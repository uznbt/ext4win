"""Test penulisan ke ext4 ber-journal yang bersih dan penolakan journal kotor."""

from __future__ import annotations

import os
import tempfile
import unittest

from ext4ref import NotSupported
from ext4ref.fs import Ext4FS
from ext4ref.mkfs import build_image


class TestCleanJournal(unittest.TestCase):
    def setUp(self) -> None:
        self._dir = tempfile.TemporaryDirectory()

    def tearDown(self) -> None:
        self._dir.cleanup()

    def _image(self, name: str, **kwargs) -> str:
        path = os.path.join(self._dir.name, name)
        kwargs.setdefault("inodes", 128)
        build_image(path, {"hello.txt": b"hello journal\n"}, **kwargs)
        return path

    def test_clean_journal_allows_write(self):
        path = self._image("clean.img", journal=True)
        with Ext4FS(path, writable=False) as fs:
            self.assertTrue(fs.sb.has_journal)
            self.assertEqual(fs.journal_state(), "clean")
            self.assertEqual(fs.volume_info().journal_state, "clean")
            ok, reason = fs.writable_status()
            self.assertTrue(ok, reason)

        with Ext4FS(path, writable=True) as fs:
            self.assertEqual(fs.journal_state(), "clean")
            fs.create_file("/written.txt", b"clean journal write")
            fs.mkdir("/folder")
            fs.create_file("/folder/nested.bin", bytes(range(64)))

        with Ext4FS(path, writable=False) as fs:
            self.assertEqual(fs.read_file("/written.txt"), b"clean journal write")
            self.assertEqual(fs.read_file("/folder/nested.bin"), bytes(range(64)))
            self.assertTrue(fs.sb.state_valid)
            self.assertFalse(fs.sb.needs_recovery)

    def test_clean_journal_with_metadata_csum(self):
        path = self._image("clean_csum.img", journal=True, metadata_csum=True)
        with Ext4FS(path, writable=True) as fs:
            self.assertEqual(fs.journal_state(), "clean")
            fs.create_file("/csum.txt", b"checksums stay valid")
        with Ext4FS(path, writable=False) as fs:
            self.assertEqual(fs.read_file("/csum.txt"), b"checksums stay valid")
            self.assertTrue(fs.sb.checksum_valid())
            for group in fs.groups:
                self.assertTrue(group.checksum_valid(fs.sb))
            for path in ("/hello.txt", "/csum.txt"):
                self.assertTrue(fs.resolve(path).checksum_valid(fs.sb))

    def test_dirty_journal_rejected_for_write(self):
        path = self._image("dirty.img", journal=True, journal_dirty=True)
        with Ext4FS(path, writable=False) as fs:
            self.assertEqual(fs.journal_state(), "dirty")
            ok, reason = fs.writable_status()
            self.assertFalse(ok)
            self.assertIn("journal kotor", reason)
        with self.assertRaises(NotSupported):
            Ext4FS(path, writable=True)

    def test_unclean_state_rejected_for_write(self):
        path = self._image("unclean.img", state=0)
        with Ext4FS(path, writable=False) as fs:
            self.assertFalse(fs.sb.state_valid)
        with self.assertRaises(NotSupported):
            Ext4FS(path, writable=True)

    def test_needs_recovery_rejected_for_write(self):
        path = self._image("recovery.img", journal=True)
        # Set INCOMPAT_RECOVER langsung di superblock (offset file 1024+0x60).
        with open(path, "r+b") as f:
            f.seek(1024 + 0x60)
            value = int.from_bytes(f.read(4), "little")
            f.seek(1024 + 0x60)
            f.write((value | 0x0004).to_bytes(4, "little"))
        with Ext4FS(path, writable=False) as fs:
            self.assertTrue(fs.sb.needs_recovery)
            self.assertEqual(fs.journal_state(), "dirty")
        with self.assertRaises(NotSupported):
            Ext4FS(path, writable=True)


if __name__ == "__main__":
    unittest.main()
