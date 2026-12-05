"""Deteksi partisi Linux (ext4) di Windows.

Menggunakan PowerShell ``Get-Partition`` untuk menemukan partisi dengan
GUID tipe Linux filesystem (GPT) atau tipe MBR 0x83, lalu memverifikasi
magic ext4 (0xEF53) dengan membaca superblock secara langsung.

Membaca/menulis partisi fisik membutuhkan hak Administrator.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
from dataclasses import dataclass


# GUID tipe partisi Linux filesystem (GPT)
LINUX_FS_GUID = "{0fc63daf-8483-4772-8e79-3d69d8477de4}"
# GUID tipe partisi Linux swap
LINUX_SWAP_GUID = "{0657fd6d-a4ab-43c4-84e5-0933c84b4f4f}"
# GUID tipe partisi Linux home
LINUX_HOME_GUID = "{933ac7e1-2eb4-4f13-b844-0e14e2aef915}"
# GUID tipe partisi Linux LVM / RAID (bukan ext4, tapi sering ada di disk Linux)
LINUX_LVM_GUID = "{e6d6d379-f507-44c2-a23c-238f2a3df928}"
LINUX_RAID_GUID = "{a19d880f-05fc-4d3b-a006-743f0f84911e}"
# GUID root Linux (x86, x86-64, ARM32, ARM64) dan server data
LINUX_ROOT_X86_GUID = "{44479540-f297-41b2-9af7-d131d5f0458a}"
LINUX_ROOT_X64_GUID = "{4f68bce3-e8cd-4db1-96e7-fbcaf984b709}"
LINUX_ROOT_ARM_GUID = "{69dad710-2ce4-4e3c-b16c-21a1d49abed3}"
LINUX_ROOT_ARM64_GUID = "{b921b045-1df0-41c3-af44-4c6f280d3fae}"
LINUX_SERVER_DATA_GUID = "{3b8f8425-20e0-4f3b-907f-1a25a76f98e8}"
# dm-crypt / LUKS (bukan ext4 langsung, tapi menandai partisi Linux)
LINUX_DM_CRYPT_GUID = "{7ffec5c9-2d00-49b7-8941-3ea10a5586b7}"
LINUX_LUKS_GUID = "{ca7d7ccb-63ed-4c53-861c-1742536059cc}"
# /boot (XBOOTLDR) dan extended boot loader
LINUX_XBOOTLDR_GUID = "{bc13c2ff-59e6-4262-a352-b275fd6f7172}"

_LINUX_GUIDS = {
    LINUX_FS_GUID,
    LINUX_SWAP_GUID,
    LINUX_HOME_GUID,
    LINUX_LVM_GUID,
    LINUX_RAID_GUID,
    LINUX_ROOT_X86_GUID,
    LINUX_ROOT_X64_GUID,
    LINUX_ROOT_ARM_GUID,
    LINUX_ROOT_ARM64_GUID,
    LINUX_SERVER_DATA_GUID,
    LINUX_DM_CRYPT_GUID,
    LINUX_LUKS_GUID,
    LINUX_XBOOTLDR_GUID,
}
_MBR_LINUX = 0x83
_MBR_EXTENDED = {0x05, 0x0F, 0x85, 0x15, 0x1F, 0x91, 0x9B, 0xC5, 0xCF, 0xD5}



class PartitionError(Exception):
    """Gagal menemukan/membuka partisi Linux."""


@dataclass(frozen=True)
class MountedVolume:
    """Volume Windows yang masih ter-mount pada sebuah disk."""

    disk_number: int
    partition_number: int
    drive_letter: str
    access_paths: str
    size: int
    label: str = ""

    def __str__(self) -> str:
        name = self.drive_letter or self.access_paths or f"partisi {self.partition_number}"
        extra = f" ({self.label})" if self.label else ""
        return f"{name}{extra}"


@dataclass
class LinuxPartition:
    """Informasi satu partisi Linux yang ditemukan."""

    disk_number: int
    partition_number: int
    offset: int       # byte offset dari awal disk
    size: int         # ukuran partisi dalam byte
    gpt_type: str
    disk_path: str    # e.g. \\.\PhysicalDrive0
    label: str = ""
    verified: bool = False
    error: str = ""

    @property
    def size_gb(self) -> float:
        return self.size / (1024 ** 3)

    @property
    def spec(self) -> str:
        """Spec sumber yang bisa dipakai CLI, mis. ``part:0:2``."""
        return f"part:{self.disk_number}:{self.partition_number}"

    def __str__(self) -> str:
        label = f" ({self.label})" if self.label else ""
        return (
            f"Disk {self.disk_number}, Partisi {self.partition_number}{label}: "
            f"{self.size_gb:.1f} GB @ offset {self.offset}"
        )


@dataclass(frozen=True)
class PartitionTableEntry:
    """Satu entri tabel partisi MBR/GPT (belum diverifikasi ext4)."""

    disk_number: int
    partition_number: int
    offset: int
    size: int
    type_id: str
    label: str = ""


def is_linux_type(type_id: str) -> bool:
    """True jika tipe partisi menandakan Linux (GPT GUID atau MBR 0x83)."""
    text = (type_id or "").strip().lower()
    if text.startswith("mbr:"):
        try:
            return int(text[4:], 16) == _MBR_LINUX
        except ValueError:
            return False
    return text in _LINUX_GUIDS


def _guid_from_bytes(raw: bytes) -> str:
    """Ubah 16 byte GUID GPT (mixed-endian) menjadi string standar."""
    if len(raw) < 16 or not any(raw):
        return ""
    d1 = int.from_bytes(raw[0:4], "little")
    d2 = int.from_bytes(raw[4:6], "little")
    d3 = int.from_bytes(raw[6:8], "little")
    tail = raw[8:16].hex()
    return f"{{{d1:08x}-{d2:04x}-{d3:04x}-{tail[:4]}-{tail[4:]}}}"


def _mbr_entry(
    sector: bytes,
    index: int,
    base_lba: int,
    partition_number: int,
    disk_number: int,
    sector_size: int,
) -> PartitionTableEntry | None:
    """Parse satu entri MBR/EBR pada ``sector`` (16 byte di 446+16*index)."""
    offset = 446 + index * 16
    if len(sector) < offset + 16:
        return None
    part_type = sector[offset + 4]
    start_lba = int.from_bytes(sector[offset + 8 : offset + 12], "little")
    sectors = int.from_bytes(sector[offset + 12 : offset + 16], "little")
    if part_type == 0 or sectors == 0:
        return None
    return PartitionTableEntry(
        disk_number=disk_number,
        partition_number=partition_number,
        offset=(base_lba + start_lba) * sector_size,
        size=sectors * sector_size,
        type_id=f"mbr:0x{part_type:02x}",
    )


def _read_extended_chain(
    dev,
    extended_start: int,
    disk_number: int,
    sector_size: int,
) -> list[PartitionTableEntry]:
    """Ikuti rantai EBR dan kembalikan partisi logis (nomor 5+)."""
    entries: list[PartitionTableEntry] = []
    current = extended_start
    number = 5
    visited: set[int] = set()

    while current not in visited and len(visited) < 128:
        visited.add(current)
        try:
            sector = dev.read(current * sector_size, sector_size)
        except (OSError, ValueError):
            break
        if len(sector) < 512 or sector[510:512] != b"\x55\xaa":
            break

        # Entri pertama: partisi logis, start relatif terhadap EBR ini.
        logical = _mbr_entry(
            sector, 0, current, number, disk_number, sector_size
        )
        if logical is not None:
            entries.append(logical)
            number += 1

        # Entri kedua: EBR berikutnya, start relatif terhadap awal extended.
        next_type = sector[446 + 16 + 4]
        next_start = int.from_bytes(sector[446 + 16 + 8 : 446 + 16 + 12], "little")
        next_count = int.from_bytes(
            sector[446 + 16 + 12 : 446 + 16 + 16], "little"
        )
        if next_type in _MBR_EXTENDED and next_count:
            current = extended_start + next_start
        else:
            break

    return entries


def _read_gpt(
    dev,
    disk_number: int,
    sector_size: int,
) -> list[PartitionTableEntry]:
    """Parse GPT header + entry array dari device."""
    header = dev.read(sector_size, sector_size)
    if len(header) < 92 or header[:8] != b"EFI PART":
        return []

    entry_lba = int.from_bytes(header[72:80], "little")
    entry_count = int.from_bytes(header[80:84], "little")
    entry_size = int.from_bytes(header[84:88], "little")
    if not (128 <= entry_size <= 4096) or not (0 < entry_count <= 4096):
        return []

    table_size = entry_count * entry_size
    try:
        table = dev.read(entry_lba * sector_size, table_size)
    except (OSError, ValueError):
        return []
    if len(table) < table_size:
        return []

    entries: list[PartitionTableEntry] = []
    for index in range(entry_count):
        raw = table[index * entry_size : (index + 1) * entry_size]
        type_id = _guid_from_bytes(raw[:16])
        if not type_id:
            continue
        first_lba = int.from_bytes(raw[32:40], "little")
        last_lba = int.from_bytes(raw[40:48], "little")
        if last_lba < first_lba:
            continue
        name = ""
        if entry_size >= 128:
            name = (
                raw[56:128]
                .decode("utf-16le", errors="ignore")
                .split("\x00", 1)[0]
                .strip()
            )
        entries.append(
            PartitionTableEntry(
                disk_number=disk_number,
                partition_number=index + 1,
                offset=first_lba * sector_size,
                size=(last_lba - first_lba + 1) * sector_size,
                type_id=type_id,
                label=name,
            )
        )
    return entries


def read_partition_table(
    disk_path: str,
    disk_number: int | None = None,
) -> list[PartitionTableEntry]:
    """Baca tabel partisi langsung dari disk/image (MBR, EBR, atau GPT).

    Tidak bergantung pada PowerShell. Pada Windows, membuka
    ``\\\\.\\PhysicalDriveN`` membutuhkan Administrator.
    """
    from .device import RawPartitionDevice, physical_drive_number

    if disk_number is None:
        number = physical_drive_number(disk_path)
        disk_number = 0 if number is None else number

    dev = RawPartitionDevice(disk_path, 0, 0, writable=False)
    try:
        sector_size = getattr(dev, "sector_size", 512)
        mbr = dev.read(0, max(512, sector_size))
        if len(mbr) < 512 or mbr[510:512] != b"\x55\xaa":
            return []

        primary_types = [mbr[446 + i * 16 + 4] for i in range(4)]
        if 0xEE in primary_types:
            return _read_gpt(dev, disk_number, sector_size)

        entries: list[PartitionTableEntry] = []
        extended: list[int] = []
        for index in range(4):
            part_type = primary_types[index]
            if part_type in _MBR_EXTENDED:
                start = int.from_bytes(
                    mbr[446 + index * 16 + 8 : 446 + index * 16 + 12],
                    "little",
                )
                if start:
                    extended.append(start)
                continue
            entry = _mbr_entry(
                mbr, index, 0, index + 1, disk_number, sector_size
            )
            if entry is not None:
                entries.append(entry)

        for extended_start in extended:
            entries.extend(
                _read_extended_chain(
                    dev, extended_start, disk_number, sector_size
                )
            )
        return entries
    finally:
        dev.close()


def list_physical_disks(max_disks: int = 32) -> list[int]:
    """Daftar nomor ``PhysicalDriveN`` yang ada (butuh admin untuk dibaca).

    Enumerasi memakai WMI ``Win32_DiskDrive`` agar tidak membuka disk yang
    tidak ada / card reader kosong (open bisa menggantung). Fallback: probe
    nomor 0..max_disks-1.
    """
    if sys.platform != "win32":
        return []

    script = r"""
