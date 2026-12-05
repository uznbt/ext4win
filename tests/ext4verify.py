"""Verifikasi ketat image ext4 hasil engine C.

Modul ini memeriksa konsistensi metadata yang tidak dicek oleh reader
ext4ref biasa:

- checksum superblock, group descriptor, bitmap, inode, tail direktori,
  dan tail blok extent
- counter free block/inode/used_dirs terhadap bitmap
- bg_itable_unused
- setiap blok data/extent-tree yang direferensikan inode ditandai terpakai
- tidak ada blok ganda antar-inode
- struktur direktori (".", "..", rec_len, nama, inode)
- link count direktori
- i_blocks

Dipakai oleh tests/test_core_write.py.
"""

from __future__ import annotations

import os
import struct
from dataclasses import dataclass, field

from ext4ref import const
from ext4ref.crc32c import crc32c
from ext4ref.extent import Extent, ExtentIndex, parse_node
from ext4ref.groupdesc import GroupDesc
from ext4ref.inode import Inode, compute_checksum as compute_inode_checksum, inode_csum_seed
from ext4ref.superblock import Superblock


class VerifyError(AssertionError):
    pass


class _FileImage:
    """Tampilan mirip bytes untuk image besar tanpa membaca seluruh file."""

    def __init__(self, path: str | os.PathLike[str], size: int) -> None:
        self._path = path
        self._size = size

    def __len__(self) -> int:
        return self._size

    def __getitem__(self, key):
        if isinstance(key, slice):
            start, stop, step = key.indices(self._size)
            if step != 1:
                raise ValueError("slice dengan step tidak didukung")
            if stop <= start:
                return b""
            with open(self._path, "rb") as f:
                f.seek(start)
                return f.read(stop - start)
        if isinstance(key, int):
            if key < 0:
                key += self._size
            if not 0 <= key < self._size:
                raise IndexError(key)
            with open(self._path, "rb") as f:
                f.seek(key)
                return f.read(1)[0]
        raise TypeError(key)


def _u16(buf: bytes, off: int) -> int:
    return struct.unpack_from("<H", buf, off)[0]


def _u32(buf: bytes, off: int) -> int:
    return struct.unpack_from("<I", buf, off)[0]


@dataclass
class InodeInfo:
    ino: int
    inode: Inode
    data_blocks: set[int] = field(default_factory=set)
    tree_blocks: set[int] = field(default_factory=set)
    extents: list[Extent] = field(default_factory=list)


