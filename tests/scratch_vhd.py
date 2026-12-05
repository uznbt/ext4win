"""Pembuat VHD uji coba berisi satu partisi ext4.

VHD ini dipakai untuk validasi driver kernel. Strukturnya:

    LBA 0            : MBR dengan satu partisi tipe 0x83
    offset 1 MiB     : image ext4 mentah (superblock di +1024)
    akhir file       : footer VHD fixed 512 byte

Semua operasi hanya menyentuh file VHD yang dibuat modul ini. Tidak ada
disk fisik yang disentuh.

Pemakaian:
    python tests/scratch_vhd.py build --vhd scratch.vhd --json scratch.json
    python tests/scratch_vhd.py info --vhd scratch.vhd
    python tests/scratch_vhd.py extract --vhd scratch.vhd --out part.img
"""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import struct
import sys
import uuid as uuidlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from ext4ref.mkfs import Symlink, build_image
from ext4ref.superblock import Superblock

SECTOR = 512
PARTITION_OFFSET = 1 << 20  # 1 MiB
EXT4_SUPER_OFFSET = 1024
EXT4_UUID_OFFSET = 0x68

DEFAULT_TREE = {
    "hello.txt": b"Hello from the ext4drv scratch VHD.\n",
    "readonly.txt": b"read-only probe\n",
    "dir": {
        "nested.txt": b"nested content\n",
        # Target absolut: driver harus mengubahnya menjadi path relatif
        # terhadap direktori induk symlink.
        "link-nested.txt": Symlink("/dir/nested.txt"),
    },
    # Target relatif: dipakai apa adanya oleh reparse point Windows.
    "link-hello.txt": Symlink("hello.txt"),
    # Symlink direktori: menguji komponen tengah path (dirlink\nested.txt)
    # yang sekarang diikuti oleh resolver engine/driver.
    "dirlink": Symlink("dir"),
    "big.bin": bytes((i * 31 + 7) & 0xFF for i in range(300_000)),
}


def _flatten_tree(tree: dict, prefix: str = "") -> dict[str, bytes]:
    files: dict[str, bytes] = {}
    for name, value in tree.items():
        path = f"{prefix}/{name}"
        if isinstance(value, dict):
            files.update(_flatten_tree(value, path))
        elif isinstance(value, Symlink):
            # Engine membaca isi symlink sebagai target (bukan file target),
            # sama seperti fs.read_file() pada ext4.
            files[path] = value.target.encode("utf-8")
        else:
            files[path] = bytes(value)
    return files

VHD_COOKIE = b"conectix"


