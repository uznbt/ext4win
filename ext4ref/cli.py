"""CLI: python -m ext4ref <perintah> <sumber> ...

Sumber bisa berupa file image (``D:\\image.ext4``) atau partisi Linux asli
dengan format ``part:DISK:PART`` / ``part:auto``.
"""

from __future__ import annotations

import argparse
import os
import sys
import time

from . import __version__
from .fs import Ext4Error, Ext4FS, NotSupported
from .source import Source, parse_source


def _human(size: int) -> str:
    units = ("B", "K", "M", "G", "T")
    value = float(size)
    for unit in units:
        if value < 1024 or unit == units[-1]:
            return f"{value:.0f}{unit}" if unit == "B" else f"{value:.1f}{unit}"
        value /= 1024
    return f"{size}B"


def _fmt_time(ts: int) -> str:
    try:
        return time.strftime("%Y-%m-%d %H:%M", time.localtime(ts))
    except (OverflowError, OSError, ValueError):
        return str(ts)


def _is_admin() -> bool:
    if os.name != "nt":
        return False
    try:
        import ctypes

        return bool(ctypes.windll.shell32.IsUserAnAdmin())
    except Exception:
        return False


def cmd_doctor(args) -> int:
    """Diagnostik sumber ext4: admin/broker, volume ter-mount, journal, writability."""
    from .device import physical_drive_number

    src = _resolve_source(args)
    print(f"sumber        : {src.describe()}")
    if _use_broker(args) and src.is_physical:
        try:
            from .broker import load_broker_config

            config = load_broker_config()
            print(f"broker        : aktif (pipe {config.pipe_name})")
            print(f"config        : {config.path}")
            for entry in config.allowed:
                print(f"  allow       : {entry.describe()}")
        except Ext4Error as exc:
            print(f"broker        : GAGAL: {exc}", file=sys.stderr)
            return 2
    else:
        print(
            "administrator : "
            f"{'ya' if _is_admin() else 'TIDAK (raw write butuh admin atau --broker)'}"
        )

    if src.is_physical:
        disk_number = src.disk_number
        if disk_number is None:
            disk_number = physical_drive_number(src.path)
        if disk_number is not None:
            from .partition import mounted_volumes_on_disk

            volumes = mounted_volumes_on_disk(disk_number)
            if volumes:
                print(
                    "volume mounted: "
                    + ", ".join(str(volume) for volume in volumes)
                )
                print(
                    "  -> Windows biasanya menolak raw write selama volume di "
                    "disk ini ter-mount; lepaskan drive letter dulu."
                )
            else:
                print("volume mounted: tidak ada")

    try:
        with Ext4FS(
            device=_open_device(src, False, args),
            verify=not getattr(args, "no_verify", False),
        ) as fs:
            info = fs.volume_info()
            print(f"ext4          : ya (block size {info.block_size})")
            print(f"journal       : {info.journal_state}")
            print(f"needs_recovery: {fs.sb.needs_recovery}")
            print(f"state_valid   : {fs.sb.state_valid}")
            print(f"metadata_csum : {fs.sb.has_metadata_csum}")
            ok, reason = fs.writable_status()
            print(f"bisa ditulis  : {'ya' if ok else 'TIDAK'}")
            if reason:
                print(f"  alasan      : {reason}")
            _print_warnings(fs)
    except (Ext4Error, OSError) as exc:
        print(f"gagal membuka ext4: {exc}", file=sys.stderr)
        return 2

    if getattr(args, "check_write", False) and src.is_physical:
        try:
            dev = _open_device(src, True, args)
            dev.close()
            print("akses tulis   : device bisa dibuka untuk write")
        except (OSError, Ext4Error) as exc:
            print(f"akses tulis   : GAGAL: {exc}", file=sys.stderr)
            return 1
    return 0


