# Roadmap

Estimasi di bawah adalah untuk **satu developer berpengalaman Windows kernel + ext4**,
bekerja penuh waktu, dengan VM test dan image disk yang bisa di-`fsck`.

## M0 — Engine referensi userspace (read-only)

**Status: selesai.**

- Parser superblock, group descriptor, inode, extent tree, block map klasik.
- Verifikasi checksum crc32c (superblock, GDT, inode, bitmap).
- Direktori linear dan HTree (baca).
- CLI untuk inspeksi dan extract image (`info`, `ls`, `cat`, `stat`, `tree`, `extract`).
- Mini-mkfs untuk membuat fixture test yang valid.
- Unit test suite (`tests/test_ext4.py`).

**Keluaran:** `ext4ref/`, `tools/mkfs_ext4.py`, `tests/test_ext4.py`.

## M1 — Tulis penuh di userspace (Python)

**Status: selesai.**

- Alokasi/pelepasan blok (block bitmap + group descriptor + superblock counter).
- Alokasi inode (inode bitmap).
- Insert/split/rebuild extent tree (termasuk depth > 0 dan checksum tail).
- Tambah/hapus/rename entry direktori linear.
- Tulis ke direktori HTree dengan **de-index otomatis** (flag `EXT4_INDEX_FL`
  dihapus, entry ditulis ulang sebagai direktori linear yang valid).
- Update semua checksum on-disk (`metadata_csum`, GDT, inode, bitmap, directory
  tail checksum).
- Inisialisasi lazy grup kosong `uninit_bg` (`BLOCK_UNINIT`/`INODE_UNINIT`) saat
  alokasi pertama, termasuk rebuild bitmap dan update `itable_unused`.
- Penolakan fitur berisiko untuk tulis (engine Python `ext4ref`):
  `sparse_super2`, `meta_bg`, `bigalloc`, `inline_data`, quota, project quota,
  MMP, orphan, dan journal kotor/external.
- Penulisan Python ke filesystem ber-journal **hanya jika journal bersih**
  (`s_state` valid, `needs_recovery=0`, JBD2 `s_start=0`); engine C melakukan
  replay otomatis (lihat M3).
- CLI write: `mkdir`, `put`, `rm`, plus `doctor` untuk diagnostik read-only.
- Unit test suite komprehensif (`tests/test_write.py`, `tests/test_journal.py`,
  `tests/test_uninit.py`).

**Keluaran:** `ext4ref/writer.py`, `ext4ref/cli.py`, `tests/test_write.py`,
`tests/test_journal.py`.

## M1.5 — Partisi Linux asli & mount drive letter

**Status: implementasi selesai; validasi baca/tulis pada partisi asli selesai
(2026-10-27), `e2fsck -fn` bersih dari initramfs CachyOS sebelum root
di-mount.**

- Deteksi partisi Linux lewat parser langsung MBR/EBR/GPT, dengan PowerShell
  `Get-Partition` sebagai fallback; probe magic ext4 sebelum membuka partisi.
- `RawPartitionDevice`: `CreateFileW` ke `\\.\PhysicalDriveN`, read-modify-write
  per sektor, bounds check, `fsync`, deteksi sector size 512/4096.
- Spec CLI: `part:auto`, `part:DISK:PART`, `raw:PATH:OFFSET:SIZE`, `disk:N`.
- Perintah `doctor`: cek hak Administrator, volume Windows yang ter-mount,
  status journal, `needs_recovery`, `metadata_csum`, dan izin tulis; opsi
  `--check-write` mencoba membuka device fisik untuk write tanpa menulis data.
- Konfirmasi tulis perangkat fisik (`--force` / `EXT4WIN_ASSUME_YES=1`).
- Peringatan volume Windows yang masih ter-mount di disk yang sama, plus pesan
  error yang menjelaskan cara melepas drive letter.
- `mount` drive letter memakai folder staging + `subst` + sinkronisasi dua arah,
  dengan manifest hash dan `unmount` yang menyinkronkan perubahan terakhir.
