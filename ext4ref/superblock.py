"""Superblock ext4 (1024 byte pada offset 1024)."""

from __future__ import annotations

import struct
from dataclasses import dataclass

from . import const
from .crc32c import crc32c


@dataclass
class Superblock:
    raw: bytes

    # ---- field mentah yang sering dipakai
    inodes_count: int
    blocks_count: int
    free_blocks_count: int
    free_inodes_count: int
    first_data_block: int
    log_block_size: int
    blocks_per_group: int
    inodes_per_group: int
    magic: int
    state: int
    rev_level: int
    first_ino: int
    inode_size: int
    desc_size_field: int
    feature_compat: int
    feature_incompat: int
    feature_ro_compat: int
    uuid: bytes
    volume_name: str
    last_mounted: str
    checksum: int
    checksum_type: int
    checksum_seed_field: int
    journal_inum: int
    journal_dev: int
    last_orphan: int
    reserved_gdt_blocks: int

    # ------------------------------------------------------------------ parse

    @classmethod
    def parse(cls, raw: bytes) -> "Superblock":
        if len(raw) != const.EXT4_SUPER_SIZE:
            raise ValueError("superblock harus 1024 byte")
        u16 = lambda o: struct.unpack_from("<H", raw, o)[0]
        u32 = lambda o: struct.unpack_from("<I", raw, o)[0]

        def cstr(off: int, length: int) -> str:
            data = raw[off : off + length].split(b"\x00", 1)[0]
            return data.decode("utf-8", "replace")

        blocks_lo = u32(0x04)
        blocks_hi = u32(0x150)
        free_lo = u32(0x0C)
        free_hi = u32(0x158)
        incompat = u32(0x60)
        is64 = bool(incompat & const.INCOMPAT_64BIT)

        return cls(
            raw=raw,
            inodes_count=u32(0x00),
            blocks_count=blocks_lo | (blocks_hi << 32 if is64 else 0),
            free_blocks_count=free_lo | (free_hi << 32 if is64 else 0),
            free_inodes_count=u32(0x10),
            first_data_block=u32(0x14),
            log_block_size=u32(0x18),
            blocks_per_group=u32(0x20),
            inodes_per_group=u32(0x28),
            magic=u16(0x38),
            state=u16(0x3A),
            rev_level=u32(0x4C),
            first_ino=u32(0x54),
            inode_size=u16(0x58),
            desc_size_field=u16(0xFE),
            feature_compat=u32(0x5C),
            feature_incompat=incompat,
            feature_ro_compat=u32(0x64),
            uuid=raw[0x68:0x78],
            volume_name=cstr(0x78, 16),
            last_mounted=cstr(0x88, 64),
            checksum=u32(0x3FC),
            checksum_type=raw[0x175],
            checksum_seed_field=u32(0x270),
            journal_inum=u32(0xE0),
            journal_dev=u32(0xE4),
            last_orphan=u32(0xE8),
            reserved_gdt_blocks=u16(0xCE),
        )

    # ------------------------------------------------------------- properties

    @property
    def block_size(self) -> int:
        if self.log_block_size > const.EXT4_MAX_BLOCK_LOG_SIZE:
            raise ValueError(f"s_log_block_size tidak valid: {self.log_block_size}")
        return 1024 << self.log_block_size

    @property
    def is_64bit(self) -> bool:
        return bool(self.feature_incompat & const.INCOMPAT_64BIT)

    @property
    def desc_size(self) -> int:
        if not self.is_64bit:
            return 32
        if self.desc_size_field < 32:
            raise ValueError(f"s_desc_size tidak valid: {self.desc_size_field}")
        return self.desc_size_field

    @property
    def groups_count(self) -> int:
        if self.blocks_per_group == 0:
            raise ValueError("s_blocks_per_group = 0")
        span = self.blocks_count - self.first_data_block
        return (span + self.blocks_per_group - 1) // self.blocks_per_group

    @property
    def gdt_block(self) -> int:
        """Blok awal group descriptor table."""
        return self.first_data_block + 1

    @property
    def has_metadata_csum(self) -> bool:
        return bool(self.feature_ro_compat & const.RO_COMPAT_METADATA_CSUM)

    @property
    def has_gdt_csum(self) -> bool:
        return bool(self.feature_ro_compat & const.RO_COMPAT_GDT_CSUM)

    @property
    def has_filetype(self) -> bool:
        return bool(self.feature_incompat & const.INCOMPAT_FILETYPE)

    @property
    def has_extents(self) -> bool:
        return bool(self.feature_incompat & const.INCOMPAT_EXTENTS)

    @property
    def needs_recovery(self) -> bool:
        return bool(self.feature_incompat & const.INCOMPAT_RECOVER)

    @property
    def state_valid(self) -> bool:
        """True jika s_state menandai filesystem bersih (EXT4_VALID_FS)."""
        return bool(self.state & const.EXT4_VALID_FS)

    @property
    def has_errors(self) -> bool:
        return bool(self.state & const.EXT4_ERROR_FS)

    @property
    def has_journal(self) -> bool:
        return bool(self.feature_compat & const.COMPAT_HAS_JOURNAL)

    @property
    def csum_seed(self) -> int:
        """Seed crc32c untuk metadata checksum."""
        if self.feature_incompat & const.INCOMPAT_CSUM_SEED:
            return self.checksum_seed_field
        return crc32c(self.uuid)

    @property
    def inode_size_effective(self) -> int:
        if self.rev_level == 0:
            return const.EXT4_GOOD_OLD_INODE_SIZE
        size = self.inode_size
        if not (const.EXT4_GOOD_OLD_INODE_SIZE <= size <= self.block_size):
            raise ValueError(f"s_inode_size tidak valid: {size}")
        if size & (size - 1):
            raise ValueError(f"s_inode_size bukan pangkat dua: {size}")
        return size

    # ---------------------------------------------------------------- checksum

    def checksum_valid(self) -> bool | None:
        """None jika filesystem tidak memakai metadata_csum."""
        if not self.has_metadata_csum:
            return None
        return crc32c(self.raw[:0x3FC]) == self.checksum

    def feature_names(self) -> list[str]:
        names = []
        for prefix, value, table in (
            ("compat", self.feature_compat, _COMPAT_NAMES),
            ("incompat", self.feature_incompat, _INCOMPAT_NAMES),
            ("ro_compat", self.feature_ro_compat, _RO_COMPAT_NAMES),
        ):
            for bit, name in table:
                if value & bit:
                    names.append(f"{prefix}:{name}")
        return names

    def unsupported_features(self) -> list[str]:
        """Feature yang membuat engine ini tidak boleh menyentuh filesystem."""
        bad = []
        for bit, name in _UNSUPPORTED_INCOMPAT:
            if self.feature_incompat & bit:
                bad.append(name)
        for bit, name in _UNSUPPORTED_RO_COMPAT:
            if self.feature_ro_compat & bit:
                bad.append(name)
        return bad


