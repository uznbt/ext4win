"""Mini-mkfs untuk membuat image ext4 valid sebagai fixture test.

Yang dihasilkan:
- 1 block group, 32/64-bit descriptor sederhana (32 byte)
- extent tree (depth 0 atau 1)
- direktori linear (belum HTree)
- opsional metadata_csum (crc32c)

Bukan pengganti `mke2fs`. Tujuannya hanya membuat image yang bisa dibaca
kembali oleh engine dan (untuk image non-journal) diterima `e2fsck -fn`.
"""

from __future__ import annotations

import os
import struct
import time
import uuid as uuidlib
from dataclasses import dataclass, field

from . import const
from .crc32c import crc32c
from .extent import Extent, encode_extent, encode_header
from .inode import compute_checksum, inode_csum_seed
from .superblock import Superblock

FT = const


@dataclass(frozen=True)
class Symlink:
    """Penanda untuk membuat symlink di image test."""

    target: str


@dataclass
class _Node:
    name: bytes
    is_dir: bool
    data: bytes = b""
    link_target: bytes = b""
    parent: "_Node | None" = None
    children: list["_Node"] = field(default_factory=list)
    ino: int = 0
    blocks: list[int] = field(default_factory=list)
    content: bytes = b""
    size: int = 0


class _ImageSink:
    """Tulis image utuh (in-memory) atau sparse (hanya blok yang ditulis)."""

    def __init__(self, path: str | os.PathLike[str], size: int,
                 sparse: bool) -> None:
        self._path = path
        self._size = size
        self._buffer = None if sparse else bytearray(size)
        self._file = None
        if sparse:
            self._file = open(path, "w+b")
            if os.name == "nt":
                _set_sparse_windows(self._file)
            self._file.truncate(size)

    def write(self, offset: int, data: bytes | bytearray) -> None:
        if offset < 0 or offset + len(data) > self._size:
            raise ValueError("tulisan di luar ukuran image")
        if self._buffer is not None:
            self._buffer[offset : offset + len(data)] = data
        else:
            self._file.seek(offset)
            self._file.write(data)

    def finish(self) -> None:
        if self._buffer is not None:
            with open(self._path, "wb") as f:
                f.write(self._buffer)
            return
        self._file.flush()
        self._file.close()
        self._file = None


def _set_sparse_windows(file) -> None:
    """Tandai file sparse sebelum truncate agar image 5 GiB tidak makan disk."""
    import ctypes
    import msvcrt
    from ctypes import wintypes

    handle = msvcrt.get_osfhandle(file.fileno())
    returned = wintypes.DWORD()
    ok = ctypes.windll.kernel32.DeviceIoControl(
        wintypes.HANDLE(handle), 0x000900C4, None, 0, None, 0,
        ctypes.byref(returned), None)
    if not ok:
        raise OSError("FSCTL_SET_SPARSE gagal; image besar tidak bisa sparse")