- Unit test offset image, spec `raw:`, deteksi partisi, dan parsing volume.
- Validasi nyata: `part:0:4` (CachyOS, 40,2 GB, `metadata_csum` + `64bit`),
  backup 512 MB + verifikasi SHA-256, dry-run sparse 40 GB, tulis
  `/ext4win-test.txt`, baca balik, audit checksum dan free count. Hanya 8 blok
  berubah. Detail: `docs/VALIDATION.md`.

**Sisa pekerjaan:**

- ~~Jalankan `sudo e2fsck -fn /dev/<partisi>` dari live Linux~~ **Selesai
  2026-10-27**: dijalankan dari initramfs CachyOS sebelum root di-mount;
  bersih, hanya satu saran optimasi extent tree non-fatal pada inode 2273492
  di luar area tulis.
- Uji `mkdir`, `rm`, `mount`, dan `unmount` pada partisi asli (saat ini baru
  `put` + baca balik yang divalidasi nyata).
- Uji integrasi multi-grup nyata untuk inisialisasi `uninit_bg` (saat ini
  inisialisasi bitmap grup kosong baru diuji dengan fake FS).
- Verifikasi backup superblock/GDT setelah tulis (writer hanya menulis primary).
- `mount` masih menelusuri seluruh filesystem untuk ekstraksi; partisi 40 GB
  tidak praktis. Perlu pruning traversal berbasis `extract_paths` atau desain
  mount lain (mis. driver kernel) sebelum mount partisi besar dipakai.

**Keluaran:** `ext4ref/device.py`, `ext4ref/partition.py`, `ext4ref/source.py`,
`ext4ref/mounter.py`, `tests/test_partition.py`.

## M1.6 — Broker akses tanpa Administrator

**Status: selesai & tervalidasi baca/tulis (2026-10-27); mount partisi besar
belum tervalidasi.**

- Service Windows `ext4win-broker` berjalan sebagai `LocalSystem`, membuka raw
  disk sesuai allowlist, dan melayani I/O lewat named pipe.
- Instalasi sekali via UAC: kompilasi C#, resolve `part:`/`raw:` saat elevated,
  tulis `broker.ini`, set ACL, pasang service Auto, smoke test.
- Allowlist device/offset/size tidak bisa diubah user; config read-only (`R`),
  binary `(RX)`.
- Pipe hanya untuk SID user pemasang + SYSTEM/Administrators; `NETWORK` ditolak.
- Protokol biner `E4BR` v1: hello/read/write/flush, chunk maksimum 1 MiB,
  alignment + read-modify-write per sector, flush ke raw disk.
- Pipe multi-instance + `ReaderWriterLockSlim`: banyak reader, writer eksklusif;
  client retry saat pipe sibuk.
- Integrasi `--broker` pada `doctor`, `info`, `ls`, `cat`, `stat`, `tree`,
  `extract`, `mkdir`, `put`, `rm`, `mount`, dan `partitions`.
- 18 unit test broker (config, resolve, protokol fake pipe), total 90 test OK.
- Validasi partisi asli sebagai user biasa: baca, tulis 156 byte, baca balik,
  audit checksum, 12 reader paralel, 8 CLI paralel, writer-lock, ACL.
- Detail: `broker/README.md` dan `docs/VALIDATION.md`.

**Sisa pekerjaan:**

- `mount --broker` pada partisi 40 GB belum tervalidasi; uji pertama timeout
  karena traversal seluruh filesystem, bukan karena broker.
- ~~Jalankan `e2fsck -fn` setelah semua uji tulis selesai.~~ **Selesai
  2026-10-27** (initramfs CachyOS sebelum root di-mount; bersih).
- Pertimbangkan rotasi log dan pembatasan ukuran log service.

## Jalur read-only untuk File Explorer (WinFsp)

**Status: selesai & tervalidasi (2026-10-29).**

Saat itu driver WDM M2 belum bisa dibangun (WDK/MSVC belum terpasang) dan belum
ada VM test. Agar partisi ext4 tetap muncul di File Explorer tanpa menunggu WDM,
dipakai WinFsp 2.1.25156 (driver kernel bertanda tangan) dengan adapter
userspace. Sejak 2026-11-02 WDK sudah terpasang dan `ext4drv.sys` bisa
dibangun; WinFsp tetap dipertahankan sebagai jalur baca harian.