$ErrorActionPreference = 'SilentlyContinue'
Get-CimInstance Win32_DiskDrive |
    Where-Object { $_.MediaLoaded -ne $false -and $_.Size -gt 0 } |
    Sort-Object Index |
    ForEach-Object { [int]$_.Index } |
    ConvertTo-Json -Compress
"""
    output = _powershell_raw(script, timeout=15)
    if output:
        try:
            data = json.loads(output)
        except json.JSONDecodeError:
            data = None
        if isinstance(data, int):
            data = [data]
        if isinstance(data, list):
            numbers = []
            for item in data:
                try:
                    number = int(item)
                except (TypeError, ValueError):
                    continue
                if 0 <= number < max_disks and number not in numbers:
                    numbers.append(number)
            if numbers:
                return numbers

    from .device import RawPartitionDevice

    found: list[int] = []
    for number in range(max_disks):
        path = rf"\\.\PhysicalDrive{number}"
        try:
            dev = RawPartitionDevice(path, 0, 512, writable=False)
        except (OSError, ValueError):
            continue
        else:
            dev.close()
            found.append(number)
    return found


def _powershell_raw(script: str, attempts: int = 1, timeout: int = 20) -> str:
    """Jalankan PowerShell dan kembalikan stdout mentah (string kosong jika gagal)."""
    if sys.platform != "win32":
        return ""

    creationflags = 0x08000000  # CREATE_NO_WINDOW
    for attempt in range(max(1, attempts)):
        try:
            result = subprocess.run(
                ["powershell", "-NoProfile", "-NonInteractive", "-Command", script],
                capture_output=True,
                text=True,
                timeout=timeout,
                creationflags=creationflags,
            )
        except (subprocess.TimeoutExpired, FileNotFoundError, OSError):
            result = None
        if result is not None and result.returncode == 0:
            output = (result.stdout or "").strip()
            if output and output != "null":
                return output
        if attempt + 1 < attempts:
            import time

            time.sleep(0.25)
    return ""


def _powershell_json(script: str, attempts: int = 1) -> list[dict]:
    """Jalankan PowerShell dan parse JSON array/objek hasilnya.

    ``Get-Partition`` kadang mengembalikan output kosong pada pemanggilan
    pertama ketika storage service baru bangun; ``attempts`` memberi retry
    singkat untuk kasus itu.
    """
    output = _powershell_raw(script, attempts)
    if not output:
        return []
    try:
        data = json.loads(output)
    except json.JSONDecodeError:
        return []
    if isinstance(data, dict):
        data = [data]
    if not isinstance(data, list):
        return []
    return [item for item in data if isinstance(item, dict)]


def mounted_volumes_on_disk(disk_number: int) -> list[MountedVolume]:
    """Daftar volume Windows yang masih ter-mount pada disk tertentu.

    Windows biasanya menolak menulis ke ``\\\\.\\PhysicalDriveN`` selama ada
    volume ter-mount di disk yang sama. Fungsi ini dipakai untuk memberi
    peringatan sebelum operasi tulis.
    """
    if sys.platform != "win32" or disk_number < 0:
        return []

    script = f"""
