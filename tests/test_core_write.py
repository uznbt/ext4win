"""Uji end-to-end engine C lewat tests/ext4ctl.exe.

Setiap kasus membangun image ext4 dengan ext4ref, menjalankan operasi
baca/tulis melalui harness C (proses terpisah, jadi setiap perintah juga
menguji mount/unmount dan persistensi on-disk), lalu memverifikasi hasilnya
dengan ext4verify.verify_image dan pembaca Python ext4ref.

Jalankan dari root proyek:
    python -m unittest tests.test_core_write -v
"""

from __future__ import annotations

import os
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

from ext4ref import Ext4FS
from ext4ref import const
from ext4ref.mkfs import build_image

try:
    from .ext4verify import verify_image
except ImportError:  # discover -s tests mengimpor modul sebagai top-level
    from ext4verify import verify_image

ROOT = Path(__file__).resolve().parent.parent
# Di Windows default-nya ext4ctl.exe; di Linux set EXT4CTL ke binary hasil
# kompilasi GCC, mis. EXT4CTL=/tmp/opencode/ext4ctl-linux.
CTL = Path(os.environ.get("EXT4CTL", ROOT / "tests" / "ext4ctl.exe"))


def _run(image: Path, *args: str, stdin: bytes | None = None,
         expect: int = 0) -> subprocess.CompletedProcess:
    proc = subprocess.run(
        [str(CTL), str(image), *args],
        input=stdin if stdin is not None else b"",
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )
    if proc.returncode != expect:
        raise AssertionError(
            f"{' '.join(args)} -> rc={proc.returncode}, expected {expect}\n"
            f"stdout: {proc.stdout[-2000:]!r}\n"
            f"stderr: {proc.stderr[-2000:]!r}"
        )
    return proc


def _read(image: Path, path: str) -> bytes:
    with Ext4FS(str(image), writable=False) as fs:
        return fs.read_file(path)


def _names(image: Path, path: str) -> list[str]:
    with Ext4FS(str(image), writable=False) as fs:
        return [entry.name_str for entry in fs.listdir(path)]


def _resolve(image: Path, path: str) -> tuple[str, int | None]:
    """Jalankan perintah resolve harness; kembalikan (path, ino opsional)."""
    proc = _run(image, "resolve", path)
    values: dict[str, str] = {}
    for line in proc.stdout.decode().splitlines():
        key, sep, value = line.partition("=")
        if sep:
            values[key] = value
    return values["path"], (int(values["ino"]) if "ino" in values else None)


def _stat(image: Path, path: str) -> dict[str, int]:
    """Jalankan perintah stat harness; semua nilai dikembalikan sebagai int."""
    proc = _run(image, "stat", path)
    values: dict[str, int] = {}
    for line in proc.stdout.decode().splitlines():
        key, sep, value = line.partition("=")
        if sep:
            values[key] = int(value, 0)
    return values


def _patch_features(image: Path, *, compat: int | None = None,
                    incompat: int | None = None,
                    ro_compat: int | None = None) -> None:
    """Ubah feature bit superblock tanpa memperbarui checksum.

    Cukup untuk menguji penolakan mount; image hasil patch tidak diverifikasi
    ulang.
    """
    data = bytearray(image.read_bytes())
    base = const.EXT4_SUPER_OFFSET
    if compat is not None:
        struct.pack_into("<I", data, base + 0x5C, compat)
    if incompat is not None:
        struct.pack_into("<I", data, base + 0x60, incompat)
    if ro_compat is not None:
        struct.pack_into("<I", data, base + 0x64, ro_compat)
    image.write_bytes(data)


class HarnessTest(unittest.TestCase):
    maxDiff = None

    def setUp(self) -> None:
        if not CTL.is_file():
            self.skipTest(f"harness tidak ada: {CTL}")
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.image = self.tmp / "fs.img"

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def build(self, tree: dict | None = None, **options) -> None:
        build_image(str(self.image), tree or {}, **options)


