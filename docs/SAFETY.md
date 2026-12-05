# Keselamatan data

Proyek ini menyentuh filesystem secara langsung. Satu bug bisa menghapus data.
Aturan di bawah berlaku untuk engine userspace **dan** driver kernel.

## Aturan wajib

1. **Jangan pernah** menguji pada partisi yang berisi data penting.
2. **Jangan pernah** menulis ke partisi yang sedang di-mount Linux (read-write).
   Dua writer = korupsi.
3. Selalu `umount` bersih dari Linux sebelum diakses dari Windows.
4. Backup dulu. Untuk partisi asli, buat image dengan `dd` atau gunakan snapshot
   VM. Untuk image file, salin file tersebut.
5. Jika filesystem ditandai `needs_recovery` (`INCOMPAT_RECOVER`) atau
   `s_state` tidak clean, **jangan menulis** dari jalur Python atau broker.
   Jalankan `e2fsck -f` di Linux. Engine C memang bisa me-replay journal
   internal, tetapi fitur itu baru diuji user-mode dan belum divalidasi kernel,
   jadi belum boleh diandalkan untuk data nyata.
6. Engine Python hanya boleh menulis jika journal bersih (`journal: clean`) atau
   tidak ada journal (`journal: none`). Journal kotor, journal external, orphan,
   MMP, quota, dan project quota **ditolak** oleh jalur Python. Engine C
   me-replay journal internal yang didukung saat mount R/W; journal external,
   `ASYNC_COMMIT`, `FAST_COMMIT`, dan checksum v1 tetap **ditolak**.
7. Setelah setiap operasi tulis: jalankan `e2fsck -fn <device>` di Linux.
   Hasilnya harus bersih, tanpa prompt interaktif.
8. Jangan melepas volume sistem `C:` atau volume yang dipakai pagefile saat
   mencoba mengosongkan drive letter untuk akses raw.
9. Broker tanpa Administrator **hanya memindahkan elevasi**, bukan menghilangkan
   risiko. Backup, larangan dua writer, pemeriksaan journal, dan `e2fsck -fn`
   tetap wajib.

## Untuk engine Python (M1)

Engine membuka sumber dengan mode baca (`rb`) secara default. Mode tulis hanya
aktif jika `writable=True` dan pemeriksaan berikut lolos:

- `s_state` valid (`EXT4_VALID_FS`) dan `needs_recovery == 0`;
- tidak ada `EXT4_ERROR_FS`, `RO_COMPAT_READONLY`, `RO_COMPAT_ORPHAN_PRESENT`;
- journal `none` atau `clean` (JBD2 `s_start == 0`, bukan external);
- tidak ada orphan inode, MMP, quota, atau project quota yang aktif;
- grup 0 tidak berstatus `BLOCK_UNINIT` (grup kosong lain diinisialisasi lazy);
- fitur `sparse_super2`, `meta_bg`, `bigalloc`, dan `inline_data` tidak aktif;
- ukuran superblock tidak melebihi device/partisi.

Penulisan metadata dilakukan **langsung tanpa commit jbd2**. Ini bukan operasi
atomic: crash di tengah transaksi bisa meninggalkan filesystem tidak konsisten.
Jika transaksi gagal, engine menandai `s_state` tidak clean dan tidak menulis
bitmap/GDT setengah jadi.

Direktori HTree (`EXT4_INDEX_FL`) ditulis dengan mengubahnya menjadi direktori
linear. Ini menghindari split/merge `dx_node`, tetapi menghilangkan index.
Jalankan `e2fsck -D` di Linux jika ingin meng-index ulang.

## Akses partisi fisik (raw)

- Jalankan PowerShell sebagai **Administrator**.
- Tutup Explorer, antivirus, dan aplikasi lain yang memakai disk.
- Windows biasanya menolak menulis ke `\\.\PhysicalDriveN` selama masih ada
  volume ter-mount di disk yang sama. Lepaskan drive letter volume tersebut
  lebih dulu; jangan lepaskan volume sistem.