def _confirm_raw_write(src: Source, args) -> None:
    """Minta konfirmasi sebelum menulis ke device fisik."""
    if not src.is_physical:
        return
    warning = (
        f"PERINGATAN: menulis langsung ke {src.describe()}.\n"
        "  - Pastikan partisi TIDAK sedang di-mount Linux.\n"
        "  - Backup data; operasi ini tidak memakai jbd2 dan tidak atomic.\n"
        "  - Setelah selesai, jalankan e2fsck -fn di Linux."
    )
    from .device import physical_drive_number

    disk_number = src.disk_number
    if disk_number is None:
        disk_number = physical_drive_number(src.path)
    if disk_number is not None:
        from .partition import mounted_volumes_on_disk

        volumes = mounted_volumes_on_disk(disk_number)
        if volumes:
            names = ", ".join(str(volume) for volume in volumes)
            warning += (
                f"\n  - PERINGATAN: volume berikut masih ter-mount di disk "
                f"{disk_number}: {names}.\n"
                "    Windows biasanya menolak penulisan raw selama volume itu "
                "ter-mount. Lepaskan drive letter-nya lebih dulu (jangan lepas "
                "volume sistem C:)."
            )
    if getattr(args, "force", False) or os.environ.get("EXT4WIN_ASSUME_YES") == "1":
        print(warning, file=sys.stderr)
        return
    print(warning, file=sys.stderr)
    if not sys.stdin.isatty():
        raise Ext4Error(
            "menulis ke device fisik membutuhkan konfirmasi. "
            "Jalankan ulang dengan --force (atau set EXT4WIN_ASSUME_YES=1)."
        )
    try:
        answer = input("Ketik YES untuk melanjutkan: ").strip()
    except EOFError:
        answer = ""
    if answer != "YES":
        raise Ext4Error("dibatalkan oleh pengguna")


def _use_broker(args) -> bool:
    return bool(getattr(args, "broker", False))


def _resolve_source(args) -> Source:
    """Resolve sumber, memakai config broker bila ``--broker`` aktif.

    Untuk file image, broker tidak diperlukan; ``resolve_broker_source``
    otomatis kembali ke :func:`parse_source`.
    """
    src = getattr(args, "_source", None)
    if src is not None:
        return src

    if _use_broker(args):
        from .broker import resolve_broker_source

        src = resolve_broker_source(
            args.image,
            allow_unverified=getattr(args, "allow_unverified", False),
        )
    else:
        src = parse_source(
            args.image,
            allow_unverified=getattr(args, "allow_unverified", False),
        )
    args._source = src
    return src


def _open_device(src: Source, writable: bool, args):
    """Buka device langsung (admin) atau lewat broker (user biasa)."""
    if _use_broker(args) and src.is_physical:
        from .broker import open_broker_device

        return open_broker_device(src, writable=writable)
    return src.open(writable=writable)


def _open(args, writable: bool = False) -> Ext4FS:
    src = _resolve_source(args)
    if writable:
        _confirm_raw_write(src, args)
    dev = _open_device(src, writable, args)
    return Ext4FS(
        device=dev,
        writable=writable,
        verify=not getattr(args, "no_verify", False),
    )


def _print_warnings(fs: Ext4FS) -> None:
    for warning in fs.warnings:
        print(f"peringatan: {warning}", file=sys.stderr)


def cmd_info(args) -> int:
    with _open(args) as fs:
        info = fs.volume_info()
        print(f"volume      : {info.volume_name!r}")
        print(f"uuid        : {info.uuid}")
        print(f"block size  : {info.block_size}")
        print(f"blocks      : {info.blocks_count} ({_human(info.blocks_count * info.block_size)})")
        print(f"inodes      : {info.inodes_count} (size {info.inode_size})")
        print(f"free        : {info.free_blocks} blok, {info.free_inodes} inode")
        print(f"groups      : {info.groups}")
        print(f"fitur       : {', '.join(info.features) or '-'}")
        sb = fs.sb
        print(f"needs_recovery: {sb.needs_recovery}")
        print(f"metadata_csum : {sb.has_metadata_csum}")
        print(f"journal       : {info.journal_state}")
        _print_warnings(fs)
    return 0