def verify_image(path: str | os.PathLike[str], check_contents: bool = True) -> None:
    """Raise VerifyError jika ada inkonsistensi metadata."""
    image = _FileImage(path, os.path.getsize(path))

    sb = Superblock.parse(image[const.EXT4_SUPER_OFFSET :
                                 const.EXT4_SUPER_OFFSET + const.EXT4_SUPER_SIZE])

    if sb.magic != const.EXT4_SUPER_MAGIC:
        raise VerifyError(f"magic superblock salah: 0x{sb.magic:04X}")
    if not sb.state_valid or sb.has_errors:
        raise VerifyError(f"state superblock tidak bersih: 0x{sb.state:04X}")
    if sb.has_metadata_csum and not sb.checksum_valid():
        raise VerifyError("checksum superblock tidak cocok")
    if sb.blocks_count * sb.block_size > len(image):
        raise VerifyError("blocks_count melebihi ukuran image")

    bs = sb.block_size
    inode_size = sb.inode_size_effective
    groups = sb.groups_count
    gdt_start = sb.gdt_block * bs

    group_descs: list[GroupDesc] = []
    for g in range(groups):
        start = gdt_start + g * sb.desc_size
        raw = image[start : start + sb.desc_size]
        if len(raw) != sb.desc_size:
            raise VerifyError(f"GDT grup {g} terpotong")
        gd = GroupDesc.parse(g, raw)
        group_descs.append(gd)
        if sb.has_metadata_csum:
            valid = gd.checksum_valid(sb)
            if not valid:
                raise VerifyError(f"checksum GDT grup {g} tidak cocok")

    # ------------------------------------------------------------- bitmaps
    total_free_blocks = 0
    total_free_inodes = 0
    total_used_dirs = 0
    block_bitmaps: list[bytearray] = []
    inode_bitmaps: list[bytearray] = []
    used_blocks: set[int] = set()
    used_inodes: set[int] = set()

    for g, gd in enumerate(group_descs):
        bb_raw = image[gd.block_bitmap * bs : (gd.block_bitmap + 1) * bs]
        ib_raw = image[gd.inode_bitmap * bs : (gd.inode_bitmap + 1) * bs]
        if len(bb_raw) != bs or len(ib_raw) != bs:
            raise VerifyError(f"bitmap grup {g} terpotong")
        bb = bytearray(bb_raw)
        ib = bytearray(ib_raw)
        block_bitmaps.append(bb)
        inode_bitmaps.append(ib)

        if sb.has_metadata_csum:
            bb_n = sb.blocks_per_group // 8
            ib_n = sb.inodes_per_group // 8
            bb_csum = crc32c(bytes(bb[:bb_n]), sb.csum_seed)
            ib_csum = crc32c(bytes(ib[:ib_n]), sb.csum_seed)
            if gd.raw[0x18:0x1A] != struct.pack("<H", bb_csum & 0xFFFF):
                raise VerifyError(f"checksum block bitmap grup {g} tidak cocok")
            if gd.raw[0x1A:0x1C] != struct.pack("<H", ib_csum & 0xFFFF):
                raise VerifyError(f"checksum inode bitmap grup {g} tidak cocok")
            if sb.desc_size >= 64:
                if gd.raw[0x38:0x3A] != struct.pack("<H", (bb_csum >> 16) & 0xFFFF):
                    raise VerifyError(f"checksum-hi block bitmap grup {g} tidak cocok")
                if gd.raw[0x3A:0x3C] != struct.pack("<H", (ib_csum >> 16) & 0xFFFF):
                    raise VerifyError(f"checksum-hi inode bitmap grup {g} tidak cocok")

        # bit blok valid untuk grup ini
        group_first_block = sb.first_data_block + g * sb.blocks_per_group
        valid_blocks = min(sb.blocks_per_group,
                           sb.blocks_count - group_first_block)
        free_blocks = 0
        for i in range(valid_blocks):
            bit = (bb[i >> 3] >> (i & 7)) & 1
            if bit:
                used_blocks.add(group_first_block + i)
            else:
                free_blocks += 1
        # bit padding harus terpakai
        for i in range(valid_blocks, sb.blocks_per_group):
            if not ((bb[i >> 3] >> (i & 7)) & 1):
                raise VerifyError(f"bit padding block bitmap grup {g} kosong")
        if free_blocks != gd.free_blocks_count:
            raise VerifyError(
                f"free_blocks grup {g}: GDT {gd.free_blocks_count}, bitmap {free_blocks}")
        total_free_blocks += free_blocks

        first_ino = g * sb.inodes_per_group + 1
        valid_inodes = min(sb.inodes_per_group, sb.inodes_count - first_ino + 1)
        free_inodes = 0
        for i in range(valid_inodes):
            bit = (ib[i >> 3] >> (i & 7)) & 1
            if bit:
                used_inodes.add(first_ino + i)
            else:
                free_inodes += 1
        for i in range(valid_inodes, sb.inodes_per_group):
            if not ((ib[i >> 3] >> (i & 7)) & 1):
                raise VerifyError(f"bit padding inode bitmap grup {g} kosong")
        if free_inodes != gd.free_inodes_count:
            raise VerifyError(
                f"free_inodes grup {g}: GDT {gd.free_inodes_count}, bitmap {free_inodes}")
        total_free_inodes += free_inodes

        trailing = 0
        for i in range(valid_inodes - 1, -1, -1):
            if (ib[i >> 3] >> (i & 7)) & 1:
                break
            trailing += 1
        if trailing != gd.itable_unused:
            raise VerifyError(
                f"itable_unused grup {g}: GDT {gd.itable_unused}, bitmap {trailing}")

    if sb.free_blocks_count != total_free_blocks:
        raise VerifyError(
            f"superblock free_blocks {sb.free_blocks_count} != bitmap {total_free_blocks}")
    if sb.free_inodes_count != total_free_inodes:
        raise VerifyError(
            f"superblock free_inodes {sb.free_inodes_count} != bitmap {total_free_inodes}")

    # ------------------------------------------------------------- inode scan
    infos: dict[int, InodeInfo] = {}
    claimed_blocks: dict[int, int] = {}

    for g, gd in enumerate(group_descs):
        itable = gd.inode_table * bs
        ipg = sb.inodes_per_group
        first_ino = g * ipg + 1
        valid_inodes = min(ipg, sb.inodes_count - first_ino + 1)
        for i in range(valid_inodes):
            ino = first_ino + i
            if ino not in used_inodes:
                continue
            off = itable + i * inode_size
            raw = image[off : off + inode_size]
            if len(raw) != inode_size:
                raise VerifyError(f"inode {ino} terpotong")
            if raw.count(0) == inode_size:
                # Inode reserved yang belum diinisialisasi.
                if ino >= sb.first_ino:
                    raise VerifyError(f"inode {ino} dialokasikan tetapi kosong")
                continue

            inode = Inode.parse(ino, raw, sb, inode_size)
            if sb.has_metadata_csum:
                # Inode 128 byte hanya menyimpan 16 bit checksum.
                expected = compute_inode_checksum(raw, ino, sb)
                mask = 0xFFFFFFFF if inode_size >= 0x84 else 0xFFFF
                if (expected & mask) != (inode.checksum & mask):
                    raise VerifyError(f"checksum inode {ino} tidak cocok")
            if inode.dtime != 0:
                raise VerifyError(f"inode {ino} terpakai tetapi dtime != 0")
            if inode.links_count == 0:
                raise VerifyError(f"inode {ino} terpakai tetapi links_count 0")

            info = InodeInfo(ino=ino, inode=inode)
            if inode.is_dir:
                total_used_dirs += 1
            if inode.uses_extents:
                _walk_extent_root(
                    image, sb, inode, inode.i_block, info,
                    claimed_blocks, used_blocks, depth_guard=0,
                )
            info.data_blocks -= info.tree_blocks
            expected_blocks = (len(info.data_blocks) + len(info.tree_blocks)) * (bs // 512)
            if not (inode.flags & const.EXT4_HUGE_FILE_FL):
                if inode.blocks_count != expected_blocks:
                    raise VerifyError(
                        f"i_blocks inode {ino}: {inode.blocks_count} != {expected_blocks}")
            infos[ino] = info

    if total_used_dirs != sum(gd.used_dirs_count for gd in group_descs):
        raise VerifyError("jumlah used_dirs tidak cocok dengan group descriptor")

    # Semua inode yang menunjuk direktori harus punya link count benar.
    subdirs: dict[int, int] = {ino: 0 for ino in infos}
    dir_parents: dict[int, int] = {}
    for ino, info in infos.items():
        if not info.inode.is_dir:
            continue
        entries = _read_dir_entries(image, sb, info)
        if not entries:
            raise VerifyError(f"direktori {ino} kosong")
        if entries[0].name != b"." or entries[0].inode != ino:
            raise VerifyError(f"direktori {ino}: entri '.' salah")
        if len(entries) < 2 or entries[1].name != b"..":
            raise VerifyError(f"direktori {ino}: entri '..' tidak ada")
        dir_parents[ino] = entries[1].inode
        seen: set[bytes] = set()
        for entry in entries:
            if entry.name in seen:
                raise VerifyError(f"direktori {ino}: nama ganda {entry.name!r}")
            seen.add(entry.name)
            if entry.name in (b".", b".."):
                continue
            if entry.inode not in infos:
                raise VerifyError(
                    f"direktori {ino}: entri {entry.name!r} menunjuk inode "
                    f"{entry.inode} yang tidak terpakai")
            child = infos[entry.inode]
            if entry.file_type != child.inode.file_type:
                raise VerifyError(
                    f"direktori {ino}: tipe entri {entry.name!r} tidak cocok")
            if child.inode.is_dir:
                subdirs[ino] += 1
                if entry.inode == ino:
                    raise VerifyError(f"direktori {ino}: subdirektori diri sendiri")
        if ino == const.EXT4_ROOT_INO:
            if dir_parents[ino] != ino:
                raise VerifyError("'..' root harus menunjuk root")
        elif dir_parents[ino] not in infos:
            raise VerifyError(f"'..' direktori {ino} menunjuk inode tidak terpakai")

    for ino, info in infos.items():
        if not info.inode.is_dir:
            continue
        expected = 2 + subdirs.get(ino, 0)
        if info.inode.links_count != expected:
            raise VerifyError(
                f"links_count direktori {ino}: {info.inode.links_count} != {expected}")

    # Relasi parent-child harus konsisten.
    for ino, parent in dir_parents.items():
        if ino == const.EXT4_ROOT_INO:
            continue
        parent_info = infos.get(parent)
        if parent_info is None or not parent_info.inode.is_dir:
            raise VerifyError(f"parent direktori {ino} bukan direktori")
        names = [e.name for e in _read_dir_entries(image, sb, parent_info)]
        if not any(e.inode == ino for e in _read_dir_entries(image, sb, parent_info)):
            raise VerifyError(f"direktori {ino} tidak punya entri di parent {parent}")

    if check_contents:
        _verify_contents(path, infos)


# --------------------------------------------------------------------- extent


def _walk_extent_root(image, sb, inode, root, info, claimed, used_blocks, depth_guard):
    bs = sb.block_size
    try:
        header, items = parse_node(bytes(root))
    except Exception as exc:  # noqa: BLE001 - dikonversi ke VerifyError
        raise VerifyError(f"extent inode {inode.ino} rusak: {exc}") from exc

    seed = inode_csum_seed(sb.csum_seed, inode.ino, inode.generation)
    if header.depth == 0:
        for item in items:
            assert isinstance(item, Extent)
            info.extents.append(item)
            _claim_data_range(item, inode.ino, info, claimed, used_blocks,
                              sb.blocks_count)
        return

    for item in items:
        assert isinstance(item, ExtentIndex)
        leaf = item.leaf
        if leaf >= sb.blocks_count:
            raise VerifyError(f"inode {inode.ino}: blok extent {leaf} di luar FS")
        if leaf in claimed:
            raise VerifyError(f"blok extent {leaf} dipakai ganda")
        claimed[leaf] = inode.ino
        info.tree_blocks.add(leaf)
        block = image[leaf * bs : (leaf + 1) * bs]
        if len(block) != bs:
            raise VerifyError(f"blok extent {leaf} terpotong")
        if sb.has_metadata_csum:
            hdr_max = _u16(block, 4)
            tail_off = 12 + hdr_max * 12
            if tail_off + 4 > bs:
                raise VerifyError(f"tail extent blok {leaf} di luar blok")
            expected = crc32c(block[:tail_off], seed)
            actual = _u32(block, tail_off)
            if expected != actual:
                raise VerifyError(
                    f"checksum tail extent blok {leaf} (inode {inode.ino}) tidak cocok")
        _walk_extent_root(image, sb, inode, block, info, claimed, used_blocks,
                          depth_guard + 1)


def _claim_data_range(ext, ino, info, claimed, used_blocks, blocks_count):
    if ext.length == 0:
        raise VerifyError(f"inode {ino}: extent panjang 0")
    if ext.physical + ext.length > blocks_count:
        raise VerifyError(f"inode {ino}: extent fisik di luar FS")
    for i in range(ext.length):
        block = ext.physical + i
        if block in claimed:
            raise VerifyError(
                f"blok data {block} dipakai ganda oleh inode {ino} dan {claimed[block]}")
        claimed[block] = ino
        info.data_blocks.add(block)
        if block not in used_blocks:
            raise VerifyError(
                f"blok data {block} inode {ino} tidak ditandai terpakai di bitmap")


# ------------------------------------------------------------------ directory


@dataclass(frozen=True)
class DirEntry:
    inode: int
    rec_len: int
    name_len: int
    file_type: int
    name: bytes
    offset: int


def _read_dir_entries(image, sb, info: InodeInfo) -> list[DirEntry]:
    bs = sb.block_size
    if info.inode.size % bs != 0:
        raise VerifyError(
            f"ukuran direktori inode {info.ino} bukan kelipatan blok: {info.inode.size}")
    blocks = info.inode.size // bs
    extent_map: dict[int, int] = {}
    for ext in info.extents:
        for i in range(ext.length):
            extent_map[ext.logical + i] = ext.physical + i
    if len(extent_map) != blocks:
        raise VerifyError(
            f"direktori inode {info.ino}: peta blok {len(extent_map)} != {blocks}")

    usable = bs - (12 if sb.has_metadata_csum else 0)
    result: list[DirEntry] = []
    seed = inode_csum_seed(sb.csum_seed, info.ino, info.inode.generation)

    for logical in range(blocks):
        block = image[extent_map[logical] * bs : (extent_map[logical] + 1) * bs]
        if len(block) != bs:
            raise VerifyError(f"blok direktori {extent_map[logical]} terpotong")

        if sb.has_metadata_csum:
            tail = block[usable:]
            if len(tail) != 12:
                raise VerifyError(f"direktori {info.ino}: tail hilang")
            if _u32(tail, 0) != 0 or _u16(tail, 4) != 12 or tail[6] != 0 or tail[7] != 0xDE:
                raise VerifyError(f"direktori {info.ino}: tail rusak")
            expected = crc32c(block[:usable], seed)
            if _u32(tail, 8) != expected:
                raise VerifyError(
                    f"checksum tail direktori {info.ino} blok {logical} tidak cocok")

        offset = 0
        block_entries: list[DirEntry] = []
        while offset < usable:
            if offset + 8 > usable:
                raise VerifyError(f"direktori {info.ino}: entri melewati batas")
            ino = _u32(block, offset)
            rec_len = _u16(block, offset + 4)
            name_len = block[offset + 6]
            file_type = block[offset + 7]
            if rec_len < 8 or rec_len % 4 != 0 or offset + rec_len > usable:
                raise VerifyError(
                    f"direktori {info.ino}: rec_len tidak valid di offset {offset}")
            if name_len > rec_len - 8:
                raise VerifyError(
                    f"direktori {info.ino}: name_len > rec_len di offset {offset}")
            if ino != 0:
                if name_len == 0:
                    raise VerifyError(f"direktori {info.ino}: entri tanpa nama")
                name = block[offset + 8 : offset + 8 + name_len]
                if b"/" in name or b"\x00" in name:
                    raise VerifyError(f"direktori {info.ino}: nama tidak valid {name!r}")
                block_entries.append(
                    DirEntry(ino, rec_len, name_len, file_type, name, offset))
            offset += rec_len
        if offset != usable:
            raise VerifyError(f"direktori {info.ino}: layout tidak mencapai akhir usable")

        # Hanya blok 0 yang wajib punya "." dan ".."; blok lanjutan boleh kosong.
        if logical == 0:
            if not block_entries or block_entries[0].name != b".":
                raise VerifyError(f"direktori {info.ino}: '.' bukan entri pertama")
            if len(block_entries) < 2 or block_entries[1].name != b"..":
                raise VerifyError(f"direktori {info.ino}: '..' bukan entri kedua")
        result.extend(block_entries)

    return result


# -------------------------------------------------------------------- content


def _verify_contents(path: str, infos: dict[int, InodeInfo]) -> None:
    from ext4ref import Ext4FS

    fs = Ext4FS(path, verify=True)
    try:
        if fs.warnings:
            raise VerifyError(f"warning reader: {fs.warnings}")
        if fs.sb.checksum_valid() is False:
            raise VerifyError("checksum superblock tidak valid (reader)")
        seen: set[int] = set()

        def walk(ino: int, dirpath: str) -> None:
            if ino in seen:
                raise VerifyError(f"direktori {dirpath} dikunjungi dua kali")
            seen.add(ino)
            for entry in fs.listdir(dirpath):
                if entry.name_str in (".", ".."):
                    continue
                child_path = dirpath.rstrip("/") + "/" + entry.name_str
                info = infos.get(entry.inode)
                if info is None:
                    raise VerifyError(f"entri {child_path} menunjuk inode hilang")
                if info.inode.is_dir:
                    walk(entry.inode, child_path)
                elif info.inode.size > 64 * 1024 * 1024:
                    # File besar/sparse: cukup pastikan mapping awal dan akhir
                    # bisa dibaca tanpa mengalokasikan seluruh isi di memori.
                    fs.read_file_range(child_path, 0, 1)
                    fs.read_file_range(child_path, info.inode.size - 1, 1)
                else:
                    # Pastikan reader bisa membaca seluruh isi tanpa error.
                    fs.read_file(child_path)

        walk(const.EXT4_ROOT_INO, "/")
    finally:
        fs.close()
