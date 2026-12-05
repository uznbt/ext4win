"""Resolusi sumber ext4: file image atau partisi Linux asli.

Format spec yang didukung CLI:

- ``D:\\image.ext4``              → file image biasa
- ``part:auto``                   → pilih otomatis partisi ext4 terbesar
- ``part:0:2``                    → disk 0, partisi 2
- ``raw:\\\\.\\PhysicalDrive0:1048576:1073741824`` → device + offset + size
- ``disk:0``                      → seluruh PhysicalDrive0 (offset 0)
- ``\\\\.\\PhysicalDrive0``       → device fisik (offset 0)

Semua offset dalam byte.
"""

from __future__ import annotations

import os
from dataclasses import dataclass

from .device import open_device
from .errors import Ext4Error


class SourceError(Ext4Error):
    """Sumber ext4 tidak bisa di-resolve/dibuka."""


@dataclass(frozen=True)
class Source:
    """Deskripsi sumber ext4 yang siap dibuka."""

    kind: str                 # image | partition | raw | disk
    path: str
    offset: int = 0
    size: int = 0
    disk_number: int | None = None
    partition_number: int | None = None
    label: str = ""

    @property
    def is_physical(self) -> bool:
        """True hanya untuk device fisik Windows (butuh admin + konfirmasi)."""
        from .device import is_raw_device_path

        return is_raw_device_path(self.path)

    @property
    def is_raw(self) -> bool:
        return self.kind in ("partition", "raw", "disk") or self.is_physical

    @property
    def spec(self) -> str:
        if self.kind == "partition" and self.disk_number is not None:
            return f"part:{self.disk_number}:{self.partition_number}"
        if self.kind == "raw":
            return f"raw:{self.path}:{self.offset}:{self.size}"
        if self.kind == "disk":
            return f"disk:{self.disk_number}"
        return self.path

    def open(self, writable: bool = False):
        return open_device(
            self.path,
            writable=writable,
            partition_offset=self.offset,
            partition_size=self.size,
        )

    def describe(self) -> str:
        if self.kind == "partition":
            return (
                f"partisi disk {self.disk_number} nomor {self.partition_number} "
                f"({self.path}, offset {self.offset}, size {self.size})"
            )
        if self.kind in ("raw", "disk"):
            return f"{self.path} offset {self.offset} size {self.size}"
        return self.path


def _parse_part_spec(rest: str, allow_unverified: bool) -> Source:
    from .partition import (
        PartitionError,
        find_ext4_partitions,
        probe_ext4,
        resolve_partition,
    )

    if rest == "auto":
        parts = find_ext4_partitions()
        if not parts:
            raise SourceError(
                "tidak ada partisi ext4 yang terdeteksi. Jalankan sebagai "
                "Administrator dan pastikan disk Linux terpasang."
            )
        part = max(parts, key=lambda p: p.size)
        return Source(
            kind="partition",
            path=part.disk_path,
            offset=part.offset,
            size=part.size,
            disk_number=part.disk_number,
            partition_number=part.partition_number,
            label=part.label,
        )

    pieces = rest.split(":")
    if len(pieces) != 2:
        raise SourceError(
            f"format partisi tidak valid: 'part:{rest}' (pakai part:DISK:PART)"
        )
    try:
        disk_number = int(pieces[0])
        partition_number = int(pieces[1])
    except ValueError as exc:
        raise SourceError(
            f"nomor disk/partisi harus angka: 'part:{rest}'"
        ) from exc

    try:
        part = resolve_partition(disk_number, partition_number)
    except PartitionError as exc:
        raise SourceError(str(exc)) from exc

    ok, error = probe_ext4(part)
    part.verified = ok
    part.error = "" if ok else error
    if not ok and not allow_unverified:
        raise SourceError(
            f"partisi {part.spec} bukan ext4 yang valid: {error}. "
            "Gunakan --allow-unverified hanya jika Anda yakin."
        )
    return Source(
        kind="partition",
        path=part.disk_path,
        offset=part.offset,
        size=part.size,
        disk_number=part.disk_number,
        partition_number=part.partition_number,
        label=part.label,
    )


def parse_source(
    spec: str | os.PathLike[str] | Source | None,
    *,
    allow_unverified: bool = False,
) -> Source:
    """Ubah spec CLI menjadi :class:`Source`."""
    if isinstance(spec, Source):
        return spec
    if spec is None:
        raise SourceError("sumber ext4 tidak diberikan")

    text = os.fspath(spec).strip()
    if not text:
        raise SourceError("sumber ext4 kosong")

    if text.startswith("part:"):
        return _parse_part_spec(text[5:], allow_unverified)

    if text.startswith("raw:"):
        rest = text[4:]
        try:
            path, offset_text, size_text = rest.rsplit(":", 2)
            offset = int(offset_text, 0)
            size = int(size_text, 0)
        except (ValueError, TypeError) as exc:
            raise SourceError(
                "format raw tidak valid (pakai raw:PATH:OFFSET:SIZE)"
            ) from exc
        if not path:
            raise SourceError("path raw kosong")
        if offset < 0 or size <= 0:
            raise SourceError("offset harus >= 0 dan size harus > 0")
        return Source(kind="raw", path=path, offset=offset, size=size)

    if text.startswith("disk:"):
        try:
            number = int(text[5:])
        except ValueError as exc:
            raise SourceError("format disk tidak valid (pakai disk:N)") from exc
        if number < 0:
            raise SourceError("nomor disk negatif")
        return Source(
            kind="disk",
            path=rf"\\.\PhysicalDrive{number}",
            disk_number=number,
        )

    from .device import is_raw_device_path

    if is_raw_device_path(text):
        return Source(kind="raw", path=text)

    path = os.path.abspath(text)
    if not os.path.exists(path):
        raise SourceError(f"file image tidak ditemukan: {path}")
    if os.path.isdir(path):
        raise SourceError(f"path adalah direktori, bukan image: {path}")
    return Source(kind="image", path=path)


def source_from_dict(info: dict) -> Source:
    """Rekonstruksi Source dari record active.json."""
    if "path" in info:
        return Source(
            kind=str(info.get("kind") or "raw"),
            path=str(info["path"]),
            offset=int(info.get("offset") or 0),
            size=int(info.get("size") or 0),
            disk_number=info.get("disk_number"),
            partition_number=info.get("partition_number"),
        )
    if "source" in info:
        return parse_source(info["source"])
    if "image" in info:
        return parse_source(info["image"])
    raise SourceError("record mount tidak memiliki sumber ext4")