def cmd_partitions(args) -> int:
    if _use_broker(args):
        from .broker import load_broker_config

        try:
            config = load_broker_config()
        except Ext4Error as exc:
            print(f"Error: {exc}", file=sys.stderr)
            return 2
        print(f"Broker aktif (pipe {config.pipe_name})")
        print(f"Config: {config.path}")
        print(f"{'SPEC':<14} {'UKURAN':>10}  {'MODE':<8} DEVICE")
        print("-" * 78)
        for entry in config.allowed:
            if entry.disk_number >= 0 and entry.partition_number >= 0:
                spec = f"part:{entry.disk_number}:{entry.partition_number}"
            else:
                spec = f"raw:{entry.device}:{entry.offset}:{entry.size}"
            mode = "auto" if entry.auto else "manual"
            print(
                f"{spec:<14} {_human(entry.size):>10}  {mode:<8} "
                f"{entry.device} @ {entry.offset}"
            )
        print("-" * 78)
        print("Tidak perlu Administrator. Contoh: python -m ext4ref info "
              f"{spec} --broker")
        return 0

    from .partition import find_ext4_partitions

    parts = find_ext4_partitions(include_unverified=True)
    if not parts:
        print(
            "Tidak ada partisi Linux/ext4 yang terdeteksi.\n"
            "Tanpa Administrator, gunakan --broker setelah instalasi sekali "
            "(broker\\install-broker.ps1).",
            file=sys.stderr,
        )
        return 1

    print(f"{'SPEC':<14} {'UKURAN':>10}  {'STATUS':<20} DEVICE")
    print("-" * 78)
    for part in parts:
        if part.verified:
            status = "ext4"
        elif "akses ditolak" in part.error:
            status = "butuh Administrator"
        elif "magic" in part.error:
            status = "bukan ext4"
        else:
            status = "gagal probe"
        print(
            f"{part.spec:<14} {_human(part.size):>10}  {status:<20} "
            f"{part.disk_path} @ {part.offset}"
        )
        if not part.verified and status == "gagal probe":
            print(f"  {part.error.splitlines()[0]}")
    print("-" * 78)
    print("Contoh: python -m ext4ref info " + parts[0].spec)
    return 0


def cmd_ls(args) -> int:
    with _open(args) as fs:
        inode = fs.resolve(args.path)
        if not inode.is_dir:
            _print_entry(fs, args.path.rsplit("/", 1)[-1] or args.path, inode, args.long)
            return 0
        entries = sorted(fs.listdir(inode), key=lambda e: e.name)
        for entry in entries:
            if entry.name in (b".", b".."):
                continue
            try:
                child = fs.inode(entry.inode)
            except Ext4Error as exc:
                print(f"??? {entry.name_str}: {exc}", file=sys.stderr)
                continue
            _print_entry(fs, entry.name_str, child, args.long)
        _print_warnings(fs)
    return 0


def _print_entry(fs: Ext4FS, name: str, inode, long: bool) -> None:
    if long:
        suffix = ""
        if inode.is_symlink:
            try:
                suffix = " -> " + fs.readlink(inode)
            except Ext4Error:
                suffix = " -> ?"
        print(
            f"{inode.mode_str()} {inode.uid:>5}:{inode.gid:<5} "
            f"{_human(inode.size):>8} {_fmt_time(inode.mtime)} {name}{suffix}"
        )
    else:
        print(name)


def cmd_cat(args) -> int:
    with _open(args) as fs:
        data = fs.read_file(args.path)
        sys.stdout.buffer.write(data)
        sys.stdout.buffer.flush()
    return 0


def cmd_stat(args) -> int:
    with _open(args) as fs:
        inode = fs.resolve(args.path)
        print(f"inode       : {inode.ino}")
        print(f"mode        : {inode.mode_str()} (0o{inode.mode:o})")
        print(f"uid:gid     : {inode.uid}:{inode.gid}")
        print(f"size        : {inode.size}")
        print(f"links       : {inode.links_count}")
        print(f"blocks      : {inode.blocks_count} (512B)")
        print(f"flags       : 0x{inode.flags:08X}")
        print(f"extents     : {inode.uses_extents}")
        print(f"mtime       : {_fmt_time(inode.mtime)}")
        if inode.is_symlink:
            print(f"target      : {fs.readlink(inode)}")
    return 0


def cmd_tree(args) -> int:
    with _open(args) as fs:
        for path, inode in fs.walk(args.path, max_depth=args.depth):
            if path == "/":
                depth = 0
            else:
                depth = path.count("/")
                if args.path != "/":
                    depth -= args.path.count("/")
                depth = max(0, depth)
            suffix = "/" if inode.is_dir and path != "/" else ""
            print(f"{'  ' * depth}{path.rsplit('/', 1)[-1] or '/'}{suffix}")
    return 0


def cmd_extract(args) -> int:
    dest_root = os.path.abspath(args.dest)
    os.makedirs(dest_root, exist_ok=True)
    count = 0

    with _open(args) as fs:
        base = fs.resolve(args.path)
        for path, inode in fs.walk(base, max_depth=args.depth):
            rel = path.lstrip("/")
            if args.path not in ("/", "") and rel.startswith(args.path.strip("/")):
                rel = rel[len(args.path.strip("/")) :].lstrip("/")
            rel = rel.replace("/", os.sep)
            target = os.path.join(dest_root, rel) if rel else dest_root

            safe = os.path.abspath(target)
            if not safe.startswith(dest_root):
                print(f"lewati path tidak aman: {path}", file=sys.stderr)
                continue

            if inode.is_dir:
                os.makedirs(target, exist_ok=True)
            elif inode.is_symlink:
                link = fs.readlink(inode)
                print(f"symlink {path} -> {link} (dilewati)", file=sys.stderr)
            else:
                os.makedirs(os.path.dirname(target) or dest_root, exist_ok=True)
                with open(target, "wb") as f:
                    f.write(fs.read_file(inode))
                count += 1

    print(f"{count} file diekstrak ke {dest_root}")
    return 0


