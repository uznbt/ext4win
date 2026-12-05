"""Uji struktur VHD fixture untuk validasi driver (tanpa admin)."""

from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

from ext4ref import Ext4FS
from ext4ref.mkfs import Symlink

try:
    from .ext4verify import verify_image
    from .scratch_vhd import (PARTITION_OFFSET, build_scratch_vhd,
                              extract_partition, read_vhd_info)
except ImportError:  # discover -s tests
    from ext4verify import verify_image
    from scratch_vhd import (PARTITION_OFFSET, build_scratch_vhd,
                             extract_partition, read_vhd_info)


class TestScratchVhd(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)
        self.vhd = self.tmp / "scratch.vhd"
        self.tree = {
            "hello.txt": b"hello vhd\n",
            "dir": {"nested.txt": b"nested\n"},
            "big.bin": bytes((i * 13 + 5) & 0xFF for i in range(20000)),
        }

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_fixed_vhd_layout_and_content(self):
        meta = build_scratch_vhd(
            self.vhd,
            tree=self.tree,
            block_size=1024,
            inode_size=256,
            groups=2,
            inodes=64,
            metadata_csum=True,
            journal=True,
            journal_blocks=32,
        )

        self.assertEqual(meta["partition_offset"], PARTITION_OFFSET)
        self.assertEqual(meta["vhd_size"], self.vhd.stat().st_size)

        info = read_vhd_info(self.vhd)
        self.assertEqual(info["uuid"], meta["uuid"])
        self.assertEqual(info["partition_offset"], PARTITION_OFFSET)
        self.assertEqual(info["partition_size"], meta["partition_size"])
        self.assertEqual(info["disk_type"], 2)

        raw = self.tmp / "part.img"
        extract_partition(self.vhd, raw)
        self.assertEqual(raw.stat().st_size, meta["partition_size"])

        verify_image(str(raw))
        with Ext4FS(str(raw), writable=False) as fs:
            self.assertEqual(fs.read_file("/hello.txt"), self.tree["hello.txt"])
            self.assertEqual(fs.read_file("/dir/nested.txt"),
                             self.tree["dir"]["nested.txt"])
            self.assertEqual(fs.read_file("/big.bin"), self.tree["big.bin"])

    def test_symlink_fixture_relative_and_absolute(self):
        tree = {
            "hello.txt": b"hello symlink\n",
            "link-rel.txt": Symlink("hello.txt"),
            "dir": {"link-abs.txt": Symlink("/hello.txt")},
            "dirlink": Symlink("dir"),
        }
        meta = build_scratch_vhd(
            self.vhd,
            tree=tree,
            block_size=1024,
            inode_size=256,
            groups=2,
            inodes=64,
            metadata_csum=True,
            journal=True,
            journal_blocks=32,
        )
        self.assertTrue(meta["files"]["/link-rel.txt"]["size"])
        raw = self.tmp / "part.img"
        extract_partition(self.vhd, raw)
        verify_image(str(raw))
        with Ext4FS(str(raw), writable=False) as fs:
            self.assertEqual(fs.readlink("/link-rel.txt"), "hello.txt")
            self.assertEqual(fs.readlink("/dir/link-abs.txt"), "/hello.txt")
            self.assertEqual(fs.read_file("/link-rel.txt"), b"hello.txt")
            self.assertEqual(fs.readlink("/dirlink"), "dir")
            self.assertTrue(fs.resolve("/dirlink").is_symlink)

    def test_4k_block_without_journal(self):
        meta = build_scratch_vhd(
            self.vhd,
            tree=self.tree,
            block_size=4096,
            inode_size=128,
            groups=2,
            inodes=64,
            metadata_csum=False,
            journal=False,
        )
        self.assertEqual(meta["block_size"], 4096)
        raw = self.tmp / "part.img"
        extract_partition(self.vhd, raw)
        verify_image(str(raw))
        with Ext4FS(str(raw), writable=False) as fs:
            self.assertEqual(fs.read_file("/big.bin"), self.tree["big.bin"])


if __name__ == "__main__":
    unittest.main()