class TestWriteMatrix(HarnessTest):
    """Matriks blok/inode/checksum untuk operasi tulis umum."""

    CONFIGS = [
        dict(block_size=1024, inode_size=256, metadata_csum=False),
        dict(block_size=1024, inode_size=128, metadata_csum=True),
        dict(block_size=4096, inode_size=256, metadata_csum=False),
        dict(block_size=4096, inode_size=256, metadata_csum=True),
    ]

    def test_create_append_pwrite_truncate(self):
        base = bytes((i * 37 + 11) & 0xFF for i in range(9000))
        extra = bytes((i * 19 + 3) & 0xFF for i in range(300))
        patch = bytes((i * 7 + 1) & 0xFF for i in range(700))
        expected = bytearray(base + extra)
        expected[500:500 + len(patch)] = patch
        del expected[2000:]

        for opts in self.CONFIGS:
            with self.subTest(**opts):
                self.build(
                    {
                        "seed.txt": b"seed\n",
                        "folder": {"nested.txt": b"nested\n"},
                    },
                    **opts,
                )
                _run(self.image, "create", "/fresh.bin")
                _run(self.image, "write", "/fresh.bin", stdin=base)
                self.assertEqual(_read(self.image, "/fresh.bin"), base)

                _run(self.image, "append", "/fresh.bin", stdin=extra)
                self.assertEqual(_read(self.image, "/fresh.bin"), base + extra)

                _run(self.image, "pwrite", "/fresh.bin", "500", stdin=patch)
                full = bytearray(base + extra)
                full[500:500 + len(patch)] = patch
                self.assertEqual(_read(self.image, "/fresh.bin"), bytes(full))

                _run(self.image, "truncate", "/fresh.bin", "2000")
                self.assertEqual(_read(self.image, "/fresh.bin"), bytes(full[:2000]))

                _run(self.image, "truncate", "/fresh.bin", "3000")
                grown = bytes(full[:2000]) + b"\x00" * 1000
                self.assertEqual(_read(self.image, "/fresh.bin"), grown)

                verify_image(str(self.image))

    def test_directories_rename_and_growth(self):
        for opts in self.CONFIGS:
            with self.subTest(**opts):
                self.build({"root.txt": b"root\n"}, inodes=256, **opts)

                _run(self.image, "mkdir", "/dir")
                _run(self.image, "create", "/dir/a.txt")
                _run(self.image, "write", "/dir/a.txt", stdin=b"alpha")
                _run(self.image, "mv", "/dir/a.txt", "/dir/b.txt")
                self.assertNotIn("a.txt", _names(self.image, "/dir"))
                self.assertEqual(_read(self.image, "/dir/b.txt"), b"alpha")

                _run(self.image, "create", "/dir/replace.txt")
                _run(self.image, "write", "/dir/replace.txt", stdin=b"old")
                _run(self.image, "mvf", "/dir/b.txt", "/dir/replace.txt")
                self.assertNotIn("b.txt", _names(self.image, "/dir"))
                self.assertEqual(_read(self.image, "/dir/replace.txt"), b"alpha")

                _run(self.image, "mkdir", "/empty")
                _run(self.image, "rmdir", "/empty")
                self.assertNotIn("empty", _names(self.image, "/"))

                for i in range(60):
                    _run(self.image, "create", f"/dir/f{i:03d}.txt")
                names = _names(self.image, "/dir")
                self.assertEqual(sum(1 for n in names if n.startswith("f")), 60)
                for i in range(0, 60, 2):
                    _run(self.image, "rm", f"/dir/f{i:03d}.txt")
                names = _names(self.image, "/dir")
                self.assertEqual(
                    sorted(n for n in names if n.startswith("f")),
                    [f"f{i:03d}.txt" for i in range(1, 60, 2)],
                )

                verify_image(str(self.image))

    def test_sparse_write(self):
        for opts in self.CONFIGS:
            with self.subTest(**opts):
                self.build({}, **opts)
                bs = opts["block_size"]
                offset = 3 * bs + 17
                marker = b"SPARSE-END"
                _run(self.image, "create", "/sparse.bin")
                _run(self.image, "pwrite", "/sparse.bin", str(offset), stdin=marker)
                expected = b"\x00" * offset + marker
                self.assertEqual(_read(self.image, "/sparse.bin"), expected)
                verify_image(str(self.image))


class TestExtentDepth(HarnessTest):
    def test_many_disjoint_extents(self):
        self.build({}, block_size=1024, inode_size=256, metadata_csum=True)
        bs = 1024
        _run(self.image, "create", "/big.bin")
        blocks: dict[int, bytes] = {}
        # Blok logis genap saja -> 20 extent terpisah, memaksa extent tree
        # kedalaman 1 (root hanya menampung 4 extent).
        for i in range(0, 40, 2):
            data = bytes([(i + j) & 0xFF for j in range(bs)])
            blocks[i] = data
            _run(self.image, "pwrite", "/big.bin", str(i * bs), stdin=data)

        expected = b"".join(blocks.get(i, b"\x00" * bs) for i in range(39))
        self.assertEqual(_read(self.image, "/big.bin"), expected)

        with Ext4FS(str(self.image), writable=False) as fs:
            inode = fs.resolve("/big.bin")
            self.assertGreater(inode.flags & 0x80000, 0)  # EXT4_EXTENTS_FL
        verify_image(str(self.image))


