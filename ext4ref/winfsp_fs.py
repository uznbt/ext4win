"""Adapter read-only ext4 untuk WinFsp.

WinFsp menyediakan driver filesystem kernel yang sudah ditandatangani
(signed) untuk Windows. Proses Python ini hanya menyediakan operasi
filesystem di user mode; seluruh pembacaan blok tetap memakai engine
``ext4ref`` (langsung sebagai Administrator, atau lewat broker sebagai user
biasa).

Adapter ini **read-only**: tidak ada operasi tulis, rename, atau hapus yang
diteruskan ke partisi. Volume juga dibuat dengan ``read_only_volume=1`` agar
Windows menolak operasi tulis sejak awal.
"""

from __future__ import annotations

import bisect
import os
import threading
import time
from collections import OrderedDict, deque

from . import const
from .errors import Ext4Error, NotFound, NotSupported
from .fs import Ext4FS
from .inode import Inode

try:
    from winfspy import (
        BaseFileContext,
        BaseFileSystemOperations,
        CREATE_FILE_CREATE_OPTIONS,
        FILE_ATTRIBUTE,
        FileSystem,
        NTStatusAccessDenied,
        NTStatusEndOfFile,
        NTStatusError,
        NTStatusMediaWriteProtected,
        NTStatusNotADirectory,
        NTStatusObjectNameNotFound,
    )
    from winfspy.plumbing import NTSTATUS
    from winfspy.plumbing.security_descriptor import SecurityDescriptor
    from winfspy.plumbing.win32_filetime import EPOCH_AS_FILETIME, filetime_now
except ImportError as exc:  # pragma: no cover - hanya relevan di Windows
    raise ImportError(
        "WinFsp adapter membutuhkan paket 'winfspy' dan WinFsp yang sudah "
        "terpasang. Jalankan: pip install winfspy"
    ) from exc


# Security descriptor permisif: volume read-only, jadi tidak ada risiko izin
# tulis. Everyone diberi akses penuh agar Explorer/alat lain tidak gagal
# membuka file; lapisan FSP tetap menolak semua write.
_SECURITY_DESCRIPTOR = (
    "O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;WD)"
)


class Ext4FileContext(BaseFileContext):
    """Konteks satu handle yang dibuka oleh WinFsp."""

    def __init__(self, path: str, inode: Inode) -> None:
        self.path = path
        self.inode = inode

    def __repr__(self) -> str:  # pragma: no cover - debugging
        return f"Ext4FileContext(path={self.path!r}, ino={self.inode.ino})"


