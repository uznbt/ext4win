"""Operasi tulis ext4 (M1).

Cakupan:
- alokasi/pelepasan blok dan inode (bitmap + group descriptor + superblock)
- extent tree rebuild (depth 0..5), termasuk tail checksum metadata_csum
- tambah/hapus entry direktori linear
- create/write/append/truncate/unlink/rmdir/rename/mkdir
- update checksum superblock, GDT, bitmap, inode

Batasan yang disengaja:
- filesystem ber-journal hanya boleh ditulis jika journal bersih
  (s_state valid, needs_recovery=0, JBD2 s_start=0). Engine **tidak**
  melakukan commit jbd2; ini setara menulis metadata secara langsung.
- journal kotor / external journal / needs_recovery ditolak.
- direktori HTree tidak boleh ditulis (ditolak)
- sparse file belum didukung (lubang diisi blok nyata)
- tanpa transaction log: crash di tengah operasi bisa meninggalkan image
  tidak konsisten. Selalu backup sebelum menulis.
"""

from __future__ import annotations

import struct
import time

from . import const
from .crc32c import crc32c
from .errors import AlreadyExists, Ext4Error, NoSpace, NotFound, NotSupported
from .extent import (
    Extent,
    ExtentIndex,
    encode_extent,
    encode_header,
    encode_index,
    parse_node,
    validate_extents,
)
from .groupdesc import compute_checksum as gdt_checksum
from .inode import Inode, inode_csum_seed


def _align4(value: int) -> int:
    return (value + 3) & ~3


def _split(path: str) -> tuple[str, str]:
    cleaned = path.replace("\\", "/").strip("/")
    if not cleaned:
        raise Ext4Error("path tidak valid")
    parent, _, name = cleaned.rpartition("/")
    if not name:
        raise Ext4Error(f"path tidak valid: {path!r}")
    return ("/" + parent if parent else "/"), name