class TestHardlinkSymlink(HarnessTest):
    """Hard link dan symlink: link count, tipe inode, fast/slow target."""

    CONFIGS = [
        dict(block_size=1024, inode_size=256, metadata_csum=False),
        dict(block_size=1024, inode_size=128, metadata_csum=True),
        dict(block_size=4096, inode_size=256, metadata_csum=True),
    ]

    def test_hardlink_link_count_and_unlink(self):
        for opts in self.CONFIGS:
            with self.subTest(**opts):
                self.build({"seed.txt": b"seed\n"}, inodes=256, **opts)
                _run(self.image, "create", "/orig.txt")
                _run(self.image, "write", "/orig.txt", stdin=b"hardlink-data")
                _run(self.image, "mkdir", "/dir")

                _run(self.image, "link", "/orig.txt", "/alias.txt")
                _run(self.image, "link", "/orig.txt", "/dir/alias2.txt")

                with Ext4FS(str(self.image), writable=False) as fs:
                    orig = fs.resolve("/orig.txt")
                    alias = fs.resolve("/alias.txt")
                    alias2 = fs.resolve("/dir/alias2.txt")
                    self.assertEqual(orig.ino, alias.ino)
                    self.assertEqual(orig.ino, alias2.ino)
                    self.assertEqual(orig.links_count, 3)
                self.assertEqual(_read(self.image, "/alias.txt"), b"hardlink-data")
                self.assertEqual(_read(self.image, "/dir/alias2.txt"),
                                 b"hardlink-data")

                _run(self.image, "rm", "/alias.txt")
                with Ext4FS(str(self.image), writable=False) as fs:
                    self.assertEqual(fs.resolve("/orig.txt").links_count, 2)
                self.assertEqual(_read(self.image, "/orig.txt"), b"hardlink-data")

                _run(self.image, "rm", "/orig.txt")
                with Ext4FS(str(self.image), writable=False) as fs:
                    self.assertEqual(fs.resolve("/dir/alias2.txt").links_count, 1)
                self.assertEqual(_read(self.image, "/dir/alias2.txt"),
                                 b"hardlink-data")
                _run(self.image, "rm", "/dir/alias2.txt")
                with Ext4FS(str(self.image), writable=False) as fs:
                    with self.assertRaises(Exception):
                        fs.resolve("/dir/alias2.txt")
                verify_image(str(self.image))

    def test_hardlink_rejects_conflict_and_directory(self):
        self.build({"keep.txt": b"keep\n", "dir": {}},
                   block_size=1024, inode_size=256, metadata_csum=True)
        _run(self.image, "link", "/keep.txt", "/keep.txt", expect=2)
        _run(self.image, "link", "/keep.txt", "/dir", expect=2)
        _run(self.image, "link", "/missing.txt", "/new.txt", expect=2)
        self.assertNotIn("new.txt", _names(self.image, "/"))
        verify_image(str(self.image))

    def test_symlink_fast_exact_60_and_slow(self):
        for opts in self.CONFIGS:
            with self.subTest(**opts):
                self.build({"target.txt": b"target-data\n"}, inodes=256, **opts)
                bs = opts["block_size"]
                fast_target = "target.txt"
                exact = "e" * 60
                # >60 byte (slow symlink); untuk bs=1024 melewati dua blok.
                slow_target = "s" * (bs * 2 + 17 if bs == 1024 else 200)

                _run(self.image, "symlink", fast_target, "/fast")
                _run(self.image, "symlink", exact, "/exact60")
                _run(self.image, "symlink", slow_target, "/slow")

                self.assertEqual(
                    _run(self.image, "readlink", "/fast").stdout,
                    fast_target.encode(),
                )
                self.assertEqual(
                    _run(self.image, "readlink", "/exact60").stdout,
                    exact.encode(),
                )
                self.assertEqual(
                    _run(self.image, "readlink", "/slow").stdout,
                    slow_target.encode(),
                )

                with Ext4FS(str(self.image), writable=False) as fs:
                    fast = fs.resolve("/fast")
                    exact_inode = fs.resolve("/exact60")
                    slow = fs.resolve("/slow")
                    self.assertTrue(fast.is_symlink)
                    self.assertTrue(exact_inode.is_symlink)
                    self.assertTrue(slow.is_symlink)
                    self.assertEqual(fast.flags & const.EXT4_EXTENTS_FL, 0)
                    self.assertEqual(exact_inode.flags & const.EXT4_EXTENTS_FL, 0)
                    self.assertNotEqual(slow.flags & const.EXT4_EXTENTS_FL, 0)
                    self.assertEqual(fast.blocks_count, 0)
                    self.assertEqual(exact_inode.blocks_count, 0)
                    self.assertGreater(slow.blocks_count, 0)
                    self.assertEqual(fast.links_count, 1)
                    self.assertEqual(fast.size, len(fast_target))
                    self.assertEqual(exact_inode.size, 60)
                    self.assertEqual(slow.size, len(slow_target))
                self.assertEqual(_read(self.image, "/fast"), fast_target.encode())
                self.assertEqual(_read(self.image, "/slow"), slow_target.encode())

                verify_image(str(self.image))

                _run(self.image, "mv", "/slow", "/slow-renamed")
                self.assertEqual(
                    _run(self.image, "readlink", "/slow-renamed").stdout,
                    slow_target.encode(),
                )
                _run(self.image, "rm", "/fast")
                _run(self.image, "rm", "/exact60")
                _run(self.image, "rm", "/slow-renamed")
                with Ext4FS(str(self.image), writable=False) as fs:
                    with self.assertRaises(Exception):
                        fs.resolve("/slow-renamed")
                verify_image(str(self.image))

    def test_symlink_rejects_bad_targets(self):
        self.build({"keep.txt": b"keep\n"}, block_size=1024,
                   inode_size=256, metadata_csum=True)
        _run(self.image, "symlink", "target", "/keep.txt", expect=2)
        _run(self.image, "symlink", "target", "/missing/child", expect=2)
        _run(self.image, "symlink", "x" * 4097, "/too-long", expect=2)
        _run(self.image, "readlink", "/keep.txt", expect=2)
        self.assertNotIn("too-long", _names(self.image, "/"))
        verify_image(str(self.image))

    def test_convert_empty_file_to_symlink(self):
        """FSCTL_SET_REPARSE_POINT: file kosong menjadi symlink inode sama."""
        for opts in self.CONFIGS:
            with self.subTest(**opts):
                self.build(
                    {
                        "target.txt": b"target-data\n",
                        "fast.txt": b"",
                        "slow.txt": b"",
                    },
                    inodes=256,
                    **opts,
                )
                bs = opts["block_size"]
                fast_target = "target.txt"
                slow_target = "s" * (bs * 2 + 17 if bs == 1024 else 200)

                fast_ino = int(_run(self.image, "lookup", "/fast.txt").stdout)
                _run(self.image, "setlink", "/fast.txt", fast_target)
                _run(self.image, "setlink", "/slow.txt", slow_target)

                self.assertEqual(
                    int(_run(self.image, "lookup", "/fast.txt").stdout),
                    fast_ino,
                )
                self.assertEqual(
                    _run(self.image, "readlink", "/fast.txt").stdout,
                    fast_target.encode(),
                )
                self.assertEqual(
                    _run(self.image, "readlink", "/slow.txt").stdout,
                    slow_target.encode(),
                )

                with Ext4FS(str(self.image), writable=False) as fs:
                    fast = fs.resolve("/fast.txt")
                    slow = fs.resolve("/slow.txt")
                    self.assertTrue(fast.is_symlink)
                    self.assertTrue(slow.is_symlink)
                    self.assertEqual(fast.flags & const.EXT4_EXTENTS_FL, 0)
                    self.assertNotEqual(slow.flags & const.EXT4_EXTENTS_FL, 0)
                    self.assertEqual(fast.blocks_count, 0)
                    self.assertGreater(slow.blocks_count, 0)
                    self.assertEqual(fast.links_count, 1)
                    self.assertEqual(fast.size, len(fast_target))
                    self.assertEqual(slow.size, len(slow_target))
                    types = {
                        entry.name_str: entry.file_type
                        for entry in fs.listdir("/")
                    }
                    self.assertEqual(types["fast.txt"], const.FT_SYMLINK)
                    self.assertEqual(types["slow.txt"], const.FT_SYMLINK)

                self.assertEqual(_read(self.image, "/fast.txt"),
                                 fast_target.encode())
                self.assertEqual(_read(self.image, "/slow.txt"),
                                 slow_target.encode())
                verify_image(str(self.image))

                _run(self.image, "rm", "/fast.txt")
                _run(self.image, "rm", "/slow.txt")
                verify_image(str(self.image))

    def test_convert_rejects_nonempty_directory_and_hardlink(self):
        self.build(
            {"keep.txt": b"keep\n", "empty.txt": b"", "dir": {}},
            block_size=1024,
            inode_size=256,
            metadata_csum=True,
        )
        _run(self.image, "setlink", "/keep.txt", "target", expect=2)
        _run(self.image, "setlink", "/dir", "target", expect=2)
        _run(self.image, "setlink", "/missing.txt", "target", expect=2)
        _run(self.image, "setlink", "/empty.txt", "x" * 4097, expect=2)

        _run(self.image, "link", "/empty.txt", "/alias.txt")
        _run(self.image, "setlink", "/empty.txt", "target", expect=2)
        with Ext4FS(str(self.image), writable=False) as fs:
            empty = fs.resolve("/empty.txt")
            alias = fs.resolve("/alias.txt")
            self.assertEqual(empty.ino, alias.ino)
            self.assertFalse(empty.is_symlink)
            self.assertEqual(empty.links_count, 2)
            self.assertFalse(fs.resolve("/keep.txt").is_symlink)
            self.assertTrue(fs.resolve("/dir").is_dir)

        _run(self.image, "rm", "/alias.txt")
        _run(self.image, "setlink", "/empty.txt", "target.txt")
        self.assertEqual(_run(self.image, "readlink", "/empty.txt").stdout,
                         b"target.txt")
        self.assertEqual(_read(self.image, "/keep.txt"), b"keep\n")
        verify_image(str(self.image))

    def test_revert_symlink_to_empty_file(self):
        """FSCTL_DELETE_REPARSE_POINT: symlink menjadi file kosong, inode sama."""
        for opts in self.CONFIGS:
            with self.subTest(**opts):
                self.build(
                    {"target.txt": b"target-data\n", "fast.txt": b"",
                     "slow.txt": b""},
                    inodes=256,
                    **opts,
                )
                bs = opts["block_size"]
                slow_target = "s" * (bs * 2 + 17 if bs == 1024 else 200)

                fast_ino = int(_run(self.image, "lookup", "/fast.txt").stdout)
                slow_ino = int(_run(self.image, "lookup", "/slow.txt").stdout)
                _run(self.image, "setlink", "/fast.txt", "target.txt")
                _run(self.image, "setlink", "/slow.txt", slow_target)
                with Ext4FS(str(self.image), writable=False) as fs:
                    self.assertTrue(fs.resolve("/fast.txt").is_symlink)
                    self.assertGreater(fs.resolve("/slow.txt").blocks_count, 0)

                _run(self.image, "dellink", "/fast.txt")
                _run(self.image, "dellink", "/slow.txt")

                self.assertEqual(
                    int(_run(self.image, "lookup", "/fast.txt").stdout),
                    fast_ino,
                )
                self.assertEqual(
                    int(_run(self.image, "lookup", "/slow.txt").stdout),
                    slow_ino,
                )
                with Ext4FS(str(self.image), writable=False) as fs:
                    for path in ("/fast.txt", "/slow.txt"):
                        inode = fs.resolve(path)
                        self.assertFalse(inode.is_symlink)
                        self.assertEqual(inode.mode & const.S_IFMT, const.S_IFREG)
                        self.assertEqual(inode.size, 0)
                        self.assertEqual(inode.blocks_count, 0)
                        self.assertEqual(inode.links_count, 1)
                    types = {
                        entry.name_str: entry.file_type
                        for entry in fs.listdir("/")
                    }
                    self.assertEqual(types["fast.txt"], const.FT_REG_FILE)
                    self.assertEqual(types["slow.txt"], const.FT_REG_FILE)

                # File hasil konversi harus bisa ditulis lagi seperti biasa.
                _run(self.image, "write", "/fast.txt", stdin=b"after-revert")
                self.assertEqual(_read(self.image, "/fast.txt"), b"after-revert")
                verify_image(str(self.image))

    def test_revert_rejects_non_symlink_and_hardlink(self):
        self.build(
            {"keep.txt": b"keep\n", "link.txt": b"", "dir": {}},
            block_size=1024,
            inode_size=256,
            metadata_csum=True,
        )
        _run(self.image, "setlink", "/link.txt", "keep.txt")
        _run(self.image, "link", "/link.txt", "/alias.txt")
        _run(self.image, "dellink", "/keep.txt", expect=2)
        _run(self.image, "dellink", "/dir", expect=2)
        _run(self.image, "dellink", "/missing.txt", expect=2)
        _run(self.image, "dellink", "/link.txt", expect=2)

        with Ext4FS(str(self.image), writable=False) as fs:
            link = fs.resolve("/link.txt")
            self.assertTrue(link.is_symlink)
            self.assertEqual(link.links_count, 2)
            self.assertFalse(fs.resolve("/keep.txt").is_symlink)
            self.assertTrue(fs.resolve("/dir").is_dir)

        # Setelah alias dihapus, konversi berhasil.
        _run(self.image, "rm", "/alias.txt")
        _run(self.image, "dellink", "/link.txt")
        with Ext4FS(str(self.image), writable=False) as fs:
            inode = fs.resolve("/link.txt")
            self.assertFalse(inode.is_symlink)
            self.assertEqual(inode.size, 0)
        verify_image(str(self.image))


