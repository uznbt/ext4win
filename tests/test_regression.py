"""Regression test untuk bug metadata yang ditemukan pada partisi ext4 nyata.

Mencakup:
- offset field inode (i_gid/i_links_count/i_blocks_lo/i_flags)
- checksum inode dengan i_generation bukan nol
- checksum tail direktori memakai seed per-inode (i_generation)
- checksum tail blok extent memakai seed per-inode (i_generation)
"""

from __future__ import annotations

import os
import struct
import tempfile
import unittest

from ext4ref import Ext4FS, const
from ext4ref.crc32c import crc32c
from ext4ref.extent import Extent, parse_node
from ext4ref.groupdesc import GroupDesc
from ext4ref.inode import Inode, inode_csum_seed
from ext4ref.mkfs import build_image
from ext4ref.writer import Ext4Writer


class TempImage(unittest.TestCase):
    tree: dict = {"a.txt": b"alpha"}
    options: dict = {}

    def setUp(self) -> None:
        self._dir = tempfile.TemporaryDirectory()
        self.path = os.path.join(self._dir.name, "regression.img")
        build_image(self.path, self.tree, **self.options)

    def tearDown(self) -> None:
        self._dir.cleanup()

    def fs(self, writable: bool = False) -> Ext4FS:
        return Ext4FS(self.path, writable=writable)


class TestInodeFieldOffsets(TempImage):
    """Offset inode harus sama dengan struct ext4_inode di kernel."""

    def test_offsets_match_kernel_struct(self):
        with self.fs() as fs:
            inode = fs.resolve("/")
            raw = inode.raw

            self.assertEqual(struct.unpack_from("<H", raw, 0x18)[0], inode.gid)
            self.assertEqual(
                struct.unpack_from("<H", raw, 0x1A)[0], inode.links_count
            )
            self.assertEqual(
                struct.unpack_from("<I", raw, 0x1C)[0],
                inode.blocks_count & 0xFFFFFFFF,
            )
            self.assertEqual(struct.unpack_from("<I", raw, 0x20)[0], inode.flags)

            # Root memakai extent tree, bukan block map.
            self.assertTrue(inode.uses_extents)
            self.assertEqual(inode.flags & 0x8, 0)
            self.assertGreater(inode.links_count, 0)

    def test_roundtrip_fields(self):
        with self.fs() as fs:
            inode = fs.resolve("/a.txt")
            inode.gid = 1234
            inode.links_count = 7
            inode.blocks_count = 16
            inode.flags = 0x80000

            raw = inode.to_bytes(fs.sb)
            reparsed = Inode.parse(inode.ino, raw, fs.sb)

            self.assertEqual(reparsed.gid, 1234)
            self.assertEqual(reparsed.links_count, 7)
            self.assertEqual(reparsed.blocks_count, 16)
            self.assertEqual(reparsed.flags, 0x80000)
            self.assertTrue(reparsed.uses_extents)


class TestInodeChecksumGeneration(TempImage):
    options = {"metadata_csum": True}

    def test_checksum_uses_generation(self):
        with self.fs() as fs:
            inode = fs.resolve("/a.txt")
            inode.generation = 0xDEADBEEF
            raw = inode.to_bytes(fs.sb)

            self.assertEqual(struct.unpack_from("<I", raw, 0x64)[0], 0xDEADBEEF)
            stored = struct.unpack_from("<H", raw, 0x7C)[0] | (
                struct.unpack_from("<H", raw, 0x82)[0] << 16
            )

            # Hitung ulang mengikuti ext4_inode_csum() secara eksplisit.
            seed = crc32c(
                struct.pack("<I", 0xDEADBEEF),
                crc32c(struct.pack("<I", inode.ino), fs.sb.csum_seed),
            )
            crc = crc32c(raw[0:0x7C], seed)
            crc = crc32c(b"\x00\x00", crc)
            crc = crc32c(raw[0x7E:128], crc)
            extra_isize = struct.unpack_from("<H", raw, 0x80)[0]
            crc = crc32c(raw[128:0x82], crc)
            if extra_isize >= 4:
                crc = crc32c(b"\x00\x00", crc)
                crc = crc32c(raw[0x84:256], crc)
            else:
                crc = crc32c(raw[0x82:256], crc)
            self.assertEqual(stored, crc & 0xFFFFFFFF)

            reparsed = Inode.parse(inode.ino, raw, fs.sb)
            self.assertEqual(reparsed.generation, 0xDEADBEEF)
            self.assertTrue(reparsed.checksum_valid(fs.sb))

            # Seed lama tanpa i_generation tidak boleh cocok.
            wrong = crc32c(struct.pack("<I", inode.ino), fs.sb.csum_seed)
            crc_wrong = crc32c(raw[0:0x7C], wrong)
            crc_wrong = crc32c(b"\x00\x00", crc_wrong)
            crc_wrong = crc32c(raw[0x7E:128], crc_wrong)
            crc_wrong = crc32c(raw[128:0x82], crc_wrong)
            if extra_isize >= 4:
                crc_wrong = crc32c(b"\x00\x00", crc_wrong)
                crc_wrong = crc32c(raw[0x84:256], crc_wrong)
            else:
                crc_wrong = crc32c(raw[0x82:256], crc_wrong)
            self.assertNotEqual(stored, crc_wrong & 0xFFFFFFFF)