class Ext4Writer:
    def __init__(self, fs) -> None:
        self.fs = fs
        self.sb = fs.sb
        self.bs = fs.block_size
        self.bpg = fs.sb.blocks_per_group
        self.ipg = fs.sb.inodes_per_group
        self.first = fs.sb.first_data_block
        self.inode_size = fs.inode_size
        self.metadata_csum = fs.sb.has_metadata_csum

        self._block_bitmaps: dict[int, bytearray] = {}
        self._inode_bitmaps: dict[int, bytearray] = {}
        self._dirty_block_bitmaps: set[int] = set()
        self._dirty_inode_bitmaps: set[int] = set()
        self._metadata_blocks_cache: set[int] | None = None
        self._in_txn = False

    # ---------------------------------------------------------------- bitmap

    def _group_base(self, group: int) -> int:
        return self.first + group * self.bpg

    def _has_super(self, group: int) -> bool:
        """Apakah grup punya salinan superblock/GDT (sparse_super)."""
        if not (self.sb.feature_ro_compat & const.RO_COMPAT_SPARSE_SUPER):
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

    def _metadata_blocks(self) -> set[int]:
        """Blok metadata tetap: superblock/GDT, bitmap, dan inode table."""
        if self._metadata_blocks_cache is not None:
            return self._metadata_blocks_cache

        sb = self.sb
        gdt_blocks = (
            len(self.fs.groups) * self.fs.desc_size + self.bs - 1
        ) // self.bs
        reserved = sb.reserved_gdt_blocks
        itable_blocks = (self.ipg * self.inode_size + self.bs - 1) // self.bs
        blocks: set[int] = set()

        for group in range(len(self.fs.groups)):
            if self._has_super(group):
                base = self._group_base(group)
                blocks.add(base)
                for offset in range(1, 1 + gdt_blocks + reserved):
                    block = base + offset
                    if block < sb.blocks_count:
                        blocks.add(block)

        for gd in self.fs.groups:
            blocks.add(gd.block_bitmap)
            blocks.add(gd.inode_bitmap)
            for offset in range(itable_blocks):
                block = gd.inode_table + offset
                if block < sb.blocks_count:
                    blocks.add(block)

        self._metadata_blocks_cache = blocks
        return blocks

    def _init_block_bitmap(self, group: int) -> bytearray:
        """Bangun block bitmap untuk grup dengan BLOCK_UNINIT.

        Semua blok dianggap bebas, lalu blok metadata tetap (superblock/GDT,
        bitmap, inode table) ditandai terpakai. Ini sama dengan cara kernel
        menginisialisasi grup kosong.
        """
        gd = self.fs.groups[group]
        base = self._group_base(group)
        bitmap = bytearray(self.bs)
        metadata = self._metadata_blocks()

        for index in range(self.bpg):
            block = base + index
            if block >= self.sb.blocks_count or block in metadata:
                bitmap[index >> 3] |= 1 << (index & 7)

        # Grup 0 berisi inode root/journal/resize; jangan pernah dianggap
        # kosong karena blok datanya tidak tercakup metadata tetap.
        if group == 0 and gd.block_uninit:
            raise NotSupported(
                "block bitmap grup 0 belum diinisialisasi (BLOCK_UNINIT); "
                "jalankan e2fsck di Linux dulu"
            )

        free = sum(
            1
            for index in range(self.bpg)
            if base + index < self.sb.blocks_count
            and not (bitmap[index >> 3] & (1 << (index & 7)))
        )
        old_free = gd.free_blocks_count
        gd.free_blocks_count = free
        self.sb.free_blocks_count += free - old_free
        gd.flags &= ~0x0002  # BG_BLOCK_UNINIT
        self._block_bitmaps[group] = bitmap
        self._dirty_block_bitmaps.add(group)
        return bitmap

    def _init_inode_bitmap(self, group: int) -> bytearray:
        """Bangun inode bitmap untuk grup dengan INODE_UNINIT."""
        gd = self.fs.groups[group]
        start_ino = group * self.ipg + 1
        end_ino = min(start_ino + self.ipg - 1, self.sb.inodes_count)
        bitmap = bytearray(self.bs)

        # Tabel inode grup uninit belum tentu berisi nol. Kernel menandai
        # itable_unused dan menginisialisasi tabel saat inode pertama dipakai;
        # di sini kita zero-kan seluruh tabel agar aman menyetel
        # itable_unused = 0 (seluruh tabel dianggap sudah terinisialisasi).
        itable_blocks = (self.ipg * self.inode_size + self.bs - 1) // self.bs
        zero = bytes(self.bs)
        for offset in range(itable_blocks):
            block = gd.inode_table + offset
            if block < self.sb.blocks_count:
                self.fs.dev.write_block(block, self.bs, zero)

        for ino in range(start_ino, end_ino + 1):
            index = ino - start_ino
            if ino < self.sb.first_ino:
                bitmap[index >> 3] |= 1 << (index & 7)
        for index in range(self.ipg):
            if start_ino + index > self.sb.inodes_count:
                bitmap[index >> 3] |= 1 << (index & 7)

        free = sum(
            1
            for index in range(min(self.ipg, end_ino - start_ino + 1))
            if not (bitmap[index >> 3] & (1 << (index & 7)))
        )
        old_free = gd.free_inodes_count
        gd.free_inodes_count = free
        self.sb.free_inodes_count += free - old_free
        gd.flags &= ~0x0001  # BG_INODE_UNINIT
        gd.itable_unused = 0
        self._inode_bitmaps[group] = bitmap
        self._dirty_inode_bitmaps.add(group)
        return bitmap

    def _block_bitmap(self, group: int) -> bytearray:
        bitmap = self._block_bitmaps.get(group)
        if bitmap is None:
            gd = self.fs.groups[group]
            if gd.block_uninit:
                return self._init_block_bitmap(group)
            bitmap = bytearray(self.fs.dev.read_block(gd.block_bitmap, self.bs))
            self._block_bitmaps[group] = bitmap
        return bitmap

    def _inode_bitmap(self, group: int) -> bytearray:
        bitmap = self._inode_bitmaps.get(group)
        if bitmap is None:
            gd = self.fs.groups[group]
            if gd.inode_uninit:
                return self._init_inode_bitmap(group)
            bitmap = bytearray(self.fs.dev.read_block(gd.inode_bitmap, self.bs))
            self._inode_bitmaps[group] = bitmap
        return bitmap

    def alloc_block(self) -> int:
        for group, gd in enumerate(self.fs.groups):
            if gd.block_uninit:
                self._init_block_bitmap(group)
            if gd.free_blocks_count <= 0:
                continue
            bitmap = self._block_bitmap(group)
            base = self.first + group * self.bpg
            for index in range(self.bpg):
                block = base + index
                if block >= self.sb.blocks_count:
                    break
                mask = 1 << (index & 7)
                if not (bitmap[index >> 3] & mask):
                    bitmap[index >> 3] |= mask
                    self._dirty_block_bitmaps.add(group)
                    gd.free_blocks_count -= 1
                    self.sb.free_blocks_count -= 1
                    return block
        raise NoSpace("tidak ada blok bebas")

    def free_block(self, block: int) -> None:
        group, index = divmod(block - self.first, self.bpg)
        if not 0 <= group < len(self.fs.groups):
            raise Ext4Error(f"blok di luar filesystem: {block}")
        bitmap = self._block_bitmap(group)
        mask = 1 << (index & 7)
        if not (bitmap[index >> 3] & mask):
            raise Ext4Error(f"double free blok {block}")
        bitmap[index >> 3] &= ~mask & 0xFF
        self._dirty_block_bitmaps.add(group)
        self.fs.groups[group].free_blocks_count += 1
        self.sb.free_blocks_count += 1

    def alloc_inode(self) -> int:
        for group, gd in enumerate(self.fs.groups):
            if gd.inode_uninit:
                self._init_inode_bitmap(group)
            if gd.free_inodes_count <= 0:
                continue
            bitmap = self._inode_bitmap(group)
            for index in range(self.ipg):
                ino = group * self.ipg + index + 1
                if ino > self.sb.inodes_count:
                    break
                if ino < self.sb.first_ino:
                    continue
                mask = 1 << (index & 7)
                if not (bitmap[index >> 3] & mask):
                    bitmap[index >> 3] |= mask
                    self._dirty_inode_bitmaps.add(group)
                    gd.free_inodes_count -= 1
                    self.sb.free_inodes_count -= 1
                    return ino
        raise NoSpace("tidak ada inode bebas")

    def free_inode(self, ino: int) -> None:
        group, index = divmod(ino - 1, self.ipg)
        bitmap = self._inode_bitmap(group)
        mask = 1 << (index & 7)
        if not (bitmap[index >> 3] & mask):
            raise Ext4Error(f"double free inode {ino}")
        bitmap[index >> 3] &= ~mask & 0xFF
        self._dirty_inode_bitmaps.add(group)
        self.fs.groups[group].free_inodes_count += 1
        self.sb.free_inodes_count += 1

        gd = self.fs.groups[group]
        offset = gd.inode_table * self.bs + index * self.inode_size
        self.fs.dev.write(offset, b"\x00" * self.inode_size)
        self.fs._inode_cache.pop(ino, None)
        self.fs._runs_cache.pop(ino, None)

    # ----------------------------------------------------------------- inode

    def _write_inode(self, inode: Inode) -> None:
        group, index = divmod(inode.ino - 1, self.ipg)
        offset = (
            self.fs.groups[group].inode_table * self.bs + index * self.inode_size
        )
        self.fs.dev.write(offset, inode.to_bytes(self.sb))
        self.fs._inode_cache[inode.ino] = inode
        self.fs._runs_cache.pop(inode.ino, None)

    def _new_inode(self, ino: int, mode: int, links: int) -> Inode:
        inode = Inode.parse(ino, bytes(self.inode_size), self.sb, self.inode_size)
        now = int(time.time())
        inode.mode = mode
        inode.links_count = links
        inode.size = 0
        inode.blocks_count = 0
        inode.flags = const.EXT4_EXTENTS_FL
        inode.i_block = encode_header(0, 4, 0).ljust(60, b"\x00")
        inode.atime = inode.ctime = inode.mtime = now
        inode.extra_isize = 32 if self.inode_size > const.EXT4_GOOD_OLD_INODE_SIZE else 0
        self._write_inode(inode)
        return inode

    def _touch(self, inode: Inode) -> None:
        now = int(time.time())
        inode.mtime = now
        inode.ctime = now
        self._write_inode(inode)

    # ---------------------------------------------------------------- extent

    def _extents(self, inode: Inode) -> list[Extent]:
        return [
            Extent(logical, length, physical, unwritten)
            for logical, physical, length, unwritten in self.fs._runs(inode)
        ]

    def _tree_blocks(self, inode: Inode) -> list[int]:
        blocks: list[int] = []

        def walk(buf: bytes) -> None:
            header, items = parse_node(buf)
            if header.depth == 0:
                return
            for item in items:
                blocks.append(item.leaf)
                walk(self.fs.dev.read_block(item.leaf, self.bs))

        walk(inode.i_block)
        return blocks

    @staticmethod
    def _map(extents: list[Extent], logical: int) -> int | None:
        for extent in extents:
            if extent.logical <= logical < extent.logical + extent.length:
                return extent.physical + (logical - extent.logical)
        return None

    def _insert_extent(self, extents: list[Extent], new: Extent) -> list[Extent]:
        for extent in extents:
            if (
                new.logical < extent.logical + extent.length
                and extent.logical < new.logical + new.length
            ):
                raise Ext4Error("extent overlap")
        result: list[Extent] = []
        placed = False
        for extent in extents:
            if not placed and new.logical < extent.logical:
                result.append(new)
                placed = True
            result.append(extent)
        if not placed:
            result.append(new)

        merged: list[Extent] = []
        for extent in result:
            if merged:
                prev = merged[-1]
                if (
                    prev.logical + prev.length == extent.logical
                    and prev.physical + prev.length == extent.physical
                    and prev.unwritten == extent.unwritten
                ):
                    merged[-1] = Extent(
                        prev.logical,
                        prev.length + extent.length,
                        prev.physical,
                        prev.unwritten,
                    )
                    continue
            merged.append(extent)

        validate_extents(merged)
        return merged

    def _set_extents(self, inode: Inode, extents: list[Extent]) -> None:
        validate_extents(extents)
        old_tree = self._tree_blocks(inode)
        root, new_tree, writes = self._build_tree(
            inode.ino, extents, inode.generation
        )
        for block, data in writes:
            self.fs.dev.write_block(block, self.bs, data)
        for block in old_tree:
            self.free_block(block)

        inode.i_block = root
        inode.blocks_count = (
            sum(extent.length for extent in extents) + len(new_tree)
        ) * self.bs // 512
        self._write_inode(inode)

    def _build_tree(
        self, ino: int, extents: list[Extent], generation: int = 0
    ) -> tuple[bytes, list[int], list[tuple[int, bytes]]]:
        if not extents:
            return encode_header(0, 4, 0).ljust(60, b"\x00"), [], []
        if len(extents) <= 4:
            body = encode_header(len(extents), 4, 0) + b"".join(
                encode_extent(extent) for extent in extents
            )
            return body.ljust(60, b"\x00"), [], []

        tail = 4 if self.metadata_csum else 0
        capacity = (self.bs - 12 - tail) // 12
        seed = (
            inode_csum_seed(self.sb.csum_seed, ino, generation)
            if self.metadata_csum
            else 0
        )
        tree_blocks: list[int] = []
        writes: list[tuple[int, bytes]] = []

        def emit(depth: int, entries: bytes, count: int) -> int:
            block = self.alloc_block()
            tree_blocks.append(block)
            data = bytearray(self.bs)
            data[0:12] = encode_header(count, capacity, depth)
            data[12 : 12 + len(entries)] = entries
            if self.metadata_csum:
                tail_offset = 12 + 12 * capacity
                struct.pack_into(
                    "<I", data, tail_offset, crc32c(bytes(data[:tail_offset]), seed)
                )
            writes.append((block, bytes(data)))
            return block

        chunks = [
            extents[i : i + capacity] for i in range(0, len(extents), capacity)
        ]
        indexes: list[ExtentIndex] = []
        try:
            for chunk in chunks:
                block = emit(0, b"".join(encode_extent(e) for e in chunk), len(chunk))
                indexes.append(ExtentIndex(chunk[0].logical, block))

            depth = 1
            while len(indexes) > 4:
                nodes = [
                    indexes[i : i + capacity]
                    for i in range(0, len(indexes), capacity)
                ]
                next_indexes: list[ExtentIndex] = []
                for node in nodes:
                    block = emit(
                        depth, b"".join(encode_index(i) for i in node), len(node)
                    )
                    next_indexes.append(ExtentIndex(node[0].logical, block))
                indexes = next_indexes
                depth += 1
        except BaseException:
            for block in tree_blocks:
                self.free_block(block)
            raise

        root = encode_header(len(indexes), 4, depth) + b"".join(
            encode_index(i) for i in indexes
        )
        return root.ljust(60, b"\x00"), tree_blocks, writes

    def _free_run(self, start: int, count: int) -> None:
        for block in range(start, start + count):
            self.free_block(block)

    # ------------------------------------------------------------------ data

    def _write_at(self, inode: Inode, offset: int, data: bytes) -> None:
        if not data:
            return
        if offset > inode.size:
            raise NotSupported("sparse write belum didukung")

        end = offset + len(data)
        first = offset // self.bs
        last = (end - 1) // self.bs
        extents = self._extents(inode)

        mapping: dict[int, tuple[int, bool]] = {}
        allocated: list[int] = []
        try:
            for logical in range(first, last + 1):
                physical = self._map(extents, logical)
                if physical is None:
                    physical = self.alloc_block()
                    allocated.append(physical)
                    extents = self._insert_extent(
                        extents, Extent(logical, 1, physical, False)
                    )
                    mapping[logical] = (physical, True)
                else:
                    mapping[logical] = (physical, False)

            for logical in range(first, last + 1):
                physical, is_new = mapping[logical]
                base = logical * self.bs
                low = max(offset, base) - base
                high = min(end, base + self.bs) - base
                if is_new:
                    buf = bytearray(self.bs)
                else:
                    buf = bytearray(self.fs.dev.read_block(physical, self.bs))
                buf[low:high] = data[base + low - offset : base + high - offset]
                self.fs.dev.write_block(physical, self.bs, bytes(buf))
        except BaseException:
            for block in allocated:
                self.free_block(block)
            raise

        if end > inode.size:
            inode.size = end
        inode.mtime = inode.ctime = int(time.time())
        self._set_extents(inode, extents)

    def _truncate(self, inode: Inode, new_size: int) -> None:
        if new_size < 0:
            raise ValueError("ukuran negatif")
        old_size = inode.size
        if new_size == old_size:
            return
        if new_size > old_size:
            self._write_at(inode, old_size, b"\x00" * (new_size - old_size))
            return

        keep = (new_size + self.bs - 1) // self.bs
        new_extents: list[Extent] = []
        for extent in self._extents(inode):
            if extent.logical >= keep:
                self._free_run(extent.physical, extent.length)
                continue
            if extent.logical + extent.length > keep:
                cut = extent.logical + extent.length - keep
                self._free_run(extent.physical + extent.length - cut, cut)
                extent = Extent(
                    extent.logical,
                    extent.length - cut,
                    extent.physical,
                    extent.unwritten,
                )
            new_extents.append(extent)

        if new_size and new_size % self.bs:
            physical = self._map(new_extents, keep - 1)
            if physical is not None:
                buf = bytearray(self.fs.dev.read_block(physical, self.bs))
                buf[new_size % self.bs :] = b"\x00" * (self.bs - new_size % self.bs)
                self.fs.dev.write_block(physical, self.bs, bytes(buf))

        inode.size = new_size
        inode.mtime = inode.ctime = int(time.time())
        self._set_extents(inode, new_extents)

    # ------------------------------------------------------------- direktori

    @property
    def _dir_tail_size(self) -> int:
        """Ukuran struct ext4_dir_entry_tail (metadata_csum) atau 0."""
        return 12 if self.metadata_csum else 0

    def _dir_usable(self) -> int:
        return self.bs - self._dir_tail_size

    def _set_dir_tail(self, data: bytearray, inode: Inode) -> None:
        """Tulis ulang tail checksum direktori (metadata_csum)."""
        if not self.metadata_csum:
            return
        tail_off = self.bs - 12
        struct.pack_into("<IHBB", data, tail_off, 0, 12, 0, 0xDE)
        seed = inode_csum_seed(
            self.sb.csum_seed, inode.ino, inode.generation
        )
        csum = crc32c(bytes(data[:tail_off]), seed)
        struct.pack_into("<I", data, tail_off + 8, csum)

    def _find_slot(self, data: bytearray, need: int):
        best = None
        limit = self._dir_usable()
        offset = 0
        while offset + const.DIR_ENTRY_MIN_LEN <= limit:
            ino, rec_len, name_len, _ = struct.unpack_from("<IHBB", data, offset)
            if rec_len < const.DIR_ENTRY_MIN_LEN or offset + rec_len > limit:
                break
            actual = (
                const.DIR_ENTRY_MIN_LEN
                if ino == 0
                else _align4(const.DIR_ENTRY_MIN_LEN + name_len)
            )
            if rec_len - actual >= need:
                best = (offset, ino, rec_len, name_len)
            offset += rec_len
        return best

    def _write_entry(
        self,
        data: bytearray,
        offset: int,
        rec_len: int,
        ino: int,
        name: bytes,
        file_type: int,
    ) -> None:
        struct.pack_into(
            "<IHBB", data, offset, ino, rec_len, len(name), file_type
        )
        data[offset + 8 : offset + 8 + len(name)] = name
        start = offset + 8 + len(name)
        end = offset + rec_len
        if start < end:
            data[start:end] = b"\x00" * (end - start)

    def _write_dir_block(self, inode: Inode, logical: int, data: bytearray) -> None:
        for start, physical, length, _ in self.fs._runs(inode):
            if start <= logical < start + length:
                self.fs.dev.write_block(
                    physical + (logical - start), self.bs, bytes(data)
                )
                return
        raise Ext4Error(f"blok direktori {logical} tidak ditemukan")

    def _dir_layout(
        self, dir_inode: Inode, entries: list[tuple[int, bytes, int]]
    ) -> list[bytes]:
        """Susun entry menjadi blok direktori linear (dengan tail checksum)."""
        usable = self._dir_usable()
        blocks: list[bytes] = []
        data = bytearray(self.bs)
        offset = 0
        last = 0

        def finish() -> None:
            nonlocal data, offset, last
            struct.pack_into("<H", data, last + 4, usable - last)
            self._set_dir_tail(data, dir_inode)
            blocks.append(bytes(data))
            data = bytearray(self.bs)
            offset = 0
            last = 0

        for entry_ino, entry_name, file_type in entries:
            need = _align4(8 + len(entry_name))
            if offset + need > usable:
                finish()
            self._write_entry(data, offset, need, entry_ino, entry_name, file_type)
            last = offset
            offset += need
        finish()
        return blocks

    def _dir_rebuild_linear(
        self,
        dir_inode: Inode,
        *,
        add: tuple[bytes, int, int] | None = None,
        remove: bytes | None = None,
    ) -> bool:
        """Ubah direktori HTree menjadi direktori linear sambil menulis entry.

        Index HTree hanyalah optimasi pencarian; menghapus flag ``EXT4_INDEX_FL``
        dan menulis ulang entry sebagai blok linear tetap valid untuk ext4.
        Cara ini menghindari implementasi split/merge dx_node yang kompleks.
        """
        children: list[tuple[int, bytes, int]] = []
        dot_inode = dir_inode.ino
        dotdot_inode = dir_inode.ino
        seen: set[bytes] = set()
        removed = False
        for entry in self.fs._dir_entries(dir_inode):
            if entry.name == b".":
                dot_inode = entry.inode
                continue
            if entry.name == b"..":
                dotdot_inode = entry.inode
                continue
            if remove is not None and entry.name == remove:
                removed = True
                continue
            if entry.name in seen:
                continue
            seen.add(entry.name)
            children.append((entry.inode, entry.name, entry.file_type))

        if remove is not None and not removed:
            return False

        if add is not None:
            name, ino, file_type = add
            children = [e for e in children if e[1] != name]
            children.append((ino, name, file_type))

        entries: list[tuple[int, bytes, int]] = [
            (dot_inode, b".", const.FT_DIR),
            (dotdot_inode, b"..", const.FT_DIR),
            *children,
        ]

        blocks = self._dir_layout(dir_inode, entries)
        old_blocks = max(1, dir_inode.size // self.bs)
        needed = len(blocks)
        extents = self._extents(dir_inode)
        allocated: list[int] = []

        try:
            for logical in range(needed):
                if self._map(extents, logical) is None:
                    physical = self.alloc_block()
                    allocated.append(physical)
                    extents = self._insert_extent(
                        extents, Extent(logical, 1, physical, False)
                    )

            if needed < old_blocks:
                trimmed: list[Extent] = []
                for extent in extents:
                    if extent.logical >= needed:
                        self._free_run(extent.physical, extent.length)
                        continue
                    if extent.logical + extent.length > needed:
                        keep = needed - extent.logical
                        self._free_run(extent.physical + keep, extent.length - keep)
                        extent = Extent(
                            extent.logical, keep, extent.physical, extent.unwritten
                        )
                    trimmed.append(extent)
                extents = trimmed

            for logical, data in enumerate(blocks):
                physical = self._map(extents, logical)
                if physical is None:
                    raise Ext4Error(f"blok direktori {logical} tidak ditemukan")
                self.fs.dev.write_block(physical, self.bs, data)
        except BaseException:
            for block in allocated:
                try:
                    self.free_block(block)
                except Ext4Error:
                    pass
            raise

        dir_inode.flags &= ~const.EXT4_INDEX_FL
        dir_inode.size = needed * self.bs
        dir_inode.mtime = dir_inode.ctime = int(time.time())
        self._set_extents(dir_inode, extents)
        return removed or add is not None

    def _dir_add(
        self, dir_inode: Inode, name: bytes, ino: int, file_type: int
    ) -> None:
        if dir_inode.flags & const.EXT4_INDEX_FL:
            self._dir_rebuild_linear(
                dir_inode, add=(name, ino, file_type)
            )
            return

        need = _align4(8 + len(name))
        nblocks = dir_inode.size // self.bs

        for logical in range(nblocks):
            block = self.fs._read_logical_block(dir_inode, logical)
            if block is None:
                continue
            data = bytearray(block)
            slot = self._find_slot(data, need)
            if slot is None:
                continue
            offset, old_ino, rec_len, old_name_len = slot
            if old_ino == 0:
                self._write_entry(data, offset, rec_len, ino, name, file_type)
            else:
                actual = _align4(8 + old_name_len)
                struct.pack_into("<H", data, offset + 4, actual)
                self._write_entry(
                    data, offset + actual, rec_len - actual, ino, name, file_type
                )
            self._set_dir_tail(data, dir_inode)
            self._write_dir_block(dir_inode, logical, data)
            return

        logical = nblocks
        physical = self.alloc_block()
        data = bytearray(self.bs)
        self._write_entry(data, 0, self._dir_usable(), ino, name, file_type)
        self._set_dir_tail(data, dir_inode)
        self.fs.dev.write_block(physical, self.bs, bytes(data))
        extents = self._insert_extent(
            self._extents(dir_inode), Extent(logical, 1, physical, False)
        )
        dir_inode.size += self.bs
        dir_inode.mtime = dir_inode.ctime = int(time.time())
        self._set_extents(dir_inode, extents)

    def _dir_remove(self, dir_inode: Inode, name: bytes) -> bool:
        if dir_inode.flags & const.EXT4_INDEX_FL:
            return self._dir_rebuild_linear(dir_inode, remove=name)

        nblocks = dir_inode.size // self.bs
        for logical in range(nblocks):
            block = self.fs._read_logical_block(dir_inode, logical)
            if block is None:
                continue
            data = bytearray(block)
            offset = 0
            previous = None
            limit = self._dir_usable()
            while offset + const.DIR_ENTRY_MIN_LEN <= limit:
                ino, rec_len, name_len, _ = struct.unpack_from(
                    "<IHBB", data, offset
                )
                if rec_len < const.DIR_ENTRY_MIN_LEN or offset + rec_len > limit:
                    break
                if (
                    ino != 0
                    and data[offset + 8 : offset + 8 + name_len] == name
                ):
                    if previous is None:
                        struct.pack_into("<I", data, offset, 0)
                    else:
                        previous_off, previous_rec = previous
                        struct.pack_into(
                            "<H", data, previous_off + 4, previous_rec + rec_len
                        )
                    self._set_dir_tail(data, dir_inode)
                    self._write_dir_block(dir_inode, logical, data)
                    return True
                previous = (offset, rec_len)
                offset += rec_len
        return False

    def _dir_is_empty(self, inode: Inode) -> bool:
        for entry in self.fs._dir_entries(inode):
            if entry.name not in (b".", b".."):
                return False
        return True

    # ------------------------------------------------------------- operasi

    def create_file(
        self, path: str, data: bytes = b"", mode: int = 0o644
    ) -> Inode:
        self._begin()
        parent_path, name = _split(path)
        parent = self.fs.resolve(parent_path)
        if not parent.is_dir:
            raise Ext4Error("parent bukan direktori")
        if self.fs.lookup(parent.ino, name) is not None:
            raise AlreadyExists(path)

        ino = self.alloc_inode()
        inode = self._new_inode(ino, const.S_IFREG | mode, 1)
        self._dir_add(parent, name.encode(), ino, const.FT_REG_FILE)
        self._touch(parent)
        if data:
            self._write_at(inode, 0, data)
        self.flush()
        return inode

    def write_file(self, path: str, data: bytes) -> Inode:
        try:
            inode = self.fs.resolve(path)
        except NotFound:
            return self.create_file(path, data)
        if inode.is_dir:
            raise Ext4Error("path adalah direktori")

        self._begin()
        self._truncate(inode, 0)
        self._write_at(inode, 0, data)
        self._touch(inode)
        self.flush()
        return inode

    def append_file(self, path: str, data: bytes) -> Inode:
        inode = self.fs.resolve(path)
        if inode.is_dir:
            raise Ext4Error("path adalah direktori")
        self._begin()
        self._write_at(inode, inode.size, data)
        self._touch(inode)
        self.flush()
        return inode

    def mkdir(self, path: str, mode: int = 0o755) -> Inode:
        self._begin()
        parent_path, name = _split(path)
        parent = self.fs.resolve(parent_path)
        if not parent.is_dir:
            raise Ext4Error("parent bukan direktori")
        if self.fs.lookup(parent.ino, name) is not None:
            raise AlreadyExists(path)

        ino = self.alloc_inode()
        inode = self._new_inode(ino, const.S_IFDIR | mode, 2)
        physical = self.alloc_block()
        block = bytearray(self.bs)
        self._write_entry(block, 0, 12, ino, b".", const.FT_DIR)
        self._write_entry(
            block,
            12,
            self._dir_usable() - 12,
            parent.ino,
            b"..",
            const.FT_DIR,
        )
        self._set_dir_tail(block, inode)
        self.fs.dev.write_block(physical, self.bs, bytes(block))

        inode.size = self.bs
        self._set_extents(inode, [Extent(0, 1, physical, False)])
        self._dir_add(parent, name.encode(), ino, const.FT_DIR)
        parent.links_count += 1
        self.fs.groups[(ino - 1) // self.ipg].used_dirs_count += 1
        self._touch(parent)
        self.flush()
        return inode

    def unlink(self, path: str) -> None:
        inode = self.fs.resolve(path)
        if inode.is_dir:
            return self.rmdir(path)

        parent_path, name = _split(path)
        parent = self.fs.resolve(parent_path)
        self._begin()
        if not self._dir_remove(parent, name.encode()):
            raise Ext4Error(f"entry tidak ditemukan: {name}")

        inode.links_count = max(0, inode.links_count - 1)
        inode.ctime = int(time.time())
        if inode.links_count == 0:
            self._free_inode_data(inode)
            self.free_inode(inode.ino)
        else:
            self._write_inode(inode)
        self._touch(parent)
        self.flush()

    def rmdir(self, path: str) -> None:
        inode = self.fs.resolve(path)
        if not inode.is_dir:
            raise Ext4Error("bukan direktori")
        if inode.ino == const.EXT4_ROOT_INO:
            raise Ext4Error("tidak bisa menghapus root")
        if not self._dir_is_empty(inode):
            raise Ext4Error("direktori tidak kosong")

        parent_path, name = _split(path)
        parent = self.fs.resolve(parent_path)
        self._begin()
        if not self._dir_remove(parent, name.encode()):
            raise Ext4Error(f"entry tidak ditemukan: {name}")

        self._free_inode_data(inode)
        self.free_inode(inode.ino)
        parent.links_count = max(1, parent.links_count - 1)
        self.fs.groups[(inode.ino - 1) // self.ipg].used_dirs_count -= 1
        self._touch(parent)
        self.flush()

    def rename(self, src: str, dst: str) -> None:
        inode = self.fs.resolve(src)
        if inode.is_dir:
            raise NotSupported("rename direktori belum didukung")

        src_parent_path, src_name = _split(src)
        dst_parent_path, dst_name = _split(dst)
        src_parent = self.fs.resolve(src_parent_path)
        dst_parent = self.fs.resolve(dst_parent_path)
        if not dst_parent.is_dir:
            raise Ext4Error("tujuan bukan direktori")

        if self.fs.lookup(dst_parent.ino, dst_name) is not None:
            self.unlink(dst)

        self._begin()
        if not self._dir_remove(src_parent, src_name.encode()):
            raise Ext4Error(f"entry tidak ditemukan: {src_name}")
        self._dir_add(dst_parent, dst_name.encode(), inode.ino, const.FT_REG_FILE)
        inode.ctime = int(time.time())
        self._write_inode(inode)
        self._touch(src_parent)
        if dst_parent.ino != src_parent.ino:
            self._touch(dst_parent)
        self.flush()

    def truncate(self, path: str, size: int) -> None:
        inode = self.fs.resolve(path)
        if inode.is_dir:
            raise Ext4Error("path adalah direktori")
        self._begin()
        self._truncate(inode, size)
        self.flush()

    def _free_inode_data(self, inode: Inode) -> None:
        for extent in self._extents(inode):
            self._free_run(extent.physical, extent.length)
        for block in self._tree_blocks(inode):
            self.free_block(block)
        inode.i_block = encode_header(0, 4, 0).ljust(60, b"\x00")
        inode.size = 0
        inode.blocks_count = 0

    # ---------------------------------------------------------------- flush

    @property
    def in_transaction(self) -> bool:
        return self._in_txn

    def _begin(self) -> None:
        if self._in_txn:
            return
        self._in_txn = True
        self._write_superblock(0)

    def flush(self) -> None:
        if not self._in_txn:
            return
        self._write_bitmaps()
        self._write_gdt()
        self._write_superblock(1)
        self.fs.dev.flush()
        self._in_txn = False

    def abort(self) -> None:
        """Batalkan transaksi: tandai s_state tidak clean, jangan commit.

        Bitmap/GDT di memori tidak ditulis. Blok yang sudah terlanjur ditulis
        bisa menjadi sampah, tetapi tidak direferensikan oleh metadata baru.
        """
        if not self._in_txn:
            return
        try:
            self._write_state_only(0)
            self.fs.dev.flush()
        finally:
            self._in_txn = False

    def _write_bitmaps(self) -> None:
        for group in self._dirty_block_bitmaps:
            gd = self.fs.groups[group]
            data = bytes(self._block_bitmaps[group]).ljust(self.bs, b"\x00")
            self.fs.dev.write_block(gd.block_bitmap, self.bs, data)
        for group in self._dirty_inode_bitmaps:
            gd = self.fs.groups[group]
            data = bytes(self._inode_bitmaps[group]).ljust(self.bs, b"\x00")
            self.fs.dev.write_block(gd.inode_bitmap, self.bs, data)

    def _write_gdt(self) -> None:
        for group, gd in enumerate(self.fs.groups):
            raw = bytearray(gd.raw)
            struct.pack_into("<H", raw, 0x0C, gd.free_blocks_count & 0xFFFF)
            struct.pack_into("<H", raw, 0x0E, gd.free_inodes_count & 0xFFFF)
            struct.pack_into("<H", raw, 0x10, gd.used_dirs_count & 0xFFFF)
            struct.pack_into("<H", raw, 0x12, gd.flags & 0xFFFF)
            struct.pack_into("<H", raw, 0x1C, gd.itable_unused & 0xFFFF)
            if len(raw) >= 64:
                struct.pack_into(
                    "<H", raw, 0x2C, (gd.free_blocks_count >> 16) & 0xFFFF
                )
                struct.pack_into(
                    "<H", raw, 0x2E, (gd.free_inodes_count >> 16) & 0xFFFF
                )
                struct.pack_into(
                    "<H", raw, 0x30, (gd.used_dirs_count >> 16) & 0xFFFF
                )
                struct.pack_into(
                    "<H", raw, 0x32, (gd.itable_unused >> 16) & 0xFFFF
                )

            if self.metadata_csum:
                if group in self._dirty_block_bitmaps:
                    bitmap = bytes(self._block_bitmaps[group])[: self.bpg // 8]
                    csum = crc32c(bitmap, self.sb.csum_seed)
                    struct.pack_into("<H", raw, 0x18, csum & 0xFFFF)
                    if len(raw) >= 64:
                        struct.pack_into(
                            "<H", raw, 0x38, (csum >> 16) & 0xFFFF
                        )
                if group in self._dirty_inode_bitmaps:
                    bitmap = bytes(self._inode_bitmaps[group])[: self.ipg // 8]
                    csum = crc32c(bitmap, self.sb.csum_seed)
                    struct.pack_into("<H", raw, 0x1A, csum & 0xFFFF)
                    if len(raw) >= 64:
                        struct.pack_into(
                            "<H", raw, 0x3A, (csum >> 16) & 0xFFFF
                        )

            struct.pack_into("<H", raw, 0x1E, 0)
            expected = gdt_checksum(self.sb, group, bytes(raw))
            if expected is not None:
                struct.pack_into("<H", raw, 0x1E, expected)
                gd.checksum = expected
            gd.raw = bytes(raw)
            self.fs.dev.write(
                self.sb.gdt_block * self.bs + group * self.fs.desc_size,
                bytes(raw),
            )

        self._dirty_block_bitmaps.clear()
        self._dirty_inode_bitmaps.clear()

    def _write_state_only(self, state: int) -> None:
        """Tulis hanya s_state (dan checksum) tanpa mengubah counter/free."""
        raw = bytearray(self.sb.raw)
        struct.pack_into("<H", raw, 0x3A, state)
        if self.metadata_csum:
            struct.pack_into("<I", raw, 0x3FC, 0)
            struct.pack_into("<I", raw, 0x3FC, crc32c(bytes(raw[:0x3FC])))
        self.fs.dev.write(const.EXT4_SUPER_OFFSET, bytes(raw))
        self.sb.raw = bytes(raw)
        self.sb.state = state

    def _write_superblock(self, state: int) -> None:
        raw = bytearray(self.sb.raw)
        struct.pack_into("<I", raw, 0x0C, self.sb.free_blocks_count & 0xFFFFFFFF)
        struct.pack_into("<I", raw, 0x10, self.sb.free_inodes_count & 0xFFFFFFFF)
        struct.pack_into("<H", raw, 0x3A, state)
        struct.pack_into("<I", raw, 0x30, int(time.time()))
        if self.sb.is_64bit:
            struct.pack_into(
                "<I", raw, 0x158, (self.sb.free_blocks_count >> 32) & 0xFFFFFFFF
            )
        if self.metadata_csum:
            struct.pack_into("<I", raw, 0x3FC, 0)
            struct.pack_into("<I", raw, 0x3FC, crc32c(bytes(raw[:0x3FC])))
        self.fs.dev.write(const.EXT4_SUPER_OFFSET, bytes(raw))
        self.sb.raw = bytes(raw)
        self.sb.state = state