- Gunakan perintah baca (`info`, `ls`, `cat`, `stat`) bila hanya ingin membaca.
- `--force` hanya melewati konfirmasi, **bukan** melewati pemeriksaan
  keselamatan filesystem.

Periksa status journal dan izin tulis sebelum menulis:

```powershell
ext4win doctor part:0:2
ext4win info   part:0:2
# journal       : clean
```

`doctor` menampilkan apakah proses berjalan sebagai Administrator, status
journal, state filesystem, dan alasan jika filesystem tidak boleh ditulis.
`--check-write` hanya menguji pembukaan device untuk write; tidak menulis data.
Daftar volume Windows yang masih ter-mount dapat diperiksa dengan
`Get-Partition -DiskNumber 0`.

Setelah menulis, verifikasi dari Linux:

```bash
sudo e2fsck -fn /dev/sdXN
sudo e2fsck -fn -D /dev/sdXN   # opsional: cek + index ulang direktori
```

### fsck otomatis saat boot

`fsck.mode=force fsck.repair=no` hanya menjamin pemeriksaan read-only jika
initramfs memakai systemd (`HOOKS` memuat `systemd`). Pada initramfs busybox
(`udev`), hook `fsck` mkinitcpio menjalankan `fsck -Ta -f` dan mengabaikan
`fsck.repair=no`, sehingga error yang dianggap aman bisa diperbaiki otomatis.

Untuk pemeriksaan read-only tanpa live USB pada initramfs busybox, boot dengan
`break=premount fsck.mode=skip`, lalu jalankan `e2fsck -fn` sebelum root
di-mount. Rincian ada di [`VALIDATION.md`](VALIDATION.md).

## Broker tanpa Administrator (service)

Broker memungkinkan CLI berjalan sebagai user biasa, tetapi menambah permukaan
keamanan yang harus dijaga:

- Service `ext4win-broker` berjalan sebagai **`LocalSystem`** dan membuka raw
  disk hanya untuk device/offset/size yang tercatat di
  `C:\ProgramData\ext4win\broker.ini`.
- Config dan binary **hanya bisa ditulis Administrator/SYSTEM**; user pemasang
  hanya mendapat `(R)` pada config dan `(RX)` pada binary/direktori. Jangan
  mengubah ACL ini.
- Allowlist **hanya** bisa diubah dengan menjalankan ulang
  `broker\install-broker.ps1` secara elevated. Jangan mengedit config manual.
- Named pipe hanya menerima SID user pemasang + SYSTEM/Administrators;
  `NT AUTHORITY\NETWORK` ditolak. Tidak ada listener jaringan.
- Banyak reader boleh bersamaan; writer bersifat eksklusif.
- `--force` / `EXT4WIN_ASSUME_YES=1` tetap **hanya** melewati konfirmasi.
  Pemeriksaan journal, fitur filesystem, dan batas allowlist tidak dilewati.
- Jalankan installer hanya dari source yang dipercaya. Siapa pun yang bisa
  mengganti `Ext4WinBroker.exe` atau `broker.ini` efektif memiliki akses
  SYSTEM ke raw disk.

Jika broker di-uninstall, hentikan service dan hapus service sebelum mengganti
binary. Opsi `-RemoveData` juga menghapus config/log.

## Hasil validasi partisi asli (2026-10-27)

Uji tulis pertama pada partisi ext4 asli sudah dilakukan pada `part:0:4`
(CachyOS, 40,2 GB, `metadata_csum`, journal bersih):

- backup 512 MB pertama + verifikasi SHA-256;
- dry-run pada sparse image 40 GB dari metadata asli;
- tulis `/ext4win-test.txt` (77 byte, inode 892, blok data 9283);
- tulis kedua lewat broker sebagai user biasa: `/ext4win-broker-test.txt`
  (156 byte, inode 901, blok data 9284);
