"""Pembuat fixture log JBD2 untuk menguji replay engine C.

Modul ini menulis transaksi JBD2 mentah ke area journal pada image ext4
buatan ``ext4ref``. Format yang didukung: superblock v1/v2, tag legacy
32/64-bit, checksum v2/v3, blok revoke, escape, dan wrap-around log.

Fixture sengaja menulis langsung ke blok journal sehingga test tidak
bergantung pada implementasi commit JBD2 di engine (yang belum ada).
"""

from __future__ import annotations

import struct
from pathlib import Path

from ext4ref import const
from ext4ref.crc32c import crc32c
from ext4ref.mkfs import ImageBuilder

JBD2_DESCRIPTOR = 1
JBD2_COMMIT = 2
JBD2_REVOKE = 5

FLAG_ESCAPE = 0x0001
FLAG_SAME_UUID = 0x0002
FLAG_DELETED = 0x0004
FLAG_LAST_TAG = 0x0008

INCOMPAT_REVOKE = 0x0001
INCOMPAT_64BIT = 0x0002
INCOMPAT_ASYNC_COMMIT = 0x0004
INCOMPAT_CSUM_V2 = 0x0008
INCOMPAT_CSUM_V3 = 0x0010
INCOMPAT_FAST_COMMIT = 0x0020

COMPAT_CHECKSUM = 0x0001
CRC32C_CHKSUM = 4


def be32(value: int) -> bytes:
    return struct.pack(">I", value & 0xFFFFFFFF)


class JournalLog:
    """Tulis log JBD2 ke image; posisi blok mengikuti urutan log journal."""

    def __init__(self, image: Path | str, builder: ImageBuilder, *,
                 features: int = 0, uuid: bytes | None = None) -> None:
        self.image = Path(image)
        self.builder = builder
        self.block_size = builder.block_size
        self.features = features
        self.uuid = uuid if uuid is not None else builder.uuid
        self.maxlen = builder.journal_blocks
        self.first = 1
        self.csum2 = bool(features & INCOMPAT_CSUM_V2)
        self.csum3 = bool(features & INCOMPAT_CSUM_V3)
        self.is64 = bool(features & INCOMPAT_64BIT)
        self.has_csum = self.csum2 or self.csum3
        self.seed = crc32c(self.uuid)
        self.cursor = self.first

    # ------------------------------------------------------------- posisi log

    def wrap(self, block: int) -> int:
        span = self.maxlen - self.first
        if block >= self.maxlen:
            block = self.first + (block - self.maxlen) % span
        return block

    def _phys(self, logical: int) -> int:
        return self.builder.journal_block_list[logical]

    def _write(self, logical: int, data: bytes) -> None:
        if len(data) != self.block_size:
            raise ValueError("ukuran blok journal tidak cocok")
        with open(self.image, "r+b") as f:
            f.seek(self._phys(logical) * self.block_size)
            f.write(data)

    @property
    def tag_bytes(self) -> int:
        if self.csum3:
            return 16
        size = 12 if self.is64 else 8
        if self.csum2:
            size += 2
        return size

    # ---------------------------------------------------------------- blok log

    def _tag(self, seq: int, target: int, flags: int, data: bytes) -> bytes:
        tag = bytearray(self.tag_bytes)
        struct.pack_into(">I", tag, 0, target & 0xFFFFFFFF)

        csum = 0
        if self.has_csum:
            csum = crc32c(be32(seq), self.seed)
            csum = crc32c(data, csum)

        if self.csum3:
            struct.pack_into(">I", tag, 4, flags)
            struct.pack_into(">I", tag, 8, target >> 32)
            struct.pack_into(">I", tag, 12, csum)
            return bytes(tag)

        if self.csum2:
            struct.pack_into(">H", tag, 4, csum & 0xFFFF)
        struct.pack_into(">H", tag, 6, flags)
        if self.is64:
            struct.pack_into(">I", tag, 8, target >> 32)
        return bytes(tag)

    def _descriptor(self, seq: int, entries: list[tuple[int, bytes, int]]) -> bytes:
        block = bytearray(self.block_size)
        struct.pack_into(">III", block, 0, const.JBD2_MAGIC,
                         JBD2_DESCRIPTOR, seq)
        off = 12
        for index, (target, data, flags) in enumerate(entries):
            if index:
                flags |= FLAG_SAME_UUID
            if index == len(entries) - 1:
                flags |= FLAG_LAST_TAG
            tag = self._tag(seq, target, flags, data)
            block[off:off + len(tag)] = tag
            off += len(tag)
            if index == 0:
                block[off:off + 16] = self.uuid
                off += 16

        if self.has_csum:
            struct.pack_into(">I", block, self.block_size - 4, 0)
            struct.pack_into(">I", block, self.block_size - 4,
                             crc32c(block, self.seed))
        return bytes(block)

    def _commit(self, seq: int) -> bytes:
        block = bytearray(self.block_size)
        struct.pack_into(">III", block, 0, const.JBD2_MAGIC, JBD2_COMMIT, seq)
        block[12] = CRC32C_CHKSUM
        block[13] = 4
        if self.has_csum:
            struct.pack_into(">I", block, 0x10, 0)
            struct.pack_into(">I", block, 0x10, crc32c(block, self.seed))
        return bytes(block)

    def _revoke(self, seq: int, blocks: list[int]) -> bytes:
        block = bytearray(self.block_size)
        struct.pack_into(">III", block, 0, const.JBD2_MAGIC, JBD2_REVOKE, seq)
        record = struct.Struct(">Q" if self.is64 else ">I")
        off = 16
        for target in blocks:
            record.pack_into(block, off, target)
            off += record.size
        struct.pack_into(">I", block, 12, off)
        if self.has_csum:
            struct.pack_into(">I", block, self.block_size - 4, 0)
            struct.pack_into(">I", block, self.block_size - 4,
                             crc32c(block, self.seed))
        return bytes(block)

    def _data(self, payload: bytes) -> tuple[bytes, int]:
        data = bytearray(payload[:self.block_size])
        data.extend(b"\x00" * (self.block_size - len(data)))
        flags = 0
        if bytes(data[:4]) == be32(const.JBD2_MAGIC):
            data[:4] = b"\x00" * 4
            flags |= FLAG_ESCAPE
        return bytes(data), flags

    # ------------------------------------------------------------ transaksi

    def write_txn(self, seq: int, entries: list[tuple[int, bytes]], *,
                  start: int | None = None, commit: bool = True) -> int:
        """Tulis satu transaksi; kembalikan posisi log setelah transaksi."""
        pos = self.cursor if start is None else start
        prepared = []
        for target, payload in entries:
            data, flags = self._data(payload)
            prepared.append((target, data, flags))

        self._write(pos, self._descriptor(seq, prepared))
        pos = self.wrap(pos + 1)
        for _, data, _ in prepared:
            self._write(pos, data)
            pos = self.wrap(pos + 1)
        if commit:
            self._write(pos, self._commit(seq))
            pos = self.wrap(pos + 1)
        self.cursor = pos
        return pos

    def write_revoke_txn(self, seq: int, blocks: list[int], *,
                         start: int | None = None, commit: bool = True) -> int:
        pos = self.cursor if start is None else start
        self._write(pos, self._revoke(seq, blocks))
        pos = self.wrap(pos + 1)
        if commit:
            self._write(pos, self._commit(seq))
            pos = self.wrap(pos + 1)
        self.cursor = pos
        return pos

    # ------------------------------------------------------------- superblock

    def superblock(self, *, start: int, sequence: int,
                   version: int = const.JBD2_SUPERBLOCK_V2,
                   compat: int = 0, nr_users: int = 1) -> bytes:
        block = bytearray(self.block_size)
        struct.pack_into(">III", block, 0, const.JBD2_MAGIC, version, 0)
        struct.pack_into(">I", block, 0x0C, self.block_size)
        struct.pack_into(">I", block, 0x10, self.maxlen)
        struct.pack_into(">I", block, 0x14, self.first)
        struct.pack_into(">I", block, 0x18, sequence)
        struct.pack_into(">I", block, 0x1C, start)
        if version == const.JBD2_SUPERBLOCK_V2:
            struct.pack_into(">I", block, 0x24, compat)
            struct.pack_into(">I", block, 0x28, self.features)
            struct.pack_into(">I", block, 0x2C, 0)
            block[0x30:0x40] = self.uuid
            struct.pack_into(">I", block, 0x40, nr_users)
            if self.has_csum:
                block[0x50] = CRC32C_CHKSUM
                struct.pack_into(">I", block, 0xFC, 0)
                struct.pack_into(">I", block, 0xFC,
                                 crc32c(block[:0x400]))
        return bytes(block)

    def write_superblock(self, *, start: int, sequence: int,
                         version: int = const.JBD2_SUPERBLOCK_V2,
                         compat: int = 0, nr_users: int = 1) -> None:
        self._write(0, self.superblock(start=start, sequence=sequence,
                                       version=version, compat=compat,
                                       nr_users=nr_users))
        self.cursor = self.first if start == 0 else start


