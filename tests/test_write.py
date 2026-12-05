"""Unit test untuk operasi tulis ext4 (M1 / writer.py)."""

from __future__ import annotations

import os
import struct
import tempfile
import unittest

from ext4ref import AlreadyExists, Ext4Error, Ext4FS, NotFound, NotSupported
from ext4ref.crc32c import crc32c
from ext4ref.inode import inode_csum_seed
from ext4ref.mkfs import build_image


class TempWritableImage(unittest.TestCase):
    tree: dict = {}
    options: dict = {}

    def setUp(self) -> None:
        self._dir = tempfile.TemporaryDirectory()
        self.path = os.path.join(self._dir.name, "writable.img")
        build_image(self.path, self.tree, **self.options)

    def tearDown(self) -> None:
        self._dir.cleanup()

    def fs(self, writable: bool = True) -> Ext4FS:
        return Ext4FS(self.path, writable=writable)


class TestWriteBasic(TempWritableImage):
    tree = {
        "hello.txt": b"Hello, world!\n",
        "folder": {"a.txt": b"nested file\n"},
    }

    def test_create_file(self):
        with self.fs() as fs:
            fs.create_file("/new_file.txt", b"Created from test!")
            self.assertEqual(fs.read_file("/new_file.txt"), b"Created from test!")
            with self.assertRaises(AlreadyExists):
                fs.create_file("/new_file.txt", b"duplicate")

        # Buka ulang read-only untuk memastikan persistensi on-disk
        with self.fs(writable=False) as fs:
            self.assertEqual(fs.read_file("/new_file.txt"), b"Created from test!")
            names = [e.name_str for e in fs.listdir("/")]
            self.assertIn("new_file.txt", names)

    def test_write_file_overwrite_and_create(self):
        with self.fs() as fs:
            # Overwrite file yang sudah ada
            fs.write_file("/hello.txt", b"New content completely replacing old")
            self.assertEqual(
                fs.read_file("/hello.txt"),
                b"New content completely replacing old",
            )
            # Tulis ke path baru otomatis create
            fs.write_file("/auto_created.txt", b"I am new")
            self.assertEqual(fs.read_file("/auto_created.txt"), b"I am new")

        with self.fs(writable=False) as fs:
            self.assertEqual(
                fs.read_file("/hello.txt"),
                b"New content completely replacing old",
            )
            self.assertEqual(fs.read_file("/auto_created.txt"), b"I am new")

    def test_append_file(self):
        with self.fs() as fs:
            fs.append_file("/hello.txt", b"Extra line\n")
            self.assertEqual(
                fs.read_file("/hello.txt"), b"Hello, world!\nExtra line\n"
            )

        with self.fs(writable=False) as fs:
            self.assertEqual(
                fs.read_file("/hello.txt"), b"Hello, world!\nExtra line\n"
            )

    def test_mkdir_and_nested_ops(self):
        with self.fs() as fs:
            fs.mkdir("/sub_dir")
            fs.create_file("/sub_dir/item.bin", bytes(range(50)))
            self.assertEqual(fs.read_file("/sub_dir/item.bin"), bytes(range(50)))
            names = [e.name_str for e in fs.listdir("/sub_dir")]
            self.assertIn(".", names)
            self.assertIn("..", names)
            self.assertIn("item.bin", names)

            with self.assertRaises(AlreadyExists):
                fs.mkdir("/sub_dir")

        with self.fs(writable=False) as fs:
            self.assertEqual(fs.read_file("/sub_dir/item.bin"), bytes(range(50)))

    def test_unlink_file(self):
        with self.fs() as fs:
            free_blocks_before = fs.sb.free_blocks_count
            free_inodes_before = fs.sb.free_inodes_count

            fs.unlink("/hello.txt")
            with self.assertRaises(NotFound):
                fs.resolve("/hello.txt")

            # Memastikan block dan inode dibebaskan
            self.assertGreater(fs.sb.free_blocks_count, free_blocks_before)
            self.assertEqual(fs.sb.free_inodes_count, free_inodes_before + 1)

        with self.fs(writable=False) as fs:
            names = [e.name_str for e in fs.listdir("/")]
            self.assertNotIn("hello.txt", names)

    def test_rmdir(self):
        with self.fs() as fs:
            fs.mkdir("/empty_dir")
            fs.rmdir("/empty_dir")
            with self.assertRaises(NotFound):
                fs.resolve("/empty_dir")

            # rmdir folder yang tidak kosong harus ditolak
            with self.assertRaises(Ext4Error):
                fs.rmdir("/folder")

            # rmdir root harus ditolak
            with self.assertRaises(Ext4Error):
                fs.rmdir("/")

    def test_rename(self):
        with self.fs() as fs:
            fs.rename("/hello.txt", "/folder/hello_moved.txt")
            with self.assertRaises(NotFound):
                fs.resolve("/hello.txt")
            self.assertEqual(
                fs.read_file("/folder/hello_moved.txt"), b"Hello, world!\n"
            )

        with self.fs(writable=False) as fs:
            self.assertEqual(
                fs.read_file("/folder/hello_moved.txt"), b"Hello, world!\n"
            )

    def test_truncate(self):
        with self.fs() as fs:
            # Kecilkan file
            fs.truncate("/hello.txt", 5)
            self.assertEqual(fs.read_file("/hello.txt"), b"Hello")

            # Perbesar file
            fs.truncate("/hello.txt", 10)
            self.assertEqual(fs.read_file("/hello.txt"), b"Hello\x00\x00\x00\x00\x00")