- baca balik identik, semua checksum superblock/GDT/bitmap/inode/dir tail valid;
- free count konsisten, masing-masing tulis mengubah 8 blok dan semuanya berada
  di dalam backup 512 MB;
- service broker berjalan sebagai `LocalSystem`, StartMode `Auto`; ACL config
  read-only untuk user terverifikasi;
- 12 reader paralel + 8 proses CLI paralel berhasil; writer-lock eksklusif.

Rincian dan hash ada di [`VALIDATION.md`](VALIDATION.md).

**Status verifikasi:** `e2fsck -fn` sudah dijalankan secara valid dari
initramfs systemd CachyOS sebelum root di-mount (2026-10-27 22:25), dengan
`fsck.mode=force fsck.repair=no`. Kelima pass selesai; tidak ada error
konsistensi. Satu pesan `Inode 2273492 extent tree ... Optimize? no` adalah
saran optimasi non-fatal di luar area tulis ext4win (inode 892/901, blok
≤ 9284). `fsck.fat` pada `/dev/sda1` (ESP) juga bersih; peringatan exFAT
`/dev/sda5` berasal dari partisi lain dan bukan bagian validasi ini.

Dua file uji sudah dihapus (diverifikasi 2026-10-29 lewat mount read-only).
Jangan menjalankan e2fsck dari
sistem yang sedang memakai partisi target (mis. root `/`); hasilnya tidak valid
karena journal tidak di-replay. Jika ingin mengulang, gunakan live USB atau
initramfs sebelum root di-mount.

Pelajaran dari validasi:

- Backup 512 MB hanya aman untuk perubahan di grup 0. Untuk operasi lain,
  buat backup penuh atau snapshot; jangan mengandalkan backup sebagian.
- GDT 64-byte menyimpan checksum bitmap 32-bit (low 16 di `0x18/0x1A`, high 16
  di `0x38/0x3A`). Keduanya wajib ditulis; regression test mengunci hal ini.
- Checksum inode, tail direktori, dan tail extent memakai seed per-inode yang
  memasukkan `i_generation`, bukan hanya `s_csum_seed` dan nomor inode.
- Writer hanya memperbarui primary superblock/GDT. Backup superblock/GDT di grup
  lain masih kondisi lama; `e2fsck -n` tidak memperbaruinya. Jalankan
  `e2fsck -fy`/`tune2fs` secara eksplisit hanya jika diperlukan.

## Mount read-only WinFsp (File Explorer)

Drive `Z:` dipakai untuk inspeksi dan copy read-only. Pertahanan berlapis:

- device dibuka `writable=False` (broker tidak diizinkan menulis untuk mount
  ini);
- semua callback yang mengubah data (`write`, `set_file_size`, `rename`,
  `delete`, `set_basic_info`) melempar `STATUS_MEDIA_WRITE_PROTECTED`;
- volume dibuat dengan `read_only_volume=1`.

Yang tetap harus diperhatikan:

- **Jangan** mount saat CachyOS sedang berjalan, hibernasi, atau dalam keadaan
  tidak bersih. Mount read-only tidak me-replay journal; hasil baca bisa tidak
  konsisten. Journal partisi ini sudah diperiksa bersih.
- WinFsp **bukan** pengganti `e2fsck`. Jangan gunakan drive ini untuk
  memperbaiki filesystem.
- Security descriptor adapter saat ini memberi `Everyone` akses penuh pada
  volume read-only. Artinya **semua user lokal** yang bisa melihat drive dapat
  membaca isi partisi. Pada mesin bersama, batasi descriptor atau gunakan CLI
  dengan ACL yang sesuai.
- WinFsp adalah driver kernel pihak ketiga bertanda tangan. Pemasangan butuh
  Administrator, tetapi pemakaian harian dan auto-start tidak. Proses mount
  yang berhenti hanya melepas drive; tidak menulis ke partisi.
