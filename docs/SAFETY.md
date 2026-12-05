# Keselamatan data

Proyek ini menyentuh filesystem secara langsung. Satu bug bisa menghapus data.
Aturan di bawah berlaku untuk CLI native `ext4win` **dan** driver kernel.

## Aturan wajib

1. **Jangan pernah** menguji pada partisi yang berisi data penting.
2. **Jangan pernah** menulis ke partisi yang sedang di-mount Linux (read-write).
   Dua writer = korupsi.
3. Selalu `umount` bersih dari Linux sebelum diakses dari Windows.
4. Backup dulu. Untuk partisi asli, buat image dengan `dd` atau gunakan snapshot
   VM. Untuk image file, salin file tersebut.
5. Jika filesystem ditandai `needs_recovery` (`INCOMPAT_RECOVER`) atau
   `s_state` tidak clean, jangan menulis sebelum journal di-replay dan
   `e2fsck` dijalankan. `ext4win recover` hanya me-replay journal internal yang
   didukung; journal external, `ASYNC_COMMIT`, `FAST_COMMIT`, dan checksum
   journal v1 tetap ditolak.
6. Setelah setiap operasi tulis: jalankan `e2fsck -fn <device>` di Linux.
   Hasilnya harus bersih, tanpa prompt interaktif.
7. Jangan melepas volume sistem `C:` atau volume yang dipakai pagefile saat
   mencoba mengosongkan drive letter untuk akses raw.
8. `--force` / `EXT4WIN_ASSUME_YES=1` hanya melewati konfirmasi, bukan
   pemeriksaan keselamatan filesystem.

## Akses partisi fisik (raw)

- Jalankan PowerShell sebagai **Administrator**.
- Tutup Explorer, antivirus, dan aplikasi lain yang memakai disk.
- Windows biasanya menolak menulis ke `\\.\PhysicalDriveN` selama masih ada
  volume ter-mount di disk yang sama. Lepaskan drive letter volume tersebut
  lebih dulu; jangan lepaskan volume sistem.
- Gunakan perintah baca (`info`, `ls`, `cat`, `stat`) bila hanya ingin membaca.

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

## Batasan engine tulis

- Blok data ditulis langsung (ordered mode); metadata memakai transaksi JBD2.
  Crash dapat menghilangkan operasi terakhir, tetapi integritas metadata
  diverifikasi dengan `e2fsck`.
- Backup superblock/GDT di grup lain tidak diperbarui.
- Journal external, `ASYNC_COMMIT`, `FAST_COMMIT`, quota, project quota, MMP,
  `bigalloc`, `inline_data`, `meta_bg`, `sparse_super2`, dan fitur yang belum
  didukung ditolak untuk mode tulis.
- Direktori HTree ditulis sebagai direktori linear (flag index dihapus) sampai
  di-index ulang dengan `e2fsck -D`.
- Status validasi: baca/tulis image dan replay journal sudah diuji dengan
  `e2fsck -fn` bersih. Tulis partisi fisik dengan CLI native **belum**
  dijalankan; jangan menganggapnya tervalidasi.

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

Driver kernel adalah komponen eksperimental. Aturan tambahan:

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

**Jangan pernah** memakai UUID partisi live
`d61889ca48a14a0eb367f3bb4c68814b` selama validasi.

### Crash consistency

Engine C membuat transaksi JBD2 untuk metadata saat menulis
(descriptor/data/commit, flush, checkpoint, lalu membersihkan journal) dan
me-replay JBD2 saat mount. Karena itu:

- mount R/W menghapus `EXT4_VALID_FS` sehingga filesystem ditandai tidak clean;
- unmount bersih menulis `EXT4_VALID_FS` setelah commit/checkpoint selesai;
- write/flush gagal menulis `EXT4_ERROR_FS` (tanpa `VALID_FS`);
- filesystem dengan `s_last_orphan != 0` / `ORPHAN_PRESENT` masih ditolak;
- crash saat volume R/W **wajib** diikuti `e2fsck -f` dari Linux sebelum
  mount R/W berikutnya. Journal membantu konsistensi metadata, tetapi bukan
  pengganti fsck.

Commit dan replay JBD2 sudah diuji pada image user-mode, termasuk fault
injection dan wrap-around journal. Validasi power-loss nyata di VM belum
dilakukan.

### Batasan yang diketahui

- Direktori HTree di-deindex menjadi linear saat ditulis; index hilang sampai
  `e2fsck -D` dijalankan di Linux.
- FCB di-key berdasarkan inode dengan satu path. Hardlink yang dibuka
  bersamaan dapat membuat delete/rename mengarah ke nama yang salah.
- Belum ada orphan handling (filesystem dengan orphan ditolak), inline data,
  bigalloc, quota, project, MMP, encrypt, casefold, atau verity.
- Driver belum divalidasi runtime kernel. Jangan gunakan pada partisi Linux
  produksi.

## Test signing (untuk driver kernel)

Hanya untuk VM/mesin uji, bukan produksi:

```powershell
# PowerShell Administrator
bcdedit /set testsigning on
# reboot
```

Setelah reboot, pasang sertifikat dan driver lewat `Ext4WinControl.exe` (setup
EXE/MSI) atau `Ext4WinControl-portable.exe`, lalu lakukan validasi manual pada
VHD/VM sesuai [`../driver/README.md`](../driver/README.md). Jangan aktifkan test
signing di mesin produksi. Secure Boot harus nonaktif (atau kebijakan test
signing khusus) agar driver uji bisa dimuat.

## Lisensi & patent

Jangan menyalin kode driver komersial (Paragon, dll). Implementasi harus ditulis
sendiri atau dari sumber berlisensi kompatibel (mis. Ext2Fsd = GPL).
