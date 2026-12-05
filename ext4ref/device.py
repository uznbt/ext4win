"""Abstraksi device blok.

Dua implementasi:

- :class:`BlockDevice` untuk file image (termasuk image dengan offset partisi).
- :class:`RawPartitionDevice` untuk partisi asli di ``\\\\.\\PhysicalDriveN``
  atau file container yang diakses pada offset tertentu.

Untuk partisi Linux asli di Windows, :class:`RawPartitionDevice` membuka
``\\\\.\\PhysicalDriveN`` dan melakukan I/O pada offset partisi. Operasi tulis
memakai read-modify-write agar semua offset/panjang tetap kelipatan sektor.
Membuka physical drive untuk menulis membutuhkan hak Administrator dan
partisi tidak boleh sedang dipakai Windows/Linux.
"""

from __future__ import annotations

import os
import sys


def is_raw_device_path(path: str | os.PathLike[str]) -> bool:
    """True jika path menunjuk ke device fisik Windows (bukan file biasa)."""
    text = os.fspath(path).replace("/", "\\").lower()
    return text.startswith("\\\\.\\physicaldrive") or text.startswith("\\\\.\\harddisk")


def physical_drive_number(path: str | os.PathLike[str]) -> int | None:
    """Ambil nomor disk dari ``\\\\.\\PhysicalDriveN``/``\\\\.\\HarddiskN``."""
    text = os.fspath(path).replace("/", "\\")
    lower = text.lower()
    for prefix in ("\\\\.\\physicaldrive", "\\\\.\\harddisk"):
        if lower.startswith(prefix):
            rest = text[len(prefix) :]
            digits = ""
            for char in rest:
                if char.isdigit():
                    digits += char
                else:
                    break
            if digits:
                return int(digits)
    return None


def _mounted_volume_hint(path: str | os.PathLike[str]) -> str:
    """Pesan bantuan jika ada volume ter-mount di disk yang sama."""
    disk = physical_drive_number(path)
    if disk is None or sys.platform != "win32":
        return ""
    try:
        from .partition import mounted_volumes_on_disk

        volumes = mounted_volumes_on_disk(disk)
    except Exception:
        return ""
    if not volumes:
        return ""
    names = ", ".join(str(volume) for volume in volumes)
    return (
        f"\n  Volume yang masih ter-mount di disk {disk}: {names}."
        "\n  Windows menolak penulisan raw selama volume di disk itu ter-mount."
        "\n  Lepaskan drive letter-nya lebih dulu, misalnya di PowerShell "
        f"(Administrator): Get-Partition -DiskNumber {disk}; lalu "
        "'Remove-PartitionAccessPath -DiskNumber ... -PartitionNumber ... "
        "-AccessPath ...'. Jangan melepas volume sistem (C:) atau volume "
        "yang dipakai pagefile."
    )


class BlockDevice:
    """File image ext4, dengan dukungan offset/size untuk partisi di dalam image."""

    def __init__(
        self,
        path: str | os.PathLike[str],
        writable: bool = False,
        offset: int = 0,
        size: int = 0,
    ) -> None:
        self.path = os.fspath(path)
        self.writable = writable
        self.offset = int(offset)
        self._closed = False
        self._f = open(self.path, "r+b" if writable else "rb")
        self._f.seek(0, os.SEEK_END)
        file_size = self._f.tell()

        if self.offset < 0 or self.offset > file_size:
            self._f.close()
            raise ValueError(
                f"offset {self.offset} di luar file {self.path} (size {file_size})"
            )
        if size:
            if size < 0 or self.offset + size > file_size:
                self._f.close()
                raise ValueError(
                    f"ukuran partisi {size} + offset {self.offset} "
                    f"melebihi file {self.path} (size {file_size})"
                )
            self.size = int(size)
        else:
            self.size = file_size - self.offset
        self._f.seek(self.offset)

    def read(self, offset: int, length: int) -> bytes:
        if offset < 0 or length < 0:
            raise ValueError("offset/length negatif")
        if offset + length > self.size:
            raise IOError(
                f"baca di luar device: offset={offset} len={length} size={self.size}"
            )
        self._f.seek(self.offset + offset)
        data = self._f.read(length)
        if len(data) != length:
            raise IOError(f"short read: minta {length}, dapat {len(data)}")
        return data

    def read_block(self, block: int, block_size: int) -> bytes:
        return self.read(block * block_size, block_size)

    def write(self, offset: int, data: bytes) -> None:
        if not self.writable:
            raise IOError("device dibuka read-only")
        if offset < 0 or offset + len(data) > self.size:
            raise IOError(
                f"tulis di luar device: offset={offset} len={len(data)} size={self.size}"
            )
        self._f.seek(self.offset + offset)
        self._f.write(data)

    def write_block(self, block: int, block_size: int, data: bytes) -> None:
        if len(data) != block_size:
            raise ValueError("panjang data harus sama dengan block_size")
        self.write(block * block_size, data)

    def flush(self) -> None:
        if self.writable and not self._closed:
            self._f.flush()
            os.fsync(self._f.fileno())

    def close(self) -> None:
        if not self._closed:
            self._closed = True
            self._f.close()

    def __enter__(self) -> "BlockDevice":
        return self

    def __exit__(self, *exc) -> None:
        self.close()