class Ext4WinFspOperations(BaseFileSystemOperations):
    """Operasi WinFsp yang membaca langsung dari ``Ext4FS``."""

    def __init__(self, fs: Ext4FS, volume_label: str | None = None) -> None:
        super().__init__()
        self.fs = fs
        self._volume = fs.volume_info()
        label = volume_label or self._volume.volume_name or "ext4"
        self._label = label[:31]
        self._block_size = self._volume.block_size or 4096
        self._security_descriptor = SecurityDescriptor.from_string(
            _SECURITY_DESCRIPTOR
        )
        self._root_inode = fs.inode(const.EXT4_ROOT_INO)
        # Cache listing direktori lengkap. WinFsp memanggil read_directory
        # berkali-kali dengan marker; tanpa cache, setiap batch memindai dan
        # mengurutkan ulang seluruh direktori (O(n^2) untuk direktori besar).
        self._directory_cache: OrderedDict[
            int, tuple[list[dict], list[tuple[str, str]], dict[str, dict]]
        ] = OrderedDict()
        self._directory_cache_limit = 64
        # Broker/direct device I/O dan cache internal Ext4FS tidak dirancang
        # untuk callback WinFsp yang paralel. Satu RLock menyerialisasi semua
        # akses agar protokol pipe tetap sinkron dan cache tetap konsisten.
        self._fs_lock = threading.RLock()

    # ------------------------------------------------------------- path tools

    @staticmethod
    def _normalize(file_name: str) -> str:
        """Ubah path WinFsp (``\\dir\\file``) menjadi path ext4 (``/dir/file``)."""
        text = str(file_name).replace("\\", "/")
        parts = [part for part in text.split("/") if part and part != "."]
        return "/" + "/".join(parts)

    def _resolve_path(self, path: str) -> Inode:
        """Resolve path sambil mengikuti symlink di setiap komponen.

        ``Ext4FS.resolve`` tidak mengikuti symlink. Di root CachyOS banyak
        entri penting berupa symlink (``bin`` -> ``usr/bin``, ``lib`` ->
        ``usr/lib``), jadi adapter ini perlu mengikutinya agar Explorer
        menampilkan direktori yang benar.
        """
        with self._fs_lock:
            return self._resolve_path_locked(path)

    def _resolve_path_locked(self, path: str) -> Inode:
        parts = deque(part for part in path.split("/") if part and part != ".")
        stack = [const.EXT4_ROOT_INO]
        links = 0

        while parts:
            part = parts.popleft()
            if part == ".":
                continue
            if part == "..":
                if len(stack) > 1:
                    stack.pop()
                continue

            entry = self.fs.lookup(stack[-1], part)
            if entry is None:
                raise NotFound(f"tidak ditemukan: {path} (komponen {part!r})")

            inode = self.fs.inode(entry.inode)
            if inode.is_symlink:
                links += 1
                if links > 40:
                    raise Ext4Error(f"terlalu banyak symlink saat resolve {path!r}")
                target = self.fs.readlink(inode)
                target_parts = [
                    item
                    for item in target.replace("\\", "/").split("/")
                    if item and item != "."
                ]
                if target.startswith("/"):
                    stack = [const.EXT4_ROOT_INO]
                # Symlink relatif dihitung dari direktori induk, yang saat
                # ini masih ada di puncak stack.
                parts = deque(target_parts + list(parts))
                continue

            stack.append(entry.inode)

        return self.fs.inode(stack[-1])

    def _resolve(self, file_name: str) -> tuple[str, Inode]:
        path = self._normalize(file_name)
        try:
            return path, self._resolve_path(path)
        except NotFound:
            raise NTStatusObjectNameNotFound()
        except NotSupported:
            raise NTStatusError(NTSTATUS.STATUS_NOT_SUPPORTED)
        except Ext4Error:
            # Biarkan base class memetakan ke STATUS_UNEXPECTED_IO_ERROR;
            # error tetap tercatat di log.
            raise

    # ------------------------------------------------------------- attributes

    @staticmethod
    def _attributes(inode: Inode) -> int:
        if inode.is_dir:
            return int(FILE_ATTRIBUTE.FILE_ATTRIBUTE_DIRECTORY)
        return int(
            FILE_ATTRIBUTE.FILE_ATTRIBUTE_ARCHIVE
            | FILE_ATTRIBUTE.FILE_ATTRIBUTE_READONLY
        )

    @staticmethod
    def _filetime(unix_seconds: int) -> int:
        if unix_seconds <= 0:
            return filetime_now()
        return EPOCH_AS_FILETIME + int(unix_seconds) * 10_000_000

    def _file_info(self, inode: Inode) -> dict:
        is_dir = inode.is_dir
        size = 0 if is_dir else int(inode.size)
        allocation = 0
        if not is_dir:
            allocation = (
                (size + self._block_size - 1) // self._block_size
            ) * self._block_size
        changed = inode.ctime or inode.mtime
        return {
            "file_attributes": self._attributes(inode),
            "allocation_size": allocation,
            "file_size": size,
            "creation_time": self._filetime(changed),
            "last_access_time": self._filetime(inode.atime or inode.mtime),
            "last_write_time": self._filetime(inode.mtime),
            "change_time": self._filetime(changed),
            "index_number": int(inode.ino),
        }

    # ------------------------------------------------------------- volume info

    def get_volume_info(self) -> dict:
        return {
            "total_size": self._volume.blocks_count * self._block_size,
            "free_size": self._volume.free_blocks * self._block_size,
            "volume_label": self._label,
        }

    def set_volume_label(self, volume_label: str) -> None:
        raise NTStatusMediaWriteProtected()

    # ------------------------------------------------------------- security

    def get_security_by_name(self, file_name: str):
        _path, inode = self._resolve(file_name)
        return (
            self._attributes(inode),
            self._security_descriptor.handle,
            self._security_descriptor.size,
        )

    def get_security(self, file_context: Ext4FileContext):
        return self._security_descriptor

    def set_security(self, file_context, security_information, modification_descriptor):
        raise NTStatusMediaWriteProtected()

    # ------------------------------------------------------------- open/create

    def _open_existing(self, file_name: str) -> Ext4FileContext:
        path, inode = self._resolve(file_name)
        return Ext4FileContext(path, inode)

    def create(
        self,
        file_name,
        create_options,
        granted_access,
        file_attributes,
        security_descriptor,
        allocation_size,
    ) -> Ext4FileContext:
        # Volume read-only: file yang sudah ada boleh dibuka, file baru
        # ditolak dengan STATUS_MEDIA_WRITE_PROTECTED.
        try:
            return self._open_existing(file_name)
        except NTStatusObjectNameNotFound:
            raise NTStatusMediaWriteProtected()

    def open(self, file_name, create_options, granted_access) -> Ext4FileContext:
        return self._open_existing(file_name)

    def close(self, file_context: Ext4FileContext) -> None:
        pass

    def cleanup(self, file_context, file_name, flags) -> None:
        pass

    def flush(self, file_context) -> None:
        pass

    # ------------------------------------------------------------- read

    def read(self, file_context: Ext4FileContext, offset: int, length: int) -> bytes:
        inode = file_context.inode
        if inode.is_dir:
            raise NTStatusAccessDenied()
        if offset >= inode.size:
            raise NTStatusEndOfFile()

        wanted = min(length, inode.size - offset)
        if wanted <= 0:
            raise NTStatusEndOfFile()

        with self._fs_lock:
            data = self.fs.read_file_range(inode, offset, wanted)
        if not data:
            raise NTStatusEndOfFile()
        return data

    def get_file_info(self, file_context: Ext4FileContext) -> dict:
        return self._file_info(file_context.inode)

    # ------------------------------------------------------------- directory

    def _entry_info(self, parent_path: str, name: str) -> dict | None:
        try:
            inode = self._resolve_path(
                (parent_path.rstrip("/") + "/" + name) or "/"
            )
        except Ext4Error:
            return None
        return {"file_name": name, **self._file_info(inode)}

    def _directory_entries(
        self, file_context: Ext4FileContext
    ) -> tuple[list[dict], list[tuple[str, str]], dict[str, dict]]:
        """Bangun (sekali) daftar entri direktori yang sudah terurut.

        Struktur direktori ext4 tidak berubah selama mount read-only, jadi
        hasilnya aman di-cache. Marker WinFsp dilayani dengan ``bisect``.
        """
        with self._fs_lock:
            return self._directory_entries_locked(file_context)

    def _directory_entries_locked(
        self, file_context: Ext4FileContext
    ) -> tuple[list[dict], list[tuple[str, str]], dict[str, dict]]:
        inode = file_context.inode
        cached = self._directory_cache.get(inode.ino)
        if cached is not None:
            self._directory_cache.move_to_end(inode.ino)
            return cached

        entries: list[dict] = []
        by_name: dict[str, dict] = {}
        if file_context.path != "/":
            info = {"file_name": ".", **self._file_info(inode)}
            entries.append(info)
            by_name[info["file_name"]] = info
            try:
                parent = self._resolve_path(file_context.path + "/..")
                info = {"file_name": "..", **self._file_info(parent)}
                entries.append(info)
                by_name[info["file_name"]] = info
            except Ext4Error:
                pass

        for entry in self.fs.listdir(inode):
            if entry.name in (b".", b".."):
                continue
            try:
                child = self.fs.inode(entry.inode)
            except Ext4Error:
                continue
            # Hanya symlink yang perlu di-resolve; untuk file biasa memakai
            # inode langsung menghindari lookup per entri.
            if child.is_symlink:
                try:
                    child = self._resolve_path(
                        (file_context.path.rstrip("/") + "/" + entry.name_str) or "/"
                    )
                except Ext4Error:
                    pass
            info = {"file_name": entry.name_str, **self._file_info(child)}
            entries.append(info)
            by_name[info["file_name"]] = info

        # WinFsp membutuhkan urutan yang konsisten. Gunakan casefold agar
        # Explorer tetap nyaman, lalu nama asli sebagai tie-breaker.
        entries.sort(key=lambda item: (item["file_name"].casefold(), item["file_name"]))
        keys = [(item["file_name"].casefold(), item["file_name"]) for item in entries]

        result = (entries, keys, by_name)
        self._directory_cache[inode.ino] = result
        while len(self._directory_cache) > self._directory_cache_limit:
            self._directory_cache.popitem(last=False)
        return result

    def read_directory(self, file_context: Ext4FileContext, marker: str | None):
        inode = file_context.inode
        if not inode.is_dir:
            raise NTStatusNotADirectory()

        entries, keys, _by_name = self._directory_entries(file_context)
        if marker is None:
            return list(entries)

        marker_key = (marker.casefold(), marker)
        start = bisect.bisect_right(keys, marker_key)
        return list(entries[start:])

    def get_dir_info_by_name(
        self, file_context: Ext4FileContext, file_name: str
    ) -> dict:
        _entries, _keys, by_name = self._directory_entries(file_context)
        info = by_name.get(file_name)
        if info is not None:
            return dict(info)
        info = self._entry_info(file_context.path, file_name)
        if info is None:
            raise NTStatusObjectNameNotFound()
        return info

    # ------------------------------------------------------------- write guard

    def write(self, file_context, buffer, offset, write_to_end_of_file, constrained_io):
        raise NTStatusMediaWriteProtected()

    def overwrite(
        self, file_context, file_attributes, replace_file_attributes, allocation_size
    ) -> None:
        raise NTStatusMediaWriteProtected()

    def set_basic_info(
        self,
        file_context,
        file_attributes,
        creation_time,
        last_access_time,
        last_write_time,
        change_time,
        file_info,
    ) -> dict:
        raise NTStatusMediaWriteProtected()

    def set_file_size(self, file_context, new_size, set_allocation_size) -> None:
        raise NTStatusMediaWriteProtected()

    def can_delete(self, file_context, file_name: str) -> None:
        raise NTStatusMediaWriteProtected()

    def rename(self, file_context, file_name, new_file_name, replace_if_exists):
        raise NTStatusMediaWriteProtected()

    def set_delete(self, file_context, file_name: str, delete_file: bool):
        raise NTStatusMediaWriteProtected()