class TestWriteMetadataCsum(TempWritableImage):
    options = {"metadata_csum": True, "fragment": False}
    tree = {
        "file1.txt": b"Initial checksum test data",
    }

    def _assert_dir_tails_valid(self, fs: Ext4FS, path: str) -> None:
        """Pastikan tail checksum setiap blok direktori cocok (metadata_csum)."""
        inode = fs.resolve(path)
        bs = fs.block_size
        tail_off = bs - 12
        nblocks = (inode.size + bs - 1) // bs
        seed = inode_csum_seed(
            fs.sb.csum_seed, inode.ino, inode.generation
        )
        for logical in range(nblocks):
            block = fs._read_logical_block(inode, logical)
            self.assertIsNotNone(block)
            zero1, rec_len, zero2, ftype = struct.unpack_from(
                "<IHBB", block, tail_off
            )
            self.assertEqual((zero1, rec_len, zero2, ftype), (0, 12, 0, 0xDE))
            stored = struct.unpack_from("<I", block, tail_off + 8)[0]
            self.assertEqual(stored, crc32c(block[:tail_off], seed))

    def test_csum_updates_after_write(self):
        with self.fs() as fs:
            self.assertTrue(fs.sb.has_metadata_csum)
            fs.create_file("/file2.txt", b"Second file to update checksums")
            fs.mkdir("/testdir")
            fs.create_file("/testdir/inner.txt", b"x" * 2000)
            fs.unlink("/file2.txt")
            fs.rename("/file1.txt", "/testdir/moved.txt")
            self._assert_dir_tails_valid(fs, "/")
            self._assert_dir_tails_valid(fs, "/testdir")

        # Verifikasi seluruh checksum setelah reload
        with self.fs(writable=False) as fs:
            self.assertEqual(fs.warnings, [])
            self.assertTrue(fs.sb.checksum_valid())
            for group in fs.groups:
                self.assertTrue(group.checksum_valid(fs.sb))
            for path in ("/testdir/moved.txt", "/testdir/inner.txt"):
                self.assertTrue(fs.resolve(path).checksum_valid(fs.sb))
            self._assert_dir_tails_valid(fs, "/")
            self._assert_dir_tails_valid(fs, "/testdir")


