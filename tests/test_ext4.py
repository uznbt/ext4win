import io
import os
import struct
import tempfile
import unittest
from contextlib import redirect_stdout

from ext4ref import Ext4Error, Ext4FS, NotSupported
from ext4ref import blockmap, const
from ext4ref.cli import main as cli_main
from ext4ref.crc32c import crc32c
from ext4ref.mkfs import Symlink, build_image


def _reference_crc32c(data: bytes) -> int:
    """Implementasi bit-per-bit CRC-32C standar (init/xorout 0xFFFFFFFF)."""
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 if crc & 1 else 0)
    return crc ^ 0xFFFFFFFF


class TempImage(unittest.TestCase):
    tree = {"hello.txt": b"Hello, ext4!\n"}
    options: dict = {}

    def setUp(self) -> None:
        self._dir = tempfile.TemporaryDirectory()
        self.path = os.path.join(self._dir.name, "test.img")
        build_image(self.path, self.tree, **self.options)

    def tearDown(self) -> None:
        self._dir.cleanup()

    def fs(self) -> Ext4FS:
        return Ext4FS(self.path)


class TestChecksum(unittest.TestCase):
    def test_matches_standard_crc32c(self):
        for data in (b"", b"123456789", bytes(32), bytes(range(256))):
            with self.subTest(length=len(data)):
                self.assertEqual(
                    crc32c(data) ^ 0xFFFFFFFF, _reference_crc32c(data)
                )

    def test_incremental(self):
        data = b"abcdefghij"
        whole = crc32c(data)
        part = crc32c(data[:4])
        self.assertEqual(crc32c(data[4:], part), whole)


class TestBlockMap(unittest.TestCase):
    def test_direct_and_single_indirect(self):
        bs = 1024
        per_block = bs // 4
        indirect = bytearray(bs)
        struct.pack_into("<I", indirect, 0, 500)
        struct.pack_into("<I", indirect, 4, 501)

        blocks = {500: b"", 501: b""}

        def read_block(block: int) -> bytes:
            self.assertEqual(block, 900)
            return bytes(indirect)

        i_block = struct.pack("<15I", *range(100, 112), 900, 0, 0)
        got = list(blockmap.iter_blocks(i_block, read_block, bs))
        self.assertEqual(got[:12], [(i, 100 + i) for i in range(12)])
        self.assertEqual(got[12:], [(12, 500), (13, 501)])


class TestBasic(TempImage):
    tree = {
        "hello.txt": b"Hello, ext4!\n",
        "empty": b"",
        "dir": {
            "nested.txt": b"nested content",
            "deeper": {"leaf.bin": bytes(range(200))},
        },
        "link": Symlink("dir/nested.txt"),
    }

    def test_superblock(self):
        with self.fs() as fs:
            self.assertEqual(fs.sb.magic, 0xEF53)
            self.assertEqual(fs.block_size, 1024)
            self.assertEqual(fs.sb.groups_count, 1)
            self.assertIsNone(fs.sb.checksum_valid())
            self.assertFalse(fs.sb.needs_recovery)

    def test_listdir(self):
        with self.fs() as fs:
            names = sorted(e.name_str for e in fs.listdir("/"))
            self.assertEqual(
                names, [".", "..", "dir", "empty", "hello.txt", "link"]
            )

    def test_read_file(self):
        with self.fs() as fs:
            self.assertEqual(fs.read_file("/hello.txt"), b"Hello, ext4!\n")
            self.assertEqual(fs.read_file("/empty"), b"")
            self.assertEqual(
                fs.read_file("/dir/deeper/leaf.bin"), bytes(range(200))
            )

    def test_symlink(self):
        with self.fs() as fs:
            inode = fs.resolve("/link")
            self.assertTrue(inode.is_symlink)
            self.assertTrue(inode.is_fast_symlink)
            self.assertEqual(fs.readlink("/link"), "dir/nested.txt")

    def test_walk(self):
        with self.fs() as fs:
            paths = {p for p, _ in fs.walk("/")}
            self.assertIn("/hello.txt", paths)
            self.assertIn("/dir/nested.txt", paths)
            self.assertIn("/dir/deeper/leaf.bin", paths)

    def test_dotdot(self):
        with self.fs() as fs:
            self.assertEqual(fs.resolve("/dir/../hello.txt").ino, fs.resolve("/hello.txt").ino)

    def test_not_found(self):
        with self.fs() as fs:
            with self.assertRaises(Ext4Error):
                fs.resolve("/tidak-ada")

    def test_readonly(self):
        with self.fs() as fs:
            with self.assertRaises(NotSupported):
                fs.create_file("/should_fail.txt", b"test")
            with self.assertRaises(NotSupported):
                fs.mkdir("/should_fail_dir")
            with self.assertRaises(NotSupported):
                fs.unlink("/hello.txt")

    def test_cli(self):
        out = io.StringIO()
        with redirect_stdout(out):
            self.assertEqual(cli_main(["info", self.path]), 0)
        self.assertIn("block size", out.getvalue())

    def test_extract(self):
        dest = os.path.join(self._dir.name, "out")
        with redirect_stdout(io.StringIO()):
            self.assertEqual(cli_main(["extract", self.path, "/", dest]), 0)
        with open(os.path.join(dest, "dir", "deeper", "leaf.bin"), "rb") as f:
            self.assertEqual(f.read(), bytes(range(200)))


