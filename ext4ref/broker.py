"""Client broker raw-disk untuk ext4ref.

Broker adalah Windows service yang berjalan sebagai SYSTEM dan membuka raw
disk. Client user biasa mengirim baca/tulis lewat named pipe. Hanya device,
offset, dan size yang tercantum di ``broker.ini`` yang diizinkan.

Modul ini menyediakan:

- :func:`load_broker_config` / :class:`BrokerConfig`
- :func:`resolve_broker_source` — resolve ``part:0:4`` tanpa membuka raw disk
- :class:`BrokerPartitionDevice` — device drop-in untuk :class:`Ext4FS`
- :func:`open_broker_device`
"""

from __future__ import annotations

import os
import struct
import threading
import time
from dataclasses import dataclass
from pathlib import Path

from .errors import Ext4Error
from .source import Source, SourceError, parse_source

MAGIC = b"E4BR"
VERSION = 1
OP_HELLO = 1
OP_READ = 2
OP_WRITE = 3
OP_FLUSH = 4
MAX_CHUNK = 1024 * 1024
DEFAULT_PIPE = "ext4win-broker"


class BrokerError(Ext4Error):
    """Broker tidak tersedia, config tidak valid, atau request ditolak."""


def _is_pipe_busy(exc: OSError) -> bool:
    winerror = getattr(exc, "winerror", None)
    if winerror in (2, 87, 231):  # FILE_NOT_FOUND, INVALID_PARAMETER, PIPE_BUSY
        return True
    return exc.errno in (2, 22, 231)


@dataclass(frozen=True)
class BrokerAllow:
    device: str
    offset: int
    size: int
    disk_number: int = -1
    partition_number: int = -1
    auto: bool = False

    def describe(self) -> str:
        disk = self.disk_number if self.disk_number >= 0 else "?"
        part = self.partition_number if self.partition_number >= 0 else "?"
        auto = " auto" if self.auto else ""
        return (
            f"{self.device} offset={self.offset} size={self.size} "
            f"(disk {disk} part {part}{auto})"
        )


@dataclass(frozen=True)
class BrokerConfig:
    path: str
    pipe_name: str
    user_sid: str
    allowed: tuple[BrokerAllow, ...]


def default_config_path() -> Path:
    override = os.environ.get("EXT4WIN_BROKER_CONFIG")
    if override:
        return Path(override)
    program_data = os.environ.get("PROGRAMDATA", r"C:\ProgramData")
    return Path(program_data) / "ext4win" / "broker.ini"


def _parse_allow(value: str) -> BrokerAllow | None:
    parts = [part.strip() for part in value.split("|")]
    if len(parts) < 3:
        return None
    try:
        offset = int(parts[1], 0)
        size = int(parts[2], 0)
    except ValueError:
        return None
    if not parts[0] or offset < 0 or size <= 0:
        return None
    disk = int(parts[3]) if len(parts) > 3 and parts[3].lstrip("-").isdigit() else -1
    part = int(parts[4]) if len(parts) > 4 and parts[4].lstrip("-").isdigit() else -1
    auto = len(parts) > 5 and parts[5].lower() in ("1", "true", "yes")
    return BrokerAllow(
        device=parts[0],
        offset=offset,
        size=size,
        disk_number=disk,
        partition_number=part,
        auto=auto,
    )


def load_broker_config(path: str | os.PathLike[str] | None = None) -> BrokerConfig:
    config_path = Path(path) if path is not None else default_config_path()
    if not config_path.exists():
        raise BrokerError(
            f"config broker tidak ditemukan: {config_path}. "
            "Jalankan broker\\install-broker.ps1 sebagai Administrator sekali, "
            "lalu ulangi dengan --broker."
        )

    pipe_name = DEFAULT_PIPE
    user_sid = ""
    allowed: list[BrokerAllow] = []
    try:
        lines = config_path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError as exc:
        raise BrokerError(f"gagal membaca config broker: {exc}") from exc

    for raw_line in lines:
        line = raw_line.strip()
        if not line or line.startswith("#") or line.startswith(";"):
            continue
        if "=" not in line:
            continue
        key, value = line.split("=", 1)
        key = key.strip().lower()
        value = value.strip()
        if key == "pipe" and value:
            pipe_name = value
        elif key == "user_sid":
            user_sid = value
        elif key == "allow":
            entry = _parse_allow(value)
            if entry is not None:
                allowed.append(entry)

    if not allowed:
        raise BrokerError(
            f"config broker tidak memiliki entri allow yang valid: {config_path}"
        )
    return BrokerConfig(
        path=str(config_path),
        pipe_name=pipe_name,
        user_sid=user_sid,
        allowed=tuple(allowed),
    )