class TestWriteHtree(TempWritableImage):
    """Direktori ber-index (HTree) harus bisa ditulis dengan de-index otomatis."""

    options = {"inodes": 128}
    tree = {
        "alpha.txt": b"alpha content",
        "beta.txt": b"beta content",
    }

    def _convert_root_to_htree(self, fs: Ext4FS) -> None:
        from ext4ref import const
        from ext4ref.extent import Extent

        inode = fs.resolve("/")
        writer = fs.writer
        bs = fs.block_size
        children = [
            (entry.inode, entry.name, entry.file_type)
            for entry in fs._dir_entries(inode)
            if entry.name not in (b".", b"..")
        ]
        leaf_blocks = writer._dir_layout(inode, children)
        self.assertEqual(len(leaf_blocks), 1)

        leaf_physical = writer.alloc_block()
        fs.dev.write_block(leaf_physical, bs, leaf_blocks[0])

        root = bytearray(bs)
        writer._write_entry(root, 0, 12, inode.ino, b".", const.FT_DIR)
        writer._write_entry(root, 12, bs - 12, inode.ino, b"..", const.FT_DIR)
        # dx_root_info: hash_version=1 (half_md4), info_length=8, levels=0
        struct.pack_into("<IBBB", root, 24, 0, 1, 8, 0)
        # dx_entry: countlimit (limit=508, count=1) + child pertama di +4.
        # Blok HTree adalah blok logis direktori (0=root, 1=leaf).
        struct.pack_into("<HH", root, 32, 508, 1)
        struct.pack_into("<I", root, 36, 1)

        extents = writer._extents(inode)
        root_physical = writer._map(extents, 0)
        self.assertIsNotNone(root_physical)
        fs.dev.write_block(root_physical, bs, bytes(root))
        writer._set_extents(
            inode,
            [
                Extent(0, 1, root_physical, False),
                Extent(1, 1, leaf_physical, False),
            ],
        )
        inode.size = 2 * bs
        inode.flags |= const.EXT4_INDEX_FL
        writer._write_inode(inode)
        writer.flush()

    def test_create_in_htree_directory_deindexes(self):
        with self.fs() as fs:
            self._convert_root_to_htree(fs)
            names = [e.name_str for e in fs.listdir("/")]
            self.assertIn("alpha.txt", names)
            self.assertIn("beta.txt", names)
            self.assertEqual(fs.resolve("/").flags & 0x1000, 0x1000)
            free_before = fs.sb.free_blocks_count

            fs.create_file("/gamma.txt", b"gamma content")
            root = fs.resolve("/")
            self.assertEqual(root.flags & 0x1000, 0)
            self.assertEqual(root.size, fs.block_size)
            # Satu blok data baru (-1) dan satu blok leaf HTree dibebaskan (+1).
            self.assertEqual(fs.sb.free_blocks_count, free_before)
            self.assertEqual(fs.read_file("/gamma.txt"), b"gamma content")
            self.assertEqual(fs.read_file("/alpha.txt"), b"alpha content")

        with self.fs(writable=False) as fs:
            names = [e.name_str for e in fs.listdir("/")]
            self.assertIn("gamma.txt", names)
            self.assertEqual(fs.read_file("/beta.txt"), b"beta content")
            self.assertFalse(fs.resolve("/").flags & 0x1000)

    def test_unlink_in_htree_directory_deindexes(self):
        with self.fs() as fs:
            self._convert_root_to_htree(fs)
            fs.unlink("/alpha.txt")
            self.assertFalse(fs.resolve("/").flags & 0x1000)
            with self.assertRaises(NotFound):
                fs.resolve("/alpha.txt")
            self.assertEqual(fs.read_file("/beta.txt"), b"beta content")

        with self.fs(writable=False) as fs:
            names = [e.name_str for e in fs.listdir("/")]
            self.assertNotIn("alpha.txt", names)
            self.assertIn("beta.txt", names)


class TestWriteMultiBlockAndExtent(TempWritableImage):
    options = {"inodes": 128}
    tree = {}

    def test_large_file_extent_tree(self):
        # 20 blok data @ 1024 bytes = 20480 bytes
        large_data = bytes(i % 251 for i in range(20480))
        with self.fs() as fs:
            fs.create_file("/large.bin", large_data)
            self.assertEqual(fs.read_file("/large.bin"), large_data)

        with self.fs(writable=False) as fs:
            inode = fs.resolve("/large.bin")
            self.assertEqual(inode.size, len(large_data))
            self.assertEqual(fs.read_file("/large.bin"), large_data)


class TestWriteCLI(TempWritableImage):
    tree = {"exist.txt": b"initial content\n"}

    def test_cli_mkdir_put_rm(self):
        from ext4ref.cli import main as cli_main

        # Test CLI mkdir
        ret = cli_main(["mkdir", self.path, "/test_cli_dir"])
        self.assertEqual(ret, 0)

        # Test CLI put
        local_src = os.path.join(self._dir.name, "local.txt")
        with open(local_src, "wb") as f:
            f.write(b"uploaded from local")
        ret = cli_main(["put", self.path, local_src, "/test_cli_dir/uploaded.txt"])
        self.assertEqual(ret, 0)

        # Verify content
        with self.fs(writable=False) as fs:
            self.assertEqual(
                fs.read_file("/test_cli_dir/uploaded.txt"),
                b"uploaded from local",
            )

        # Test CLI rm file
        ret = cli_main(["rm", self.path, "/exist.txt"])
        self.assertEqual(ret, 0)
        with self.fs(writable=False) as fs:
            with self.assertRaises(NotFound):
                fs.resolve("/exist.txt")

        # Test CLI rm dir
        ret = cli_main(["rm", self.path, "/test_cli_dir/uploaded.txt"])
        self.assertEqual(ret, 0)
        ret = cli_main(["rm", self.path, "/test_cli_dir"])
        self.assertEqual(ret, 0)
        with self.fs(writable=False) as fs:
            with self.assertRaises(NotFound):
                fs.resolve("/test_cli_dir")


if __name__ == "__main__":
    unittest.main()

