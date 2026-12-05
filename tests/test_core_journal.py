"""Uji replay JBD2 engine C lewat ``tests/ext4ctl.exe``.

Setiap kasus membangun image ext4 baru, menulis transaksi JBD2 mentah
dengan :mod:`tests.journal_fixture`, menjalankan perintah ``recover``
(mount rw + replay + unmount), lalu memverifikasi isi dan state journal
dengan pembaca Python ``ext4ref``.
"""

from __future__ import annotations

import os
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

from ext4ref import const
from ext4ref.crc32c import crc32c_zeroed
from ext4ref.fs import Ext4FS
from ext4ref.mkfs import build_image

try:
    from .ext4verify import verify_image
    from .journal_fixture import (
        COMPAT_CHECKSUM,
        INCOMPAT_64BIT,
        INCOMPAT_ASYNC_COMMIT,
        INCOMPAT_CSUM_V2,
        INCOMPAT_CSUM_V3,
        INCOMPAT_FAST_COMMIT,
        JournalLog,
        patch_superblock,
        set_recover,
    )
except ImportError:  # discover -s tests mengimpor modul sebagai top-level
    from ext4verify import verify_image
    from journal_fixture import (
        COMPAT_CHECKSUM,
        INCOMPAT_64BIT,
        INCOMPAT_ASYNC_COMMIT,
        INCOMPAT_CSUM_V2,
        INCOMPAT_CSUM_V3,
        INCOMPAT_FAST_COMMIT,
        JournalLog,
        patch_superblock,
        set_recover,
    )

ROOT = Path(__file__).resolve().parent.parent
# Di Windows default-nya ext4ctl.exe; di Linux set EXT4CTL ke binary hasil
# kompilasi GCC, mis. EXT4CTL=/tmp/opencode/ext4ctl-linux.
CTL = Path(os.environ.get("EXT4CTL", ROOT / "tests" / "ext4ctl.exe"))

A_ORIG = b"AAAAAAAAAAAAAAAA"
B_ORIG = b"BBBBBBBBBBBBBBBB"


def _be32(buf: bytes, offset: int) -> int:
    return struct.unpack_from(">I", buf, offset)[0]


