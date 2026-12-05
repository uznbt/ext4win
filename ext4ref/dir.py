"""Directory entry ext4, termasuk HTree (baca)."""

from __future__ import annotations

import struct
from collections.abc import Iterator
from dataclasses import dataclass

from . import const

DX_ROOT_INFO_OFFSET = 24
DX_ROOT_ENTRIES_OFFSET = 32
DX_NODE_ENTRIES_OFFSET = 8
DX_ENTRY_SIZE = 8
DX_INFO_LENGTH = 8


@dataclass(frozen=True)
class DirEntry:
    inode: int
    rec_len: int
    name_len: int
    file_type: int
    name: bytes
    offset: int

    @property
    def name_str(self) -> str:
        return self.name.decode("utf-8", "replace")


def iter_entries(data: bytes, limit: int | None = None) -> Iterator[DirEntry]:
    """Iterasi entry direktori dalam satu blok.

    `limit` membatasi panjang yang dipindai (dipakai untuk blok root HTree
    yang 24 byte pertamanya adalah "." dan "..").
    """
    end = len(data) if limit is None else min(limit, len(data))
    off = 0
    while off + const.DIR_ENTRY_MIN_LEN <= end:
        inode, rec_len, name_len, file_type = struct.unpack_from("<IHBB", data, off)
        if rec_len < const.DIR_ENTRY_MIN_LEN or off + rec_len > end:
            # Blok rusak; berhenti daripada membaca sampah.
            return
        if inode != 0 and name_len <= rec_len - const.DIR_ENTRY_MIN_LEN:
            yield DirEntry(
                inode=inode,
                rec_len=rec_len,
                name_len=name_len,
                file_type=file_type,
                name=data[off + 8 : off + 8 + name_len],
                offset=off,
            )
        off += rec_len


def find_entry(data: bytes, name: bytes, limit: int | None = None) -> DirEntry | None:
    for entry in iter_entries(data, limit):
        if entry.name == name:
            return entry
    return None


def htree_levels(root_block: bytes) -> int | None:
    """Kembalikan `indirect_levels` jika blok 0 adalah root HTree."""
    if len(root_block) < DX_ROOT_ENTRIES_OFFSET:
        return None
    hash_version = root_block[DX_ROOT_INFO_OFFSET + 4]
    info_length = root_block[DX_ROOT_INFO_OFFSET + 5]
    indirect_levels = root_block[DX_ROOT_INFO_OFFSET + 6]
    if info_length != DX_INFO_LENGTH:
        return None
    if not (const.DX_HASH_HALF_MD4 <= hash_version <= const.DX_HASH_TEA_UNSIGNED):
        return None
    if indirect_levels > 2:
        return None
    return indirect_levels


def dx_count(data: bytes, entries_offset: int) -> int:
    """Jumlah entry pada root/node HTree.

    ``entries[0]`` adalah ``struct dx_countlimit``: limit (u16) lalu count
    (u16). Entry kunci pertama ada di ``entries[1]``.
    """
    return struct.unpack_from("<H", data, entries_offset + 2)[0]


def dx_child(data: bytes, entries_offset: int, index: int) -> int:
    """Blok child ke-``index`` (0-based) pada root/node HTree.

    ``entries[0]`` adalah countlimit sekaligus child pertama: hash-nya
    implisit 0 dan bloknya ada di ``+4``. Karena itu index dimulai dari 0.
    """
    block = struct.unpack_from(
        "<I", data, entries_offset + index * DX_ENTRY_SIZE + 4
    )[0]
    return block & 0x0FFFFFFF


def is_dx_node(data: bytes) -> bool:
    """Node HTree memiliki limit di offset 4 dan entry mulai offset 8."""
    count = dx_count(data, DX_NODE_ENTRIES_OFFSET)
    return 1 <= count <= (len(data) - DX_NODE_ENTRIES_OFFSET) // DX_ENTRY_SIZE