# --------------------------------------------------------------- superblock FS

def patch_superblock(image: Path | str, builder: ImageBuilder, *,
                     incompat: int | None = None,
                     state: int | None = None,
                     journal_dev: int | None = None,
                     journal_inum: int | None = None) -> None:
    """Ubah feature/state superblock ext4 dan perbarui checksum bila perlu."""
    path = Path(image)
    data = bytearray(path.read_bytes())
    base = const.EXT4_SUPER_OFFSET
    if incompat is not None:
        struct.pack_into("<I", data, base + 0x60, incompat)
    if state is not None:
        struct.pack_into("<H", data, base + 0x3A, state)
    if journal_dev is not None:
        struct.pack_into("<I", data, base + 0xE4, journal_dev)
    if journal_inum is not None:
        struct.pack_into("<I", data, base + 0xE0, journal_inum)
    if builder.metadata_csum:
        struct.pack_into("<I", data, base + 0x3FC, 0)
        struct.pack_into("<I", data, base + 0x3FC,
                         crc32c(data[base:base + 0x3FC]))
    path.write_bytes(data)


def set_recover(image: Path | str, builder: ImageBuilder,
                enabled: bool = True) -> None:
    path = Path(image)
    data = bytearray(path.read_bytes())
    base = const.EXT4_SUPER_OFFSET
    incompat = struct.unpack_from("<I", data, base + 0x60)[0]
    if enabled:
        incompat |= const.INCOMPAT_RECOVER
    else:
        incompat &= ~const.INCOMPAT_RECOVER
    patch_superblock(path, builder, incompat=incompat)