class JournalReplayTest(unittest.TestCase):
    maxDiff = None

    def setUp(self) -> None:
        if not CTL.is_file():
            self.skipTest(f"harness tidak ada: {CTL}")
        self._dir = tempfile.TemporaryDirectory()

    def tearDown(self) -> None:
        self._dir.cleanup()

    # ------------------------------------------------------------- helper

    def _image(self, name: str, *, journal_blocks: int = 16,
               metadata_csum: bool = False,
               journal_dirty: bool = False) -> tuple[Path, object, int, int]:
        path = os.path.join(self._dir.name, name)
        builder = build_image(
            path,
            {"a.txt": A_ORIG, "b.txt": B_ORIG},
            journal=True,
            journal_blocks=journal_blocks,
            inodes=128,
            state=0,
            metadata_csum=metadata_csum,
            journal_dirty=journal_dirty,
        )
        with Ext4FS(path, writable=False) as fs:
            a_block = fs._runs(fs.resolve("/a.txt"))[0][1]
            b_block = fs._runs(fs.resolve("/b.txt"))[0][1]
        return Path(path), builder, a_block, b_block

    def _recover(self, image: Path, *, expect: int = 0):
        proc = subprocess.run(
            [str(CTL), str(image), "recover"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=False,
        )
        if expect == 0:
            self.assertEqual(
                proc.returncode, 0,
                f"recover gagal: stdout={proc.stdout!r} "
                f"stderr={proc.stderr!r}",
            )
        else:
            self.assertNotEqual(
                proc.returncode, 0,
                f"recover seharusnya gagal: stdout={proc.stdout!r}",
            )
        return proc

    def _assert_clean(self, image: Path, expected_a: bytes,
                      expected_b: bytes = B_ORIG, *,
                      metadata_csum: bool = False) -> None:
        with Ext4FS(str(image), writable=False) as fs:
            self.assertEqual(fs.read_file("/a.txt"), expected_a)
            self.assertEqual(fs.read_file("/b.txt"), expected_b)
            self.assertEqual(fs.journal_state(), "clean")
            self.assertFalse(fs.sb.needs_recovery)
            self.assertTrue(fs.sb.state_valid)
            if metadata_csum:
                self.assertTrue(fs.sb.checksum_valid())
        verify_image(str(image))

    def _journal_sb(self, image: Path, builder) -> bytes:
        raw = image.read_bytes()
        offset = builder.journal_block_list[0] * builder.block_size
        return raw[offset:offset + builder.block_size]

    def _assert_journal_csum(self, jsb: bytes) -> None:
        if _be32(jsb, 0x28) & (INCOMPAT_CSUM_V2 | INCOMPAT_CSUM_V3):
            self.assertEqual(_be32(jsb, 0xFC),
                             crc32c_zeroed(jsb, 0xFC, 4))

    # ------------------------------------------------------ replay dasar

    def test_replay_legacy_v2(self) -> None:
        image, builder, a, _ = self._image("legacy.img")
        log = JournalLog(image, builder)
        log.write_txn(1, [(a, b"LEGACY-V2-DATA!!")])
        log.write_superblock(start=1, sequence=1)
        set_recover(image, builder)

        self._recover(image)
        self._assert_clean(image, b"LEGACY-V2-DATA!!")

        jsb = self._journal_sb(image, builder)
        self.assertEqual(_be32(jsb, 0x1C), 0)   # s_start
        self.assertEqual(_be32(jsb, 0x18), 3)   # end_transaction + 1
        self.assertEqual(_be32(jsb, 0x58), 4)   # s_head

    def test_replay_journal_v1_superblock(self) -> None:
        image, builder, a, _ = self._image("journal_v1.img")
        log = JournalLog(image, builder)
        log.write_txn(1, [(a, b"LEGACY-V1-DATA!!")])
        log.write_superblock(start=1, sequence=1,
                             version=const.JBD2_SUPERBLOCK_V1)
        set_recover(image, builder)

        self._recover(image)
        self._assert_clean(image, b"LEGACY-V1-DATA!!")
        self.assertEqual(_be32(self._journal_sb(image, builder), 0x1C), 0)

    def test_replay_csum_v2(self) -> None:
        image, builder, a, _ = self._image("csum2.img")
        log = JournalLog(image, builder, features=INCOMPAT_CSUM_V2)
        log.write_txn(1, [(a, b"CSUM2-DATA-12345")])
        log.write_superblock(start=1, sequence=1)
        set_recover(image, builder)

        self._recover(image)
        self._assert_clean(image, b"CSUM2-DATA-12345")
        self._assert_journal_csum(self._journal_sb(image, builder))

    def test_replay_csum_v3(self) -> None:
        image, builder, a, _ = self._image("csum3.img")
        log = JournalLog(image, builder, features=INCOMPAT_CSUM_V3)
        log.write_txn(1, [(a, b"CSUM3-DATA-12345")])
        log.write_superblock(start=1, sequence=1)
        set_recover(image, builder)

        self._recover(image)
        self._assert_clean(image, b"CSUM3-DATA-12345")
        self._assert_journal_csum(self._journal_sb(image, builder))

    def test_replay_64bit_tags(self) -> None:
        cases = (
            ("legacy64", INCOMPAT_64BIT, b"LEGACY-64-DATA--"),
            ("csum2_64", INCOMPAT_CSUM_V2 | INCOMPAT_64BIT, b"CSUM2-64-DATA---"),
            ("csum3_64", INCOMPAT_CSUM_V3 | INCOMPAT_64BIT, b"CSUM3-64-DATA---"),
        )
        for name, features, payload in cases:
            with self.subTest(name=name):
                image, builder, a, _ = self._image(name + ".img")
                log = JournalLog(image, builder, features=features)
                log.write_txn(1, [(a, payload)])
                log.write_superblock(start=1, sequence=1)
                set_recover(image, builder)

                self._recover(image)
                self._assert_clean(image, payload)

    def test_replay_multiple_tags_and_escape(self) -> None:
        image, builder, a, b = self._image("escape.img")
        escaped = const.JBD2_MAGIC.to_bytes(4, "big") + b"-ESCAPED-123"
        self.assertEqual(len(escaped), 16)
        log = JournalLog(image, builder, features=INCOMPAT_CSUM_V3)
        log.write_txn(1, [(a, escaped), (b, b"SECOND-TAG-DATA!")])
        log.write_superblock(start=1, sequence=1)
        set_recover(image, builder)

        self._recover(image)
        self._assert_clean(image, escaped, b"SECOND-TAG-DATA!")

    def test_replay_two_transactions(self) -> None:
        image, builder, a, b = self._image("two_txn.img")
        log = JournalLog(image, builder)
        log.write_txn(1, [(a, b"FIRST-TXN-DATA--")])
        log.write_txn(2, [(b, b"SECOND-TXN-DATA-")])
        log.write_superblock(start=1, sequence=1)
        set_recover(image, builder)

        self._recover(image)
        self._assert_clean(image, b"FIRST-TXN-DATA--",
                           b"SECOND-TXN-DATA-")
        self.assertEqual(_be32(self._journal_sb(image, builder), 0x18), 4)

    def test_replay_wraps_log(self) -> None:
        image, builder, a, b = self._image("wrap.img", journal_blocks=8)
        log = JournalLog(image, builder)
        log.write_txn(1, [(a, b"WRAP-FIRST-DATA-")], start=6)
        log.write_txn(2, [(b, b"WRAP-SECOND-DATA")])
        log.write_superblock(start=6, sequence=1)
        set_recover(image, builder)

        self._recover(image)
        self._assert_clean(image, b"WRAP-FIRST-DATA-",
                           b"WRAP-SECOND-DATA")

    def test_uncommitted_transaction_not_replayed(self) -> None:
        image, builder, a, _ = self._image("uncommitted.img")
        log = JournalLog(image, builder)
        log.write_txn(1, [(a, b"UNCOMMITTED-DATA")], commit=False)
        log.write_superblock(start=1, sequence=1)
        set_recover(image, builder)

        self._recover(image)
        self._assert_clean(image, A_ORIG)
        jsb = self._journal_sb(image, builder)
        self.assertEqual(_be32(jsb, 0x1C), 0)
        self.assertEqual(_be32(jsb, 0x18), 2)

    def test_clean_journal_with_recover_flag(self) -> None:
        image, builder, _, _ = self._image("clean_recover.img")
        log = JournalLog(image, builder)
        log.write_superblock(start=0, sequence=7)
        set_recover(image, builder)

        self._recover(image)
        self._assert_clean(image, A_ORIG)
        jsb = self._journal_sb(image, builder)
        self.assertEqual(_be32(jsb, 0x1C), 0)
        self.assertEqual(_be32(jsb, 0x18), 7)  # tidak di-replay, tidak diubah

    def test_dirty_journal_without_transactions(self) -> None:
        image, builder, _, _ = self._image("dirty.img", journal_dirty=True)
        self._recover(image)
        self._assert_clean(image, A_ORIG)
        jsb = self._journal_sb(image, builder)
        self.assertEqual(_be32(jsb, 0x1C), 0)
        self.assertEqual(_be32(jsb, 0x18), 1)

    def test_clean_journal_is_noop(self) -> None:
        path = os.path.join(self._dir.name, "clean.img")
        build_image(path, {"a.txt": A_ORIG, "b.txt": B_ORIG},
                    journal=True, journal_blocks=16, inodes=128)
        self._recover(Path(path))
        self._assert_clean(Path(path), A_ORIG)

    def test_replay_metadata_csum(self) -> None:
        image, builder, a, _ = self._image("metacsum.img",
                                           metadata_csum=True)
        log = JournalLog(image, builder, features=INCOMPAT_CSUM_V3)
        log.write_txn(1, [(a, b"METADATA-CSUM-OK")])
        log.write_superblock(start=1, sequence=1)
        set_recover(image, builder)

        self._recover(image)
        self._assert_clean(image, b"METADATA-CSUM-OK",
                           metadata_csum=True)
        self._assert_journal_csum(self._journal_sb(image, builder))

    # ------------------------------------------------------ revoke

    def test_revoke_cancels_earlier_write(self) -> None:
        image, builder, a, b = self._image("revoke.img")
        log = JournalLog(image, builder, features=INCOMPAT_CSUM_V2)
        log.write_txn(1, [(a, b"REVOKED-SHOULD--")])
        log.write_txn(2, [(a, b"AFTER-REVOKE----"),
                          (b, b"B-REVOKE-TXN-2--")])
        log.write_revoke_txn(3, [a])
        log.write_superblock(start=1, sequence=1)
        set_recover(image, builder)

        self._recover(image)
        self._assert_clean(image, A_ORIG, b"B-REVOKE-TXN-2--")

    def test_revoke_does_not_cancel_later_write(self) -> None:
        image, builder, a, _ = self._image("revoke_later.img")
        log = JournalLog(image, builder)
        log.write_txn(1, [(a, b"FIRST-WRITE-----")])
        log.write_revoke_txn(2, [a])
        log.write_txn(3, [(a, b"LATER-WRITE-----")])
        log.write_superblock(start=1, sequence=1)
        set_recover(image, builder)

        self._recover(image)
        self._assert_clean(image, b"LATER-WRITE-----")

    # ------------------------------------------------------ penolakan

    def test_bad_tag_checksum_rejected(self) -> None:
        image, builder, a, _ = self._image("bad_tag.img")
        log = JournalLog(image, builder, features=INCOMPAT_CSUM_V3)
        log.write_txn(1, [(a, b"BAD-CSUM-DATA---")])
        log.write_superblock(start=1, sequence=1)
        data = bytearray(image.read_bytes())
        data[builder.journal_block_list[2] * builder.block_size + 5] ^= 0xFF
        image.write_bytes(data)
        set_recover(image, builder)

        proc = self._recover(image, expect=1)
        self.assertIn(b"CORRUPT", proc.stderr)
        with Ext4FS(str(image), writable=False) as fs:
            self.assertEqual(fs.read_file("/a.txt"), A_ORIG)
            self.assertTrue(fs.sb.needs_recovery)

    def test_bad_commit_checksum_is_uncommitted(self) -> None:
        image, builder, a, _ = self._image("bad_commit.img")
        log = JournalLog(image, builder, features=INCOMPAT_CSUM_V3)
        log.write_txn(1, [(a, b"BAD-COMMIT-DATA-")])
        log.write_superblock(start=1, sequence=1)
        data = bytearray(image.read_bytes())
        data[builder.journal_block_list[3] * builder.block_size + 0x10] ^= 0xFF
        image.write_bytes(data)
        set_recover(image, builder)

        self._recover(image)
        self._assert_clean(image, A_ORIG)
        jsb = self._journal_sb(image, builder)
        self.assertEqual(_be32(jsb, 0x1C), 0)
        self.assertEqual(_be32(jsb, 0x18), 2)

    def test_bad_journal_superblock_checksum_rejected(self) -> None:
        image, builder, _, _ = self._image("bad_jsb.img")
        log = JournalLog(image, builder, features=INCOMPAT_CSUM_V3)
        log.write_superblock(start=1, sequence=1)
        data = bytearray(image.read_bytes())
        data[builder.journal_block_list[0] * builder.block_size + 0xFC] ^= 0xFF
        image.write_bytes(data)
        set_recover(image, builder)

        proc = self._recover(image, expect=1)
        self.assertIn(b"CORRUPT", proc.stderr)

    def test_unsupported_journal_features_rejected(self) -> None:
        cases = (
            ("fast_commit", INCOMPAT_FAST_COMMIT, 0, 1),
            ("async_commit", INCOMPAT_ASYNC_COMMIT, 0, 1),
            ("checksum_v1", 0, COMPAT_CHECKSUM, 1),
            ("multi_user", 0, 0, 2),
        )
        for name, features, compat, nr_users in cases:
            with self.subTest(name=name):
                image, builder, _, _ = self._image(name + ".img")
                log = JournalLog(image, builder, features=features)
                log.write_superblock(start=1, sequence=1, compat=compat,
                                     nr_users=nr_users)
                proc = self._recover(image, expect=1)
                self.assertIn(b"NOT_SUPPORTED", proc.stderr)

    def test_external_journal_rejected(self) -> None:
        image, builder, _, _ = self._image("external.img")
        JournalLog(image, builder).write_superblock(start=0, sequence=1)
        patch_superblock(image, builder, journal_dev=1)
        proc = self._recover(image, expect=1)
        self.assertIn(b"NOT_SUPPORTED", proc.stderr)

    def test_missing_journal_inode_rejected(self) -> None:
        image, builder, _, _ = self._image("no_journal_inode.img")
        JournalLog(image, builder).write_superblock(start=0, sequence=1)
        patch_superblock(image, builder, journal_inum=0)
        proc = self._recover(image, expect=1)
        self.assertIn(b"NOT_SUPPORTED", proc.stderr)


if __name__ == "__main__":
    unittest.main()