class TestSymlinkTraversal(HarnessTest):
    """Symlink pada komponen tengah path diikuti oleh resolver engine."""

    def test_intermediate_components_and_dotdot(self):
        long_dir = "d" * 70
        self.build(
            {
                "dir": {"target.txt": b"payload\n"},
                "nested": {"keep.txt": b"keep\n"},
                long_dir: {"slow.txt": b"slow\n"},
            },
            block_size=1024,
            inode_size=256,
            metadata_csum=True,
        )

        # Symlink final dipertahankan; symlink tengah diikuti.
        for path in ("/dirlink", "/absdirlink", "/nested/up", "/chain1",
                     "/chain2", "/filelink", "/loop1", "/loop2", "/badlink",
                     "/rootlink", "/slashlink"):
            _run(self.image, "create", path)
        _run(self.image, "setlink", "/dirlink", "dir")
        _run(self.image, "setlink", "/absdirlink", "/dir")
        _run(self.image, "setlink", "/nested/up", "../dir")
        _run(self.image, "setlink", "/chain1", "chain2")
        _run(self.image, "setlink", "/chain2", "dirlink")
        _run(self.image, "setlink", "/filelink", "dir/target.txt")
        _run(self.image, "setlink", "/loop1", "loop2")
        _run(self.image, "setlink", "/loop2", "loop1")
        _run(self.image, "setlink", "/badlink", "missing")
        _run(self.image, "setlink", "/rootlink", "/")
        _run(self.image, "setlink", "/slashlink", "dir/")
        # symlink langsung (bukan konversi file kosong), termasuk slow symlink.
        _run(self.image, "symlink", "dir", "/newlink")
        _run(self.image, "symlink", long_dir, "/slowlink")

        target_ino = int(_run(self.image, "lookup", "/dir/target.txt")
                         .stdout.decode().strip())
        slow_ino = int(_run(self.image, "lookup", f"/{long_dir}/slow.txt")
                       .stdout.decode().strip())

        for path in (
            "/dirlink/target.txt",
            "/absdirlink/target.txt",
            "/nested/up/target.txt",
            "/chain1/target.txt",
            "/newlink/target.txt",
            "/slashlink/target.txt",
            "/rootlink/dir/target.txt",
            "/dirlink/../dirlink/target.txt",
            "/dirlink/./target.txt",
        ):
            with self.subTest(path=path):
                resolved, ino = _resolve(self.image, path)
                self.assertEqual(resolved, "/dir/target.txt")
                self.assertEqual(ino, target_ino)

        resolved, ino = _resolve(self.image, "/slowlink/slow.txt")
        self.assertEqual(resolved, f"/{long_dir}/slow.txt")
        self.assertEqual(ino, slow_ino)

        # Komponen terakhir tidak diikuti: filelink tetap symlink.
        resolved, ino = _resolve(self.image, "/filelink")
        self.assertEqual(resolved, "/filelink")
        self.assertEqual(ino, int(_run(self.image, "lookup", "/filelink")
                                 .stdout.decode().strip()))
        resolved, ino = _resolve(self.image, "/dirlink/filelink")
        self.assertEqual(resolved, "/dir/filelink")
        self.assertIsNone(ino)
        resolved, ino = _resolve(self.image, "/dirlink/missing.txt")
        self.assertEqual(resolved, "/dir/missing.txt")
        self.assertIsNone(ino)

        # Error komponen tengah.
        proc = _run(self.image, "resolve", "/filelink/child", expect=2)
        self.assertIn("NOT_DIR", proc.stderr.decode())
        proc = _run(self.image, "resolve", "/badlink/x", expect=2)
        self.assertIn("NOT_FOUND", proc.stderr.decode())
        proc = _run(self.image, "resolve", "/loop1/x", expect=2)
        self.assertIn("LOOP", proc.stderr.decode())

        verify_image(str(self.image))