class TestDirTailGeneration(TempImage):
    options = {"metadata_csum": True}

    def test_dir_tail_uses_generation(self):
        with self.fs(writable=True) as fs:
            root = fs.resolve("/")
            root.generation = 0x11223344
            fs.writer._write_inode(root)
            fs.create_file("/new.txt", b"data")

        with self.fs() as fs:
            root = fs.resolve("/")
            self.assertEqual(root.generation, 0x11223344)
            block = fs._read_logical_block(root, 0)
            self.assertIsNotNone(block)
            tail_off = fs.block_size - 12
            stored = struct.unpack_from("<I", block, tail_off + 8)[0]

            seed = inode_csum_seed(
                fs.sb.csum_seed, root.ino, root.generation
            )
            self.assertEqual(stored, crc32c(block[:tail_off], seed))

            wrong = crc32c(struct.pack("<I", root.ino), fs.sb.csum_seed)
            self.assertNotEqual(stored, crc32c(block[:tail_off], wrong))


class TestGdt64BitmapChecksum(TempImage):
    """GDT 64-byte menyimpan checksum bitmap 32-bit (low + high 16)."""

    options = {"metadata_csum": True}

    def test_high_halves_written(self):
        from types import SimpleNamespace

        class FakeDev:
            def __init__(self) -> None:
                self.writes: list[tuple[int, bytes]] = []

            def write(self, offset: int, data: bytes) -> None:
                self.writes.append((offset, bytes(data)))

        with self.fs() as fs:
            sb = fs.sb
            sb.feature_incompat |= const.INCOMPAT_64BIT
            sb.desc_size_field = 64

            block_bitmap = bytearray(4096)
            inode_bitmap = bytearray(4096)
            block_bitmap[0] = 0xAA
            inode_bitmap[0] = 0x55

            fake_fs = SimpleNamespace(
                sb=sb,
                desc_size=64,
                groups=[GroupDesc.parse(0, bytes(64))],
                dev=FakeDev(),
            )
            writer = SimpleNamespace(
                fs=fake_fs,
                sb=sb,
                metadata_csum=True,
                bs=4096,
                bpg=32768,
                ipg=8192,
                _block_bitmaps={0: block_bitmap},
                _inode_bitmaps={0: inode_bitmap},
                _dirty_block_bitmaps={0},
                _dirty_inode_bitmaps={0},
            )

            Ext4Writer._write_gdt(writer)

            self.assertEqual(len(fake_fs.dev.writes), 1)
            _, desc = fake_fs.dev.writes[0]
            self.assertEqual(len(desc), 64)

            block_csum = crc32c(bytes(block_bitmap[: 32768 // 8]), sb.csum_seed)
            inode_csum = crc32c(bytes(inode_bitmap[: 8192 // 8]), sb.csum_seed)
            self.assertEqual(
                struct.unpack_from("<H", desc, 0x18)[0], block_csum & 0xFFFF
            )
            self.assertEqual(
                struct.unpack_from("<H", desc, 0x38)[0], block_csum >> 16
            )
            self.assertEqual(
                struct.unpack_from("<H", desc, 0x1A)[0], inode_csum & 0xFFFF
            )
            self.assertEqual(
                struct.unpack_from("<H", desc, 0x3A)[0], inode_csum >> 16
            )
            self.assertTrue(GroupDesc.parse(0, desc).checksum_valid(sb))


class TestExtentTailGeneration(TempImage):
    options = {"metadata_csum": True}

    def test_extent_tail_uses_generation(self):
        with self.fs(writable=True) as fs:
            inode = fs.resolve("/a.txt")
            inode.generation = 0xCAFEBABE
            writer = fs.writer
            blocks = [writer.alloc_block() for _ in range(5)]
            extents = [
                Extent(logical, 1, physical, False)
                for logical, physical in enumerate(blocks)
            ]
            writer._set_extents(inode, extents)

            header, items = parse_node(inode.i_block)
            self.assertEqual(header.depth, 1)
            tree_block = items[0].leaf
            data = fs.dev.read_block(tree_block, fs.block_size)

            tail_off = 12 + 12 * ((fs.block_size - 12 - 4) // 12)
            stored = struct.unpack_from("<I", data, tail_off)[0]
            seed = inode_csum_seed(
                fs.sb.csum_seed, inode.ino, inode.generation
            )
            self.assertEqual(stored, crc32c(data[:tail_off], seed))

            wrong = crc32c(struct.pack("<I", inode.ino), fs.sb.csum_seed)
            self.assertNotEqual(stored, crc32c(data[:tail_off], wrong))


if __name__ == "__main__":
    unittest.main()
