"""Resolve spec sumber ext4 untuk installer broker.

Dijalankan sebagai Administrator oleh install-broker.ps1. Output satu baris:

    device|offset|size|disk|part|auto

``disk``/``part`` bernilai -1 jika tidak tersedia. ``auto`` bernilai 1 jika
spec aslinya ``part:auto``.
"""

from __future__ import annotations

import sys

from ext4ref.source import SourceError, parse_source


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print("pemakaian: resolve_source.py <spec>", file=sys.stderr)
        return 2

    spec = argv[1].strip()
    try:
        src = parse_source(spec)
    except (SourceError, OSError) as exc:
        print(f"gagal resolve '{spec}': {exc}", file=sys.stderr)
        return 1

    if not src.is_physical:
        print(f"'{spec}' bukan device fisik; broker hanya untuk partisi/raw", file=sys.stderr)
        return 1
    if src.size <= 0:
        print(
            f"'{spec}' tidak memiliki ukuran partisi. Gunakan part:DISK:PART "
            "atau raw:PATH:OFFSET:SIZE.",
            file=sys.stderr,
        )
        return 1

    disk = src.disk_number if src.disk_number is not None else -1
    part = src.partition_number if src.partition_number is not None else -1
    auto = 1 if spec.lower() == "part:auto" else 0
    print(f"{src.path}|{src.offset}|{src.size}|{disk}|{part}|{auto}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