class TestDirSymlinkConversion(HarnessTest):
    """mklink /D: direktori kosong dikonversi menjadi symlink inode sama."""

    def test_empty_directory_to_symlink(self):
        self.build(
            {
                "dir": {"nested.txt": b"nested\n"},
                "full": {"keep.txt": b"keep\n"},
            },
            block_size=1024,
            inode_size=256,
            metadata_csum=True,
        )

        _run(self.image, "mkdir", "/empty")
        _run(self.image, "mkdir", "/sub")
        _run(self.image, "mkdir", "/sub/child")

        before = _stat(self.image, "/empty")
        root_before = _stat(self.image, "/")["links"]
        sub_before = _stat(self.image, "/sub")["links"]
        self.assertEqual(before["mode"] & 0xF000, 0x4000)
        self.assertEqual(before["links"], 2)

        # Target pendek: fast symlink, blok direktori dibebaskan.
        _run(self.image, "setdirlink", "/empty", "dir")
        after = _stat(self.image, "/empty")
        self.assertEqual(after["ino"], before["ino"])
        self.assertEqual(after["mode"], 0xA1FF)  # S_IFLNK | 0777
        self.assertEqual(after["size"], len("dir"))
        self.assertEqual(after["links"], 1)
        self.assertEqual(after["blocks"], 0)
        self.assertEqual(_stat(self.image, "/")["links"], root_before - 1)

        with Ext4FS(str(self.image), writable=False) as fs:
            inode = fs.resolve("/empty")
            self.assertTrue(inode.is_symlink)
            self.assertEqual(fs.readlink("/empty"), "dir")

        # Symlink direktori baru bisa dipakai sebagai komponen tengah.
        resolved, ino = _resolve(self.image, "/empty/nested.txt")
        self.assertEqual(resolved, "/dir/nested.txt")
        self.assertEqual(ino, _stat(self.image, "/dir/nested.txt")["ino"])

        # Direktori di subdirektori: nlink induk 3 -> 2.
        _run(self.image, "setdirlink", "/sub/child", "..")
        self.assertEqual(_stat(self.image, "/sub")["links"], sub_before - 1)
        resolved, _ = _resolve(self.image, "/sub/child/../dir/nested.txt")
        self.assertEqual(resolved, "/dir/nested.txt")

        # Target panjang: slow symlink berbasis extent.
        long_target = "d" * 80
        _run(self.image, "mkdir", "/slowdir")
        _run(self.image, "setdirlink", "/slowdir", long_target)
        slow = _stat(self.image, "/slowdir")
        self.assertEqual(slow["mode"], 0xA1FF)
        self.assertEqual(slow["size"], len(long_target))
        self.assertGreater(slow["blocks"], 0)
        self.assertEqual(
            _run(self.image, "readlink", "/slowdir").stdout.decode(),
            long_target,
        )

        # Penolakan: direktori tidak kosong, file, target hilang, root.
        for path, needle in (
            ("/full", "NOT_EMPTY"),
            ("/dir", "NOT_EMPTY"),
            ("/dir/nested.txt", "NOT_DIR"),
            ("/missing", "NOT_FOUND"),
            ("/", "INVAL"),
        ):
            with self.subTest(path=path):
                proc = _run(self.image, "setdirlink", path, "dir", expect=2)
                self.assertIn(needle, proc.stderr.decode())

        verify_image(str(self.image))