- Auto-start memakai shortcut Startup user dan `Z:` tetap. Hentikan dengan
  `scripts\ext4win-winfsp-stop.ps1`.

## Tanda bahaya pada image/partisi

Engine akan menolak atau memberi peringatan jika:

- `s_magic != 0xEF53`;
- ukuran inode di luar 128..block_size;
- `s_desc_size` tidak valid untuk feature `64bit`;
- extent header magic salah;
- `rec_len` direktori tidak masuk akal;
- checksum metadata tidak cocok (peringatan; bisa jadi image memang korup);
- journal kotor/external, `needs_recovery`, `ASYNC_COMMIT`, `FAST_COMMIT`, atau
  checksum journal v1 (engine C hanya me-replay format yang didukung dan tetap
  menolak sisanya);
- grup 0 `BLOCK_UNINIT`, `sparse_super2`, `meta_bg`, `bigalloc`, `inline_data`,
  quota, atau project quota aktif (penulisan ditolak).

## Driver kernel `ext4drv`

Driver kernel adalah jalur utama proyek. Aturan tambahan:

### Install/uninstall driver

- **Setup Otomatis** dan `app\install.ps1 -InstallDriver` hanya untuk
  VM/komputer uji. Test signing tidak diaktifkan tanpa konfirmasi eksplisit.
- Install/update dan uninstall ditolak jika masih ada volume ext4 ter-mount.
  Unmount lewat aplikasi/Explorer lebih dulu.
- Uninstall mencabut `AllowWrite`/`WriteVolumeUuid` sebelum menghentikan
  service. Jika service tidak berhenti, jangan paksa hapus file driver;
  unmount volume lalu ulangi.
- Sertifikat uji di `LocalMachine\Root` dan `TrustedPublisher` tidak dihapus
  otomatis. Hapus manual lewat `certlm.msc` setelah tidak diperlukan.
- MSI dari release memakai `Ext4WinCleanup.exe` saat uninstall. Helper itu
  menolak uninstall jika masih ada drive ext4 ter-mount, mencabut policy,
  menghentikan/menghapus service, lalu menghapus data driver. Jangan mencampur
  MSI dengan `install.ps1`/`uninstall.ps1` pada mesin yang sama.
- Driver di zip release adalah build uji dengan sertifikat sementara runner
  GitHub. Jangan memakai sertifikat itu untuk mesin produksi; verifikasi hash
  dan uji hanya di VM/VHD dengan test signing.

### Mode tulis berlapis

1. Driver **selalu** mount read-only terlebih dahulu.
2. Mode R/W hanya dibuka jika **kedua** syarat berikut terpenuhi:
   - `HKLM\SYSTEM\CurrentControlSet\Services\ext4drv\AllowWrite` = DWORD `1`;
   - `WriteVolumeUuid` = UUID ext4 target (32 digit hex, boleh dengan tanda
     hubung), dan UUID itu sama dengan `s_uuid` superblock.
3. Tanpa `WriteVolumeUuid`, `AllowWrite=1` **tidak** membuka R/W. Semua volume
   tetap read-only. Ini mencegah partisi Linux live ikut terbuka hanya karena
   saklar global.
4. Kebijakan dibaca ulang pada setiap mount. Mengubah registry tidak mengubah
   mode volume yang sedang ter-mount; lepas dan mount ulang volume tersebut.
5. Engine tetap menolak R/W bila `s_state` tidak valid **dan tidak ada
   journal**, `EXT4_ERROR_FS`, orphan, external journal, `ASYNC_COMMIT`,
   `FAST_COMMIT`, checksum journal v1, `meta_bg`, `bigalloc`, `inline_data`,
   quota, project, MMP, encrypt, casefold, `sparse_super2`, atau GDT checksum
   lama tanpa `metadata_csum`. Journal internal yang kotor/`INCOMPAT_RECOVER`
   akan di-replay otomatis lebih dulu (diuji user-mode, belum divalidasi
   kernel).

