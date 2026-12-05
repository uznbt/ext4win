"""Mounter drive letter untuk image/partisi ext4.

Windows tidak bisa me-mount ext4 secara native. Modul ini memakai pendekatan
staging:

1. Ekstrak isi ext4 ke folder staging.
2. ``subst`` folder staging menjadi drive letter (mis. ``Z:``).
3. Selama mount, perubahan di staging disinkronkan kembali ke ext4.
4. Saat unmount, sinkronisasi terakhir dijalankan lalu ``subst /d``.

Ini **bukan** kernel mount. Aplikasi melihat drive letter biasa, tetapi
metadata/atribut Linux (permission, symlink asli, xattr) tidak sepenuhnya
dipertahankan. Untuk partisi fisik, mode tulis memerlukan Administrator dan
konfirmasi (lihat ``--force`` di CLI).
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

from .errors import AlreadyExists, Ext4Error, NotFound
from .fs import Ext4FS
from .source import Source, SourceError, parse_source, source_from_dict

MOUNTS_DIR = (
    Path(os.environ.get("LOCALAPPDATA", os.path.expanduser("~")))
    / "ext4win"
    / "mounts"
)
ACTIVE_MOUNTS_FILE = MOUNTS_DIR / "active.json"


# --------------------------------------------------------------------- helpers


def _norm_drive(drive: str | None) -> str | None:
    if not drive:
        return None
    text = drive.upper().rstrip("\\")
    if not text.endswith(":"):
        text += ":"
    return text


def get_free_drive_letter() -> str:
    """Cari drive letter yang belum dipakai, mulai dari Z: mundur ke E:."""
    existing = set()
    for letter in "ABCDEFGHIJKLMNOPQRSTUVWXYZ":
        if os.path.exists(f"{letter}:\\"):
            existing.add(letter)
    for letter in "ZYXWVUTSRQPONMLKJIHGFED":
        if letter not in existing:
            return f"{letter}:"
    raise RuntimeError("Tidak ada drive letter bebas yang tersedia.")


def _load_active_mounts() -> dict:
    if ACTIVE_MOUNTS_FILE.exists():
        try:
            with open(ACTIVE_MOUNTS_FILE, "r", encoding="utf-8") as f:
                data = json.load(f)
                return data if isinstance(data, dict) else {}
        except (OSError, json.JSONDecodeError):
            return {}
    return {}


def _save_active_mount(drive: str, info: dict) -> None:
    MOUNTS_DIR.mkdir(parents=True, exist_ok=True)
    mounts = _load_active_mounts()
    mounts[drive.upper().rstrip("\\")] = info
    tmp = ACTIVE_MOUNTS_FILE.with_suffix(".tmp")
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(mounts, f, indent=2)
    os.replace(tmp, ACTIVE_MOUNTS_FILE)


def _remove_active_mount(drive: str) -> None:
    mounts = _load_active_mounts()
    key = drive.upper().rstrip("\\")
    if key in mounts:
        del mounts[key]
        MOUNTS_DIR.mkdir(parents=True, exist_ok=True)
        tmp = ACTIVE_MOUNTS_FILE.with_suffix(".tmp")
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(mounts, f, indent=2)
        os.replace(tmp, ACTIVE_MOUNTS_FILE)


def _hash_file(path: Path) -> str:
    h = hashlib.sha256()
    try:
        with open(path, "rb") as f:
            while chunk := f.read(65536):
                h.update(chunk)
        return h.hexdigest()
    except OSError:
        return ""


def _save_hashes(path: Path, hashes: dict[str, str]) -> None:
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_suffix(".tmp")
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(hashes, f, indent=2)
        os.replace(tmp, path)
    except OSError:
        pass


def _load_hashes(path: Path) -> dict[str, str]:
    if not path or not path.exists():
        return {}
    try:
        with open(path, "r", encoding="utf-8") as f:
            data = json.load(f)
        return {str(k): str(v) for k, v in data.items()} if isinstance(data, dict) else {}
    except (OSError, json.JSONDecodeError):
        return {}


def _matches_filter(rel: str, extract_paths: list[str] | None) -> bool:
    if not extract_paths:
        return True
    for entry in extract_paths:
        clean = entry.strip("/")
        if not clean:
            return True
        if rel == clean or rel.startswith(clean + "/"):
            return True
    return False


def _source_from_info(info: dict) -> Source:
    if "path" in info:
        return Source(
            kind=str(info.get("kind") or "raw"),
            path=str(info["path"]),
            offset=int(info.get("offset") or 0),
            size=int(info.get("size") or 0),
            disk_number=info.get("disk_number"),
            partition_number=info.get("partition_number"),
        )
    if "source" in info:
        return parse_source(info["source"])
    if "image" in info:
        return parse_source(info["image"])
    raise SourceError("record mount tidak memiliki sumber ext4")


# ------------------------------------------------------------------ extraction


def extract_ext4_to_dir(
    fs: Ext4FS,
    staging_dir: Path,
    max_files: int = 0,
    extract_paths: list[str] | None = None,
) -> dict[str, str]:
    """Ekstrak file ext4 ke staging dan catat checksum awal.

    Nilai ``known_hashes`` untuk symlink diberi prefix ``symlink:`` supaya
    tidak ikut disinkronkan sebagai file biasa.
    """
    staging_dir.mkdir(parents=True, exist_ok=True)
    file_hashes: dict[str, str] = {}
    file_count = 0

    for path_str, inode in fs.walk("/"):
        rel = path_str.lstrip("/")
        if not rel:
            continue
        if not _matches_filter(rel, extract_paths):
            continue

        local_target = staging_dir / Path(rel.replace("/", os.sep))

        try:
            if inode.is_dir:
                local_target.mkdir(parents=True, exist_ok=True)
            elif inode.is_symlink:
                if max_files > 0 and file_count >= max_files:
                    break
                target = fs.readlink(inode)
                local_target.parent.mkdir(parents=True, exist_ok=True)
                with open(local_target, "w", encoding="utf-8") as f:
                    f.write(f"-> {target}")
                file_hashes[rel] = f"symlink:{target}"
                file_count += 1
            else:
                if max_files > 0 and file_count >= max_files:
                    break
                local_target.parent.mkdir(parents=True, exist_ok=True)
                data = fs.read_file(inode)
                with open(local_target, "wb") as f:
                    f.write(data)
                file_hashes[rel] = hashlib.sha256(data).hexdigest()
                file_count += 1
        except OSError as exc:
            print(f"  [extract error] {rel}: {exc}", file=sys.stderr)

    return file_hashes


# ------------------------------------------------------------------ sync back


def sync_staging_to_ext4(
    fs: Ext4FS,
    staging_dir: Path,
    known_hashes: dict[str, str],
) -> tuple[int, int, int]:
    """Sinkronkan perubahan staging kembali ke ext4.

    Returns: (jumlah dibuat, diperbarui, dihapus).
    """
    if not fs.writable:
        return (0, 0, 0)

    created = updated = deleted = 0
    current_local_files: set[str] = set()

    for root, dirs, files in os.walk(staging_dir):
        for d in dirs:
            full = Path(root) / d
            rel = full.relative_to(staging_dir).as_posix()
            try:
                fs.resolve("/" + rel)
            except NotFound:
                try:
                    fs.mkdir("/" + rel)
                    print(f"  [sync] direktori dibuat di ext4: /{rel}")
                except Exception as exc:
                    print(f"  [sync error] gagal mkdir /{rel}: {exc}")

        for file in files:
            full = Path(root) / file
            rel = full.relative_to(staging_dir).as_posix()
            current_local_files.add(rel)

            prev_hash = known_hashes.get(rel)
            if prev_hash is not None and prev_hash.startswith("symlink:"):
                # Marker symlink yang dibuat saat ekstraksi; jangan diunggah.
                continue

            curr_hash = _hash_file(full)
            if prev_hash is None:
                try:
                    with open(full, "rb") as f:
                        data = f.read()
                    fs.create_file("/" + rel, data)
                    known_hashes[rel] = curr_hash
                    created += 1
                    print(f"  [sync] file baru ditambahkan ke ext4: /{rel} ({len(data)} byte)")
                except AlreadyExists:
                    try:
                        with open(full, "rb") as f:
                            data = f.read()
                        fs.write_file("/" + rel, data)
                        known_hashes[rel] = curr_hash
                        updated += 1
                    except Exception as exc:
                        print(f"  [sync error] gagal update /{rel}: {exc}")
                except Exception as exc:
                    print(f"  [sync error] gagal membuat /{rel}: {exc}")
            elif curr_hash != prev_hash:
                try:
                    with open(full, "rb") as f:
                        data = f.read()
                    fs.write_file("/" + rel, data)
                    known_hashes[rel] = curr_hash
                    updated += 1
                    print(f"  [sync] file diperbarui di ext4: /{rel} ({len(data)} byte)")
                except Exception as exc:
                    print(f"  [sync error] gagal update /{rel}: {exc}")

    # File yang dihapus di Windows.
    for rel in list(known_hashes.keys()):
        if rel in current_local_files:
            continue
        try:
            fs.unlink("/" + rel)
            del known_hashes[rel]
            deleted += 1
            print(f"  [sync] file dihapus dari ext4: /{rel}")
        except NotFound:
            del known_hashes[rel]
        except Exception as exc:
            print(f"  [sync error] gagal unlink /{rel}: {exc}")

    fs.flush()
    return (created, updated, deleted)


# --------------------------------------------------------------------- mount


def mount_ext4(
    image_path: str | os.PathLike[str] | None = None,
    drive: str | None = None,
    writable: bool = True,
    open_explorer: bool = True,
    daemon_mode: bool = True,
    source: Source | str | None = None,
    max_files: int = 0,
    extract_paths: list[str] | None = None,
    broker: bool = False,
) -> int:
    """Mount image/partisi ext4 ke File Manager Windows sebagai drive letter."""
    if source is None:
        if image_path is None:
            print("Error: sumber ext4 tidak diberikan.", file=sys.stderr)
            return 1
        source = parse_source(image_path)
    elif isinstance(source, str):
        source = parse_source(source)

    if sys.platform != "win32":
        print("Error: mount drive letter hanya didukung di Windows.", file=sys.stderr)
        return 1

    drive = _norm_drive(drive) or get_free_drive_letter()
    if os.path.exists(drive + "\\"):
        print(f"Error: Drive {drive} sudah digunakan.", file=sys.stderr)
        return 1

    staging_dir = MOUNTS_DIR / drive[0].lower() / "root"
    if staging_dir.exists():
        shutil.rmtree(staging_dir, ignore_errors=True)
    staging_dir.mkdir(parents=True, exist_ok=True)

    print(f"Memuat ext4: {source.describe()}")
    try:
        if broker and source.is_physical:
            from .broker import open_broker_device

            dev = open_broker_device(source, writable=writable)
        else:
            dev = source.open(writable=writable)
        fs = Ext4FS(device=dev, writable=writable, verify=True)
    except Exception as exc:
        print(f"Error membuka filesystem ext4: {exc}", file=sys.stderr)
        return 1

    if writable and source.is_physical:
        via = "lewat broker " if broker else ""
        print(
            f"PERINGATAN: mode tulis ke partisi fisik {via}tanpa jbd2. "
            "Pastikan partisi tidak dipakai Linux dan sudah di-backup.",
            file=sys.stderr,
        )

    try:
        info = fs.volume_info()
        print(
            f"  Volume: {info.volume_name or '(tanpa nama)'} | "
            f"{info.blocks_count * info.block_size / (1024**3):.1f} GB | "
            f"journal={info.journal_state}"
        )
        print(f"Mengekstrak pohon filesystem ke staging: {staging_dir} ...")
        known_hashes = extract_ext4_to_dir(
            fs,
            staging_dir,
            max_files=max_files,
            extract_paths=extract_paths,
        )
        print(f"Ekstraksi selesai ({len(known_hashes)} file terindeks).")
    except Exception as exc:
        print(f"Error saat ekstraksi: {exc}", file=sys.stderr)
        fs.close()
        return 1

    hashes_file = MOUNTS_DIR / drive[0].lower() / "hashes.json"
    _save_hashes(hashes_file, known_hashes)

    ret = subprocess.run(
        ["subst", drive, str(staging_dir)], capture_output=True, text=True
    )
    if ret.returncode != 0:
        print(f"Error menjalankan subst: {ret.stderr}", file=sys.stderr)
        fs.close()
        return ret.returncode

    _save_active_mount(
        drive,
        {
            "source": source.spec,
            "kind": source.kind,
            "path": source.path,
            "offset": source.offset,
            "size": source.size,
            "disk_number": source.disk_number,
            "partition_number": source.partition_number,
            "staging": str(staging_dir),
            "hashes": str(hashes_file),
            "writable": writable,
            "broker": broker,
            "pid": os.getpid(),
            "time": time.time(),
        },
    )

    print("=" * 60)
    print(f" BERHASIL: ext4 ter-mount di File Manager sebagai {drive}\\")
    print(f" Mode: {'Read/Write (Dua Arah)' if writable else 'Read-Only'}")
    print(f" Sumber: {source.describe()}")
    print("=" * 60)

    if open_explorer:
        print(f"Membuka Windows File Manager ({drive}\\)...")
        subprocess.Popen(["explorer.exe", drive + "\\"])

    def cleanup_handler(*_args):
        print("\nMelepas drive (unmounting)...")
        try:
            if writable:
                sync_staging_to_ext4(fs, staging_dir, known_hashes)
                _save_hashes(hashes_file, known_hashes)
        finally:
            subprocess.run(["subst", drive, "/d"], capture_output=True)
            _remove_active_mount(drive)
            fs.close()
            print(f"Drive {drive} berhasil dilepas.")
        sys.exit(0)

    if not daemon_mode:
        fs.close()
        return 0

    signal.signal(signal.SIGINT, cleanup_handler)
    signal.signal(signal.SIGTERM, cleanup_handler)

    print(f"\nSinkronisasi aktif berjalan. Tekan Ctrl+C untuk unmount {drive}.\n")
    try:
        while True:
            time.sleep(1.0)
            if writable:
                sync_staging_to_ext4(fs, staging_dir, known_hashes)
                _save_hashes(hashes_file, known_hashes)
    except KeyboardInterrupt:
        cleanup_handler()

    return 0


def mount_partition(
    disk_number: int | None = None,
    partition_number: int | None = None,
    drive: str | None = None,
    open_explorer: bool = True,
    max_files: int = 0,
    extract_paths: list[str] | None = None,
    writable: bool = False,
) -> int:
    """Mount partisi Linux asli (default read-only).

    Untuk mode tulis, panggil dengan ``writable=True`` dan pastikan partisi
    tidak sedang dipakai Linux.
    """
    if disk_number is None or partition_number is None:
        spec = "part:auto"
    else:
        spec = f"part:{disk_number}:{partition_number}"
    return mount_ext4(
        source=spec,
        drive=drive,
        writable=writable,
        open_explorer=open_explorer,
        daemon_mode=True,
        max_files=max_files,
        extract_paths=extract_paths,
    )


def unmount_ext4(drive: str) -> int:
    """Lepas drive letter dan lakukan sinkronisasi terakhir jika writable."""
    drive = _norm_drive(drive) or drive
    info = _load_active_mounts().get(drive)

    if info and info.get("writable"):
        staging_text = info.get("staging")
        staging_dir = Path(staging_text) if staging_text else None
        if staging_dir and staging_dir.exists():
            hashes_path = Path(info.get("hashes") or "")
            hashes = _load_hashes(hashes_path) if info.get("hashes") else {}
            try:
                src = _source_from_info(info)
                if info.get("broker") and src.is_physical:
                    from .broker import open_broker_device

                    dev = open_broker_device(src, writable=True)
                else:
                    dev = src.open(writable=True)
                fs = Ext4FS(device=dev, writable=True)
                try:
                    sync_staging_to_ext4(fs, staging_dir, hashes)
                finally:
                    fs.close()
                if info.get("hashes"):
                    _save_hashes(hashes_path, hashes)
            except Exception as exc:
                print(
                    f"Peringatan: sinkronisasi terakhir gagal: {exc}",
                    file=sys.stderr,
                )

    ret = subprocess.run(["subst", drive, "/d"], capture_output=True, text=True)
    _remove_active_mount(drive)
    if ret.returncode == 0:
        print(f"Drive {drive} berhasil dilepas dari Windows.")
        return 0
    print(f"Gagal melepas drive {drive}: {ret.stderr}", file=sys.stderr)
    return ret.returncode
