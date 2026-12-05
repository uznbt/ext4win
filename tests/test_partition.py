"""Test akses partisi raw/offset, deteksi partisi, dan CLI sumber partisi."""

from __future__ import annotations

import os
import tempfile
import unittest
from unittest import mock

from ext4ref.cli import main as cli_main
from ext4ref.device import (
    BlockDevice,
    RawPartitionDevice,
    _mounted_volume_hint,
    open_device,
    physical_drive_number,
)
from ext4ref.fs import Ext4FS
from ext4ref.mkfs import build_image
from ext4ref.partition import (
    LINUX_FS_GUID,
    LinuxPartition,
    MountedVolume,
    find_ext4_partitions,
    is_linux_type,
    mounted_volumes_on_disk,
    probe_ext4_signature,
    read_partition_table,
)
from ext4ref.source import Source, parse_source


class TestOffsetImage(unittest.TestCase):
    def setUp(self) -> None:
        self._dir = tempfile.TemporaryDirectory()
        self.img = os.path.join(self._dir.name, "fs.img")
        build_image(self.img, {"hello.txt": b"offset image\n"})
        self.offset = 8192
        with open(self.img, "rb") as f:
            image = f.read()
        self.size = len(image)
        container = bytearray(self.offset + self.size + 4096)
        container[self.offset : self.offset + self.size] = image
        self.container = os.path.join(self._dir.name, "disk.img")
        with open(self.container, "wb") as f:
            f.write(container)

    def tearDown(self) -> None:
        self._dir.cleanup()

    def test_block_device_offset_read_write(self):
        with Ext4FS(
            self.container,
            writable=True,
            partition_offset=self.offset,
            partition_size=self.size,
        ) as fs:
            self.assertEqual(fs.read_file("/hello.txt"), b"offset image\n")
            fs.create_file("/new.txt", b"created through offset")
        with Ext4FS(
            self.container,
            writable=False,
            partition_offset=self.offset,
            partition_size=self.size,
        ) as fs:
            self.assertEqual(fs.read_file("/new.txt"), b"created through offset")

    def test_open_device_with_offset(self):
        dev = open_device(
            self.container,
            writable=False,
            partition_offset=self.offset,
            partition_size=self.size,
        )
        self.assertIsInstance(dev, BlockDevice)
        self.assertEqual(dev.size, self.size)
        try:
            with Ext4FS(device=dev) as fs:
                self.assertEqual(fs.read_file("/hello.txt"), b"offset image\n")
        finally:
            dev.close()

    def test_parse_source_raw(self):
        spec = f"raw:{self.container}:{self.offset}:{self.size}"
        src = parse_source(spec)
        self.assertEqual(src.kind, "raw")
        self.assertEqual(src.offset, self.offset)
        self.assertEqual(src.size, self.size)
        with Ext4FS(device=src.open()) as fs:
            self.assertEqual(fs.read_file("/hello.txt"), b"offset image\n")

    def test_cli_info_raw_spec(self):
        spec = f"raw:{self.container}:{self.offset}:{self.size}"
        self.assertEqual(cli_main(["info", spec]), 0)

    def test_cli_doctor_image_and_raw(self):
        self.assertEqual(cli_main(["doctor", self.img]), 0)
        spec = f"raw:{self.container}:{self.offset}:{self.size}"
        self.assertEqual(cli_main(["doctor", spec]), 0)

    def test_cli_put_raw_spec(self):
        spec = f"raw:{self.container}:{self.offset}:{self.size}"
        local = os.path.join(self._dir.name, "local.txt")
        with open(local, "wb") as f:
            f.write(b"uploaded via raw spec")
        ret = cli_main(["put", spec, local, "/uploaded.txt"])
        self.assertEqual(ret, 0)
        with Ext4FS(
            self.container,
            partition_offset=self.offset,
            partition_size=self.size,
        ) as fs:
            self.assertEqual(fs.read_file("/uploaded.txt"), b"uploaded via raw spec")


class TestRawPartitionDevice(unittest.TestCase):
    def test_unaligned_read_modify_write_on_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "raw.img")
            with open(path, "wb") as f:
                f.write(b"\x00" * 4096)

            dev = RawPartitionDevice(path, 512, 2048, writable=True)
            try:
                self.assertEqual(dev.size, 2048)
                dev.write(100, b"hello raw")
                self.assertEqual(dev.read(100, 9), b"hello raw")
            finally:
                dev.close()

            with open(path, "rb") as f:
                f.seek(512 + 100)
                self.assertEqual(f.read(9), b"hello raw")

    def test_bounds_and_readonly(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "raw.img")
            with open(path, "wb") as f:
                f.write(b"\x00" * 2048)

            dev = RawPartitionDevice(path, 0, 1024, writable=False)
            try:
                with self.assertRaises(IOError):
                    dev.write(0, b"x")
                with self.assertRaises(IOError):
                    dev.read(1000, 100)
            finally:
                dev.close()