def _volume_serial(uuid_hex: str) -> int:
    try:
        return int(uuid_hex[:8], 16) or 0xE47A
    except (TypeError, ValueError):
        return 0xE47A


def create_winfsp_filesystem(
    fs: Ext4FS,
    drive: str,
    volume_label: str | None = None,
    debug: bool = False,
) -> tuple[FileSystem, Ext4WinFspOperations]:
    """Buat objek WinFsp (belum di-start) untuk ``drive``."""
    operations = Ext4WinFspOperations(fs, volume_label=volume_label)
    block_size = fs.block_size
    sectors_per_unit = max(1, block_size // 512)
    volume = fs.volume_info()
    winfs = FileSystem(
        drive,
        operations,
        sector_size=512,
        sectors_per_allocation_unit=sectors_per_unit,
        max_component_length=255,
        volume_creation_time=filetime_now(),
        volume_serial_number=_volume_serial(volume.uuid),
        file_info_timeout=1000,
        case_sensitive_search=1,
        case_preserved_names=1,
        unicode_on_disk=1,
        persistent_acls=0,
        reparse_points=0,
        read_only_volume=1,
        post_cleanup_when_modified_only=1,
        um_file_context_is_user_context2=1,
        file_system_name=drive,
        debug=debug,
    )
    return winfs, operations


def serve_winfsp(
    fs: Ext4FS,
    drive: str,
    volume_label: str | None = None,
    open_explorer: bool = True,
    debug: bool = False,
) -> int:
    """Start filesystem dan tahan proses sampai Ctrl+C.

    ``fs`` tetap terbuka selama mount. Saat keluar, filesystem WinFsp
    dihentikan lebih dulu, lalu device ext4 ditutup.
    """
    winfs, _operations = create_winfsp_filesystem(
        fs, drive, volume_label=volume_label, debug=debug
    )
    winfs.start()
    print(f"ext4 read-only ter-mount di {drive}\\ (WinFsp)")
    print("Tekan Ctrl+C untuk melepas drive.")
    if open_explorer:
        try:
            os.startfile(f"{drive}\\")
        except OSError as exc:
            print(f"Tidak bisa membuka Explorer: {exc}")

    try:
        while True:
            time.sleep(1)
    except KeyboardInterrupt:
        print("\nMelepas drive ...")
        return 0
    finally:
        try:
            winfs.stop()
        finally:
            fs.close()