def _allowed_summary(config: BrokerConfig) -> str:
    return "; ".join(entry.describe() for entry in config.allowed)


def _find_for_part(
    config: BrokerConfig, disk_number: int, partition_number: int
) -> BrokerAllow:
    for entry in config.allowed:
        if (
            entry.disk_number == disk_number
            and entry.partition_number == partition_number
        ):
            return entry
    raise BrokerError(
        f"part:{disk_number}:{partition_number} tidak diizinkan broker. "
        f"Entri yang ada: {_allowed_summary(config)}. "
        "Jalankan ulang installer dengan -Source part:"
        f"{disk_number}:{partition_number}."
    )


def _find_for_raw(
    config: BrokerConfig, device: str, offset: int, size: int
) -> BrokerAllow:
    for entry in config.allowed:
        if (
            entry.device.lower() == device.lower()
            and entry.offset == offset
            and entry.size == size
        ):
            return entry
    raise BrokerError(
        f"raw:{device}:{offset}:{size} tidak diizinkan broker. "
        f"Entri yang ada: {_allowed_summary(config)}. "
        "Jalankan ulang installer dengan -Source yang sesuai."
    )


def _find_for_disk(config: BrokerConfig, disk_number: int) -> BrokerAllow:
    wanted = rf"\\.\PhysicalDrive{disk_number}".lower()
    for entry in config.allowed:
        if entry.device.lower() == wanted and entry.offset == 0 and entry.size > 0:
            return entry
    raise BrokerError(
        f"disk:{disk_number} tidak diizinkan broker. "
        f"Entri yang ada: {_allowed_summary(config)}. "
        "Broker hanya mengizinkan partisi/raw yang didaftarkan installer."
    )


def _looks_like_image(spec: str) -> bool:
    text = spec.strip()
    if not text:
        return False
    if text.startswith(("part:", "raw:", "disk:")):
        return False
    if text.lower().startswith(("\\\\.\\physicaldrive", "\\\\.\\harddisk")):
        return False
    return True


def resolve_broker_source(
    spec: str | os.PathLike[str] | Source | None,
    *,
    config_path: str | os.PathLike[str] | None = None,
    allow_unverified: bool = False,
) -> Source:
    """Resolve spec memakai config broker, tanpa membuka raw disk.

    ``part:auto`` memakai entri yang ditandai ``auto=1`` saat instalasi.
    ``part:DISK:PART`` dan ``raw:...`` harus cocok dengan entri ``allow``.
    File image tetap memakai :func:`parse_source` biasa (tidak butuh broker).
    """
    if isinstance(spec, Source):
        return spec
    if spec is None:
        raise SourceError("sumber ext4 tidak diberikan")

    text = os.fspath(spec).strip()
    if not text:
        raise SourceError("sumber ext4 kosong")

    if _looks_like_image(text):
        return parse_source(text, allow_unverified=allow_unverified)

    config = load_broker_config(config_path)

    if text.lower() == "part:auto":
        for entry in config.allowed:
            if entry.auto:
                return _source_from_allow(entry)
        raise BrokerError(
            "part:auto tidak tersedia di broker (installer tidak memakai "
            f"part:auto). Entri yang ada: {_allowed_summary(config)}"
        )

    if text.startswith("part:"):
        rest = text[5:]
        pieces = rest.split(":")
        if len(pieces) != 2:
            raise SourceError(
                f"format partisi tidak valid: '{text}' (pakai part:DISK:PART)"
            )
        try:
            disk_number = int(pieces[0])
            partition_number = int(pieces[1])
        except ValueError as exc:
            raise SourceError(f"nomor disk/partisi harus angka: '{text}'") from exc
        return _source_from_allow(
            _find_for_part(config, disk_number, partition_number)
        )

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
        if not path or offset < 0 or size <= 0:
            raise SourceError("path/offset/size raw tidak valid")
        return _source_from_allow(
            _find_for_raw(config, path, offset, size), kind="raw"
        )

    if text.startswith("disk:"):
        try:
            disk_number = int(text[5:])
        except ValueError as exc:
            raise SourceError("format disk tidak valid (pakai disk:N)") from exc
        return _source_from_allow(
            _find_for_disk(config, disk_number), kind="disk"
        )

    # Raw device path (\\\\.\\PhysicalDriveN) untuk seluruh disk.
    lowered = text.lower()
    if lowered.startswith(("\\\\.\\physicaldrive", "\\\\.\\harddisk")):
        for entry in config.allowed:
            if entry.device.lower() == lowered and entry.offset == 0:
                return _source_from_allow(entry)
        raise BrokerError(
            f"{text} tidak diizinkan broker. Entri yang ada: {_allowed_summary(config)}"
        )

    return parse_source(text, allow_unverified=allow_unverified)