class TestPartitionTableParsing(unittest.TestCase):
    """Parser MBR/EBR/GPT langsung dari disk/image."""

    @staticmethod
    def _put_entry(data, offset, part_type, start, count):
        data[offset + 4] = part_type
        data[offset + 8 : offset + 12] = start.to_bytes(4, "little")
        data[offset + 12 : offset + 16] = count.to_bytes(4, "little")

    @staticmethod
    def _guid_bytes(text):
        raw = bytes.fromhex(text.strip("{}").replace("-", ""))
        return (
            bytes(reversed(raw[0:4]))
            + bytes(reversed(raw[4:6]))
            + bytes(reversed(raw[6:8]))
            + raw[8:16]
        )

    def test_mbr_primary_and_logical_partitions(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "mbr.img")
            data = bytearray(16 * 1024 * 1024)
            self._put_entry(data, 446, 0x83, 2048, 2048)
            self._put_entry(data, 446 + 16, 0x0F, 8192, 4096)
            data[510:512] = b"\x55\xaa"

            # EBR pertama di LBA 8192; partisi logis mulai 63 sektor setelah EBR.
            ebr1 = 8192 * 512
            self._put_entry(data, ebr1 + 446, 0x83, 63, 1024)
            self._put_entry(data, ebr1 + 446 + 16, 0x0F, 2048, 2048)
            data[ebr1 + 510 : ebr1 + 512] = b"\x55\xaa"

            # EBR kedua di LBA 10240 (8192 + 2048).
            ebr2 = 10240 * 512
            self._put_entry(data, ebr2 + 446, 0x83, 63, 1024)
            data[ebr2 + 510 : ebr2 + 512] = b"\x55\xaa"

            with open(path, "wb") as f:
                f.write(data)

            entries = read_partition_table(path, disk_number=0)
            self.assertEqual([e.partition_number for e in entries], [1, 5, 6])
            self.assertEqual(entries[0].offset, 2048 * 512)
            self.assertEqual(entries[0].size, 2048 * 512)
            self.assertTrue(is_linux_type(entries[0].type_id))
            self.assertEqual(entries[1].offset, 8255 * 512)
            self.assertEqual(entries[2].offset, 10303 * 512)

    def test_gpt_linux_partition(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "gpt.img")
            data = bytearray(16 * 1024 * 1024)
            self._put_entry(data, 446, 0xEE, 1, 0xFFFFFFFF)
            data[510:512] = b"\x55\xaa"

            header = bytearray(512)
            header[0:8] = b"EFI PART"
            header[8:12] = (0x00010000).to_bytes(4, "little")
            header[12:16] = (92).to_bytes(4, "little")
            header[24:32] = (1).to_bytes(8, "little")
            header[32:40] = (2).to_bytes(8, "little")
            header[40:48] = (34).to_bytes(8, "little")
            header[48:56] = (32734).to_bytes(8, "little")
            header[56:72] = b"\x11" * 16
            header[72:80] = (2).to_bytes(8, "little")
            header[80:84] = (128).to_bytes(4, "little")
            header[84:88] = (128).to_bytes(4, "little")
            data[512:1024] = header

            entry = bytearray(128)
            entry[0:16] = self._guid_bytes(LINUX_FS_GUID)
            entry[16:32] = b"\x22" * 16
            entry[32:40] = (2048).to_bytes(8, "little")
            entry[40:48] = (4095).to_bytes(8, "little")
            name = "Linux root".encode("utf-16le")
            entry[56 : 56 + len(name)] = name
            data[1024 : 1024 + 128] = entry

            with open(path, "wb") as f:
                f.write(data)

            entries = read_partition_table(path, disk_number=2)
            self.assertEqual(len(entries), 1)
            part = entries[0]
            self.assertEqual(part.disk_number, 2)
            self.assertEqual(part.partition_number, 1)
            self.assertEqual(part.offset, 2048 * 512)
            self.assertEqual(part.size, 2048 * 512)
            self.assertEqual(part.type_id, LINUX_FS_GUID)
            self.assertEqual(part.label, "Linux root")
            self.assertTrue(is_linux_type(part.type_id))

    def test_no_partition_table(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "empty.img")
            with open(path, "wb") as f:
                f.write(b"\x00" * 4096)
            self.assertEqual(read_partition_table(path, 0), [])

    def test_is_linux_type(self):
        self.assertTrue(is_linux_type(LINUX_FS_GUID))
        self.assertTrue(is_linux_type("mbr:0x83"))
        self.assertFalse(is_linux_type("mbr:0x07"))
        self.assertFalse(is_linux_type("{ebd0a0a2-b9e5-4433-87c0-68b6b72699c7}"))