$ErrorActionPreference = 'SilentlyContinue'
$result = @()
Get-Partition -DiskNumber {int(disk_number)} | ForEach-Object {{
    $letter = ''
    if ($_.DriveLetter) {{ $letter = "$($_.DriveLetter):" }}
    $paths = ''
    if ($_.AccessPaths) {{ $paths = ($_.AccessPaths -join ';') }}
    if ($letter -or $paths) {{
        $result += @{{
            DiskNumber = [int]$_.DiskNumber
            PartitionNumber = [int]$_.PartitionNumber
            DriveLetter = $letter
            AccessPaths = $paths
            Size = [int64]$_.Size
        }}
    }}
}}
$result | ConvertTo-Json -Compress
"""
    volumes: list[MountedVolume] = []
    for item in _powershell_json(script, attempts=2):
        try:
            drive_letter = str(item.get("DriveLetter") or "")
            access_paths = str(item.get("AccessPaths") or "")
            if not drive_letter and not access_paths:
                continue
            volumes.append(
                MountedVolume(
                    disk_number=int(item.get("DiskNumber") or disk_number),
                    partition_number=int(item["PartitionNumber"]),
                    drive_letter=drive_letter,
                    access_paths=access_paths,
                    size=int(item.get("Size") or 0),
                    label=str(item.get("Label") or ""),
                )
            )
        except (KeyError, TypeError, ValueError):
            continue
    return volumes


def _entry_to_partition(entry: PartitionTableEntry, disk_path: str) -> LinuxPartition:
    return LinuxPartition(
        disk_number=entry.disk_number,
        partition_number=entry.partition_number,
        offset=entry.offset,
        size=entry.size,
        gpt_type=entry.type_id,
        disk_path=disk_path,
        label=entry.label,
    )


def _detect_via_powershell() -> list[LinuxPartition]:
    """Fallback: daftar semua partisi lewat ``Get-Partition``."""
    if sys.platform != "win32":
        return []

    ps_script = r"""