Contoh mengizinkan **hanya** UUID scratch `e1f44ae1...`:

```powershell
$k = 'HKLM:\SYSTEM\CurrentControlSet\Services\ext4drv'
New-ItemProperty $k -Name AllowWrite -PropertyType DWord -Value 1 -Force
New-ItemProperty $k -Name WriteVolumeUuid -PropertyType String `
  -Value 'e1f44ae16eb741c78305f3bedaed0cf0' -Force
```

Mematikan kembali (wajib setelah validasi):

```powershell
Remove-ItemProperty $k -Name AllowWrite -ErrorAction SilentlyContinue
Remove-ItemProperty $k -Name WriteVolumeUuid -ErrorAction SilentlyContinue
```

**Jangan pernah** memakai UUID partisi live `d61889ca48a14a0eb367f3bb4c68814b`
selama validasi. Script `tests\validate_driver.ps1` menolak UUID tersebut dan
hanya membuat/meng-attach VHD scratch di `C:\ProgramData\ext4drv-validation`.

### Crash consistency

Engine C sudah membuat transaksi JBD2 untuk metadata saat menulis
(descriptor/data/commit, flush, checkpoint, lalu membersihkan journal) dan
me-replay JBD2 saat mount. Karena itu:

- mount R/W menghapus `EXT4_VALID_FS` sehingga filesystem ditandai tidak clean;
- unmount bersih menulis `EXT4_VALID_FS` setelah commit/checkpoint selesai;
- write/flush gagal menulis `EXT4_ERROR_FS` (tanpa `VALID_FS`);
- filesystem dengan `s_last_orphan != 0` / `ORPHAN_PRESENT` masih ditolak;
- crash saat volume R/W **wajib** diikuti `e2fsck -f` dari Linux sebelum
  mount R/W berikutnya. Journal membantu konsistensi metadata, tetapi bukan
  pengganti fsck.

Commit dan replay JBD2 sudah diuji user-mode, termasuk fault injection dan
wrap-around journal. Validasi power-loss nyata di VM belum dilakukan.

### Batasan yang diketahui

- Direktori HTree di-deindex menjadi linear saat ditulis; index hilang sampai
  `e2fsck -D` dijalankan di Linux.
- FCB di-key berdasarkan inode dengan satu path. Hardlink yang dibuka
  bersamaan dapat membuat delete/rename mengarah ke nama yang salah.
- Belum ada orphan handling (filesystem dengan orphan ditolak), inline data,
  bigalloc, quota, project, MMP, encrypt, casefold, atau verity. Commit dan
  replay JBD2 sudah didukung dan diuji user-mode, tetapi belum diuji runtime
  kernel atau power-loss nyata.
- Driver belum pernah dijalankan di mesin ini; validasi runtime masih menunggu
  test signing + reboot + hak Administrator.

## Test signing (untuk driver kernel)

Hanya untuk VM/mesin uji, bukan produksi:

```powershell
# PowerShell Administrator
bcdedit /set testsigning on
# reboot
```

Setelah reboot, pasang sertifikat uji dan jalankan validasi scratch:

```powershell
powershell -ExecutionPolicy Bypass -File tests\validate_driver.ps1
```

Script akan menolak berjalan bila test signing belum aktif. Untuk mengaktifkan
langsung dari script:

```powershell
powershell -ExecutionPolicy Bypass -File tests\validate_driver.ps1 -EnableTestSigning
# reboot, lalu jalankan tanpa -EnableTestSigning
```

Jangan aktifkan test signing di mesin produksi. Secure Boot harus nonaktif
(atau kebijakan test signing khusus) agar driver uji bisa dimuat.

## Lisensi & patent

Jangan menyalin kode driver komersial (Paragon, dll). Implementasi harus ditulis
sendiri atau dari sumber berlisensi kompatibel (mis. Ext2Fsd = GPL).