- `ext4ref/winfsp_fs.py`: operasi WinFsp read-only (`read`, `read_directory`,
  `get_file_info`, `get_security_*`), symlink following, write guard.
- `ext4ref/fs.py`: `read_file_range`, cache blok tabel inode (prefetch 1 MiB),
  cache `listdir` read-only.
- `ext4ref/cli.py`: perintah `winfsp`.
- `scripts/ext4win-winfsp*.{cmd,vbs,ps1}`: launcher, auto-start, stop.

Yang belum:

- Performa listing pertama direktori sangat besar (mis. `/usr/bin` 3466 entri)
  masih beberapa detik karena resolusi symlink: 9,4 s lewat Explorer/PowerShell;
  listing berikutnya 1,25 s. Cache internal `read_directory` sendiri 7,7 s
  (pertama) dan ~0 s (berikutnya).
- Copy read-only tervalidasi: `libLLVMSupport.a` 18,5 MB pada 21,5 MB/s dengan
  SHA-256 identik terhadap pembacaan langsung; write ditolak
  `STATUS_MEDIA_WRITE_PROTECTED`. Detail: `docs/VALIDATION.md` bagian 10.
- WinFsp tidak menghilangkan kebutuhan WDM untuk validasi kernel; WDM M2 tetap
  target jangka panjang di VM.

## M2 — Driver kernel read-only (C / WDM)

**Status: build + signing selesai (2026-11-02); runtime belum divalidasi.**

- Porting engine inti ke C portable tanpa dependensi kernel: `ext4core/`
  (`ext4_core.c`, `ext4_crc32c.c`, `ext4_write.c`).
- Abstraksi perangkat blok `ext4_blkdev_t` yang kompatibel dengan userspace &
  kernel.
- Driver WDM filesystem (`FILE_DEVICE_DISK_FILE_SYSTEM`),
  `IoRegisterFileSystem`, `IoUnregisterFileSystem`.
- `IRP_MN_MOUNT_VOLUME`: verifikasi magic `0xEF53`, inisialisasi VCB, root FCB,
  pasang VPB.
- Dispatch `CREATE`, `CLEANUP`, `CLOSE`, `READ`, `QUERY_INFORMATION`,
  `DIRECTORY_CONTROL`, termasuk beberapa format `FileId*DirectoryInformation`.
- WDK 10.0.26100 + VS2022 Build Tools terpasang; `ext4drv.sys` + katalog
  test-signed berhasil dibangun.
- Fixture VHD scratch + verifier + script validasi runtime sudah disiapkan
  (`tests/scratch_vhd.py`, `tests/verify_scratch_rw.py`,
  `tests/validate_driver.ps1`).

**Blocker runtime:** test signing belum aktif, sesi non-admin, dan reboot
diperlukan. Tidak ada VM test di mesin ini. Kode belum boleh diklaim teruji
sampai `tests/validate_driver.ps1` lulus.

**Keluaran:** `ext4core/`, `driver/src/`, `driver/ext4drv.vcxproj`,
`driver/ext4drv.inf`, `tests/validate_driver.ps1`.

## M3 — Driver kernel read/write

**Status: implementasi + validasi user-mode selesai; validasi kernel pending.**

- `WRITE`, `SET_INFORMATION` (delete/rename/set EOF/hardlink), `FLUSH_BUFFERS`,
  `SHUTDOWN`, `SET_VOLUME_INFORMATION`.
- Alokasi blok/inode di kernel melalui engine `ext4_write.c` yang sama dengan
  harness user-mode.
- Sparse write/truncate grow (hole), extent tree depth > 0, de-index HTree.
- Hardlink: `ext4_link()`/`ext4_link_path()` menghitung `i_links_count`,
  mendukung alias lintas direktori, dan menolak direktori, nama konflik, serta
  link count berlebih. Driver menangani `FileLinkInformation` dan
  `FileLinkInformationEx` lewat `Ext4SetLinkInformation()`; path absolut
  (`RootDirectory == NULL`) dan relatif (`RootDirectory` + nama, volume sama)
  didukung. Handle volume lain ditolak `STATUS_NOT_SAME_DEVICE`.