class TestMountedVolumes(unittest.TestCase):
    def test_physical_drive_number(self):
        self.assertEqual(physical_drive_number(r"\\.\PhysicalDrive0"), 0)
        self.assertEqual(physical_drive_number(r"\\.\PhysicalDrive12"), 12)
        self.assertEqual(physical_drive_number(r"\\.\Harddisk3"), 3)
        self.assertIsNone(physical_drive_number(r"C:\image.ext4"))
        self.assertIsNone(physical_drive_number(r"\\.\HarddiskVolume1"))

    def test_mounted_volumes_parsing(self):
        rows = [
            {
                "DiskNumber": 2,
                "PartitionNumber": 1,
                "DriveLetter": "E:",
                "AccessPaths": "\\\\?\\Volume{abc}\\",
                "Size": 1024,
                "Label": "DATA",
            },
            {
                "DiskNumber": 2,
                "PartitionNumber": 2,
                "DriveLetter": "",
                "AccessPaths": "",
                "Size": 2048,
                "Label": "",
            },
        ]
        with mock.patch(
            "ext4ref.partition.sys.platform", "win32"
        ), mock.patch(
            "ext4ref.partition._powershell_json", return_value=rows
        ):
            volumes = mounted_volumes_on_disk(2)
        self.assertEqual(len(volumes), 1)
        self.assertEqual(volumes[0].drive_letter, "E:")
        self.assertEqual(volumes[0].label, "DATA")
        self.assertIn("E:", str(volumes[0]))

    def test_mounted_volume_hint_mentions_volumes(self):
        volume = MountedVolume(2, 1, "E:", "\\\\?\\Volume{abc}\\", 1024, "DATA")
        with mock.patch(
            "ext4ref.device.sys.platform", "win32"
        ), mock.patch(
            "ext4ref.partition.mounted_volumes_on_disk",
            return_value=[volume],
        ):
            hint = _mounted_volume_hint(r"\\.\PhysicalDrive2")
        self.assertIn("E:", hint)
        self.assertIn("disk 2", hint)
        self.assertIn("Remove-PartitionAccessPath", hint)


class TestPartitionDetection(unittest.TestCase):
    def _part(self, number: int, offset: int, size: int) -> LinuxPartition:
        return LinuxPartition(
            disk_number=0,
            partition_number=number,
            offset=offset,
            size=size,
            gpt_type="{0fc63daf-8483-4772-8e79-3d69d8477de4}",
            disk_path=r"\\.\PhysicalDrive0",
        )

    def test_find_ext4_filters_non_ext4(self):
        p1 = self._part(1, 1024 * 1024, 100 * 1024 * 1024)
        p2 = self._part(2, 200 * 1024 * 1024, 100 * 1024 * 1024)
        def fake_probe(part):
            if part.partition_number == 1:
                return True, ""
            return False, "magic 0x0000 (bukan ext4)"

        with mock.patch(
            "ext4ref.partition.detect_partitions", return_value=[p1, p2]
        ), mock.patch("ext4ref.partition.probe_ext4", side_effect=fake_probe):
            result = find_ext4_partitions()
            self.assertEqual([p.partition_number for p in result], [1])
            self.assertTrue(result[0].verified)

            all_parts = find_ext4_partitions(include_unverified=True)
            self.assertEqual([p.partition_number for p in all_parts], [1, 2])
            self.assertFalse(all_parts[1].verified)
            self.assertIn("bukan ext4", all_parts[1].error)

    def test_parse_source_part(self):
        part = self._part(2, 1048576, 10 * 1024 * 1024)
        with mock.patch(
            "ext4ref.partition.resolve_partition", return_value=part
        ), mock.patch(
            "ext4ref.partition.probe_ext4", return_value=(True, "")
        ):
            src = parse_source("part:0:2")
        self.assertIsInstance(src, Source)
        self.assertEqual(src.kind, "partition")
        self.assertEqual(src.offset, 1048576)
        self.assertEqual(src.size, 10 * 1024 * 1024)
        self.assertEqual(src.spec, "part:0:2")

    def test_parse_source_rejects_non_ext4(self):
        part = self._part(2, 1048576, 10 * 1024 * 1024)
        with mock.patch(
            "ext4ref.partition.resolve_partition", return_value=part
        ), mock.patch(
            "ext4ref.partition.probe_ext4",
            return_value=(False, "magic 0x0000"),
        ):
            with self.assertRaises(Exception):
                parse_source("part:0:2")

    def test_probe_signature_real_image(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "probe.img")
            build_image(path, {"a.txt": b"a"})
            self.assertTrue(probe_ext4_signature(path, 0))
            with open(os.path.join(tmp, "not.img"), "wb") as f:
                f.write(b"\x00" * 4096)
            self.assertFalse(probe_ext4_signature(os.path.join(tmp, "not.img"), 0))


if __name__ == "__main__":
    unittest.main()