def cmd_mkdir(args) -> int:
    with _open(args, writable=True) as fs:
        fs.mkdir(args.path)
        _print_warnings(fs)
    print(f"direktori dibuat: {args.path}")
    return 0


def cmd_put(args) -> int:
    with open(args.src, "rb") as f:
        data = f.read()
    with _open(args, writable=True) as fs:
        fs.write_file(args.dst, data)
        _print_warnings(fs)
    print(f"file disalin ke {args.dst} ({len(data)} byte)")
    return 0


def cmd_rm(args) -> int:
    with _open(args, writable=True) as fs:
        inode = fs.resolve(args.path)
        if inode.is_dir:
            fs.rmdir(args.path)
            print(f"direktori dihapus: {args.path}")
        else:
            fs.unlink(args.path)
            print(f"file dihapus: {args.path}")
        _print_warnings(fs)
    return 0


def cmd_mount(args) -> int:
    from .mounter import mount_ext4

    src = _resolve_source(args)
    writable = not args.read_only
    if writable:
        _confirm_raw_write(src, args)

    return mount_ext4(
        source=src,
        drive=args.drive,
        writable=writable,
        open_explorer=not args.no_open,
        daemon_mode=not args.background,
        broker=_use_broker(args),
    )


def cmd_winfsp(args) -> int:
    """Mount ext4 read-only sebagai drive Windows memakai WinFsp.

    Berbeda dari ``mount`` (staging + ``subst``), mount ini membaca langsung
    dari partisi melalui engine ``ext4ref`` dan tidak menyalin isi filesystem.
    """
    from .mounter import _norm_drive, get_free_drive_letter
    from .winfsp_fs import serve_winfsp

    source = _resolve_source(args)
    drive = _norm_drive(args.drive) or get_free_drive_letter()
    if os.path.exists(drive + "\\"):
        print(f"Error: Drive {drive} sudah digunakan.", file=sys.stderr)
        return 1

    dev = _open_device(source, writable=False, args=args)
    fs = Ext4FS(
        device=dev,
        writable=False,
        verify=not getattr(args, "no_verify", False),
    )
    try:
        info = fs.volume_info()
        print(f"Sumber : {source.describe()}")
        print(
            f"Volume : {info.volume_name or '(tanpa nama)'} | "
            f"{info.blocks_count * info.block_size / (1024**3):.1f} GB | "
            f"journal={info.journal_state}"
        )
        print(f"Mode   : Read-only (WinFsp), drive {drive}")
        return serve_winfsp(
            fs,
            drive,
            volume_label=info.volume_name,
            open_explorer=not args.no_open,
            debug=args.debug,
        )
    except BaseException:
        fs.close()
        raise


def cmd_unmount(args) -> int:
    from .mounter import unmount_ext4

    return unmount_ext4(args.drive)