- Symlink: `ext4_symlink()` untuk target `<= 60` byte sebagai fast symlink
  (target di `i_block`, `i_blocks == 0`) dan target lebih panjang sebagai slow
  symlink berbasis extent. `ext4_readlink()` membaca keduanya. Symlink
  dihapus/rename seperti file biasa. `ext4_convert_symlink_path()` mengonversi
  file reguler kosong menjadi symlink tanpa mengganti inode (dipakai driver
  untuk `FSCTL_SET_REPARSE_POINT`/`mklink`); `ext4_convert_dir_symlink_path()`
  melakukan hal yang sama untuk direktori kosong (`mklink /D`, membebaskan blok
  direktori dan menurunkan `used_dirs_count`); `ext4_replace_symlink_path()`
  mengganti target symlink yang sudah ada (nlink 1) pada inode yang sama;
  `ext4_revert_symlink_path()` melakukan kebalikannya untuk
  `FSCTL_DELETE_REPARSE_POINT` (hanya nlink 1).
- Kebijakan tulis berlapis: default RO; R/W hanya dengan `AllowWrite=1` **dan**
  `WriteVolumeUuid` yang cocok. Policy dibaca ulang setiap mount.
- Mount R/W menandai `s_state=0`; unmount mengembalikan `VALID`/`ERROR_FS`.
- Replay JBD2 otomatis saat mount R/W: superblock v1/v2, tag legacy 32/64-bit,
  checksum v2/v3, revoke, escape, dua fase scan (revoke lalu replay), dan
  wrap-around log. Urutan: replay data + flush → reset journal superblock
  (`s_start=0`, `s_sequence=end+1`, `s_head`) + flush → remount → bersihkan
  `INCOMPAT_RECOVER`/set `VALID_FS` + flush. Journal external, `ASYNC_COMMIT`,
  `FAST_COMMIT`, dan checksum v1 ditolak.
- Commit JBD2 sisi tulis: metadata ditahan di memori per transaksi, lalu
  descriptor + data + commit ditulis ke journal, di-flush, di-checkpoint ke
  lokasi asli, dan journal dibersihkan (`s_start=0`, sequence + 1, `s_head`).
  Blok data file memakai `dev_write_data()` (ordered mode) sehingga tidak
  memenuhi journal. Descriptor dipecah bila tag melebihi satu blok;
  wrap-around, checksum v2/v3, dan blok 1K/4K diuji user-mode.
- Aplikasi kontrol WinForms (`app/Ext4WinControl.cs`, build dengan
  `app/build-app.ps1`): setup otomatis, install/start/stop/uninstall service,
  scan superblock ext4, mount/unmount drive letter, baca UUID, dan atur
  `AllowWrite`/`WriteVolumeUuid` dengan proteksi UUID partisi live dan UUID
  nol. Uninstall mencabut policy, menghapus service, dan menghapus file driver.
  `app/install.ps1` mendaftarkan aplikasi di Settings > Apps dan menyediakan
  `app/uninstall.ps1` untuk uninstall penuh. `installer/Product.wxs` +
  `installer/build-msi.ps1` membuat MSI per-machine; helper
  `app/Ext4WinCleanup.cs` menangani uninstall MSI dengan guard volume ext4.
  `.github/workflows/release.yml` membangun EXE, MSI, dan driver uji di runner
  Windows. Build CI v0.2.1 berhasil menghasilkan ketiga artefak; install/uninstall
  MSI belum diuji runtime.
- File > 4 GiB: fixture sparse 5 GiB (`ext4ref/mkfs.py` dengan `sparse=True`
  memakai `FSCTL_SET_SPARSE` di Windows), harness `pread`, dan test truncate
  hole + pwrite di atas 4 GiB. Verifier membaca image besar tanpa memuat
  seluruh isi ke memori.
