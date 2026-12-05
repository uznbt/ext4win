"""Extent tree ext4 (header/index/extent)."""

from __future__ import annotations

import struct
from dataclasses import dataclass

from . import const


class ExtentError(Exception):
    pass


@dataclass(frozen=True)
class Extent:
    logical: int
    length: int
    physical: int
    unwritten: bool

    @property
    def end_logical(self) -> int:
        return self.logical + self.length


@dataclass(frozen=True)
class ExtentIndex:
    logical: int
    leaf: int


@dataclass(frozen=True)
class ExtentHeader:
    magic: int
    entries: int
    max_entries: int
    depth: int
    generation: int


def parse_header(buf: bytes, offset: int = 0) -> ExtentHeader:
    if len(buf) < offset + 12:
        raise ExtentError("buffer terlalu pendek untuk extent header")
    magic, entries, max_entries, depth, generation = struct.unpack_from(
        "<HHHHI", buf, offset
    )
    if magic != const.EXT4_EXT_MAGIC:
        raise ExtentError(f"magic extent salah: 0x{magic:04X}")
    if depth > const.EXT4_MAX_EXTENT_DEPTH:
        raise ExtentError(f"depth extent tidak masuk akal: {depth}")
    if entries > max_entries:
        raise ExtentError(f"entries {entries} > max {max_entries}")
    if offset + 12 + entries * 12 > len(buf):
        raise ExtentError("extent entries melewati akhir buffer")
    return ExtentHeader(magic, entries, max_entries, depth, generation)


def parse_node(buf: bytes) -> tuple[ExtentHeader, list[Extent | ExtentIndex]]:
    header = parse_header(buf)
    items: list[Extent | ExtentIndex] = []
    off = 12

    for _ in range(header.entries):
        if header.depth == 0:
            ee_block, ee_len, ee_start_hi, ee_start_lo = struct.unpack_from(
                "<IHHI", buf, off
            )
            unwritten = ee_len > 32768
            length = ee_len - 32768 if unwritten else ee_len
            if length == 0:
                raise ExtentError("extent dengan panjang 0")
            items.append(
                Extent(
                    logical=ee_block,
                    length=length,
                    physical=ee_start_lo | (ee_start_hi << 32),
                    unwritten=unwritten,
                )
            )
        else:
            ei_block, ei_leaf_lo, ei_leaf_hi = struct.unpack_from("<IIH", buf, off)
            items.append(
                ExtentIndex(logical=ei_block, leaf=ei_leaf_lo | (ei_leaf_hi << 32))
            )
        off += 12

    return header, items


def validate_extents(extents: list[Extent]) -> None:
    """Pastikan extent terurut, tidak overlap, dan tidak ada hole negatif."""
    prev_end = 0
    for e in extents:
        if e.logical < prev_end:
            raise ExtentError(
                f"extent overlap/urutan salah: logical {e.logical} < {prev_end}"
            )
        prev_end = e.end_logical


def encode_header(entries: int, max_entries: int, depth: int) -> bytes:
    return struct.pack("<HHHHI", const.EXT4_EXT_MAGIC, entries, max_entries, depth, 0)


def encode_extent(e: Extent) -> bytes:
    ee_len = e.length + 32768 if e.unwritten else e.length
    if ee_len > 0xFFFF:
        raise ExtentError("panjang extent melebihi 65535 blok")
    return struct.pack(
        "<IHHI", e.logical, ee_len, (e.physical >> 32) & 0xFFFF, e.physical & 0xFFFFFFFF
    )


def encode_index(i: ExtentIndex) -> bytes:
    return struct.pack(
        "<IIH", i.logical, i.leaf & 0xFFFFFFFF, (i.leaf >> 32) & 0xFFFF
    )