class RawPartitionDevice:
    """Device blok untuk partisi raw (physical disk atau file container).

    Semua offset di API ini relatif terhadap awal partisi. Di Windows,
    ``partition_size=0`` akan menanyakan ukuran disk/file secara otomatis.
    """

    SECTOR_SIZE = 512

    def __init__(
        self,
        disk_path: str,
        partition_offset: int,
        partition_size: int,
        writable: bool = False,
    ) -> None:
        self.path = disk_path
        self.writable = writable
        self.partition_offset = int(partition_offset)
        self.size = int(partition_size)
        self._sector_size = self.SECTOR_SIZE
        self._disk_size = 0
        self._closed = False

        if self.partition_offset < 0 or self.size < 0:
            raise ValueError("offset/size partisi negatif")

        if sys.platform == "win32":
            self._f, self._disk_size, self._sector_size = self._open_win32(
                disk_path, writable
            )
        else:
            mode = "r+b" if writable else "rb"
            self._f = open(disk_path, mode, buffering=0)
            self._disk_size = os.fstat(self._f.fileno()).st_size

        if self.size <= 0:
            self.size = max(0, self._disk_size - self.partition_offset)
        if self._disk_size and self.partition_offset + self.size > self._disk_size:
            self._f.close()
            self._closed = True
            raise ValueError(
                f"partisi offset={self.partition_offset} size={self.size} "
                f"melebihi device {disk_path} (size {self._disk_size})"
            )

    # ------------------------------------------------------------- Windows I/O

    @staticmethod
    def _open_win32(path: str, writable: bool):
        """Buka raw disk/file di Windows dan kembalikan (fileobj, ukuran, sektor)."""
        import ctypes
        from ctypes import wintypes
        import msvcrt

        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

        GENERIC_READ = 0x80000000
        GENERIC_WRITE = 0x40000000
        FILE_SHARE_READ = 0x00000001
        FILE_SHARE_WRITE = 0x00000002
        OPEN_EXISTING = 3
        INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

        access = GENERIC_READ | (GENERIC_WRITE if writable else 0)

        kernel32.CreateFileW.argtypes = [
            wintypes.LPCWSTR,
            wintypes.DWORD,
            wintypes.DWORD,
            wintypes.LPVOID,
            wintypes.DWORD,
            wintypes.DWORD,
            wintypes.HANDLE,
        ]
        kernel32.CreateFileW.restype = wintypes.HANDLE

        handle = kernel32.CreateFileW(
            path,
            access,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            None,
            OPEN_EXISTING,
            0,
            None,
        )
        if handle == INVALID_HANDLE_VALUE or handle is None:
            err = ctypes.get_last_error() or kernel32.GetLastError()
            if err == 5:  # ERROR_ACCESS_DENIED
                raise PermissionError(
                    f"Akses ditolak ke {path}. Jalankan sebagai Administrator "
                    "(klik kanan -> Run as Administrator)."
                    + _mounted_volume_hint(path)
                )
            if err == 32:  # ERROR_SHARING_VIOLATION
                raise PermissionError(
                    f"{path} sedang dipakai proses lain. Lepas/unmount volume "
                    "atau tutup aplikasi yang memakai disk tersebut."
                    + _mounted_volume_hint(path)
                )
            raise OSError(f"Gagal membuka {path}: error code {err}")

        disk_size = _query_size_win32(kernel32, handle)
        sector_size = _query_sector_size_win32(kernel32, handle)

        flags = os.O_RDWR if writable else os.O_RDONLY
        flags |= getattr(os, "O_BINARY", 0)
        try:
            fd = msvcrt.open_osfhandle(int(handle), flags)
        except OSError:
            kernel32.CloseHandle(handle)
            raise
        fileobj = os.fdopen(fd, "r+b" if writable else "rb", buffering=0)
        return fileobj, disk_size, sector_size

    # --------------------------------------------------------------------- I/O

    @property
    def sector_size(self) -> int:
        """Ukuran sektor logis device (512 atau 4096)."""
        return self._sector_size

    def _raw_read(self, absolute_offset: int, length: int) -> bytes:
        self._f.seek(absolute_offset)
        return self._f.read(length)

    def read(self, offset: int, length: int) -> bytes:
        """Baca dari posisi offset relatif terhadap awal partisi."""
        if offset < 0 or length < 0:
            raise ValueError("offset/length negatif")
        if offset + length > self.size:
            raise IOError(
                f"baca di luar partisi: offset={offset} len={length} size={self.size}"
            )
        if length == 0:
            return b""

        abs_offset = self.partition_offset + offset
        sector = self._sector_size
        align_start = (abs_offset // sector) * sector
        align_end = ((abs_offset + length + sector - 1) // sector) * sector
        if self._disk_size:
            align_end = min(align_end, self._disk_size)

        raw = self._raw_read(align_start, align_end - align_start)
        trim_start = abs_offset - align_start
        if len(raw) < trim_start + length:
            raise IOError(
                f"short read: minta {length}, dapat {max(0, len(raw) - trim_start)}"
            )
        return raw[trim_start : trim_start + length]

    def read_block(self, block: int, block_size: int) -> bytes:
        return self.read(block * block_size, block_size)

    def write(self, offset: int, data: bytes) -> None:
        if not self.writable:
            raise IOError("device dibuka read-only")
        if offset < 0 or offset + len(data) > self.size:
            raise IOError(
                f"tulis di luar partisi: offset={offset} len={len(data)} size={self.size}"
            )
        if not data:
            return

        abs_offset = self.partition_offset + offset
        sector = self._sector_size
        align_start = (abs_offset // sector) * sector
        align_end = ((abs_offset + len(data) + sector - 1) // sector) * sector
        if self._disk_size:
            align_end = min(align_end, self._disk_size)

        # Windows raw device hanya menerima I/O dengan offset/panjang
        # kelipatan sektor. Untuk write yang tidak aligned, baca dulu satu
        # atau dua sektor di sekitarnya lalu tulis kembali.
        try:
            if align_start != abs_offset or align_end != abs_offset + len(data):
                existing = bytearray(
                    self._raw_read(align_start, align_end - align_start)
                )
                if len(existing) < align_end - align_start:
                    raise IOError("short read saat read-modify-write")
                trim = abs_offset - align_start
                existing[trim : trim + len(data)] = data
                self._f.seek(align_start)
                self._f.write(bytes(existing))
            else:
                self._f.seek(abs_offset)
                self._f.write(data)
        except OSError as exc:
            winerror = getattr(exc, "winerror", None)
            if exc.errno in (1, 13) or winerror in (5, 19, 32, 33):
                raise PermissionError(
                    "Windows menolak menulis ke "
                    f"{self.path} pada offset {abs_offset} (error "
                    f"{winerror or exc.errno})."
                    + _mounted_volume_hint(self.path)
                    + "\n  Tutup aplikasi yang memakai disk, atau lepaskan "
                    "drive letter volume di disk yang sama lalu ulangi. "
                    "Gunakan mode --read-only jika tidak yakin."
                ) from exc
            raise

    def write_block(self, block: int, block_size: int, data: bytes) -> None:
        if len(data) != block_size:
            raise ValueError("panjang data harus sama dengan block_size")
        self.write(block * block_size, data)

    def flush(self) -> None:
        if self.writable and not self._closed:
            self._f.flush()
            try:
                os.fsync(self._f.fileno())
            except OSError:
                pass

    def close(self) -> None:
        if not self._closed:
            self._closed = True
            self._f.close()

    def __enter__(self) -> "RawPartitionDevice":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def __repr__(self) -> str:
        mode = "rw" if self.writable else "ro"
        return (
            f"RawPartitionDevice({self.path!r}, offset={self.partition_offset}, "
            f"size={self.size}, {mode})"
        )


def _query_sector_size_win32(kernel32, handle) -> int:
    """Baca bytes-per-sector via IOCTL_DISK_GET_DRIVE_GEOMETRY_EX.

    Disk 4Kn melaporkan 4096; raw I/O harus kelipatan nilai ini. Jika ioctl
    gagal (mis. file image biasa), pakai 512.
    """
    import ctypes
    from ctypes import wintypes

    IOCTL_DISK_GET_DRIVE_GEOMETRY_EX = 0x000700A0
    buffer = ctypes.create_string_buffer(256)
    returned = wintypes.DWORD(0)
    kernel32.DeviceIoControl.argtypes = [
        wintypes.HANDLE,
        wintypes.DWORD,
        wintypes.LPVOID,
        wintypes.DWORD,
        wintypes.LPVOID,
        wintypes.DWORD,
        ctypes.POINTER(wintypes.DWORD),
        wintypes.LPVOID,
    ]
    kernel32.DeviceIoControl.restype = wintypes.BOOL
    ok = kernel32.DeviceIoControl(
        handle,
        IOCTL_DISK_GET_DRIVE_GEOMETRY_EX,
        None,
        0,
        buffer,
        len(buffer),
        ctypes.byref(returned),
        None,
    )
    if ok and returned.value >= 24:
        # DISK_GEOMETRY: Cylinders(8), MediaType(4), TracksPerCylinder(4),
        # SectorsPerTrack(4), BytesPerSector(4) -> offset 20.
        value = int.from_bytes(buffer.raw[20:24], "little")
        if value in (512, 1024, 2048, 4096):
            return value
    return 512


def _query_size_win32(kernel32, handle) -> int:
    """Tanyakan ukuran disk/file ke Windows (GetFileSizeEx atau IOCTL disk)."""
    import ctypes
    from ctypes import wintypes

    size = ctypes.c_longlong(0)
    kernel32.GetFileSizeEx.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(ctypes.c_longlong),
    ]
    kernel32.GetFileSizeEx.restype = wintypes.BOOL
    if kernel32.GetFileSizeEx(handle, ctypes.byref(size)) and size.value > 0:
        return int(size.value)

    # IOCTL_DISK_GET_LENGTH_INFO
    IOCTL_DISK_GET_LENGTH_INFO = 0x0007405C
    length = ctypes.c_longlong(0)
    returned = wintypes.DWORD(0)
    kernel32.DeviceIoControl.argtypes = [
        wintypes.HANDLE,
        wintypes.DWORD,
        wintypes.LPVOID,
        wintypes.DWORD,
        wintypes.LPVOID,
        wintypes.DWORD,
        ctypes.POINTER(wintypes.DWORD),
        wintypes.LPVOID,
    ]
    kernel32.DeviceIoControl.restype = wintypes.BOOL
    ok = kernel32.DeviceIoControl(
        handle,
        IOCTL_DISK_GET_LENGTH_INFO,
        None,
        0,
        ctypes.byref(length),
        ctypes.sizeof(length),
        ctypes.byref(returned),
        None,
    )
    if ok and length.value > 0:
        return int(length.value)
    return 0


def open_device(
    path: str | os.PathLike[str],
    writable: bool = False,
    partition_offset: int = 0,
    partition_size: int = 0,
) -> BlockDevice | RawPartitionDevice:
    """Buka file image atau partisi raw.

    - ``\\\\.\\PhysicalDriveN`` / ``\\\\.\\Harddisk...`` → RawPartitionDevice.
    - File biasa dengan offset/size → BlockDevice yang di-offset (aman untuk
      image disk yang berisi tabel partisi).
    """
    text = os.fspath(path)
    if is_raw_device_path(text):
        return RawPartitionDevice(
            text, partition_offset, partition_size, writable
        )
    return BlockDevice(text, writable, partition_offset, partition_size)
