"""Test inisialisasi grup kosong (uninit_bg) pada writer."""

from __future__ import annotations

import struct
import unittest

from ext4ref import const
from ext4ref.groupdesc import GroupDesc
from ext4ref.superblock import Superblock
from ext4ref.writer import Ext4Writer


class FakeDevice:
    """Device blok in-memory minimal untuk menguji writer."""

    def __init__(self, size: int) -> None:
        self.data = bytearray(size)

    def read(self, offset: int, length: int) -> bytes:
        return bytes(self.data[offset : offset + length])

    def write(self, offset: int, data: bytes) -> None:
        self.data[offset : offset + len(data)] = data

    def read_block(self, block: int, block_size: int) -> bytes:
        return self.read(block * block_size, block_size)

    def write_block(self, block: int, block_size: int, data: bytes) -> None:
        self.write(block * block_size, data)

    def flush(self) -> None:
        pass


class FakeFS:
    def __init__(self) -> None:
        self.block_size = 1024
        self.inode_size = 256
        self.desc_size = 32
        self.groups: list[GroupDesc] = []
        self.sb = self._superblock()
        self.dev = FakeDevice(self.sb.blocks_count * self.block_size)

    def _superblock(self) -> Superblock:
        raw = bytearray(1024)
        u16 = lambda off, val: struct.pack_into("<H", raw, off, val)
        u32 = lambda off, val: struct.pack_into("<I", raw, off, val)
        u32(0x00, 32)          # inodes_count
        u32(0x04, 2049)        # blocks_count
        u32(0x0C, 0)           # free_blocks_count (diisi ulang)
        u32(0x10, 0)           # free_inodes_count (diisi ulang)
        u32(0x14, 1)           # first_data_block
        u32(0x18, 0)           # 1024-byte blocks
        u32(0x20, 1024)        # blocks_per_group
        u32(0x28, 16)          # inodes_per_group
        u16(0x38, const.EXT4_SUPER_MAGIC)
        u16(0x3A, const.EXT4_VALID_FS)
        u32(0x4C, 1)
        u32(0x54, 11)          # first_ino
        u16(0x58, 256)         # inode_size
        u32(0x60, 0)           # incompat
        u32(0x64, const.RO_COMPAT_SPARSE_SUPER | const.RO_COMPAT_GDT_CSUM)
        u16(0xCE, 0)           # reserved_gdt_blocks
        u16(0xFE, 32)          # desc_size
        return Superblock.parse(bytes(raw))

    def add_group(
        self,
        index: int,
        block_bitmap: int,
        inode_bitmap: int,
        inode_table: int,
        *,
        free_blocks: int,
        free_inodes: int,
        flags: int,
        itable_unused: int,
    ) -> None:
        raw = bytearray(32)
        struct.pack_into("<I", raw, 0x00, block_bitmap)
        struct.pack_into("<I", raw, 0x04, inode_bitmap)
        struct.pack_into("<I", raw, 0x08, inode_table)
        struct.pack_into("<H", raw, 0x0C, free_blocks & 0xFFFF)
        struct.pack_into("<H", raw, 0x0E, free_inodes & 0xFFFF)
        struct.pack_into("<H", raw, 0x10, 0)
        struct.pack_into("<H", raw, 0x12, flags)
        struct.pack_into("<H", raw, 0x1C, itable_unused)
        self.groups.append(GroupDesc.parse(index, bytes(raw)))


class TestUninitGroup(unittest.TestCase):
    def setUp(self) -> None:
        self.fs = FakeFS()
        # Grup 0: sudah terinisialisasi, tanpa blok/inode bebas.
        self.fs.add_group(
            0,
            block_bitmap=3,
            inode_bitmap=4,
            inode_table=5,
            free_blocks=0,
            free_inodes=0,
            flags=0,
            itable_unused=0,
        )
        # Grup 1: kosong, bitmap belum diinisialisasi.
        # base = 1 + 1024 = 1025; backup SB/GDT di 1025/1026,
        # bitmap di 1027/1028, inode table 1029..1032.
        self.fs.add_group(
            1,
            block_bitmap=1027,
            inode_bitmap=1028,
            inode_table=1029,
            free_blocks=1016,
            free_inodes=16,
            flags=0x0001 | 0x0002,  # INODE_UNINIT | BLOCK_UNINIT
            itable_unused=16,
        )
        self.fs.sb.free_blocks_count = 1016
        self.fs.sb.free_inodes_count = 16
        self.writer = Ext4Writer(self.fs)

    def test_init_block_bitmap_marks_metadata(self):
        gd = self.fs.groups[1]
        bitmap = self.writer._init_block_bitmap(1)
        self.assertFalse(gd.block_uninit)
        self.assertEqual(gd.free_blocks_count, 1016)
        self.assertEqual(self.fs.sb.free_blocks_count, 1016)
        for block in (1025, 1026, 1027, 1028, 1029, 1030, 1031, 1032):
            index = block - 1025
            self.assertTrue(bitmap[index >> 3] & (1 << (index & 7)), block)
        index = 1033 - 1025
        self.assertFalse(bitmap[index >> 3] & (1 << (index & 7)))

    def test_init_inode_bitmap(self):
        gd = self.fs.groups[1]
        for block in range(1029, 1033):
            self.fs.dev.write(
                block * self.fs.block_size, b"\xAA" * self.fs.block_size
            )
        bitmap = self.writer._init_inode_bitmap(1)
        self.assertFalse(gd.inode_uninit)
        self.assertEqual(gd.free_inodes_count, 16)
        self.assertEqual(gd.itable_unused, 0)
        self.assertEqual(self.fs.sb.free_inodes_count, 16)
        self.assertEqual(bitmap, bytes(self.fs.block_size))
        for block in range(1029, 1033):
            self.assertEqual(
                self.fs.dev.read(block * self.fs.block_size, self.fs.block_size),
                bytes(self.fs.block_size),
            )

    def test_alloc_block_and_inode_initialize_group(self):
        block = self.writer.alloc_block()
        self.assertEqual(block, 1033)
        self.assertFalse(self.fs.groups[1].block_uninit)

        ino = self.writer.alloc_inode()
        self.assertEqual(ino, 17)
        self.assertFalse(self.fs.groups[1].inode_uninit)

    def test_write_gdt_persists_flags_and_checksum(self):
        self.writer._init_block_bitmap(1)
        self.writer._init_inode_bitmap(1)
        self.writer._write_gdt()

        raw0 = self.fs.dev.read(2 * self.fs.block_size, 32)
        raw1 = self.fs.dev.read(2 * self.fs.block_size + 32, 32)
        gd0 = GroupDesc.parse(0, raw0)
        gd1 = GroupDesc.parse(1, raw1)
        self.assertFalse(gd1.block_uninit)
        self.assertFalse(gd1.inode_uninit)
        self.assertEqual(gd1.free_blocks_count, 1016)
        self.assertEqual(gd1.free_inodes_count, 16)
        self.assertTrue(gd0.checksum_valid(self.fs.sb))
        self.assertTrue(gd1.checksum_valid(self.fs.sb))


if __name__ == "__main__":
    unittest.main()