class ImageBuilder:
    def __init__(
        self,
        block_size: int = 1024,
        inode_size: int = 256,
        inodes: int = 64,
        blocks_per_group: int | None = None,
        metadata_csum: bool = False,
        fragment: bool = True,
        uuid: bytes | None = None,
        mtime: int | None = None,
        journal: bool = False,
        journal_blocks: int = 1,
        journal_dirty: bool = False,
        state: int = 1,
        groups: int = 1,
        sparse_super: bool = True,
        sparse: bool = False,
    ) -> None:
        if block_size < 1024 or block_size & (block_size - 1):
            raise ValueError("block_size harus pangkat dua >= 1024")
        if inode_size not in (128, 256, 512, 1024):
            raise ValueError("inode_size harus 128/256/512/1024")
        if groups < 1:
            raise ValueError("groups harus >= 1")
        if inodes % (8 * groups):
            raise ValueError("inodes harus kelipatan 8*groups")
        if blocks_per_group is None:
            blocks_per_group = 2048 if block_size <= 1024 else 512

        self.block_size = block_size
        self.inode_size = inode_size
        self.inodes = inodes
        self.groups = groups
        self.inodes_per_group = inodes // groups
        self.blocks_per_group = blocks_per_group
        self.metadata_csum = metadata_csum
        self.fragment = fragment and not metadata_csum
        self.uuid = uuid or uuidlib.UUID("6f1c1e2a-1111-4222-8333-944455556666").bytes
        self.mtime = mtime or int(time.time())
        self.first_data_block = 1 if block_size == 1024 else 0
        self.blocks_count = self.first_data_block + groups * blocks_per_group
        self.journal = journal
        self.journal_blocks = max(1, int(journal_blocks))
        self.journal_dirty = journal_dirty
        self.state = state
        self.sparse_super = sparse_super
        self.sparse = sparse
        self.journal_block_list: list[int] = []
        self._extra_blocks: dict[int, bytes] = {}

        self.desc_size = 32
        self.gdt_block = self.first_data_block + 1
        self.gdt_blocks = (
            groups * self.desc_size + block_size - 1
        ) // block_size
        self.inode_table_blocks = (
            self.inodes_per_group * inode_size + block_size - 1
        ) // block_size

        # Tata letak metadata per grup. Grup dengan backup superblock diawali
        # superblock + salinan GDT; grup lain langsung bitmap.
        self.group_first: list[int] = []
        self.group_has_super: list[bool] = []
        self.block_bitmap_blocks: list[int] = []
        self.inode_bitmap_blocks: list[int] = []
        self.inode_table_blocks_list: list[int] = []
        self.group_meta_end: list[int] = []

        self.used: set[int] = set()
        for g in range(groups):
            first = self.first_data_block + g * blocks_per_group
            has_super = self._has_super_block(g)
            rel = 0
            if has_super:
                rel += 1  # superblock
                rel += self.gdt_blocks
            block_bitmap_rel = rel
            rel += 1
            inode_bitmap_rel = rel
            rel += 1
            inode_table_rel = rel
            rel += self.inode_table_blocks

            self.group_first.append(first)
            self.group_has_super.append(has_super)
            self.block_bitmap_blocks.append(first + block_bitmap_rel)
            self.inode_bitmap_blocks.append(first + inode_bitmap_rel)
            self.inode_table_blocks_list.append(first + inode_table_rel)
            self.group_meta_end.append(first + rel)
            self.used.update(range(first, first + rel))

        # Alias grup 0 agar kode/test lama tetap kompatibel.
        self.block_bitmap_block = self.block_bitmap_blocks[0]
        self.inode_bitmap_block = self.inode_bitmap_blocks[0]
        self.inode_table_block = self.inode_table_blocks_list[0]
        self.data_start = self.group_meta_end[0]
        self._next_data = self.data_start
        self._next_ino = 12

    def _has_super_block(self, group: int) -> bool:
        if not self.sparse_super:
            return True
        if group in (0, 1):
            return True
        for base in (3, 5, 7):
            value = base
            while value < group:
                value *= base
            if value == group:
                return True
        return False

    # ------------------------------------------------------------------ public

    def build(self, path: str | os.PathLike[str], tree: dict) -> None:
        root = self._make_node(b"/", tree, None)
        root.ino = const.EXT4_ROOT_INO
        self._all_nodes = list(self._walk_nodes(root))

        self._assign_inodes(root)
        self._build_dir_contents(root)
        self._allocate_dir_blocks(root)
        self._allocate_file_blocks(root)
        self._allocate_extent_leaves(root)
        if self.journal:
            self._setup_journal()

        sb_bytes = self._build_superblock()
        sb = Superblock.parse(sb_bytes)

        inode_tables = [
            bytearray(self.inode_table_blocks * self.block_size)
            for _ in range(self.groups)
        ]
        inode_bitmaps = [
            bytearray(self.inodes_per_group // 8) for _ in range(self.groups)
        ]
        self._write_inodes(root, sb, inode_tables, inode_bitmaps)
        if self.journal:
            self._write_journal_inode(sb, inode_tables, inode_bitmaps)

        block_bitmaps = self._build_block_bitmap()
        gdt = self._build_gdt(sb, block_bitmaps, inode_bitmaps)

        if self.metadata_csum:
            self._patch_bitmap_checksums(sb, gdt, block_bitmaps, inode_bitmaps)
            for g in range(self.groups):
                struct.pack_into(
                    "<H", gdt, g * self.desc_size + 0x1E,
                    self._gdt_checksum(sb, gdt, g),
                )
            struct.pack_into("<I", sb_bytes, 0x3FC, crc32c(sb_bytes[:0x3FC]))

        sink = _ImageSink(path, self.blocks_count * self.block_size, self.sparse)
        for g in range(self.groups):
            first = self.group_first[g]
            if self.group_has_super[g]:
                sb_off = first * self.block_size + (1024 % self.block_size)
                sink.write(sb_off, sb_bytes)
                gdt_off = (first + 1) * self.block_size
                gdt_len = self.gdt_blocks * self.block_size
                sink.write(gdt_off, gdt.ljust(gdt_len, b"\x00"))

            bb = block_bitmaps[g]
            sink.write(self.block_bitmap_blocks[g] * self.block_size, bb)

            ib = inode_bitmaps[g]
            sink.write(self.inode_bitmap_blocks[g] * self.block_size, ib)

            it = inode_tables[g]
            sink.write(self.inode_table_blocks_list[g] * self.block_size, it)

        for node in self._walk_nodes(root):
            if node.is_dir:
                for i, block in enumerate(node.blocks):
                    start = i * self.block_size
                    sink.write(block * self.block_size,
                               node.content[start : start + self.block_size])
            elif node.is_dir is False and node.data and not node.link_target:
                for i, block in enumerate(node.blocks):
                    start = i * self.block_size
                    chunk = node.data[start : start + self.block_size]
                    chunk = chunk.ljust(self.block_size, b"\x00")
                    sink.write(block * self.block_size, chunk)

        for block, data in self._extra_blocks.items():
            sink.write(block * self.block_size, data)

        sink.finish()

    # ------------------------------------------------------------------ nodes

    def _make_node(self, name: bytes, tree, parent: _Node | None) -> _Node:
        if isinstance(tree, dict):
            node = _Node(name=name, is_dir=True, parent=parent)
            for child_name, child_tree in tree.items():
                child_name_b = child_name.encode() if isinstance(child_name, str) else child_name
                node.children.append(self._make_node(child_name_b, child_tree, node))
            return node
        if isinstance(tree, Symlink):
            return _Node(
                name=name,
                is_dir=False,
                link_target=tree.target.encode(),
                parent=parent,
            )
        if isinstance(tree, bytes):
            return _Node(name=name, is_dir=False, data=tree, parent=parent)
        raise TypeError(f"nilai tree tidak didukung: {type(tree)!r}")

    def _assign_inodes(self, root: _Node) -> None:
        for node in self._walk_nodes(root):
            if node.ino:
                continue
            node.ino = self._next_ino
            self._next_ino += 1
            if self._next_ino > self.inodes:
                raise ValueError("inode habis; naikkan parameter inodes")

    def _walk_nodes(self, node: _Node):
        yield node
        for child in node.children:
            yield from self._walk_nodes(child)

    # ------------------------------------------------------------- directories

    def _build_dir_contents(self, root: _Node) -> None:
        for node in self._walk_nodes(root):
            if not node.is_dir:
                continue
            parent = node.parent or node
            entries = [
                (node.ino, b".", const.FT_DIR),
                (parent.ino, b"..", const.FT_DIR),
            ]
            for child in node.children:
                entries.append((child.ino, child.name, _ftype(child)))
            node.content = self._pack_dir(entries, node.ino)
            node.size = len(node.content)

    def _pack_dir(self, entries: list[tuple[int, bytes, int]], ino: int) -> bytes:
        bs = self.block_size
        tail = 12 if self.metadata_csum else 0
        usable = bs - tail
        seed = (
            inode_csum_seed(crc32c(self.uuid), ino) if self.metadata_csum else 0
        )
        out = bytearray()
        block_start = 0
        last_off = 0

        def finish_block() -> None:
            nonlocal out, block_start, last_off
            struct.pack_into(
                "<H", out, block_start + last_off + 4, usable - last_off
            )
            out += b"\x00" * (usable - (len(out) - block_start))
            if tail:
                tail_off = len(out)
                out += struct.pack("<IHBB", 0, 12, 0, 0xDE) + b"\x00" * 4
                csum = crc32c(
                    bytes(out[block_start:tail_off]),
                    seed,
                )
                struct.pack_into("<I", out, tail_off + 8, csum)
            block_start = len(out)
            last_off = 0

        for entry_ino, name, ftype in entries:
            need = _align4(8 + len(name))
            if len(out) - block_start + need > usable:
                finish_block()
            off = len(out) - block_start
            out += struct.pack("<IHBB", entry_ino, need, len(name), ftype) + name
            out += b"\x00" * (need - 8 - len(name))
            last_off = off

        finish_block()
        return bytes(out)

    # -------------------------------------------------------------- alokasi

    def _find_free(self, start: int) -> int:
        total = self.blocks_count - self.first_data_block
        block = start
        if block < self.first_data_block or block >= self.blocks_count:
            block = self.first_data_block
        for _ in range(total):
            if block not in self.used:
                return block
            block += 1
            if block >= self.blocks_count:
                block = self.first_data_block
        raise ValueError("blok habis; naikkan blocks_per_group")

    def _alloc(self, count: int, fragmented: bool) -> list[int]:
        blocks: list[int] = []
        if fragmented:
            for _ in range(count):
                block = self._find_free(self._next_data)
                blocks.append(block)
                self.used.add(block)
                self._next_data = block + 2
        else:
            total = self.blocks_count - self.first_data_block
            start = self._next_data
            found = None
            for _ in range(total):
                run_start = self._find_free(start)
                if run_start + count <= self.blocks_count and all(
                    (run_start + i) not in self.used for i in range(count)
                ):
                    found = run_start
                    break
                start = run_start + 1
            if found is None:
                raise ValueError("blok habis; naikkan blocks_per_group")
            for i in range(count):
                self.used.add(found + i)
            blocks = list(range(found, found + count))
            self._next_data = found + count
        return blocks

    def _allocate_dir_blocks(self, root: _Node) -> None:
        for node in self._walk_nodes(root):
            if node.is_dir:
                n = len(node.content) // self.block_size
                node.blocks = self._alloc(n, fragmented=False)

    def _allocate_file_blocks(self, root: _Node) -> None:
        for node in self._walk_nodes(root):
            if node.is_dir or node.link_target or not node.data:
                continue
            n = (len(node.data) + self.block_size - 1) // self.block_size
            node.blocks = self._alloc(n, fragmented=self.fragment)

    def _allocate_extent_leaves(self, root: _Node) -> None:
        self._extra_blocks: dict[int, bytes] = {}
        for node in self._walk_nodes(root):
            if node.is_dir:
                extents = self._extents_from_blocks(node.blocks)
                node.size = len(node.content)
            elif node.link_target or not node.data:
                continue
            else:
                extents = self._extents_from_blocks(node.blocks)

            if len(extents) <= 4:
                continue
            if self.metadata_csum:
                raise ValueError(
                    "metadata_csum + extent depth > 0 belum didukung mkfs"
                )
            per_leaf = (self.block_size - 12) // 12
            if len(extents) > per_leaf:
                raise ValueError("terlalu banyak extent untuk satu leaf")

            leaf_block = self._alloc(1, fragmented=False)[0]
            body = encode_header(len(extents), per_leaf, 0) + b"".join(
                encode_extent(e) for e in extents
            )
            self._extra_blocks[leaf_block] = body.ljust(self.block_size, b"\x00")
            node.blocks_extra = [leaf_block]

    # --------------------------------------------------------------- journal

    def _setup_journal(self) -> None:
        """Alokasikan blok journal dan isi superblock JBD2 (fixture test)."""
        self.journal_block_list = self._alloc(
            self.journal_blocks, fragmented=False
        )
        self._extra_blocks[self.journal_block_list[0]] = (
            self._build_journal_superblock()
        )

    def _build_journal_superblock(self) -> bytes:
        block = bytearray(self.block_size)
        struct.pack_into(">I", block, 0x00, const.JBD2_MAGIC)
        struct.pack_into(">I", block, 0x04, const.JBD2_SUPERBLOCK_V2)
        struct.pack_into(">I", block, 0x08, 0)  # h_sequence
        struct.pack_into(">I", block, 0x0C, self.block_size)
        struct.pack_into(">I", block, 0x10, self.journal_blocks)  # s_maxlen
        struct.pack_into(">I", block, 0x14, 1)  # s_first
        struct.pack_into(">I", block, 0x18, 0)  # s_sequence
        struct.pack_into(">I", block, 0x1C, 1 if self.journal_dirty else 0)
        struct.pack_into(">I", block, 0x20, 0)  # s_errno
        return bytes(block)

    def _used_inode_count(self) -> int:
        # Inode 1..10 dicadangkan (s_first_ino = 11) dan sudah mencakup root
        # (inode 2). Node lain mulai dari inode 12. Inode 8 (journal) juga
        # sudah termasuk rentang cadangan sehingga tidak dihitung dua kali.
        return 10 + (self._next_ino - 12)

    def _write_journal_inode(
        self,
        sb: Superblock,
        tables: list[bytearray],
        bitmaps: list[bytearray],
    ) -> None:
        ino = const.EXT4_JOURNAL_INO
        table = tables[0]
        bitmap = bitmaps[0]
        extents = self._extents_from_blocks(self.journal_block_list)
        if len(extents) <= 4:
            body = encode_header(len(extents), 4, 0) + b"".join(
                encode_extent(e) for e in extents
            )
            i_block = body.ljust(60, b"\x00")
            tree_blocks = 0
        else:
            raise ValueError("journal_blocks terlalu besar untuk fixture")

        raw = _pack_inode(
            mode=const.S_IFREG | 0o600,
            size=self.journal_blocks * self.block_size,
            links=1,
            blocks_512=(
                (len(self.journal_block_list) + tree_blocks) * self.block_size // 512
            ),
            flags=const.EXT4_EXTENTS_FL,
            i_block=i_block,
            mtime=self.mtime,
            inode_size=self.inode_size,
            extra_isize=32 if self.inode_size > 128 else 0,
        )
        if self.metadata_csum:
            csum = compute_checksum(bytes(raw), ino, sb)
            struct.pack_into("<H", raw, 0x7C, csum & 0xFFFF)
            if self.inode_size > 128:
                struct.pack_into("<H", raw, 0x82, (csum >> 16) & 0xFFFF)

        index = ino - 1
        table[index * self.inode_size : (index + 1) * self.inode_size] = raw
        bitmap[index // 8] |= 1 << (index % 8)

    # ---------------------------------------------------------------- inode

    def _extents_from_blocks(self, blocks: list[int]) -> list[Extent]:
        extents: list[Extent] = []
        for logical, physical in enumerate(blocks):
            if (
                extents
                and extents[-1].logical + extents[-1].length == logical
                and extents[-1].physical + extents[-1].length == physical
            ):
                prev = extents[-1]
                extents[-1] = Extent(prev.logical, prev.length + 1, prev.physical, False)
            else:
                extents.append(Extent(logical, 1, physical, False))
        return extents

    def _encode_i_block(self, node: _Node) -> tuple[bytes, int]:
        if node.link_target:
            return node.link_target.ljust(60, b"\x00")[:60], 0
        if not node.blocks:
            return encode_header(0, 4, 0).ljust(60, b"\x00"), 0

        extents = self._extents_from_blocks(node.blocks)
        extra = getattr(node, "blocks_extra", [])
        if len(extents) <= 4:
            body = encode_header(len(extents), 4, 0) + b"".join(
                encode_extent(e) for e in extents
            )
            return body.ljust(60, b"\x00"), 0

        index = struct.pack(
            "<IIH", extents[0].logical, extra[0] & 0xFFFFFFFF, (extra[0] >> 32) & 0xFFFF
        )
        body = encode_header(1, 4, 1) + index
        return body.ljust(60, b"\x00"), 1

    def _write_inodes(
        self,
        root: _Node,
        sb: Superblock,
        tables: list[bytearray],
        bitmaps: list[bytearray],
    ) -> None:
        # Inode 1..s_first_ino-1 dicadangkan dan harus ditandai terpakai.
        for ino in range(1, min(const.EXT4_GOOD_OLD_FIRST_INO, self.inodes + 1)):
            index = ino - 1
            bitmaps[0][index // 8] |= 1 << (index % 8)

        for node in self._walk_nodes(root):
            if node.is_dir:
                mode = const.S_IFDIR | 0o755
                links = 2 + sum(1 for c in node.children if c.is_dir)
                i_block, tree_blocks = self._encode_i_block(node)
                blocks_512 = (len(node.blocks) + tree_blocks) * self.block_size // 512
                size = node.size
                flags = const.EXT4_EXTENTS_FL
            elif node.link_target:
                mode = const.S_IFLNK | 0o777
                links = 1
                i_block, tree_blocks = self._encode_i_block(node)
                blocks_512 = 0
                size = len(node.link_target)
                flags = 0
            else:
                mode = const.S_IFREG | 0o644
                links = 1
                i_block, tree_blocks = self._encode_i_block(node)
                blocks_512 = (len(node.blocks) + tree_blocks) * self.block_size // 512
                size = len(node.data)
                flags = const.EXT4_EXTENTS_FL

            raw = _pack_inode(
                mode=mode,
                size=size,
                links=links,
                blocks_512=blocks_512,
                flags=flags,
                i_block=i_block,
                mtime=self.mtime,
                inode_size=self.inode_size,
                extra_isize=32 if self.inode_size > 128 else 0,
            )
            if self.metadata_csum:
                csum = compute_checksum(bytes(raw), node.ino, sb)
                struct.pack_into("<H", raw, 0x7C, csum & 0xFFFF)
                if self.inode_size > 128:
                    struct.pack_into("<H", raw, 0x82, (csum >> 16) & 0xFFFF)

            group = (node.ino - 1) // self.inodes_per_group
            index = (node.ino - 1) % self.inodes_per_group
            table = tables[group]
            table[index * self.inode_size : (index + 1) * self.inode_size] = raw
            bitmaps[group][index // 8] |= 1 << (index % 8)

    # --------------------------------------------------------------- metadata

    def _build_superblock(self) -> bytearray:
        sb = bytearray(1024)
        free_blocks = self._count_free_blocks()
        free_inodes = self.inodes - self._used_inode_count()

        def u16(off, val):
            struct.pack_into("<H", sb, off, val)

        def u32(off, val):
            struct.pack_into("<I", sb, off, val)

        u32(0x00, self.inodes)
        u32(0x04, self.blocks_count)
        u32(0x08, 0)
        u32(0x0C, free_blocks)
        u32(0x10, free_inodes)
        u32(0x14, self.first_data_block)
        u32(0x18, self.block_size.bit_length() - 11)
        u32(0x1C, self.block_size.bit_length() - 11)
        u32(0x20, self.blocks_per_group)
        u32(0x24, self.blocks_per_group)
        u32(0x28, self.inodes_per_group)
        u32(0x2C, self.mtime)
        u32(0x30, self.mtime)
        u16(0x34, 0)
        u16(0x36, 0xFFFF)
        u16(0x38, const.EXT4_SUPER_MAGIC)
        u16(0x3A, self.state)  # default clean (1)
        u16(0x3C, 1)  # errors=continue
        u32(0x40, self.mtime)
        u32(0x44, 0)
        u32(0x48, 0)  # creator_os = linux
        u32(0x4C, 1)  # dynamic rev
        u16(0x50, 0)
        u16(0x52, 0)
        u32(0x54, const.EXT4_GOOD_OLD_FIRST_INO)
        u16(0x58, self.inode_size)
        u16(0x5A, 0)
        u32(0x5C, const.COMPAT_HAS_JOURNAL if self.journal else 0)
        incompat = const.INCOMPAT_FILETYPE | const.INCOMPAT_EXTENTS
        ro_compat = (
            const.RO_COMPAT_SPARSE_SUPER
            | const.RO_COMPAT_LARGE_FILE
            | const.RO_COMPAT_EXTRA_ISIZE
        )
        if self.metadata_csum:
            ro_compat |= const.RO_COMPAT_METADATA_CSUM
        u32(0x60, incompat)
        u32(0x64, ro_compat)
        sb[0x68:0x78] = self.uuid
        sb[0x78:0x78 + 12] = b"ext4ref-test"
        sb[0x88:0x88 + 1] = b"/"
        u32(0xCC, 0)
        sb[0xCD] = 0
        u16(0xCE, 0)
        u32(0xE0, const.EXT4_JOURNAL_INO if self.journal else 0)
        u32(0xE4, 0)
        u32(0xE8, 0)
        u32(0xEC, 0)
        u32(0xF0, 0)
        u32(0xF4, 0)
        u32(0xF8, 0)
        sb[0xFC] = 1  # half_md4
        u16(0xFE, 0)  # desc size (32-bit)
        u32(0x100, 0)
        u32(0x104, 0)
        u32(0x108, self.mtime)
        u32(0x150, 0)
        u32(0x154, 0)
        u32(0x158, 0)
        u16(0x15C, 32)
        u16(0x15E, 32)
        u32(0x160, 0)
        u32(0x164, 0)
        u16(0x166, 0)
        struct.pack_into("<Q", sb, 0x168, 0)
        u32(0x170, 0)
        sb[0x174] = 0
        sb[0x175] = 1 if self.metadata_csum else 0
        u32(0x178, 0)
        return sb

    def _count_free_blocks(self) -> int:
        valid = [
            b
            for b in range(self.first_data_block, self.blocks_count)
            if b not in self.used
        ]
        return len(valid)

    def _build_block_bitmap(self) -> list[bytearray]:
        bitmaps: list[bytearray] = []
        for g in range(self.groups):
            first = self.group_first[g]
            bitmap = bytearray(self.blocks_per_group // 8)
            for i in range(self.blocks_per_group):
                block = first + i
                if block >= self.blocks_count or block in self.used:
                    bitmap[i // 8] |= 1 << (i % 8)
            bitmaps.append(bitmap)
        return bitmaps

    def _build_gdt(
        self,
        sb: Superblock,
        block_bitmaps: list[bytearray],
        inode_bitmaps: list[bytearray],
    ) -> bytearray:
        gdt = bytearray(self.groups * self.desc_size)
        ipg = self.inodes_per_group

        for g in range(self.groups):
            off = g * self.desc_size
            struct.pack_into("<I", gdt, off + 0x00, self.block_bitmap_blocks[g])
            struct.pack_into("<I", gdt, off + 0x04, self.inode_bitmap_blocks[g])
            struct.pack_into("<I", gdt, off + 0x08, self.inode_table_blocks_list[g])

            first = self.group_first[g]
            free_blocks = sum(
                1
                for i in range(self.blocks_per_group)
                if first + i < self.blocks_count and (first + i) not in self.used
            )

            first_ino = g * ipg + 1
            valid_inodes = min(ipg, self.inodes - first_ino + 1)
            ib = inode_bitmaps[g]
            free_inodes = sum(
                1
                for i in range(valid_inodes)
                if not (ib[i >> 3] & (1 << (i & 7)))
            )
            dirs = sum(
                1
                for node in self._all_nodes
                if node.is_dir and (node.ino - 1) // ipg == g
            )

            # bg_itable_unused: jumlah inode kosong berturut-turut di akhir
            # tabel inode grup ini.
            unused = 0
            for i in range(valid_inodes - 1, -1, -1):
                if ib[i >> 3] & (1 << (i & 7)):
                    break
                unused += 1

            struct.pack_into("<H", gdt, off + 0x0C, free_blocks)
            struct.pack_into("<H", gdt, off + 0x0E, free_inodes)
            struct.pack_into("<H", gdt, off + 0x10, dirs)
            struct.pack_into("<H", gdt, off + 0x12, 0)
            struct.pack_into("<H", gdt, off + 0x1C, unused)

        return gdt

    def _patch_bitmap_checksums(
        self,
        sb: Superblock,
        gdt: bytearray,
        block_bitmaps: list[bytearray],
        inode_bitmaps: list[bytearray],
    ) -> None:
        for g in range(self.groups):
            off = g * self.desc_size
            bb_csum = crc32c(bytes(block_bitmaps[g]), sb.csum_seed)
            ib_csum = crc32c(bytes(inode_bitmaps[g]), sb.csum_seed)
            struct.pack_into("<H", gdt, off + 0x18, bb_csum & 0xFFFF)
            struct.pack_into("<H", gdt, off + 0x1A, ib_csum & 0xFFFF)
            if self.desc_size >= 64:
                struct.pack_into("<H", gdt, off + 0x38, (bb_csum >> 16) & 0xFFFF)
                struct.pack_into("<H", gdt, off + 0x3A, (ib_csum >> 16) & 0xFFFF)

    def _gdt_checksum(self, sb: Superblock, gdt: bytearray, group: int) -> int:
        off = group * self.desc_size
        crc = crc32c(struct.pack("<I", group), sb.csum_seed)
        crc = crc32c(bytes(gdt[off : off + 0x1E]), crc)
        crc = crc32c(b"\x00\x00", crc)  # bg_checksum dianggap nol
        crc = crc32c(bytes(gdt[off + 0x20 : off + self.desc_size]), crc)
        return crc & 0xFFFF


# ---------------------------------------------------------------- helpers


def _align4(value: int) -> int:
    return (value + 3) & ~3


def _ftype(node: _Node) -> int:
    if node.is_dir:
        return const.FT_DIR
    if node.link_target:
        return const.FT_SYMLINK
    return const.FT_REG_FILE


def _pack_inode(
    *,
    mode: int,
    size: int,
    links: int,
    blocks_512: int,
    flags: int,
    i_block: bytes,
    mtime: int,
    inode_size: int,
    extra_isize: int,
) -> bytearray:
    raw = bytearray(inode_size)
    struct.pack_into("<H", raw, 0x00, mode)
    struct.pack_into("<I", raw, 0x04, size & 0xFFFFFFFF)
    struct.pack_into("<I", raw, 0x08, mtime)
    struct.pack_into("<I", raw, 0x0C, mtime)
    struct.pack_into("<I", raw, 0x10, mtime)
    struct.pack_into("<H", raw, 0x1A, links)
    struct.pack_into("<I", raw, 0x1C, blocks_512 & 0xFFFFFFFF)
    struct.pack_into("<I", raw, 0x20, flags)
    raw[0x28:0x64] = i_block
    struct.pack_into("<I", raw, 0x6C, (size >> 32) & 0xFFFFFFFF)
    struct.pack_into("<H", raw, 0x74, (blocks_512 >> 32) & 0xFFFF)
    if inode_size > 128:
        struct.pack_into("<H", raw, 0x80, extra_isize)
    return raw


def build_image(path, tree: dict, **kwargs) -> ImageBuilder:
    builder = ImageBuilder(**kwargs)
    builder.build(path, tree)
    return builder
