"""Verifikasi hasil validasi driver pada scratch image.

Dipakai oleh tests/validate_driver.ps1 setelah VHD dilepas, atau manual:

    python tests/verify_scratch_rw.py --image part.img --mode ro
    python tests/verify_scratch_rw.py --image part.img --mode rw

Mode RO memastikan image tidak berubah (bila --expect-sha diberikan) dan
isi awal masih utuh. Mode RW memeriksa hasil operasi tulis yang dilakukan
script PowerShell.
"""

from __future__ import annotations

import argparse
import hashlib
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from ext4ref import Ext4FS
from ext4ref import const

try:
    from .ext4verify import verify_image
    from .scratch_vhd import DEFAULT_TREE, _flatten_tree
except ImportError:  # discover -s tests
    from ext4verify import verify_image
    from scratch_vhd import DEFAULT_TREE, _flatten_tree


BIG_PATTERN_SIZE = 131072
BIG_TRUNCATED = 120000
BIG_GROWN = 140000
SPARSE_OFFSET = 500000
SPARSE_BYTE = 0xAB


def big_pattern() -> bytes:
    return bytes((i * 17 + 3) & 0xFF for i in range(BIG_PATTERN_SIZE))


def expected_rw_files() -> dict[str, bytes]:
    big = big_pattern()[:BIG_TRUNCATED] + b"\x00" * (BIG_GROWN - BIG_TRUNCATED)
    return {
        "/rwrenamed/renamed.txt": b"created\nappended\n",
        "/rw-big.bin": big,
        "/rw-sparse.bin": b"\x00" * SPARSE_OFFSET + bytes([SPARSE_BYTE]),
        "/rw-symlink-target.txt": b"symlink-target\n",
        # Hardlink dan rename dengan tujuan melalui symlink direktori
        # (dirlink -> dir) harus dikanonikalisasi ke /dir.
        "/dir/rw-hardlink-in-dir.txt": b"hardlink-dirlink\n",
        "/dir/rw-rename-dst.txt": b"renamed-through-dirlink\n",
        # Hardlink relatif: sumber dan alias di root.
        "/rw-hardlink-rel-source.txt": b"hardlink-relative\n",
        "/rw-hardlink-rel-alias.txt": b"hardlink-relative\n",
        # Ditulis lewat symlink: isi target berubah, bukan inode symlink.
        "/rw-link-write-target.txt": b"through-link\n",
        # FSCTL_DELETE_REPARSE_POINT mengubah symlink menjadi file kosong.
        "/rw-link-delete.txt": b"",
    }


EXPECTED_RW_SYMLINKS = {
    # mklink relatif: target disimpan apa adanya.
    "/rw-link-relative.txt": b"rw-symlink-target.txt",
    # mklink absolut di volume yang sama: driver menyimpan path absolut ext4.
    "/rw-link-absolute.txt": b"/rw-symlink-target.txt",
    "/rw-link-write.txt": b"rw-link-write-target.txt",
    # mklink /D: direktori kosong dikonversi menjadi symlink.
    "/rw-dirlink": b"dir",
}


def _names(fs: Ext4FS, path: str) -> list[str]:
    return [entry.name_str for entry in fs.listdir(path)]


def verify_ro(image: Path, expect_sha: str | None) -> None:
    verify_image(str(image))
    if expect_sha:
        actual = hashlib.sha256(image.read_bytes()).hexdigest()
        if actual != expect_sha:
            raise AssertionError(
                f"image RO berubah: sha256 {actual} != {expect_sha}"
            )

    with Ext4FS(str(image), writable=False) as fs:
        if not fs.sb.state_valid or fs.sb.needs_recovery:
            raise AssertionError("superblock tidak valid setelah mount RO")
        for path, data in _flatten_tree(DEFAULT_TREE).items():
            got = fs.read_file(path)
            if got != data:
                raise AssertionError(f"isi {path} berubah pada mount RO")
        dirlink = fs.resolve("/dirlink")
        if not dirlink.is_symlink:
            raise AssertionError("/dirlink bukan symlink direktori")
        if fs.read_file("/dirlink") != b"dir":
            raise AssertionError("target /dirlink berubah pada mount RO")

        root = _names(fs, "/")
        leaked = [name for name in root if name.startswith("rw")]
        if leaked:
            raise AssertionError(f"mount RO meninggalkan file tulis: {leaked}")