class TestSymlinkReplacement(HarnessTest):
    """FSCTL_SET_REPARSE_POINT pada symlink yang sudah ada: ganti target."""

    def test_replace_target_in_place(self):
        self.build(
            {
                "a.txt": b"aaa\n",
                "dir": {"nested.txt": b"nested\n"},
            },
            block_size=1024,
            inode_size=256,
            metadata_csum=True,
        )

        _run(self.image, "symlink", "a.txt", "/link")
        before = _stat(self.image, "/link")
        self.assertEqual(before["mode"], 0xA1FF)
        self.assertEqual(_run(self.image, "readlink", "/link").stdout, b"a.txt")

        # Fast -> fast: inode tetap, target berubah, tanpa blok data.
        _run(self.image, "relink", "/link", "dir/nested.txt")
        fast = _stat(self.image, "/link")
        self.assertEqual(fast["ino"], before["ino"])
        self.assertEqual(fast["mode"], 0xA1FF)
        self.assertEqual(fast["size"], len("dir/nested.txt"))
        self.assertEqual(fast["links"], 1)
        self.assertEqual(fast["blocks"], 0)
        self.assertEqual(
            _run(self.image, "readlink", "/link").stdout, b"dir/nested.txt")

        # Fast -> slow: extent baru dialokasikan.
        long_target = "d" * 80
        _run(self.image, "relink", "/link", long_target)
        slow = _stat(self.image, "/link")
        self.assertEqual(slow["ino"], before["ino"])
        self.assertEqual(slow["size"], len(long_target))
        self.assertGreater(slow["blocks"], 0)
        self.assertEqual(
            _run(self.image, "readlink", "/link").stdout, long_target.encode())

        # Slow -> fast: blok slow lama dibebaskan.
        _run(self.image, "relink", "/link", "a.txt")
        freed = _stat(self.image, "/link")
        self.assertEqual(freed["ino"], before["ino"])
        self.assertEqual(freed["blocks"], 0)
        self.assertEqual(_run(self.image, "readlink", "/link").stdout, b"a.txt")

        # Penolakan: file biasa, path hilang, target kosong, symlink hardlink.
        for path, target, needle in (
            ("/a.txt", "x", "INVAL"),
            ("/missing", "x", "NOT_FOUND"),
            ("/link", "", "INVAL"),
        ):
            with self.subTest(path=path, target=target):
                proc = _run(self.image, "relink", path, target, expect=2)
                self.assertIn(needle, proc.stderr.decode())

        _run(self.image, "link", "/link", "/alias")
        proc = _run(self.image, "relink", "/link", "dir", expect=2)
        self.assertIn("INVAL", proc.stderr.decode())
        _run(self.image, "rm", "/alias")

        verify_image(str(self.image))


