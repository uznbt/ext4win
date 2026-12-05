"""CRC32C (Castagnoli) persis seperti yang dipakai ext4.

Linux memakai `crc32c_le(seed, buf, len)` dengan seed awal ~0 dan **tanpa**
final xor. Implementasi di bawah mengikuti konvensi itu: nilai `crc` yang
diberikan dipakai apa adanya sebagai state, dan hasilnya tidak di-invert.
"""

from __future__ import annotations

POLY = 0x82F63B78  # refleksi dari 0x1EDC6F41


def _build_table() -> tuple[int, ...]:
    table = []
    for i in range(256):
        crc = i
        for _ in range(8):
            crc = (crc >> 1) ^ (POLY if (crc & 1) else 0)
        table.append(crc & 0xFFFFFFFF)
    return tuple(table)


_TABLE = _build_table()

# Alias agar terbaca di kode pemanggil.
CRC32C_INIT = 0xFFFFFFFF


def crc32c(data: bytes | bytearray | memoryview, crc: int = CRC32C_INIT) -> int:
    """Hitung crc32c dari `data`, melanjutkan dari state `crc`."""
    table = _TABLE
    for b in data:
        crc = (crc >> 8) ^ table[(crc ^ b) & 0xFF]
    return crc & 0xFFFFFFFF


def crc32c_zeroed(buf: bytes, offset: int, length: int, crc: int = CRC32C_INIT) -> int:
    """Hitung crc32c dengan `length` byte pada `offset` dianggap nol.

    Dipakai untuk checksum yang disimpan di tengah struktur (field checksum
    harus dianggap nol saat menghitung).
    """
    crc = crc32c(buf[:offset], crc)
    crc = crc32c(b"\x00" * length, crc)
    return crc32c(buf[offset + length :], crc)