class TestFragmented(TempImage):
    data = bytes(range(256)) * 40  # 10 blok 1K
    tree = {"big.bin": data}

    def test_multi_extent_depth1(self):
        with self.fs() as fs:
            inode = fs.resolve("/big.bin")
            self.assertTrue(inode.uses_extents)
            runs = fs._runs(inode)
            self.assertGreater(len(runs), 4, "fixture harus depth > 0")
            self.assertEqual(fs.read_file("/big.bin"), self.data)


class TestBlockSize4K(TempImage):
    options = {"block_size": 4096}
    tree = {"a.txt": b"x" * 5000, "b.txt": b"y" * 8192}

    def test_read(self):
        with self.fs() as fs:
            self.assertEqual(fs.block_size, 4096)
            self.assertEqual(fs.read_file("/a.txt"), b"x" * 5000)
            self.assertEqual(fs.read_file("/b.txt"), b"y" * 8192)


class TestMetadataCsum(TempImage):
    options = {"metadata_csum": True, "fragment": False}
    tree = {
        "a.txt": b"csum test",
        "dir": {"b.txt": b"nested" * 100},
    }

    def test_checksums(self):
        with self.fs() as fs:
            self.assertTrue(fs.sb.has_metadata_csum)
            self.assertTrue(fs.sb.checksum_valid())
            self.assertEqual(fs.warnings, [])
            for group in fs.groups:
                self.assertTrue(group.checksum_valid(fs.sb))
            for ino in (2, fs.resolve("/a.txt").ino, fs.resolve("/dir").ino):
                self.assertTrue(fs.inode(ino).checksum_valid(fs.sb))

    def test_read(self):
        with self.fs() as fs:
            self.assertEqual(fs.read_file("/a.txt"), b"csum test")
            self.assertEqual(fs.read_file("/dir/b.txt"), b"nested" * 100)


class TestLargeDir(TempImage):
    options = {"inodes": 128}
    tree = {f"file_{i:03d}_with_a_long_name.txt": f"isi {i}".encode() for i in range(80)}

    def test_multiblock_dir(self):
        with self.fs() as fs:
            inode = fs.resolve("/")
            self.assertGreater(inode.size, fs.block_size)
            names = [e.name_str for e in fs.listdir("/") if e.name not in (b".", b"..")]
            self.assertEqual(len(names), 80)
            self.assertIn("file_079_with_a_long_name.txt", names)
            self.assertEqual(fs.read_file("/file_042_with_a_long_name.txt"), b"isi 42")


class TestInvalid(unittest.TestCase):
    def test_not_ext4(self):
        with tempfile.NamedTemporaryFile(delete=False) as f:
            f.write(b"\x00" * 4096)
            path = f.name
        try:
            with self.assertRaises(Ext4Error):
                Ext4FS(path)
        finally:
            os.unlink(path)

    def test_truncated(self):
        with tempfile.NamedTemporaryFile(delete=False) as f:
            f.write(b"\x00" * 1024)
            path = f.name
        try:
            with self.assertRaises((Ext4Error, IOError)):
                Ext4FS(path)
        finally:
            os.unlink(path)


class TestInodeSize128(TempImage):
    options = {"inode_size": 128}
    tree = {"a.txt": b"inode 128"}

    def test_read(self):
        with self.fs() as fs:
            self.assertEqual(fs.inode_size, 128)
            self.assertEqual(fs.read_file("/a.txt"), b"inode 128")


class TestCorruptionDetection(TempImage):
    options = {"metadata_csum": True, "fragment": False}
    tree = {"a.txt": b"checksum"}

    def test_bad_superblock_checksum_warns(self):
        with self.fs() as fs:
            self.assertEqual(fs.warnings, [])
        with open(self.path, "r+b") as f:
            f.seek(1024 + 0x78)  # s_volume_name
            f.write(b"X")
        with self.fs() as fs:
            self.assertFalse(fs.sb.checksum_valid())
            self.assertTrue(any("superblock" in w for w in fs.warnings))

    def test_bad_inode_checksum_warns(self):
        with self.fs() as fs:
            ino = fs.resolve("/a.txt").ino
            group = (ino - 1) // fs.sb.inodes_per_group
            index = (ino - 1) % fs.sb.inodes_per_group
            offset = (
                fs.groups[group].inode_table * fs.block_size
                + index * fs.inode_size
                + 0x7C
            )
        with open(self.path, "r+b") as f:
            f.seek(offset)
            current = f.read(2)
            f.seek(offset)
            f.write(bytes(b ^ 0xFF for b in current))
        with self.fs() as fs:
            fs.inode(ino)
            self.assertTrue(any(f"inode {ino}" in w for w in fs.warnings))

    def test_unsupported_feature_rejected(self):
        with open(self.path, "r+b") as f:
            f.seek(1024 + 0x60)
            incompat = struct.unpack("<I", f.read(4))[0]
            f.seek(1024 + 0x60)
            f.write(struct.pack("<I", incompat | const.INCOMPAT_INLINE_DATA))
        with self.assertRaises(NotSupported):
            Ext4FS(self.path)


if __name__ == "__main__":
    unittest.main()