class TestLargeSparseFile(HarnessTest):
    """File > 4 GiB pada volume sparse; menguji i_size_high dan hole."""

    def test_file_above_4gib(self):
        # 80 grup x 16384 blok x 4096 = 5 GiB. Image dibuat sparse agar tidak
        # mengalokasikan 5 GiB di disk.
        self.build({}, block_size=4096, inode_size=256, metadata_csum=True,
                   inodes=2560, blocks_per_group=16384, groups=80,
                   sparse=True)
        size = 4 * 1024 ** 3 + 12345
        payload = b"beyond-4gib"
        payload_offset = 4 * 1024 ** 3 + 8192
        hole_offset = 4 * 1024 ** 3 + 100

        _run(self.image, "create", "/big.bin")
        _run(self.image, "truncate", "/big.bin", str(size))
        _run(self.image, "pwrite", "/big.bin", str(payload_offset),
             stdin=payload)

        stat = _run(self.image, "stat", "/big.bin").stdout.decode()
        self.assertIn(f"size={size}\n", stat)
        self.assertIn("blocks=8\n", stat)

        self.assertEqual(
            _run(self.image, "pread", "/big.bin", str(payload_offset),
                 str(len(payload))).stdout,
            payload,
        )
        self.assertEqual(
            _run(self.image, "pread", "/big.bin", str(hole_offset),
                 "16").stdout,
            b"\x00" * 16,
        )

        with Ext4FS(str(self.image), writable=False) as fs:
            inode = fs.resolve("/big.bin")
            self.assertEqual(inode.size, size)
            self.assertEqual(inode.blocks_count, 8)
            self.assertEqual(
                fs.read_file_range("/big.bin", payload_offset, len(payload)),
                payload,
            )
            self.assertEqual(
                fs.read_file_range("/big.bin", hole_offset, 16),
                b"\x00" * 16,
            )

        verify_image(str(self.image))