def _chs(lba: int, heads: int = 16, sectors: int = 63) -> bytes:
    cylinder = lba // (heads * sectors)
    if cylinder > 1023:
        cylinder = 1023
    head = (lba // sectors) % heads
    sector = (lba % sectors) + 1
    return bytes([
        head,
        ((cylinder >> 2) & 0xC0) | (sector & 0x3F),
        cylinder & 0xFF,
    ])


def _mbr(partition_sectors: int, disk_signature: int) -> bytes:
    if partition_sectors <= 0:
        raise ValueError("ukuran partisi harus positif")
    mbr = bytearray(SECTOR)
    struct.pack_into("<I", mbr, 440, disk_signature & 0xFFFFFFFF)

    entry = bytearray(16)
    entry[0] = 0x00  # tidak bootable
    entry[1:4] = _chs(PARTITION_OFFSET // SECTOR)
    entry[4] = 0x83  # Linux
    entry[5:8] = _chs(PARTITION_OFFSET // SECTOR + partition_sectors - 1)
    struct.pack_into("<I", entry, 8, PARTITION_OFFSET // SECTOR)
    struct.pack_into("<I", entry, 12, partition_sectors)
    mbr[446:462] = entry
    mbr[510:512] = b"\x55\xAA"
    return bytes(mbr)


def _vhd_footer(size: int, unique_id: bytes | None = None,
                timestamp: int | None = None) -> bytes:
    if size % SECTOR:
        raise ValueError("ukuran disk harus kelipatan 512")
    if timestamp is None:
        epoch = dt.datetime(2000, 1, 1, tzinfo=dt.timezone.utc)
        now = dt.datetime.now(dt.timezone.utc)
        timestamp = int((now - epoch).total_seconds())

    total_sectors = size // SECTOR
    heads, sectors = 16, 63
    cylinders = max(1, total_sectors // (heads * sectors))
    if cylinders > 65535:
        cylinders = 65535

    footer = bytearray(SECTOR)
    footer[0:8] = VHD_COOKIE
    struct.pack_into(">I", footer, 8, 0x00000002)       # features
    struct.pack_into(">I", footer, 12, 0x00010000)       # versi format
    struct.pack_into(">Q", footer, 16, 0xFFFFFFFFFFFFFFFF)  # data offset
    struct.pack_into(">I", footer, 24, timestamp & 0xFFFFFFFF)
    footer[28:32] = b"win "                                # creator app
    struct.pack_into(">I", footer, 32, 0x00010000)       # creator version
    footer[36:40] = b"Wi2k"                                # creator host
    struct.pack_into(">Q", footer, 40, size)             # original size
    struct.pack_into(">Q", footer, 48, size)             # current size
    footer[56:60] = struct.pack(">HBB", cylinders, heads, sectors)
    struct.pack_into(">I", footer, 60, 2)                # fixed disk
    footer[68:84] = unique_id or uuidlib.uuid4().bytes
    footer[84] = 0
    # checksum dihitung paling akhir dengan field checksum masih nol
    struct.pack_into(">I", footer, 64, (~sum(footer)) & 0xFFFFFFFF)
    return bytes(footer)


def _read_ext4_uuid(path: Path) -> str:
    with open(path, "rb") as f:
        f.seek(EXT4_SUPER_OFFSET)
        sb_raw = f.read(1024)
    if len(sb_raw) != 1024:
        raise ValueError("image ext4 terlalu pendek")
    sb = Superblock.parse(sb_raw)
    return bytes(sb.uuid).hex()


def build_scratch_vhd(vhd_path: str | os.PathLike[str],
                      *,
                      block_size: int = 1024,
                      inode_size: int = 256,
                      groups: int = 8,
                      inodes: int = 256,
                      metadata_csum: bool = True,
                      journal: bool = True,
                      journal_blocks: int = 256,
                      tree: dict | None = None,
                      keep_raw: bool = False) -> dict:
    """Bangun VHD fixed berisi partisi ext4 dan kembalikan metadata."""
    vhd = Path(vhd_path).resolve()
    vhd.parent.mkdir(parents=True, exist_ok=True)
    raw_path = vhd.with_suffix(".ext4.raw")

    fs_uuid = uuidlib.uuid4().bytes
    builder = build_image(
        str(raw_path),
        tree if tree is not None else DEFAULT_TREE,
        block_size=block_size,
        inode_size=inode_size,
        groups=groups,
        inodes=inodes,
        metadata_csum=metadata_csum,
        journal=journal,
        journal_blocks=journal_blocks,
        uuid=fs_uuid,
    )

    raw_size = raw_path.stat().st_size
    if raw_size % SECTOR:
        raise ValueError("image ext4 tidak kelipatan 512 byte")
    part_sectors = raw_size // SECTOR
    disk_size = PARTITION_OFFSET + raw_size
    disk_size = (disk_size + SECTOR - 1) & ~(SECTOR - 1)
    part_digest = hashlib.sha256()
    with open(raw_path, "rb") as src:
        for chunk in iter(lambda: src.read(1 << 20), b""):
            part_digest.update(chunk)

    with open(vhd, "wb") as out:
        signature = int.from_bytes(builder.uuid[0:4], "little")
        out.write(_mbr(part_sectors, disk_signature=signature))
        out.write(b"\x00" * (PARTITION_OFFSET - SECTOR))
        with open(raw_path, "rb") as src:
            while True:
                chunk = src.read(1 << 20)
                if not chunk:
                    break
                out.write(chunk)
        padding = disk_size - (PARTITION_OFFSET + raw_size)
        if padding:
            out.write(b"\x00" * padding)
        out.write(_vhd_footer(disk_size))

    if not keep_raw:
        raw_path.unlink(missing_ok=True)

    uuid_hex = _read_ext4_uuid(raw_path) if keep_raw else builder.uuid.hex()
    if uuid_hex != builder.uuid.hex():
        raise AssertionError("UUID superblock tidak cocok dengan builder")

    used_tree = tree if tree is not None else DEFAULT_TREE
    files = {}
    for path, data in _flatten_tree(used_tree).items():
        files[path] = {
            "size": len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
        }

    digest = hashlib.sha256()
    with open(vhd, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)

    return {
        "vhd": str(vhd),
        "uuid": uuid_hex,
        "partition_offset": PARTITION_OFFSET,
        "partition_size": raw_size,
        "partition_sectors": part_sectors,
        "partition_sha256": part_digest.hexdigest(),
        "vhd_size": vhd.stat().st_size,
        "disk_size": disk_size,
        "block_size": builder.block_size,
        "inode_size": builder.inode_size,
        "groups": builder.groups,
        "inodes": builder.inodes,
        "journal": bool(journal),
        "metadata_csum": bool(metadata_csum),
        "files": files,
        "sha256": digest.hexdigest(),
    }


def read_vhd_info(vhd_path: str | os.PathLike[str]) -> dict:
    path = Path(vhd_path)
    size = path.stat().st_size
    if size < SECTOR * 2:
        raise ValueError("file terlalu pendek untuk VHD")
    with open(path, "rb") as f:
        mbr = f.read(SECTOR)
        f.seek(size - SECTOR)
        footer = f.read(SECTOR)

    if footer[0:8] != VHD_COOKIE:
        raise ValueError("footer VHD tidak valid")
    expected = struct.unpack_from(">I", footer, 64)[0]
    probe = bytearray(footer)
    struct.pack_into(">I", probe, 64, 0)
    actual = (~sum(probe)) & 0xFFFFFFFF
    if expected != actual:
        raise ValueError("checksum footer VHD tidak valid")

    disk_size = struct.unpack_from(">Q", footer, 48)[0]
    if disk_size + SECTOR != size:
        raise ValueError("ukuran file tidak cocok dengan footer VHD")
    disk_type = struct.unpack_from(">I", footer, 60)[0]
    if disk_type != 2:
        raise ValueError("bukan VHD fixed")

    if mbr[510:512] != b"\x55\xAA":
        raise ValueError("signature MBR tidak valid")
    entry = mbr[446:462]
    part_type = entry[4]
    start_lba = struct.unpack_from("<I", entry, 8)[0]
    sectors = struct.unpack_from("<I", entry, 12)[0]
    if part_type != 0x83 or start_lba * SECTOR != PARTITION_OFFSET or sectors == 0:
        raise ValueError("partisi MBR bukan ext4 pada offset 1 MiB")

    uuid_hex = None
    with open(path, "rb") as f:
        f.seek(PARTITION_OFFSET + EXT4_SUPER_OFFSET)
        sb_raw = f.read(1024)
    if len(sb_raw) == 1024:
        uuid_hex = bytes(Superblock.parse(sb_raw).uuid).hex()

    return {
        "vhd": str(path.resolve()),
        "uuid": uuid_hex,
        "partition_offset": start_lba * SECTOR,
        "partition_size": sectors * SECTOR,
        "vhd_size": size,
        "disk_size": disk_size,
        "disk_type": disk_type,
    }


def extract_partition(vhd_path: str | os.PathLike[str],
                      out_path: str | os.PathLike[str]) -> dict:
    info = read_vhd_info(vhd_path)
    out = Path(out_path)
    out.parent.mkdir(parents=True, exist_ok=True)
    with open(vhd_path, "rb") as src, open(out, "wb") as dst:
        src.seek(info["partition_offset"])
        remaining = info["partition_size"]
        while remaining:
            chunk = src.read(min(1 << 20, remaining))
            if not chunk:
                raise ValueError("VHD terpotong saat ekstraksi")
            dst.write(chunk)
            remaining -= len(chunk)
    info["extracted"] = str(out.resolve())
    return info


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Pembuat VHD uji ext4")
    sub = parser.add_subparsers(dest="command", required=True)

    build = sub.add_parser("build", help="bangun VHD + partisi ext4")
    build.add_argument("--vhd", required=True)
    build.add_argument("--json")
    build.add_argument("--block-size", type=int, default=1024)
    build.add_argument("--inode-size", type=int, default=256)
    build.add_argument("--groups", type=int, default=8)
    build.add_argument("--inodes", type=int, default=256)
    build.add_argument("--no-journal", action="store_true")
    build.add_argument("--no-csum", action="store_true")
    build.add_argument("--journal-blocks", type=int, default=256)
    build.add_argument("--keep-raw", action="store_true")

    info = sub.add_parser("info", help="baca metadata VHD")
    info.add_argument("--vhd", required=True)

    extract = sub.add_parser("extract", help="ekstrak partisi ext4")
    extract.add_argument("--vhd", required=True)
    extract.add_argument("--out", required=True)

    args = parser.parse_args(argv)
    if args.command == "build":
        meta = build_scratch_vhd(
            args.vhd,
            block_size=args.block_size,
            inode_size=args.inode_size,
            groups=args.groups,
            inodes=args.inodes,
            metadata_csum=not args.no_csum,
            journal=not args.no_journal,
            journal_blocks=args.journal_blocks,
            keep_raw=args.keep_raw,
        )
        text = json.dumps(meta, indent=2)
        if args.json:
            Path(args.json).write_text(text + "\n", encoding="utf-8")
        print(text)
        return 0
    if args.command == "info":
        print(json.dumps(read_vhd_info(args.vhd), indent=2))
        return 0
    if args.command == "extract":
        print(json.dumps(extract_partition(args.vhd, args.out), indent=2))
        return 0
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