_COMPAT_NAMES = [
    (const.COMPAT_HAS_JOURNAL, "has_journal"),
    (const.COMPAT_EXT_ATTR, "ext_attr"),
    (const.COMPAT_RESIZE_INODE, "resize_inode"),
    (const.COMPAT_DIR_INDEX, "dir_index"),
    (const.COMPAT_SPARSE_SUPER2, "sparse_super2"),
    (const.COMPAT_ORPHAN_FILE, "orphan_file"),
]

_INCOMPAT_NAMES = [
    (const.INCOMPAT_FILETYPE, "filetype"),
    (const.INCOMPAT_RECOVER, "needs_recovery"),
    (const.INCOMPAT_META_BG, "meta_bg"),
    (const.INCOMPAT_EXTENTS, "extents"),
    (const.INCOMPAT_64BIT, "64bit"),
    (const.INCOMPAT_FLEX_BG, "flex_bg"),
    (const.INCOMPAT_CSUM_SEED, "csum_seed"),
    (const.INCOMPAT_LARGEDIR, "largedir"),
    (const.INCOMPAT_INLINE_DATA, "inline_data"),
    (const.INCOMPAT_ENCRYPT, "encrypt"),
    (const.INCOMPAT_CASEFOLD, "casefold"),
]

_RO_COMPAT_NAMES = [
    (const.RO_COMPAT_SPARSE_SUPER, "sparse_super"),
    (const.RO_COMPAT_LARGE_FILE, "large_file"),
    (const.RO_COMPAT_HUGE_FILE, "huge_file"),
    (const.RO_COMPAT_GDT_CSUM, "uninit_bg"),
    (const.RO_COMPAT_DIR_NLINK, "dir_nlink"),
    (const.RO_COMPAT_EXTRA_ISIZE, "extra_isize"),
    (const.RO_COMPAT_BIGALLOC, "bigalloc"),
    (const.RO_COMPAT_METADATA_CSUM, "metadata_csum"),
    (const.RO_COMPAT_PROJECT, "project"),
    (const.RO_COMPAT_VERITY, "verity"),
]

# Fitur yang belum diimplementasikan dan berbahaya untuk ditebak.
_UNSUPPORTED_INCOMPAT = [
    (const.INCOMPAT_COMPRESSION, "compression"),
    (const.INCOMPAT_JOURNAL_DEV, "journal_dev"),
    (const.INCOMPAT_META_BG, "meta_bg"),
    (const.INCOMPAT_EA_INODE, "ea_inode"),
    (const.INCOMPAT_DIRDATA, "dirdata"),
    (const.INCOMPAT_INLINE_DATA, "inline_data"),
    (const.INCOMPAT_ENCRYPT, "encrypt"),
    (const.INCOMPAT_CASEFOLD, "casefold"),
]

_UNSUPPORTED_RO_COMPAT = [
    (const.RO_COMPAT_BIGALLOC, "bigalloc"),
    (const.RO_COMPAT_VERITY, "verity"),
]