$ErrorActionPreference = 'SilentlyContinue'
$results = @()
Get-Partition | ForEach-Object {
    $gpt = ''
    if ($_.GptType) { $gpt = $_.GptType.ToLower() }
    $mbr = 0
    if ($_.MbrType) { $mbr = [int]$_.MbrType }
    $results += @{
        DiskNumber = [int]$_.DiskNumber
        PartitionNumber = [int]$_.PartitionNumber
        Offset = [int64]$_.Offset
        Size = [int64]$_.Size
        GptType = $gpt
        MbrType = $mbr
    }
}
$results | ConvertTo-Json -Compress
"""

    partitions: list[LinuxPartition] = []
    for item in _powershell_json(ps_script, attempts=2):
        try:
            disk = int(item["DiskNumber"])
            part = int(item["PartitionNumber"])
            offset = int(item["Offset"])
            size = int(item["Size"])
        except (KeyError, TypeError, ValueError):
            continue
        gpt = str(item.get("GptType") or "").lower()
        mbr = int(item.get("MbrType") or 0)
        type_id = gpt or f"mbr:0x{mbr:02x}"
        label = ""
        if not gpt and mbr:
            label = f"MBR 0x{mbr:02X}"
        partitions.append(
            LinuxPartition(
                disk_number=disk,
                partition_number=part,
                offset=offset,
                size=size,
                gpt_type=type_id,
                disk_path=rf"\\.\PhysicalDrive{disk}",
                label=label,
            )
        )
    return partitions


def detect_partitions() -> list[LinuxPartition]:
    """Deteksi semua partisi pada semua disk.

    Prioritas: baca langsung tabel MBR/EBR/GPT dari ``\\\\.\\PhysicalDriveN``
    (butuh Administrator). Jika tidak ada disk yang bisa dibuka, fallback ke
    PowerShell ``Get-Partition``. Verifikasi ext4 tetap dilakukan terpisah
    oleh :func:`probe_ext4`.
    """
    if sys.platform != "win32":
        return []

    direct: list[LinuxPartition] = []
    opened = 0
    for disk_number in list_physical_disks():
        path = rf"\\.\PhysicalDrive{disk_number}"
        try:
            table = read_partition_table(path, disk_number)
        except (OSError, ValueError):
            continue
        opened += 1
        direct.extend(_entry_to_partition(entry, path) for entry in table)

    if opened:
        return direct
    return _detect_via_powershell()


def detect_linux_partitions() -> list[LinuxPartition]:
    """Deteksi partisi bertipe Linux (belum tentu ext4)."""
    return [part for part in detect_partitions() if is_linux_type(part.gpt_type)]


def probe_ext4(part: LinuxPartition) -> tuple[bool, str]:
    """Cek signature ext4 dan kembalikan (valid, pesan_error)."""
    try:
        from .device import RawPartitionDevice

        probe_size = 2048
        if part.size and part.size < probe_size:
            probe_size = part.size
        dev = RawPartitionDevice(
            part.disk_path, part.offset, probe_size, writable=False
        )
        try:
            # Superblock ext4 ada di offset 1024; magic di 0x38 (0xEF53).
            sb_data = dev.read(1024, 1024)
            magic = int.from_bytes(sb_data[0x38:0x3A], "little")
            if magic != 0xEF53:
                return False, f"magic 0x{magic:04X} (bukan ext4)"
            log_bs = int.from_bytes(sb_data[0x18:0x1C], "little")
            if log_bs > 6:
                return False, f"block size tidak valid (log={log_bs})"
            return True, ""
        finally:
            dev.close()
    except PermissionError as exc:
        return False, f"akses ditolak: {exc}"
    except (OSError, IOError) as exc:
        return False, f"I/O error: {exc}"


def probe_ext4_signature(
    disk_path: str, partition_offset: int, partition_size: int = 0
) -> bool:
    """Cek apakah partisi memiliki signature ext4 (magic 0xEF53)."""
    part = LinuxPartition(
        disk_number=-1,
        partition_number=-1,
        offset=partition_offset,
        size=partition_size,
        gpt_type="",
        disk_path=disk_path,
    )
    ok, _ = probe_ext4(part)
    return ok


def find_ext4_partitions(include_unverified: bool = False) -> list[LinuxPartition]:
    """Temukan partisi ext4 (verifikasi magic 0xEF53).

    Semua partisi diprobe, bukan hanya yang bertipe Linux, karena ext4 bisa
    berada pada partisi yang tipe GPT/MBR-nya tidak standar (mis. hasil clone
    atau image restore).

    Args:
        include_unverified: jika True, partisi bertipe Linux yang gagal
            diverifikasi tetap dikembalikan dengan ``verified=False`` dan
            ``error`` terisi. Partisi Windows yang bukan ext4 tidak ikut
            ditampilkan.
    """
    result: list[LinuxPartition] = []
    for part in detect_partitions():
        ok, error = probe_ext4(part)
        part.verified = ok
        part.error = "" if ok else error
        if ok or (include_unverified and is_linux_type(part.gpt_type)):
            result.append(part)
    return result


def resolve_partition(
    disk_number: int, partition_number: int, require_ext4: bool = False
) -> LinuxPartition:
    """Cari satu partisi berdasarkan nomor disk/partisi."""
    for part in detect_partitions():
        if (
            part.disk_number == disk_number
            and part.partition_number == partition_number
        ):
            if require_ext4:
                ok, error = probe_ext4(part)
                part.verified = ok
                part.error = "" if ok else error
                if not ok:
                    raise PartitionError(
                        f"partisi {part.spec} bukan ext4 yang valid: {error}"
                    )
            return part
    raise PartitionError(
        f"partisi disk {disk_number} nomor {partition_number} tidak ditemukan. "
        "Jalankan sebagai Administrator agar tabel partisi bisa dibaca."
    )


def select_partition_interactive(
    partitions: list[LinuxPartition],
) -> LinuxPartition | None:
    """Tampilkan daftar partisi dan minta user memilih secara interaktif."""
    if not partitions:
        print("Tidak ada partisi Linux yang ditemukan.")
        return None

    print("\nPartisi Linux yang ditemukan:")
    print("-" * 70)
    for i, part in enumerate(partitions, 1):
        status = "ext4" if part.verified else (part.error or "belum diverifikasi")
        print(f"  [{i}] {part.spec}")
        print(f"      Ukuran: {part.size_gb:.1f} GB")
        print(f"      Offset: {part.offset}")
        print(f"      Device: {part.disk_path} ({status})")
    print("-" * 70)

    if len(partitions) == 1:
        print("Hanya 1 partisi ditemukan, menggunakan otomatis.")
        return partitions[0]

    while True:
        try:
            choice = input(f"Pilih partisi [1-{len(partitions)}]: ").strip()
            idx = int(choice) - 1
            if 0 <= idx < len(partitions):
                return partitions[idx]
            print(f"Pilihan tidak valid. Masukkan angka 1-{len(partitions)}.")
        except (ValueError, EOFError):
            return None
