"""Unit test broker: config, resolve tanpa raw disk, dan protokol pipe.

Tidak memerlukan service Windows. :class:`FakePipe` meniru sisi server C#
(handshake, read, write, flush, error) sehingga client Python bisa diuji
tanpa membuka device fisik.
"""

from __future__ import annotations

import os
import struct
import tempfile
import unittest
from unittest import mock

from ext4ref import broker
from ext4ref.broker import (
    BrokerError,
    BrokerPartitionDevice,
    load_broker_config,
    open_broker_device,
    resolve_broker_source,
)
from ext4ref.source import SourceError

DEVICE = r"\\.\PhysicalDrive0"
OFFSET = 150614310912
SIZE = 43185602560


class FakePipe:
    """Sisi server minimal untuk protokol E4BR v1."""

    def __init__(
        self,
        backing: bytearray,
        *,
        sector_size: int = 512,
        max_chunk: int = 64,
        allowed: bool = True,
        read_only: bool = False,
    ) -> None:
        self.backing = backing
        self.sector_size = sector_size
        self.max_chunk = max_chunk
        self.allowed = allowed
        self.read_only = read_only
        self.closed = False
        self.hello = None
        self.requests: list[int] = []
        self.writes: list[tuple[int, bytes]] = []
        self.flushes = 0
        self._in = bytearray()
        self._out = bytearray()

    # File-like API yang dipakai BrokerPartitionDevice.
    def write(self, data) -> int:
        self._in.extend(bytes(data))
        self._process()
        return len(data)

    def read(self, length: int) -> bytes:
        if not self._out:
            return b""
        chunk = bytes(self._out[:length])
        del self._out[:length]
        return chunk

    def close(self) -> None:
        self.closed = True

    def _response_ok(self) -> None:
        self._out.extend(struct.pack("<II", 0, 0))

    def _response_error(self, message: str) -> None:
        payload = message.encode("utf-8")
        self._out.extend(struct.pack("<II", 2, len(payload)) + payload)

    def _process(self) -> None:
        while True:
            if len(self._in) < 8:
                return
            magic = bytes(self._in[:4])
            version, op = struct.unpack_from("<HH", self._in, 4)
            if magic != broker.MAGIC or version != broker.VERSION:
                raise AssertionError("request broker tidak valid")
            self.requests.append(op)

            if op == broker.OP_HELLO:
                if len(self._in) < 29:
                    return
                path_len = struct.unpack_from("<I", self._in, 8)[0]
                total = 29 + path_len
                if len(self._in) < total:
                    return
                offset, size = struct.unpack_from("<QQ", self._in, 12)
                writable = self._in[28] != 0
                path = bytes(self._in[29:total]).decode("utf-8")
                del self._in[:total]
                self.hello = (path, offset, size, writable)
                if not self.allowed:
                    self._out.extend(
                        struct.pack("<IIII", 2, 0, 0, 4) + b"nope"
                    )
                else:
                    self._out.extend(
                        struct.pack(
                            "<IIII",
                            0,
                            self.sector_size,
                            self.max_chunk,
                            0,
                        )
                    )
                continue

            if op == broker.OP_READ:
                if len(self._in) < 20:
                    return
                length = struct.unpack_from("<I", self._in, 8)[0]
                offset = struct.unpack_from("<Q", self._in, 12)[0]
                del self._in[:20]
                if offset + length > len(self.backing):
                    self._response_error("read di luar partisi")
                    continue
                data = bytes(self.backing[offset : offset + length])
                self._out.extend(struct.pack("<II", 0, len(data)) + data)
                continue

            if op == broker.OP_WRITE:
                if len(self._in) < 20:
                    return
                length = struct.unpack_from("<I", self._in, 8)[0]
                offset = struct.unpack_from("<Q", self._in, 12)[0]
                total = 20 + length
                if len(self._in) < total:
                    return
                data = bytes(self._in[20:total])
                del self._in[:total]
                if self.read_only:
                    self._response_error("device dibuka read-only")
                    continue
                if offset + length > len(self.backing):
                    self._response_error("write di luar partisi")
                    continue
                self.backing[offset : offset + length] = data
                self.writes.append((offset, data))
                self._response_ok()
                continue

            if op == broker.OP_FLUSH:
                del self._in[:8]
                self.flushes += 1
                self._response_ok()
                continue

            raise AssertionError(f"op broker tidak dikenal: {op}")


class FakeDevice(BrokerPartitionDevice):
    """BrokerPartitionDevice yang memakai FakePipe, bukan named pipe nyata."""

    def __init__(self, pipe: FakePipe, *, writable: bool = True) -> None:
        self.fake_pipe = pipe
        super().__init__(
            DEVICE,
            0,
            len(pipe.backing),
            writable=writable,
            pipe_name="test-broker",
        )

    def _connect(self) -> None:
        self._f = self.fake_pipe
        self._handshake()