def _source_from_allow(entry: BrokerAllow, kind: str | None = None) -> Source:
    disk = entry.disk_number if entry.disk_number >= 0 else None
    part = entry.partition_number if entry.partition_number >= 0 else None
    if kind is None:
        kind = "partition" if disk is not None and part is not None else "raw"
    return Source(
        kind=kind,
        path=entry.device,
        offset=entry.offset,
        size=entry.size,
        disk_number=disk,
        partition_number=part,
    )


def _find_matching_entry(
    config: BrokerConfig, source: Source
) -> BrokerAllow:
    for entry in config.allowed:
        if (
            entry.device.lower() == source.path.lower()
            and entry.offset == source.offset
            and entry.size == source.size
        ):
            return entry
    raise BrokerError(
        f"sumber {source.describe()} tidak diizinkan broker. "
        f"Entri yang ada: {_allowed_summary(config)}"
    )


class BrokerPartitionDevice:
    """Device block yang membaca/menulis lewat broker service."""

    def __init__(
        self,
        device_path: str,
        partition_offset: int,
        partition_size: int,
        writable: bool = False,
        pipe_name: str | None = None,
    ) -> None:
        self.path = device_path
        self.partition_offset = int(partition_offset)
        self.size = int(partition_size)
        self.writable = writable
        self._closed = False
        self._f = None
        self.sector_size = 512
        self.max_chunk = MAX_CHUNK
        # Protokol pipe bersifat sinkron: satu request harus selesai sebelum
        # request berikutnya. WinFsp memanggil callback dari beberapa thread,
        # jadi semua transaksi I/O wajib diserialisasi agar request/response
        # tidak tercampur (yang menyebabkan deadlock).
        self._io_lock = threading.Lock()

        if self.partition_offset < 0 or self.size <= 0:
            raise ValueError("offset/size partisi tidak valid")

        if pipe_name is None:
            pipe_name = load_broker_config().pipe_name
        self.pipe_name = pipe_name
        self._connect()

    # ------------------------------------------------------------------ pipe

    def _connect(self) -> None:
        pipe_path = rf"\\.\pipe\{self.pipe_name}"
        deadline = time.monotonic() + 5.0
        while True:
            try:
                self._f = open(pipe_path, "r+b", buffering=0)
                break
            except OSError as exc:
                # Service membuat ulang instance pipe setelah client selesai.
                # Saat beberapa CLI berjalan bersamaan, CreateFile bisa
                # sesaat gagal dengan ERROR_PIPE_BUSY/FILE_NOT_FOUND.
                if not _is_pipe_busy(exc) or time.monotonic() >= deadline:
                    raise BrokerError(
                        f"tidak bisa terhubung ke broker '{self.pipe_name}': {exc}. "
                        "Pastikan service ext4win-broker berjalan; install sekali "
                        "dengan broker\\install-broker.ps1."
                    ) from exc
                time.sleep(0.05)
        self._handshake()

    def _handshake(self) -> None:
        path_bytes = self.path.encode("utf-8")
        header = struct.pack(
            "<4sHHIQQB",
            MAGIC,
            VERSION,
            OP_HELLO,
            len(path_bytes),
            self.partition_offset,
            self.size,
            1 if self.writable else 0,
        )
        self._write_all(header + path_bytes)

        status, sector_size, max_chunk = struct.unpack(
            "<III", self._read_exact(12)
        )
        msg_len = struct.unpack("<I", self._read_exact(4))[0]
        message = self._read_exact(msg_len).decode("utf-8", "replace")
        if status != 0:
            self.close()
            raise BrokerError(message or "broker menolak handshake")
        if sector_size not in (512, 1024, 2048, 4096):
            sector_size = 512
        if max_chunk <= 0:
            max_chunk = MAX_CHUNK
        self.sector_size = sector_size
        self.max_chunk = min(int(max_chunk), MAX_CHUNK)

    def _write_all(self, data: bytes) -> None:
        if self._f is None:
            raise BrokerError("broker belum terhubung")
        view = memoryview(data)
        while view:
            try:
                written = self._f.write(view)
            except OSError as exc:
                raise BrokerError(f"gagal menulis ke broker: {exc}") from exc
            if not written:
                raise BrokerError("broker menutup koneksi saat write")
            view = view[written:]

    def _read_exact(self, length: int) -> bytes:
        if self._f is None:
            raise BrokerError("broker belum terhubung")
        chunks: list[bytes] = []
        remaining = length
        while remaining > 0:
            try:
                chunk = self._f.read(remaining)
            except OSError as exc:
                raise BrokerError(f"gagal membaca dari broker: {exc}") from exc
            if not chunk:
                raise BrokerError("broker menutup koneksi")
            chunks.append(chunk)
            remaining -= len(chunk)
        return b"".join(chunks)

    # ------------------------------------------------------------------- I/O

    def _check_range(self, offset: int, length: int) -> None:
        if offset < 0 or length < 0:
            raise ValueError("offset/length negatif")
        if offset + length > self.size:
            raise IOError(
                f"I/O di luar partisi: offset={offset} len={length} size={self.size}"
            )

    def read(self, offset: int, length: int) -> bytes:
        self._check_range(offset, length)
        if length == 0:
            return b""

        with self._io_lock:
            parts: list[bytes] = []
            done = 0
            while done < length:
                chunk_len = min(self.max_chunk, length - done)
                self._write_all(
                    struct.pack(
                        "<4sHHIQ",
                        MAGIC,
                        VERSION,
                        OP_READ,
                        chunk_len,
                        offset + done,
                    )
                )
                status, response_len = struct.unpack("<II", self._read_exact(8))
                payload = (
                    self._read_exact(response_len) if response_len else b""
                )
                if status != 0:
                    raise BrokerError(payload.decode("utf-8", "replace"))
                if len(payload) != chunk_len:
                    raise BrokerError(
                        f"broker mengembalikan {len(payload)} byte, "
                        f"diharapkan {chunk_len}"
                    )
                parts.append(payload)
                done += chunk_len
            return b"".join(parts)

    def read_block(self, block: int, block_size: int) -> bytes:
        return self.read(block * block_size, block_size)

    def write(self, offset: int, data: bytes) -> None:
        if not self.writable:
            raise IOError("device dibuka read-only")
        self._check_range(offset, len(data))
        if not data:
            return

        with self._io_lock:
            done = 0
            while done < len(data):
                chunk = data[done : done + self.max_chunk]
                self._write_all(
                    struct.pack(
                        "<4sHHIQ",
                        MAGIC,
                        VERSION,
                        OP_WRITE,
                        len(chunk),
                        offset + done,
                    )
                    + chunk
                )
                status, response_len = struct.unpack("<II", self._read_exact(8))
                payload = (
                    self._read_exact(response_len) if response_len else b""
                )
                if status != 0:
                    raise BrokerError(payload.decode("utf-8", "replace"))
                done += len(chunk)

    def write_block(self, block: int, block_size: int, data: bytes) -> None:
        if len(data) != block_size:
            raise ValueError("panjang data harus sama dengan block_size")
        self.write(block * block_size, data)

    def flush(self) -> None:
        if self._closed:
            return
        with self._io_lock:
            self._write_all(
                struct.pack("<4sHH", MAGIC, VERSION, OP_FLUSH)
            )
            status, response_len = struct.unpack("<II", self._read_exact(8))
            payload = self._read_exact(response_len) if response_len else b""
            if status != 0:
                raise BrokerError(payload.decode("utf-8", "replace"))

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        if self._f is not None:
            try:
                self._f.close()
            except OSError:
                pass
            self._f = None

    def __enter__(self) -> "BrokerPartitionDevice":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def __repr__(self) -> str:
        mode = "rw" if self.writable else "ro"
        return (
            f"BrokerPartitionDevice({self.path!r}, "
            f"offset={self.partition_offset}, size={self.size}, {mode})"
        )


def open_broker_device(
    source: Source,
    writable: bool = False,
    config_path: str | os.PathLike[str] | None = None,
) -> BrokerPartitionDevice:
    config = load_broker_config(config_path)
    _find_matching_entry(config, source)
    return BrokerPartitionDevice(
        source.path,
        source.offset,
        source.size,
        writable=writable,
        pipe_name=config.pipe_name,
    )


def describe_allowed(
    config_path: str | os.PathLike[str] | None = None,
) -> list[str]:
    config = load_broker_config(config_path)
    return [entry.describe() for entry in config.allowed]