def verify_rw(image: Path) -> None:
    verify_image(str(image))

    with Ext4FS(str(image), writable=False) as fs:
        if not fs.sb.state_valid:
            raise AssertionError("superblock tidak valid setelah unmount RW")
        if fs.sb.needs_recovery:
            raise AssertionError("superblock masih butuh recovery setelah unmount")

        for path, data in _flatten_tree(DEFAULT_TREE).items():
            got = fs.read_file(path)
            if got != data:
                raise AssertionError(f"file awal {path} rusak setelah operasi RW")

        for path, expected in expected_rw_files().items():
            got = fs.read_file(path)
            if got != expected:
                if len(got) != len(expected):
                    detail = f"panjang {len(got)} != {len(expected)}"
                else:
                    first = next(
                        (i for i, (a, b) in enumerate(zip(got, expected))
                         if a != b),
                        -1,
                    )
                    detail = f"byte pertama berbeda di offset {first}"
                raise AssertionError(f"isi {path} salah: {detail}")

        # Hardlink lewat dirlink: dua nama, inode sama, link count 2.
        hl_dir = fs.resolve("/dir/rw-hardlink-in-dir.txt")
        hl_src = fs.resolve("/rw-hardlink-dirlink.txt")
        if hl_dir.ino != hl_src.ino:
            raise AssertionError("hardlink lewat dirlink memakai inode berbeda")
        if hl_src.links_count != 2:
            raise AssertionError(
                f"link count hardlink lewat dirlink salah: {hl_src.links_count}")

        # Hardlink relatif: dua nama di root, inode sama, link count 2.
        rel_src = fs.resolve("/rw-hardlink-rel-source.txt")
        rel_alias = fs.resolve("/rw-hardlink-rel-alias.txt")
        if rel_src.ino != rel_alias.ino:
            raise AssertionError("hardlink relatif memakai inode berbeda")
        if rel_src.links_count != 2:
            raise AssertionError(
                f"link count hardlink relatif salah: {rel_src.links_count}")

        root = _names(fs, "/")
        if "rw-temp.txt" in root:
            raise AssertionError("file sementara tidak terhapus")
        if "rw-del" in root:
            raise AssertionError("direktori uji hapus masih ada")
        if "rwdir" in root:
            raise AssertionError("direktori lama masih ada setelah rename")

        for path, target in EXPECTED_RW_SYMLINKS.items():
            inode = fs.resolve(path)
            if not inode.is_symlink:
                raise AssertionError(f"{path} bukan symlink setelah mklink")
            got = fs.read_file(path)
            if got != target:
                raise AssertionError(
                    f"target {path} salah: {got!r} != {target!r}")

        # Symlink direktori fixture harus tetap utuh setelah operasi tulis.
        dirlink = fs.resolve("/dirlink")
        if not dirlink.is_symlink:
            raise AssertionError("/dirlink bukan symlink setelah operasi RW")
        if fs.read_file("/dirlink") != b"dir":
            raise AssertionError("target /dirlink berubah setelah operasi RW")

        # FSCTL_DELETE_REPARSE_POINT: inode yang sama kini file reguler kosong.
        deleted = fs.resolve("/rw-link-delete.txt")
        if deleted.is_symlink:
            raise AssertionError("/rw-link-delete.txt masih symlink")
        if deleted.mode & const.S_IFMT != const.S_IFREG:
            raise AssertionError("/rw-link-delete.txt bukan file reguler")
        if deleted.size != 0:
            raise AssertionError(
                f"/rw-link-delete.txt tidak kosong: {deleted.size} byte")
        if deleted.links_count != 1:
            raise AssertionError("/rw-link-delete.txt link count salah")

        renamed = _names(fs, "/rwrenamed")
        if sorted(n for n in renamed if n not in (".", "..")) != ["renamed.txt"]:
            raise AssertionError(f"isi /rwrenamed salah: {renamed}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Verifikasi image scratch")
    parser.add_argument("--image", required=True)
    parser.add_argument("--mode", choices=("ro", "rw"), required=True)
    parser.add_argument("--expect-sha")
    args = parser.parse_args(argv)

    image = Path(args.image)
    if not image.is_file():
        print(f"image tidak ada: {image}", file=sys.stderr)
        return 2
    try:
        if args.mode == "ro":
            verify_ro(image, args.expect_sha)
        else:
            verify_rw(image)
    except AssertionError as exc:
        print(f"VERIFY FAILED: {exc}", file=sys.stderr)
        return 1
    print(f"VERIFY OK ({args.mode}): {image}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