class BrokerConfigTest(unittest.TestCase):
    def setUp(self) -> None:
        self._dir = tempfile.TemporaryDirectory()
        self.addCleanup(self._dir.cleanup)
        self.config_path = os.path.join(self._dir.name, "broker.ini")

    def write_config(self, allow: str, *, auto: bool = False) -> None:
        auto_text = "1" if auto else "0"
        lines = [
            "# test",
            "pipe=test-pipe",
            "user_sid=S-1-5-21-1-2-3-1001",
            f"allow={allow}|{auto_text}",
        ]
        with open(self.config_path, "w", encoding="ascii") as handle:
            handle.write("\n".join(lines) + "\n")

    def test_load_config(self) -> None:
        self.write_config(f"{DEVICE}|{OFFSET}|{SIZE}|0|4")
        config = load_broker_config(self.config_path)
        self.assertEqual(config.pipe_name, "test-pipe")
        self.assertEqual(config.user_sid, "S-1-5-21-1-2-3-1001")
        self.assertEqual(len(config.allowed), 1)
        entry = config.allowed[0]
        self.assertEqual(entry.device, DEVICE)
        self.assertEqual(entry.offset, OFFSET)
        self.assertEqual(entry.size, SIZE)
        self.assertEqual(entry.disk_number, 0)
        self.assertEqual(entry.partition_number, 4)
        self.assertFalse(entry.auto)

    def test_invalid_allow_ditolak(self) -> None:
        with open(self.config_path, "w", encoding="ascii") as handle:
            handle.write("pipe=x\nallow=bukan-angka|bukan-offset|100\n")
        with self.assertRaises(BrokerError):
            load_broker_config(self.config_path)

    def test_config_hilang(self) -> None:
        with self.assertRaises(BrokerError):
            load_broker_config(os.path.join(self._dir.name, "tidak-ada.ini"))

    def test_resolve_part_dan_auto(self) -> None:
        self.write_config(f"{DEVICE}|{OFFSET}|{SIZE}|0|4")
        source = resolve_broker_source("part:0:4", config_path=self.config_path)
        self.assertEqual(source.kind, "partition")
        self.assertEqual(source.path, DEVICE)
        self.assertEqual(source.offset, OFFSET)
        self.assertEqual(source.size, SIZE)
        self.assertEqual(source.disk_number, 0)
        self.assertEqual(source.partition_number, 4)

        with self.assertRaises(BrokerError):
            resolve_broker_source("part:0:5", config_path=self.config_path)

        with self.assertRaises(BrokerError):
            resolve_broker_source("part:auto", config_path=self.config_path)

        self.write_config(f"{DEVICE}|{OFFSET}|{SIZE}|0|4", auto=True)
        auto_source = resolve_broker_source(
            "part:auto", config_path=self.config_path
        )
        self.assertEqual(auto_source.spec, "part:0:4")

    def test_resolve_raw_dan_disk(self) -> None:
        self.write_config(f"{DEVICE}|{OFFSET}|{SIZE}|0|4")
        raw = resolve_broker_source(
            f"raw:{DEVICE}:{OFFSET}:{SIZE}", config_path=self.config_path
        )
        self.assertEqual(raw.kind, "raw")
        self.assertEqual(raw.offset, OFFSET)

        with self.assertRaises(BrokerError):
            resolve_broker_source(
                f"raw:{DEVICE}:{OFFSET}:{SIZE + 1}",
                config_path=self.config_path,
            )

        self.write_config(f"{DEVICE}|0|{SIZE}|0|-1")
        disk = resolve_broker_source("disk:0", config_path=self.config_path)
        self.assertEqual(disk.path, DEVICE)
        self.assertEqual(disk.offset, 0)

    def test_resolve_image_tetap_lokal(self) -> None:
        image = os.path.join(self._dir.name, "image.ext4")
        with open(image, "wb") as handle:
            handle.write(b"bukan ext4")
        source = resolve_broker_source(image, config_path=self.config_path)
        self.assertEqual(source.kind, "image")
        self.assertEqual(source.path, os.path.abspath(image))

    def test_spec_tidak_dikenal(self) -> None:
        self.write_config(f"{DEVICE}|{OFFSET}|{SIZE}|0|4")
        with self.assertRaises(SourceError):
            resolve_broker_source("part:0", config_path=self.config_path)


