"""Test untuk Windows File Manager mounter (drive letter mapping & sync)."""

from __future__ import annotations

import os
import tempfile
import unittest
from pathlib import Path

from ext4ref.fs import Ext4FS
from ext4ref.mkfs import build_image
from ext4ref.mounter import (
    extract_ext4_to_dir,
    get_free_drive_letter,
    mount_ext4,
    sync_staging_to_ext4,
    unmount_ext4,
)


class TestMount(unittest.TestCase):
    def setUp(self) -> None:
        self._dir = tempfile.TemporaryDirectory()
        self.img_path = os.path.join(self._dir.name, "test_mount.img")
        self.tree = {
            "catatan.txt": b"Halo dari ext4 di Windows File Manager!\n",
            "dokumen": {
                "proyek.txt": b"Laporan kernel ext4 untuk Windows.\n",
            },
        }
        build_image(self.img_path, self.tree)

    def tearDown(self) -> None:
        self._dir.cleanup()

    def test_mount_read_and_sync(self):
        # Cari drive letter bebas (misal Z: atau Y:)
        drive = get_free_drive_letter()

        # Mount drive tanpa daemon loop & tanpa pop explorer
        ret = mount_ext4(
            self.img_path,
            drive=drive,
            writable=True,
            open_explorer=False,
            daemon_mode=False,
        )
        self.assertEqual(ret, 0)

        try:
            # 1. Pastikan drive kebaca langsung lewat Windows API / Path
            self.assertTrue(os.path.exists(f"{drive}\\"))
            self.assertTrue(os.path.exists(f"{drive}\\catatan.txt"))
            self.assertTrue(os.path.exists(f"{drive}\\dokumen\\proyek.txt"))

            # 2. Baca isi file via Windows drive letter
            with open(f"{drive}\\catatan.txt", "rb") as f:
                content = f.read()
            self.assertEqual(content, b"Halo dari ext4 di Windows File Manager!\n")

            # 3. Tulis file baru dari sisi Windows (simulasi pengguna via File Manager)
            with open(f"{drive}\\dari_file_manager.txt", "wb") as f:
                f.write(b"Dibuat langsung di File Manager!")

            # Buat folder baru di Windows
            os.makedirs(f"{drive}\\folder_baru", exist_ok=True)
            with open(f"{drive}\\folder_baru\\rahasia.bin", "wb") as f:
                f.write(b"\xDE\xAD\xBE\xEF")

            # 4. Sinkronkan perubahan kembali ke image ext4
            from ext4ref.mounter import MOUNTS_DIR

            staging_dir = MOUNTS_DIR / drive[0].lower() / "root"
            known_hashes = {"catatan.txt": "", "dokumen/proyek.txt": ""}
            with Ext4FS(self.img_path, writable=True) as fs:
                sync_staging_to_ext4(fs, staging_dir, known_hashes)

        finally:
            # 5. Unmount drive
            unmount_ret = unmount_ext4(drive)
            self.assertEqual(unmount_ret, 0)
            self.assertFalse(os.path.exists(f"{drive}\\"))

        # 6. Verifikasi image ext4 asli sekarang berisi file yang dibuat di Windows File Manager
        with Ext4FS(self.img_path, writable=False) as fs:
            self.assertEqual(
                fs.read_file("/dari_file_manager.txt"),
                b"Dibuat langsung di File Manager!",
            )
            self.assertEqual(
                fs.read_file("/folder_baru/rahasia.bin"),
                b"\xDE\xAD\xBE\xEF",
            )


if __name__ == "__main__":
    unittest.main()
