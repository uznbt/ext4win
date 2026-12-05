"""Group descriptor ext4."""

from __future__ import annotations

import struct
from dataclasses import dataclass

from .crc32c import crc32c
from .superblock import Superblock

BG_INODE_UNINIT = 0x0001
BG_BLOCK_UNINIT = 0x0002
BG_INODE_ZEROED = 0x0004


@dataclass
class GroupDesc:
    index: int
    raw: bytes
    block_bitmap: int
    inode_bitmap: int
    inode_table: int
    free_blocks_count: int
    free_inodes_count: int
    used_dirs_count: int
    flags: int
    itable_unused: int
    checksum: int

    @classmethod
    def parse(cls, index: int, raw: bytes) -> "GroupDesc":
        u16 = lambda o: struct.unpack_from("<H", raw, o)[0]
        u32 = lambda o: struct.unpack_from("<I", raw, o)[0]

        def hi16(off: int) -> int:
            return u16(off) << 16 if len(raw) >= off + 2 else 0

        return cls(
            index=index,
            raw=raw,
            block_bitmap=u32(0x00) | (hi16(0x20) if len(raw) >= 64 else 0),
            inode_bitmap=u32(0x04) | (hi16(0x24) if len(raw) >= 64 else 0),
            inode_table=u32(0x08) | (hi16(0x28) if len(raw) >= 64 else 0),
            free_blocks_count=u16(0x0C) | (hi16(0x2C) if len(raw) >= 64 else 0),
            free_inodes_count=u16(0x0E) | (hi16(0x2E) if len(raw) >= 64 else 0),
            used_dirs_count=u16(0x10) | (hi16(0x30) if len(raw) >= 64 else 0),
            flags=u16(0x12),
            itable_unused=u16(0x1C) | (hi16(0x32) if len(raw) >= 64 else 0),
            checksum=u16(0x1E),
        )

    @property
    def inode_uninit(self) -> bool:
        return bool(self.flags & BG_INODE_UNINIT)

    @property
    def block_uninit(self) -> bool:
        return bool(self.flags & BG_BLOCK_UNINIT)

    def checksum_valid(self, sb: Superblock) -> bool | None:
        expected = compute_checksum(sb, self.index, self.raw)
        if expected is None:
            return None
        return expected == self.checksum


def compute_checksum(sb: Superblock, index: int, raw: bytes) -> int | None:
    """Checksum group descriptor (16 bit) sesuai ext4_group_desc_csum()."""
    desc_size = min(len(raw), sb.desc_size)
    if sb.has_metadata_csum:
        crc = crc32c(struct.pack("<I", index), sb.csum_seed)
        crc = crc32c(raw[0:0x1E], crc)
        crc = crc32c(b"\x00\x00", crc)  # bg_checksum dianggap nol
        crc = crc32c(raw[0x20:desc_size], crc)
        return crc & 0xFFFF
    if sb.has_gdt_csum:
        crc = crc32c(sb.uuid)
        crc = crc32c(raw[0:0x1E], crc)
        crc = crc32c(b"\x00\x00", crc)
        crc = crc32c(raw[0x20:desc_size], crc)
        return crc & 0xFFFF
    return None
