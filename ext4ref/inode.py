"""Inode ext4."""

from __future__ import annotations

import struct
from dataclasses import dataclass

from . import const
from .crc32c import crc32c
from .superblock import Superblock


@dataclass
class Inode:
    ino: int
    raw: bytes
    mode: int
    uid: int
    gid: int
    size: int
    atime: int
    ctime: int
    mtime: int
    dtime: int
    links_count: int
    blocks_count: int
    flags: int
    i_block: bytes
    extra_isize: int
    checksum: int
    inode_size: int
    generation: int = 0

    # ------------------------------------------------------------------ parse

    @classmethod
    def parse(
        cls, ino: int, raw: bytes, sb: Superblock, inode_size: int | None = None
    ) -> "Inode":
        size = inode_size if inode_size is not None else sb.inode_size_effective
        if len(raw) < size:
            raise ValueError(f"inode {ino}: data {len(raw)} < {size} byte")

        u16 = lambda o: struct.unpack_from("<H", raw, o)[0]
        u32 = lambda o: struct.unpack_from("<I", raw, o)[0]

        mode = u16(0x00)
        is_dir = (mode & const.S_IFMT) == const.S_IFDIR

        size_lo = u32(0x04)
        size_hi = u32(0x6C)
        if is_dir:
            # largedir memakai i_size_high, tapi belum didukung; direktori
            # normal selalu < 4 GiB.
            file_size = size_lo
        else:
            file_size = size_lo | (size_hi << 32)

        blocks_lo = u32(0x1C)
        blocks_hi = u16(0x74)
        blocks = blocks_lo | (blocks_hi << 32)

        uid = u16(0x02) | (u16(0x78) << 16)
        gid = u16(0x18) | (u16(0x7A) << 16)

        return cls(
            ino=ino,
            raw=raw[:size],
            mode=mode,
            uid=uid,
            gid=gid,
            size=file_size,
            atime=u32(0x08),
            ctime=u32(0x0C),
            mtime=u32(0x10),
            dtime=u32(0x14),
            links_count=u16(0x1A),
            blocks_count=blocks,
            flags=u32(0x20),
            i_block=raw[0x28:0x64],
            extra_isize=u16(0x80) if size > const.EXT4_GOOD_OLD_INODE_SIZE else 0,
            checksum=u16(0x7C) | ((u16(0x82) << 16) if size > 0x84 else 0),
            inode_size=size,
            generation=u32(0x64),
        )

    # ------------------------------------------------------------- properties

    @property
    def file_type(self) -> int:
        return const.mode_to_type(self.mode)

    @property
    def is_dir(self) -> bool:
        return (self.mode & const.S_IFMT) == const.S_IFDIR

    @property
    def is_reg(self) -> bool:
        return (self.mode & const.S_IFMT) == const.S_IFREG

    @property
    def is_symlink(self) -> bool:
        return (self.mode & const.S_IFMT) == const.S_IFLNK

    @property
    def is_fast_symlink(self) -> bool:
        return self.is_symlink and self.blocks_count == 0 and self.size <= 60

    @property
    def uses_extents(self) -> bool:
        return bool(self.flags & const.EXT4_EXTENTS_FL)

    @property
    def is_inline(self) -> bool:
        return bool(self.flags & const.EXT4_INLINE_DATA_FL)

    def mode_str(self) -> str:
        return const.mode_to_str(self.mode)

    # ------------------------------------------------------------------ write

    def to_bytes(self, sb: Superblock) -> bytes:
        """Serialisasi field yang bisa berubah kembali ke representasi on-disk."""
        raw = bytearray(self.raw)

        def u16(off: int, value: int) -> None:
            struct.pack_into("<H", raw, off, value & 0xFFFF)

        def u32(off: int, value: int) -> None:
            struct.pack_into("<I", raw, off, value & 0xFFFFFFFF)

        u16(0x00, self.mode)
        u16(0x02, self.uid)
        u32(0x04, self.size)
        u32(0x08, self.atime)
        u32(0x0C, self.ctime)
        u32(0x10, self.mtime)
        u32(0x14, self.dtime)
        u16(0x18, self.gid)
        u16(0x1A, self.links_count)
        u32(0x1C, self.blocks_count)
        u32(0x20, self.flags)
        u32(0x64, self.generation)
        raw[0x28:0x64] = self.i_block[:60].ljust(60, b"\x00")
        u32(0x6C, self.size >> 32)
        u16(0x74, self.blocks_count >> 32)
        u16(0x78, self.uid >> 16)
        u16(0x7A, self.gid >> 16)
        if len(raw) > const.EXT4_GOOD_OLD_INODE_SIZE:
            u16(0x80, self.extra_isize)

        if sb.has_metadata_csum:
            u16(0x7C, 0)
            if len(raw) >= 0x84:
                u16(0x82, 0)
            csum = compute_checksum(bytes(raw), self.ino, sb)
            u16(0x7C, csum)
            if len(raw) >= 0x84 and self.extra_isize >= 4:
                u16(0x82, csum >> 16)
            self.checksum = csum

        self.raw = bytes(raw)
        return self.raw

    # ---------------------------------------------------------------- checksum

    def checksum_valid(self, sb: Superblock) -> bool | None:
        if not sb.has_metadata_csum:
            return None
        expected = compute_checksum(self.raw, self.ino, sb)
        if self.inode_size < 0x84 or self.extra_isize < 4:
            # Tanpa ruang untuk i_checksum_hi hanya 16 bit yang disimpan.
            return (expected & 0xFFFF) == (self.checksum & 0xFFFF)
        return expected == self.checksum


def inode_csum_seed(base_seed: int, ino: int, generation: int = 0) -> int:
    """Bangun ``ei->i_csum_seed``: base -> ino -> i_generation.

    Kernel **selalu** mem-hash 4 byte ``i_generation`` (walau nol), lihat
    ``ext4_iget()``. Seed ini dipakai untuk checksum inode, tail direktori,
    dan tail blok extent.
    """
    seed = crc32c(struct.pack("<I", ino & 0xFFFFFFFF), base_seed)
    return crc32c(struct.pack("<I", generation & 0xFFFFFFFF), seed)


def compute_checksum(raw: bytes, ino: int, sb: Superblock) -> int:
    """ext4_inode_csum(): checksum 32 bit untuk satu inode.

    Kernel membangun ``ei->i_csum_seed`` per inode dari
    ``s_csum_seed -> ino -> i_generation`` (lihat ext4_iget). Seed inode
    **bukan** langsung ``sb.csum_seed``.
    """
    inode_size = len(raw)
    seed = inode_csum_seed(
        sb.csum_seed, ino, struct.unpack_from("<I", raw, 0x64)[0]
    )

    crc = crc32c(raw[0:0x7C], seed)
    crc = crc32c(b"\x00\x00", crc)  # i_checksum_lo dianggap nol
    crc = crc32c(raw[0x7E:const.EXT4_GOOD_OLD_INODE_SIZE], crc)

    if inode_size > const.EXT4_GOOD_OLD_INODE_SIZE:
        extra_isize = struct.unpack_from("<H", raw, 0x80)[0]
        crc = crc32c(raw[const.EXT4_GOOD_OLD_INODE_SIZE : 0x82], crc)
        if extra_isize >= 4:  # i_checksum_hi muat di area extra
            crc = crc32c(b"\x00\x00", crc)
            crc = crc32c(raw[0x84:inode_size], crc)
        else:
            crc = crc32c(raw[0x82:inode_size], crc)

    return crc & 0xFFFFFFFF