class BrokerProtocolTest(unittest.TestCase):
    def make(self, *, writable: bool = True, **kwargs) -> FakeDevice:
        pipe = FakePipe(bytearray(range(256)) * 16, **kwargs)
        device = FakeDevice(pipe, writable=writable)
        self.addCleanup(device.close)
        return device

    def test_handshake(self) -> None:
        device = self.make(max_chunk=128)
        self.assertEqual(device.sector_size, 512)
        self.assertEqual(device.max_chunk, 128)
        self.assertEqual(
            device.fake_pipe.hello, (DEVICE, 0, len(device.fake_pipe.backing), True)
        )

    def test_read_dan_write_unaligned(self) -> None:
        device = self.make()
        backing = device.fake_pipe.backing
        expected = bytes(backing[10:30])
        self.assertEqual(device.read(10, 20), expected)

        device.write(10, b"X" * 20)
        self.assertEqual(bytes(backing[10:30]), b"X" * 20)
        self.assertEqual(bytes(backing[9:10]), bytes(range(256))[9:10])
        self.assertEqual(device.read(10, 20), b"X" * 20)

    def test_chunking(self) -> None:
        device = self.make(max_chunk=64)
        data = bytes(range(150))
        device.write(100, data)
        self.assertEqual(device.read(100, 150), data)
        write_ops = [
            op for op in device.fake_pipe.requests if op == broker.OP_WRITE
        ]
        read_ops = [
            op for op in device.fake_pipe.requests if op == broker.OP_READ
        ]
        self.assertEqual(len(write_ops), 3)
        self.assertEqual(len(read_ops), 3)

    def test_block_io_dan_flush(self) -> None:
        device = self.make()
        self.assertEqual(len(device.read_block(1, 512)), 512)
        device.write_block(1, 512, b"\xAA" * 512)
        self.assertEqual(device.read_block(1, 512), b"\xAA" * 512)
        device.flush()
        self.assertEqual(device.fake_pipe.flushes, 1)

    def test_di_luar_batas(self) -> None:
        device = self.make()
        size = len(device.fake_pipe.backing)
        with self.assertRaises(IOError):
            device.read(size - 10, 20)
        with self.assertRaises(IOError):
            device.write(size - 10, b"x" * 20)
        # Tidak ada request yang dikirim untuk I/O di luar batas.
        self.assertNotIn(broker.OP_READ, device.fake_pipe.requests)
        self.assertNotIn(broker.OP_WRITE, device.fake_pipe.requests)

    def test_handshake_ditolak(self) -> None:
        pipe = FakePipe(bytearray(1024), allowed=False)
        with self.assertRaises(BrokerError) as ctx:
            FakeDevice(pipe)
        self.assertIn("nope", str(ctx.exception))
        self.assertTrue(pipe.closed)

    def test_write_ditolak_read_only(self) -> None:
        device = self.make(writable=False)
        # Server menolak write jika koneksi read-only; client juga menolak
        # sebelum mengirim request.
        with self.assertRaises(IOError):
            device.write(0, b"x")
        self.assertNotIn(broker.OP_WRITE, device.fake_pipe.requests)

    def test_error_dari_server(self) -> None:
        pipe = FakePipe(bytearray(1024), read_only=True)
        device = FakeDevice(pipe, writable=True)
        self.addCleanup(device.close)
        with self.assertRaises(BrokerError) as ctx:
            device.write(0, b"x")
        self.assertIn("read-only", str(ctx.exception))

    def test_koneksi_putus(self) -> None:
        device = self.make()
        device.fake_pipe.read = lambda length: b""
        with self.assertRaises(BrokerError):
            device.read(0, 1)


class OpenBrokerDeviceTest(unittest.TestCase):
    def setUp(self) -> None:
        self._dir = tempfile.TemporaryDirectory()
        self.addCleanup(self._dir.cleanup)
        self.config_path = os.path.join(self._dir.name, "broker.ini")
        with open(self.config_path, "w", encoding="ascii") as handle:
            handle.write(f"pipe=test\nallow={DEVICE}|{OFFSET}|{SIZE}|0|4\n")

    def test_open_mencocokkan_allow(self) -> None:
        source = resolve_broker_source(
            "part:0:4", config_path=self.config_path
        )
        pipe = FakePipe(bytearray(4096))

        def fake_connect(device: BrokerPartitionDevice) -> None:
            device._f = pipe
            device._handshake()

        with mock.patch.object(BrokerPartitionDevice, "_connect", fake_connect):
            device = open_broker_device(
                source, writable=False, config_path=self.config_path
            )
        self.addCleanup(device.close)
        self.assertEqual(device.pipe_name, "test")
        self.assertEqual(pipe.hello[0], DEVICE)
        self.assertEqual(pipe.hello[1], OFFSET)
        self.assertEqual(pipe.hello[2], SIZE)

    def test_open_menolak_sumber_lain(self) -> None:
        source = broker.Source(
            kind="partition",
            path=DEVICE,
            offset=OFFSET + 1,
            size=SIZE,
            disk_number=0,
            partition_number=4,
        )
        with self.assertRaises(BrokerError):
            open_broker_device(source, config_path=self.config_path)


if __name__ == "__main__":
    unittest.main()
