"""API tingkat tinggi untuk membaca filesystem ext4."""

from __future__ import annotations

import os
from collections import OrderedDict
from collections.abc import Iterator
from dataclasses import dataclass, field

from . import blockmap, const, dir as dirmod
from .device import BlockDevice, open_device
from .errors import AlreadyExists, Ext4Error, NoSpace, NotFound, NotSupported
from .extent import Extent, ExtentError, ExtentIndex, parse_node, validate_extents
from .groupdesc import GroupDesc
from .inode import Inode
from .superblock import Superblock


@dataclass
class VolumeInfo:
    block_size: int
    blocks_count: int
    inodes_count: int
    free_blocks: int
    free_inodes: int
    groups: int
    inode_size: int
    uuid: str
    volume_name: str
    features: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    journal_state: str = "none"


class Ext4FS:
    def __init__(
        self,
        path: str | os.PathLike[str] | None = None,
        writable: bool = False,
        verify: bool = True,
        device: "BlockDevice | None" = None,
        partition_offset: int = 0,
        partition_size: int = 0,
    ) -> None:
        if device is not None:
            if writable and not getattr(device, "writable", False):
                raise ValueError("device dibuka read-only, tidak bisa writable")
            self.dev = device
        elif path is not None:
            self.dev = open_device(
                path,
                writable=writable,
                partition_offset=partition_offset,
                partition_size=partition_size,
            )
        else:
            raise ValueError("path atau device harus diberikan")
        self.writable = writable
        self.partition_offset = partition_offset
        self.partition_size = partition_size
        self.writer = None
        self.verify = verify
        self.warnings: list[str] = []
        self._inode_cache: dict[int, Inode] = {}
        self._runs_cache: dict[int, list[tuple[int, int, int, bool]]] = {}
        # Cache blok tabel inode. Satu blok 4 KiB berisi 16 inode (ukuran
        # 256 byte); tanpa cache, membaca 3000 entri direktori berarti 3000
        # round-trip ke broker. Prefetch 1 MiB per miss menekan itu drastis.
        self._inode_block_cache: OrderedDict[int, bytes] = OrderedDict()
        self._inode_block_cache_limit = 8192  # ~32 MiB untuk blok 4 KiB
        # Cache hasil listdir saat read-only. Selama mount Windows, isi
        # direktori tidak berubah; cache ini menghindari pemindaian ulang
        # direktori besar (mis. /usr/bin) untuk setiap resolusi symlink.
        self._dir_cache: dict[int, list[dirmod.DirEntry]] | None = (
            {} if not writable else None
        )
        # Indeks nama -> entry per direktori, agar lookup O(1) saat resolve
        # symlink pada direktori besar.
        self._dir_name_cache: dict[int, dict[bytes, dirmod.DirEntry]] | None = (
            {} if not writable else None
        )

        try:
            self._init()
        except BaseException:
            self.dev.close()
            raise

    def _init(self) -> None:
        raw_sb = self.dev.read(const.EXT4_SUPER_OFFSET, const.EXT4_SUPER_SIZE)
        self.sb = Superblock.parse(raw_sb)

        if self.sb.magic != const.EXT4_SUPER_MAGIC:
            raise Ext4Error(
                f"bukan ext4: magic 0x{self.sb.magic:04X} (harus 0xEF53)"
            )
        unsupported = self.sb.unsupported_features()
        if unsupported:
            raise NotSupported(
                "feature belum didukung: " + ", ".join(unsupported)
            )

        self.block_size = self.sb.block_size
        self.inode_size = self.sb.inode_size_effective
        self.desc_size = self.sb.desc_size

        if self.dev.size and self.sb.blocks_count * self.block_size > self.dev.size:
            raise Ext4Error(
                "superblock menyatakan "
                f"{self.sb.blocks_count} blok x {self.block_size} byte, "
                f"melebihi ukuran device/partisi ({self.dev.size} byte)"
            )

        if self.verify:
            ok = self.sb.checksum_valid()
            if ok is False:
                self.warnings.append("checksum superblock tidak cocok")

        if self.sb.needs_recovery:
            self.warnings.append(
                "filesystem ditandai needs_recovery: journal belum di-replay, "
                "isi bisa tidak konsisten"
            )
        if not self.sb.state_valid:
            self.warnings.append(
                f"s_state=0x{self.sb.state:04X} tidak menandai clean; "
                "jalankan e2fsck sebelum menulis"
            )

        self.groups = self._load_groups()
        self.root = self.inode(const.EXT4_ROOT_INO)

        if self.writable:
            self._check_writable()
            from .writer import Ext4Writer

            self.writer = Ext4Writer(self)

    # ------------------------------------------------------------ journal/check

    def journal_state(self) -> str:
        """Status journal: none/clean/dirty/external/invalid.

        ``clean`` berarti superblock JBD2 punya ``s_start == 0`` sehingga
        tidak ada transaksi yang perlu di-replay. Engine tetap tidak menulis
        journal; ini hanya pemeriksaan keamanan sebelum menulis metadata
        secara langsung.
        """
        sb = self.sb
        if not (sb.feature_compat & const.COMPAT_HAS_JOURNAL):
            return "none"
        if sb.needs_recovery:
            return "dirty"
        if sb.journal_dev:
            return "external"

        inum = sb.journal_inum or const.EXT4_JOURNAL_INO
        if not 1 <= inum <= sb.inodes_count:
            return "invalid"
        try:
            inode = self.inode(inum)
            if inode.size < self.block_size:
                return "invalid"
            block = self._read_logical_block(inode, 0)
        except Ext4Error:
            return "invalid"
        if block is None or len(block) < 0x20:
            return "invalid"

        magic = int.from_bytes(block[0:4], "big")
        blocktype = int.from_bytes(block[4:8], "big")
        if magic != const.JBD2_MAGIC or blocktype not in (
            const.JBD2_SUPERBLOCK_V1,
            const.JBD2_SUPERBLOCK_V2,
        ):
            return "invalid"
        start = int.from_bytes(block[0x1C:0x20], "big")
        return "clean" if start == 0 else "dirty"

    def _writable_error(self) -> str | None:
        """Alasan filesystem tidak boleh ditulis, atau None jika aman."""
        sb = self.sb
        if sb.feature_ro_compat & const.RO_COMPAT_READONLY:
            return "filesystem ditandai read-only (RO_COMPAT_READONLY)"
        if not sb.state_valid:
            return (
                f"filesystem tidak ditandai clean (s_state=0x{sb.state:04X}); "
                "jalankan e2fsck di Linux dulu"
            )
        if sb.has_errors:
            return "filesystem ditandai error (EXT4_ERROR_FS); jalankan e2fsck dulu"
        if sb.needs_recovery:
            return "filesystem ditandai needs_recovery; jalankan e2fsck di Linux dulu"
        if sb.last_orphan:
            return (
                f"masih ada orphan inode (s_last_orphan={sb.last_orphan}); "
                "jalankan e2fsck dulu"
            )
        if sb.feature_incompat & const.INCOMPAT_MMP:
            return (
                "MMP (multiple mount protection) aktif; tidak aman menulis "
                "tanpa koordinasi dengan Linux"
            )
        if sb.feature_ro_compat & const.RO_COMPAT_QUOTA:
            return "quota aktif; engine belum memperbarui quota file"
        if sb.feature_ro_compat & const.RO_COMPAT_PROJECT:
            return "project quota aktif; engine belum memperbarui quota file"
        if sb.feature_ro_compat & const.RO_COMPAT_ORPHAN_PRESENT:
            return (
                "orphan file berisi entri (RO_COMPAT_ORPHAN_PRESENT); "
                "jalankan e2fsck dulu"
            )
        if self.groups and self.groups[0].block_uninit:
            return (
                "block bitmap grup 0 belum diinisialisasi (BLOCK_UNINIT); "
                "jalankan e2fsck di Linux dulu"
            )
        if sb.feature_compat & const.COMPAT_SPARSE_SUPER2:
            return (
                "fitur sparse_super2 belum didukung untuk penulisan; "
                "gunakan mode read-only"
            )

        state = self.journal_state()
        if state == "external":
            return "external journal belum didukung"
        if state == "invalid":
            return "journal superblock tidak valid; jangan menulis, jalankan e2fsck"
        if state == "dirty":
            return (
                "journal kotor (s_start != 0); jalankan e2fsck/e2fsck -fy "
                "di Linux dulu"
            )
        return None

    def writable_status(self) -> tuple[bool, str]:
        """Cek apakah filesystem boleh ditulis tanpa membuka mode tulis."""
        error = self._writable_error()
        return (False, error) if error else (True, "")

    def _check_writable(self) -> None:
        error = self._writable_error()
        if error:
            raise NotSupported(error)
        if any(gd.block_uninit or gd.inode_uninit for gd in self.groups):
            self.warnings.append(
                "ada grup kosong berstatus uninit; engine akan menginisialisasi "
                "bitmap grup tersebut saat blok/inode pertama dialokasikan."
            )
        if self.journal_state() == "clean":
            self.warnings.append(
                "filesystem ber-journal bersih: engine menulis metadata langsung "
                "tanpa commit jbd2. Backup dulu dan jangan hentikan proses saat "
                "menulis; setelahnya jalankan e2fsck -fn."
            )

    # ------------------------------------------------------------------ setup

    def _load_groups(self) -> list[GroupDesc]:
        count = self.sb.groups_count
        raw = self.dev.read(
            self.sb.gdt_block * self.block_size, count * self.desc_size
        )
        groups = []
        for i in range(count):
            desc = GroupDesc.parse(i, raw[i * self.desc_size : (i + 1) * self.desc_size])
            if self.verify:
                ok = desc.checksum_valid(self.sb)
                if ok is False:
                    self.warnings.append(
                        f"checksum group descriptor {i} tidak cocok"
                    )
            groups.append(desc)
        return groups

    def close(self) -> None:
        writer = self.writer
        self.writer = None
        try:
            if writer is not None:
                if getattr(writer, "in_transaction", False):
                    # Operasi gagal di tengah jalan: jangan commit metadata
                    # setengah jadi. Biarkan s_state tidak clean agar fsck
                    # memeriksa filesystem.
                    writer.abort()
                else:
                    writer.flush()
        finally:
            self.dev.close()

    def __enter__(self) -> "Ext4FS":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    # ------------------------------------------------------------------ inode

    def inode(self, ino: int) -> Inode:
        cached = self._inode_cache.get(ino)
        if cached is not None:
            return cached
        if not 1 <= ino <= self.sb.inodes_count:
            raise Ext4Error(f"nomor inode di luar rentang: {ino}")

        group = (ino - 1) // self.sb.inodes_per_group
        index = (ino - 1) % self.sb.inodes_per_group
        if group >= len(self.groups):
            raise Ext4Error(f"inode {ino}: group {group} tidak ada")
        table = self.groups[group].inode_table
        offset = table * self.block_size + index * self.inode_size
        block = offset // self.block_size
        block_offset = offset - block * self.block_size

        raw_block = self._inode_block_cache.get(block)
        if raw_block is None:
            table_blocks = (
                self.sb.inodes_per_group * self.inode_size + self.block_size - 1
            ) // self.block_size
            first_block = block
            count = min(
                256,
                table + table_blocks - first_block,
            )
            if count > 0:
                data = self.dev.read(first_block * self.block_size, count * self.block_size)
                for i in range(count):
                    chunk = data[i * self.block_size : (i + 1) * self.block_size]
                    if len(chunk) < self.block_size:
                        break
                    self._inode_block_cache[first_block + i] = chunk
                    self._inode_block_cache.move_to_end(first_block + i)
                while len(self._inode_block_cache) > self._inode_block_cache_limit:
                    self._inode_block_cache.popitem(last=False)
                raw_block = self._inode_block_cache.get(block)
            if raw_block is None:
                raw_block = self.dev.read(block * self.block_size, self.block_size)
        raw = raw_block[block_offset : block_offset + self.inode_size]
        if len(raw) < self.inode_size:
            raw = self.dev.read(offset, self.inode_size)
        inode = Inode.parse(ino, raw, self.sb, self.inode_size)

        if self.verify:
            ok = inode.checksum_valid(self.sb)
            if ok is False:
                self.warnings.append(f"checksum inode {ino} tidak cocok")

        self._inode_cache[ino] = inode
        return inode

    # ------------------------------------------------------------- blok data

    def _extent_runs(self, inode: Inode) -> list[tuple[int, int, int, bool]]:
        def walk(buf: bytes, expect_depth: int | None = None) -> Iterator[Extent]:
            header, items = parse_node(buf)
            if expect_depth is not None and header.depth != expect_depth:
                raise ExtentError(
                    f"depth extent tidak konsisten: {header.depth} != {expect_depth}"
                )
            if header.depth == 0:
                for item in items:
                    assert isinstance(item, Extent)
                    yield item
                return
            for item in items:
                assert isinstance(item, ExtentIndex)
                if not 0 < item.leaf < self.sb.blocks_count:
                    raise ExtentError(f"blok extent di luar rentang: {item.leaf}")
                child = self.dev.read_block(item.leaf, self.block_size)
                yield from walk(child, header.depth - 1)

        extents = list(walk(inode.i_block))
        validate_extents(extents)
        return [(e.logical, e.physical, e.length, e.unwritten) for e in extents]

    def _runs(self, inode: Inode) -> list[tuple[int, int, int, bool]]:
        cached = self._runs_cache.get(inode.ino)
        if cached is not None:
            return cached

        if inode.uses_extents:
            runs = self._extent_runs(inode)
        else:
            def read_block(block: int) -> bytes:
                return self.dev.read_block(block, self.block_size)

            runs = [
                (logical, physical, 1, False)
                for logical, physical in blockmap.iter_blocks(
                    inode.i_block, read_block, self.block_size
                )
            ]

        for logical, physical, length, _ in runs:
            if physical + length > self.sb.blocks_count:
                raise Ext4Error(
                    f"inode {inode.ino}: blok {physical}+{length} di luar filesystem"
                )
        self._runs_cache[inode.ino] = runs
        return runs

    def _read_logical_block(self, inode: Inode, logical: int) -> bytes | None:
        for start, physical, length, unwritten in self._runs(inode):
            if start <= logical < start + length:
                if unwritten:
                    return b"\x00" * self.block_size
                return self.dev.read_block(
                    physical + (logical - start), self.block_size
                )
        return None

    # ------------------------------------------------------------------ file

    def read_file(self, target: int | str) -> bytes:
        inode = self.resolve(target)
        if inode.is_dir:
            raise Ext4Error(f"{target!r} adalah direktori")
        if inode.is_inline:
            raise NotSupported("inline data belum didukung")
        if inode.is_fast_symlink:
            return inode.i_block[: inode.size]

        size = inode.size
        if size == 0:
            return b""
        if size > self.sb.blocks_count * self.block_size:
            raise Ext4Error(f"inode {inode.ino}: ukuran {size} tidak masuk akal")

        out = bytearray(size)
        for logical, physical, length, unwritten in self._runs(inode):
            if unwritten:
                continue
            offset = logical * self.block_size
            if offset >= size:
                continue
            n = min(length * self.block_size, size - offset)
            out[offset : offset + n] = self.dev.read(physical * self.block_size, n)
        return bytes(out)

    def read_file_range(self, target: int | str, offset: int, length: int) -> bytes:
        """Baca sebagian isi file tanpa memuat seluruh file.

        Dipakai oleh adapter WinFsp: Windows membaca file dalam potongan
        kecil, jadi membaca seluruh file setiap kali akan sangat lambat untuk
        file besar. Blok yang tidak dialokasikan (hole) dan extent *unwritten*
        dikembalikan sebagai nol, sesuai semantik ext4.
        """
        inode = self.resolve(target)
        if inode.is_dir:
            raise Ext4Error(f"{target!r} adalah direktori")
        if inode.is_inline:
            raise NotSupported("inline data belum didukung")
        if offset < 0 or length < 0:
            raise Ext4Error("offset/length tidak boleh negatif")
        if inode.is_fast_symlink:
            return inode.i_block[offset : offset + length]

        size = inode.size
        if size > self.sb.blocks_count * self.block_size:
            raise Ext4Error(f"inode {inode.ino}: ukuran {size} tidak masuk akal")
        if offset >= size or length == 0:
            return b""

        end = min(size, offset + length)
        out = bytearray(end - offset)
        for start, physical, count, unwritten in self._runs(inode):
            if unwritten:
                continue
            run_start = start * self.block_size
            run_end = (start + count) * self.block_size
            if run_end <= offset or run_start >= end:
                continue
            lo = max(offset, run_start)
            hi = min(end, run_end)
            data = self.dev.read(physical * self.block_size + (lo - run_start), hi - lo)
            out[lo - offset : hi - offset] = data[: hi - lo]
        return bytes(out)

    def readlink(self, target: int | str) -> str:
        inode = self.resolve(target)
        if not inode.is_symlink:
            raise Ext4Error("bukan symlink")
        return self.read_file(inode).decode("utf-8", "replace")

    # ------------------------------------------------------------- direktori

    def _dir_entries(self, inode: Inode) -> Iterator[dirmod.DirEntry]:
        if not inode.is_dir:
            raise Ext4Error(f"inode {inode.ino} bukan direktori")
        if inode.is_inline:
            raise NotSupported("inline data (direktori) belum didukung")

        block0 = self._read_logical_block(inode, 0)
        if block0 is None:
            return

        levels = None
        if inode.flags & const.EXT4_INDEX_FL:
            levels = dirmod.htree_levels(block0)

        if levels is None:
            nblocks = (inode.size + self.block_size - 1) // self.block_size
            for logical in range(nblocks):
                data = self._read_logical_block(inode, logical)
                if data is not None:
                    yield from dirmod.iter_entries(data)
            return

        # Root HTree: hanya "." dan ".." yang berupa entry biasa.
        yield from dirmod.iter_entries(block0, limit=dirmod.DX_ROOT_INFO_OFFSET)
        count = dirmod.dx_count(block0, dirmod.DX_ROOT_ENTRIES_OFFSET)
        for i in range(count):
            child = dirmod.dx_child(block0, dirmod.DX_ROOT_ENTRIES_OFFSET, i)
            yield from self._walk_dir_node(inode, child, levels)

    def _walk_dir_node(
        self, inode: Inode, logical: int, levels: int
    ) -> Iterator[dirmod.DirEntry]:
        if not 0 <= logical < (inode.size + self.block_size - 1) // self.block_size:
            raise Ext4Error(f"blok HTree di luar rentang: {logical}")
        data = self._read_logical_block(inode, logical)
        if data is None:
            raise Ext4Error(f"blok HTree hilang: {logical}")
        if levels == 0:
            yield from dirmod.iter_entries(data)
            return
        count = dirmod.dx_count(data, dirmod.DX_NODE_ENTRIES_OFFSET)
        if not 1 <= count <= (self.block_size - dirmod.DX_NODE_ENTRIES_OFFSET) // 8:
            raise Ext4Error(f"HTree node rusak: count={count}")
        for i in range(count):
            yield from self._walk_dir_node(
                inode,
                dirmod.dx_child(data, dirmod.DX_NODE_ENTRIES_OFFSET, i),
                levels - 1,
            )

    def listdir(self, target: int | str = "/") -> list[dirmod.DirEntry]:
        inode = self.resolve(target)
        if self._dir_cache is not None:
            cached = self._dir_cache.get(inode.ino)
            if cached is not None:
                return list(cached)
        entries = list(self._dir_entries(inode))
        if self._dir_cache is not None:
            self._dir_cache[inode.ino] = entries
        return list(entries)

    def lookup(self, dir_ino: int, name: str | bytes) -> dirmod.DirEntry | None:
        needle = name.encode() if isinstance(name, str) else name
        if self._dir_name_cache is not None:
            index = self._dir_name_cache.get(dir_ino)
            if index is None:
                index = {entry.name: entry for entry in self.listdir(dir_ino)}
                self._dir_name_cache[dir_ino] = index
            return index.get(needle)
        for entry in self.listdir(dir_ino):
            if entry.name == needle:
                return entry
        return None

    def resolve(self, target: int | str | Inode) -> Inode:
        if isinstance(target, Inode):
            return target
        if isinstance(target, int):
            return self.inode(target)
        if not target:
            raise NotFound("path kosong")

        parts = [p for p in target.replace("\\", "/").split("/") if p]
        stack = [const.EXT4_ROOT_INO]
        for part in parts:
            if part == ".":
                continue
            if part == "..":
                if len(stack) > 1:
                    stack.pop()
                continue
            entry = self.lookup(stack[-1], part)
            if entry is None:
                raise NotFound(f"tidak ditemukan: {target} (komponen {part!r})")
            stack.append(entry.inode)
        return self.inode(stack[-1])

    # ------------------------------------------------------------- tulis (M1)

    def _writer(self):
        if self.writer is None:
            raise NotSupported("filesystem dibuka read-only")
        return self.writer

    def create_file(
        self, path: str, data: bytes = b"", mode: int = 0o644
    ) -> Inode:
        return self._writer().create_file(path, data, mode)

    def write_file(self, path: str, data: bytes) -> Inode:
        return self._writer().write_file(path, data)

    def append_file(self, path: str, data: bytes) -> Inode:
        return self._writer().append_file(path, data)

    def mkdir(self, path: str, mode: int = 0o755) -> Inode:
        return self._writer().mkdir(path, mode)

    def unlink(self, path: str) -> None:
        return self._writer().unlink(path)

    def rmdir(self, path: str) -> None:
        return self._writer().rmdir(path)

    def rename(self, src: str, dst: str) -> None:
        return self._writer().rename(src, dst)

    def truncate(self, path: str, size: int) -> None:
        return self._writer().truncate(path, size)

    def flush(self) -> None:
        if self.writer is not None:
            self.writer.flush()

    # ------------------------------------------------------------------ misc

    def walk(self, target: int | str | Inode = "/", max_depth: int = 64):
        """Hasilkan (path, inode) secara depth-first."""
        inode = self.resolve(target)
        base = "/" if isinstance(target, (int, Inode)) else target
        visited: set[int] = set()
        stack: list[tuple[str, Inode, int]] = [(base, inode, 0)]
        while stack:
            path, node, depth = stack.pop()
            yield path, node
            if not node.is_dir or depth >= max_depth or node.ino in visited:
                continue
            visited.add(node.ino)
            children = []
            for entry in self._dir_entries(node):
                if entry.name in (b".", b".."):
                    continue
                child_path = path.rstrip("/") + "/" + entry.name_str
                try:
                    child = self.inode(entry.inode)
                except Ext4Error:
                    continue
                children.append((child_path, child, depth + 1))
            stack.extend(reversed(children))

    def volume_info(self) -> VolumeInfo:
        return VolumeInfo(
            block_size=self.block_size,
            blocks_count=self.sb.blocks_count,
            inodes_count=self.sb.inodes_count,
            free_blocks=self.sb.free_blocks_count,
            free_inodes=self.sb.free_inodes_count,
            groups=self.sb.groups_count,
            inode_size=self.inode_size,
            uuid=self.sb.uuid.hex(),
            volume_name=self.sb.volume_name,
            features=self.sb.feature_names(),
            warnings=list(self.warnings),
            journal_state=self.journal_state(),
        )

    @staticmethod
    def stat_mode(inode: Inode) -> int:
        return inode.mode