def _add_common(p: argparse.ArgumentParser) -> None:
    # SUPPRESS supaya nilai global (sebelum subcommand) tidak ditimpa default.
    p.add_argument(
        "--force",
        action="store_true",
        default=argparse.SUPPRESS,
        help="lewati konfirmasi tulis ke device fisik",
    )
    p.add_argument(
        "--no-verify",
        action="store_true",
        default=argparse.SUPPRESS,
        help="lewati verifikasi checksum metadata",
    )
    p.add_argument(
        "--allow-unverified",
        action="store_true",
        help="izinkan part:... walau probe ext4 gagal",
    )
    p.add_argument(
        "--broker",
        action="store_true",
        default=argparse.SUPPRESS,
        help="akses partisi fisik lewat service broker (tanpa Administrator)",
    )


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="ext4ref", description="Alat inspeksi & manipulasi filesystem ext4"
    )
    parser.add_argument("--version", action="version", version=__version__)
    parser.add_argument(
        "--no-verify",
        action="store_true",
        help="lewati verifikasi checksum metadata",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="lewati konfirmasi tulis ke partisi fisik",
    )
    parser.add_argument(
        "--broker",
        action="store_true",
        help="akses partisi fisik lewat service broker (tanpa Administrator)",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("partitions", help="daftar partisi Linux/ext4 yang terdeteksi")
    p.add_argument(
        "--broker",
        action="store_true",
        default=argparse.SUPPRESS,
        help="tampilkan allowlist broker, tanpa membuka raw disk",
    )
    p.set_defaults(func=cmd_partitions)

    p = sub.add_parser(
        "doctor",
        help="diagnostik admin/broker, volume ter-mount, journal, dan izin tulis",
    )
    p.add_argument("image")
    p.add_argument(
        "--check-write",
        action="store_true",
        help="coba buka device fisik untuk write (tidak menulis data)",
    )
    _add_common(p)
    p.set_defaults(func=cmd_doctor)

    p = sub.add_parser("info", help="tampilkan info superblock")
    p.add_argument("image")
    _add_common(p)
    p.set_defaults(func=cmd_info)

    p = sub.add_parser("ls", help="daftar isi direktori")
    p.add_argument("image")
    p.add_argument("path", nargs="?", default="/")
    p.add_argument("-l", "--long", action="store_true")
    _add_common(p)
    p.set_defaults(func=cmd_ls)

    p = sub.add_parser("cat", help="cetak isi file ke stdout")
    p.add_argument("image")
    p.add_argument("path")
    _add_common(p)
    p.set_defaults(func=cmd_cat)

    p = sub.add_parser("stat", help="info satu inode")
    p.add_argument("image")
    p.add_argument("path")
    _add_common(p)
    p.set_defaults(func=cmd_stat)

    p = sub.add_parser("tree", help="tampilkan pohon direktori")
    p.add_argument("image")
    p.add_argument("path", nargs="?", default="/")
    p.add_argument("--depth", type=int, default=16)
    _add_common(p)
    p.set_defaults(func=cmd_tree)

    p = sub.add_parser("extract", help="ekstrak file/direktori ke folder lokal")
    p.add_argument("image")
    p.add_argument("path")
    p.add_argument("dest")
    p.add_argument("--depth", type=int, default=64)
    _add_common(p)
    p.set_defaults(func=cmd_extract)

    p = sub.add_parser("mkdir", help="buat direktori baru")
    p.add_argument("image")
    p.add_argument("path")
    _add_common(p)
    p.set_defaults(func=cmd_mkdir)

    p = sub.add_parser("put", help="salin file dari Windows ke image/partisi ext4")
    p.add_argument("image")
    p.add_argument("src")
    p.add_argument("dst")
    _add_common(p)
    p.set_defaults(func=cmd_put)

    p = sub.add_parser("rm", help="hapus file atau direktori kosong")
    p.add_argument("image")
    p.add_argument("path")
    _add_common(p)
    p.set_defaults(func=cmd_rm)

    p = sub.add_parser(
        "mount",
        help="mount image/partisi ext4 ke Windows File Manager",
    )
    p.add_argument("image", help="image atau part:DISK:PART / part:auto")
    p.add_argument(
        "drive",
        nargs="?",
        default=None,
        help="contoh: Z: atau E: (otomatis jika kosong)",
    )
    p.add_argument("--read-only", action="store_true", help="mount mode hanya-baca")
    p.add_argument("--no-open", action="store_true", help="jangan otomatis buka File Explorer")
    p.add_argument(
        "--background",
        action="store_true",
        help="langsung return setelah mount tanpa loop sinkronisasi",
    )
    _add_common(p)
    p.set_defaults(func=cmd_mount)

    p = sub.add_parser(
        "winfsp",
        help="mount ext4 read-only sebagai drive Windows lewat WinFsp",
    )
    p.add_argument("image", help="image atau part:DISK:PART / part:auto")
    p.add_argument(
        "drive",
        nargs="?",
        default=None,
        help="contoh: Z: atau E: (otomatis jika kosong)",
    )
    p.add_argument("--no-open", action="store_true", help="jangan buka File Explorer")
    p.add_argument("--debug", action="store_true", help="log debug WinFsp")
    _add_common(p)
    p.set_defaults(func=cmd_winfsp)

    p = sub.add_parser("unmount", help="lepas drive ext4 dari Windows File Manager")
    p.add_argument("drive", help="contoh: Z:")
    p.set_defaults(func=cmd_unmount)

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except NotSupported as exc:
        print(f"tidak didukung: {exc}", file=sys.stderr)
        return 3
    except Ext4Error as exc:
        print(f"error ext4: {exc}", file=sys.stderr)
        return 2
    except OSError as exc:
        print(f"error I/O: {exc}", file=sys.stderr)
        return 1