- **138 unit test userspace lulus**, termasuk matriks block/inode/checksum,
  multi-grup, journal kotor, replay JBD2 (21 test: superblock v1/v2, tag
  32/64-bit, checksum v2/v3, revoke, escape, wrap-around, metadata_csum,
  penolakan fitur/checksum rusak), `RECOVER`, `BIGALLOC`, `inline_data`,
  hardlink, symlink fast/exact-60/slow, symlink di komponen tengah path,
  konversi file kosong dan direktori kosong menjadi symlink dan sebaliknya,
  penggantian target symlink, file > 4 GiB, dan jaminan RO tidak menulis.
- Uji tambahan di harness C (`ext4ctl`): round-trip 1K/4K dengan/tanpa
  checksum journal, transaksi multi-descriptor, wrap-around 300 transaksi,
  injeksi kegagalan tulis, dan replay `e2fsck -fy`.

**Sisa pekerjaan:**

- Jalankan `tests/validate_driver.ps1` sebagai Administrator setelah
  mengaktifkan test signing dan reboot — pada VHD scratch saja. Script sudah
  memuat uji hardlink RW (`fsutil hardlink create`).
- Uji crash consistency dengan snapshot VM: matikan paksa saat write, lalu
  `e2fsck -fn` di Linux.
- Validasi `e2fsck` nyata atas hasil tulis driver.
- Kompilasi dan uji aplikasi kontrol `app/Ext4WinControl.exe` di Windows
  (install service, scan UUID, mount RO/RW, unmount) pada VHD scratch.
- Orphan handling (saat ini `s_last_orphan`/`ORPHAN_PRESENT` ditolak).
  ~~Replay JBD2 dan recovery `RECOVER`~~ **selesai** (2026-11-10) di engine C.
  ~~Commit JBD2 sisi tulis~~ **selesai** (2026-12-05) di engine C: transaksi
  descriptor/data/commit/checkpoint, multi-descriptor, wrap-around, csum
  v2/v3, dan uji crash injeksi tulis + replay `e2fsck`; validasi kernel belum.
- ~~Expose symlink sebagai reparse point Windows (`FSCTL_GET_REPARSE_POINT`,
  `FileAttributeTagInformation`)~~ **Implementasi selesai** (2026-11-09):
  atribut reparse, tag direktori, FSCTL_GET_REPARSE_POINT; target absolut
  dinormalisasi menjadi relatif. `FSCTL_SET_REPARSE_POINT` + `mklink` sudah
  menangani symlink file (target relatif atau absolut same-volume).
  `FSCTL_DELETE_REPARSE_POINT` mengubah symlink nlink 1 menjadi file kosong,
  dan CreateFile biasa mengikuti symlink final lewat `STATUS_REPARSE`.
  `FILE_SUPPORTS_REPARSE_POINTS` diiklankan. Symlink di komponen tengah path
  (`dirlink\file.txt`) diikuti `ext4_resolve_intermediate()` untuk create,
  rename, dan hardlink (target relatif/absolut, `.`/`..`, maks. 40 link).
  `mklink /D` mengubah direktori kosong menjadi symlink pada inode yang sama,
  dan target symlink yang sudah ada bisa diganti pada inode yang sama.
  Belum diuji runtime. Symlink di komponen tengah diselesaikan engine;
  trailing separator (`dirlink\`) dikembalikan sebagai `STATUS_REPARSE`
  dengan `Reserved` 2 byte.
- xattr/ACL.

**Risiko:** sangat tinggi. Wajib memakai image disk disposable dan backup.
Partisi live `Z:`/`part:0:4` tidak boleh dipakai sampai scratch validation dan
`e2fsck` lulus.

## M4 — Hardening & fitur lanjut

**Estimasi: berkelanjutan.**

- 64-bit block numbers lanjut, flex_bg, meta_bg, bigalloc.
- HTree hash (half_md4/tea) untuk lookup cepat di partisi berukuran besar,
  termasuk re-index setelah de-index.
- xattr, ACL, sparse file, inline data, project quota.
- Verity/encryption: **tidak didukung** (butuh kripto + kebijakan OS).
- `fsck` compatibility matrix dan fuzzing image.