class TestMultiGroup(HarnessTest):
    def test_allocations_cross_groups(self):
        self.build({}, block_size=1024, inode_size=256, metadata_csum=True,
                   groups=4, inodes=128)
        for i in range(40):
            _run(self.image, "create", f"/g{i:02d}.bin")
        names = _names(self.image, "/")
        self.assertEqual(sum(1 for n in names if n.startswith("g")), 40)
        with Ext4FS(str(self.image), writable=False) as fs:
            inos = [fs.resolve(f"/g{i:02d}.bin").ino for i in range(40)]
            self.assertGreater(max(inos), fs.sb.inodes_per_group)
        for i in range(0, 40, 3):
            _run(self.image, "rm", f"/g{i:02d}.bin")
        for i in range(0, 40, 3):
            _run(self.image, "create", f"/h{i:02d}.bin")
        names = _names(self.image, "/")
        self.assertEqual(sum(1 for n in names if n.startswith("h")), 14)
        verify_image(str(self.image))


class TestSafetyGates(HarnessTest):
    TREE = {"keep.txt": b"keep\n"}

    def test_clean_journal_allows_rw(self):
        self.build(self.TREE, block_size=1024, inode_size=256, journal=True,
                   journal_blocks=32)
        _run(self.image, "create", "/after.txt")
        self.assertIn("after.txt", _names(self.image, "/"))
        verify_image(str(self.image))

    def test_dirty_journal_rejects_rw_but_allows_ro(self):
        self.build(self.TREE, block_size=1024, inode_size=256,
                   journal=True, journal_dirty=True)
        _run(self.image, "create", "/nope.txt", expect=2)
        self.assertIn("keep.txt", _names(self.image, "/"))
        self.assertNotIn("nope.txt", _names(self.image, "/"))

    def test_invalid_state_rejects_rw_but_allows_ro(self):
        self.build(self.TREE, block_size=1024, inode_size=256, state=0)
        _run(self.image, "create", "/nope.txt", expect=2)
        self.assertIn("keep.txt", _names(self.image, "/"))

    def test_recover_flag_rejects_rw(self):
        self.build(self.TREE, block_size=1024, inode_size=256)
        _patch_features(
            self.image,
            incompat=const.INCOMPAT_FILETYPE | const.INCOMPAT_EXTENTS |
            const.INCOMPAT_RECOVER,
        )
        _run(self.image, "create", "/nope.txt", expect=2)
        self.assertNotIn("nope.txt", _names(self.image, "/"))

    def test_bigalloc_rejects_rw(self):
        self.build(self.TREE, block_size=1024, inode_size=256)
        ro = (const.RO_COMPAT_SPARSE_SUPER | const.RO_COMPAT_LARGE_FILE |
              const.RO_COMPAT_EXTRA_ISIZE | const.RO_COMPAT_BIGALLOC)
        _patch_features(self.image, ro_compat=ro)
        _run(self.image, "create", "/nope.txt", expect=2)

    def test_inline_data_rejects_mount(self):
        self.build(self.TREE, block_size=1024, inode_size=256)
        _patch_features(
            self.image,
            incompat=const.INCOMPAT_FILETYPE | const.INCOMPAT_EXTENTS |
            const.INCOMPAT_INLINE_DATA,
        )
        _run(self.image, "ls", "/", expect=2)

    def test_read_only_mount_never_writes(self):
        self.build(self.TREE, block_size=1024, inode_size=256,
                   metadata_csum=True)
        before = self.image.read_bytes()
        _run(self.image, "cat", "/keep.txt")
        self.assertEqual(self.image.read_bytes(), before)


if __name__ == "__main__":
    unittest.main()
