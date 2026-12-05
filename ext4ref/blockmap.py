"""Block map klasik (inode tanpa EXTENTS_FL)."""

from __future__ import annotations

import struct
from collections.abc import Iterator

from . import const


def iter_blocks(
    i_block: bytes, read_block, block_size: int
) -> Iterator[tuple[int, int]]:
    """Hasilkan (logical_block, physical_block) untuk semua blok teralokasi.

    Hole (pointer 0) dilewati; pemanggil harus mengisi nol untuk blok yang
    tidak dihasilkan.
    """
    if len(i_block) < const.EXT4_N_BLOCKS * 4:
        raise ValueError("i_block terlalu pendek")

    ptrs = struct.unpack_from("<15I", i_block)

    for i in range(const.EXT4_NDIR_BLOCKS):
        if ptrs[i]:
            yield i, ptrs[i]

    per_block = block_size // 4

    def walk(block: int, level: int, start: int) -> Iterator[tuple[int, int]]:
        if block == 0:
            return
        data = read_block(block)
        span = per_block ** (level - 1)
        for i in range(per_block):
            child = struct.unpack_from("<I", data, i * 4)[0]
            if child == 0:
                continue
            logical = start + i * span
            if level == 1:
                yield logical, child
            else:
                yield from walk(child, level - 1, logical)

    yield from walk(ptrs[const.EXT4_IND_BLOCK], 1, const.EXT4_NDIR_BLOCKS)
    yield from walk(ptrs[const.EXT4_DIND_BLOCK], 2, const.EXT4_NDIR_BLOCKS + per_block)
    yield from walk(
        ptrs[const.EXT4_TIND_BLOCK],
        3,
        const.EXT4_NDIR_BLOCKS + per_block + per_block * per_block,
    )
