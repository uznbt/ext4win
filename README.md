<div align="center">

<img src="docs/assets/banner.svg" alt="ext4win — ext4 filesystem access for Windows" width="100%">

# ext4win

**Akses filesystem ext4 dari Windows lewat CLI native C, aplikasi kontrol, dan driver kernel.**

<a href="LICENSE"><img alt="License: Apache 2.0" src="https://img.shields.io/badge/license-Apache--2.0-blue.svg"></a>
<a href="#mulai-cepat"><img alt="Platform: Windows 10/11 x64" src="https://img.shields.io/badge/platform-Windows%2010%2F11%20x64-0078D4.svg"></a>
<a href="#build-cli"><img alt="CLI: native C11" src="https://img.shields.io/badge/CLI-native%20C11-555555.svg"></a>
<a href="https://github.com/uznbt/ext4win/releases"><img alt="Release" src="https://img.shields.io/github/v/release/uznbt/ext4win?label=release&amp;color=3fb950"></a>

[Instalasi](#mulai-cepat) · [Pemakaian CLI](#pemakaian-cli) · [Status](#status) · [Kontribusi](CONTRIBUTING.md) · [Lisensi](#lisensi)

</div>

ext4win membuka partisi ext4 dari Windows. Komponen utama untuk pengguna adalah
**`ext4win.exe`**, CLI native C11 yang membaca dan menulis image ext4 maupun
partisi fisik tanpa .NET dan tanpa runtime tambahan. Aplikasi kontrol WinForms
dan driver kernel tersedia untuk mount dan integrasi Windows.

> [!WARNING]
> **Menulis ke partisi fisik selalu berisiko.** CLI meminta konfirmasi atau
> `--force`, tetapi tidak ada backup otomatis. Lepaskan drive letter volume
> tersebut di Windows, pastikan partisi tidak sedang di-mount Linux, dan jalankan
> `e2fsck -fn` setelah selesai. Baca [`docs/SAFETY.md`](docs/SAFETY.md).

## Daftar isi

- [Mulai cepat](#mulai-cepat)
- [Pemakaian CLI](#pemakaian-cli)
- [Sumber ext4](#sumber-ext4)
- [Perintah baca](#perintah-baca)
- [Perintah tulis](#perintah-tulis)
- [Partisi fisik dan keselamatan](#partisi-fisik-dan-keselamatan)
- [Build CLI](#build-cli)
- [GUI, driver, dan MSI](#gui-driver-dan-msi)
- [Status](#status)
- [Struktur proyek](#struktur-proyek)
- [Pengembangan dan pengujian](#pengembangan-dan-pengujian)
- [Rilis](#rilis)
- [Lisensi](#lisensi)

## Mulai cepat

### Installer (EXE)

Unduh `ext4win-Setup-0.2.5-x64.exe` dari
[rilis terbaru](https://github.com/uznbt/ext4win/releases/latest), lalu
double-click. EXE adalah bootstrapper yang membuka wizard instalasi MSI dan
memasang:

- `Ext4WinControl.exe` + `Ext4WinCleanup.exe`;
- `ext4win.exe` (CLI native);
- `driver\ext4drv.sys`, `driver\ext4drv.inf`, `driver\ext4drv.cer`;
- README, LICENSE, shortcut Start Menu dan Desktop, serta entri di
  **Settings > Apps**.

Setelah instalasi, buka **ext4win Control**. Saat pertama dijalankan, aplikasi
menawarkan **Setup ext4win** untuk mengaktifkan test signing (perlu reboot),
mengimpor sertifikat uji, dan membuat service `ext4drv`. Driver hanya untuk
VM/komputer uji atau VHD disposable.

Jika service berhasil dibuat tetapi `sc start ext4drv` gagal dengan
**error 577**, test signing belum aktif pada boot tersebut. Secure Boot harus
nonaktif, lalu jalankan PowerShell sebagai Administrator:

```powershell
bcdedit /set testsigning on
```

Restart Windows, lalu buka **ext4win Control** dan klik **Start**. Jangan
aktifkan test signing di mesin produksi: Windows akan masuk mode uji dan tidak
lagi menolak driver bertanda tangan test.

Alternatif MSI (tanpa bootstrapper):

```powershell
msiexec /i ext4win-Setup-0.2.5-x64.msi
```

`Ext4WinControl-portable.exe` juga membawa driver tertanam, tetapi aset itu
tidak mendaftarkan aplikasi di Windows. Pakai paket
`ext4win-portable-0.2.5-x64.zip` bila ingin aplikasi + CLI + folder `driver\`
tanpa instalasi.

### Portable CLI

```powershell
# Dari folder hasil ekstrak / build
.\ext4win.exe --version

# Inspeksi image, read-only
.\ext4win.exe info image.ext4
.\ext4win.exe ls -l image.ext4 /
.\ext4win.exe cat image.ext4 /etc/hostname
.\ext4win.exe extract image.ext4 / C:\temp\isi-ext4

# Partisi fisik (PowerShell sebagai Administrator)
.\ext4win.exe partitions
.\ext4win.exe doctor part:auto
.\ext4win.exe info part:auto
```

`ext4win.exe` mandiri: tidak ada paket, runtime, atau dependensi yang perlu
dipasang untuk memakainya.

### Persyaratan

| Kebutuhan | Dipakai untuk |
|---|---|
| Windows 10/11 x64 | Menjalankan CLI, aplikasi, raw I/O, driver, MSI |
| PowerShell 5.1+ | Build, instalasi MSI, dan skrip proyek |
| VS2022 Build Tools (C++) | Build `ext4win.exe` dari sumber |
| .NET Framework 4.x | Build aplikasi WinForms (`csc.exe`) |
| WDK 10.0.26100 | Build driver kernel (wajib untuk rilis) |
| WiX Toolset 6.0.2 | Build MSI dan setup EXE (wajib untuk rilis) |

Pengguna rilis tidak membutuhkan compiler, .NET, atau runtime lain untuk
menjalankan CLI.

## Pemakaian CLI

Bentuk umum:

```text
ext4win <perintah> <sumber> [argumen] [opsi]
```

Contoh cepat:

```powershell
# Informasi dan navigasi
ext4win info    D:\image.ext4
ext4win ls      D:\image.ext4 /
ext4win ls -l   D:\image.ext4 /home
ext4win stat    D:\image.ext4 /etc/hostname
ext4win tree    D:\image.ext4 / --depth 3

# Baca isi dan ekstrak
ext4win cat      D:\image.ext4 /etc/hostname > hostname.txt
ext4win extract  D:\image.ext4 /home/user C:\temp\user
ext4win readlink D:\image.ext4 /usr/bin/editor

# Tulis ke image
ext4win mkdir   D:\image.ext4 /data
ext4win put     D:\image.ext4 C:\dokumen.txt /data/dokumen.txt
ext4win write   D:\image.ext4 /data/catatan.txt   # data dari stdin
ext4win mv      D:\image.ext4 /data/lama.txt /data/baru.txt
ext4win mv      D:\image.ext4 /a.txt /b.txt --force
ext4win link    D:\image.ext4 /data/a.txt /data/hardlink.txt
ext4win symlink D:\image.ext4 /data/a.txt /data/link.txt
ext4win truncate D:\image.ext4 /data/a.txt 1024
ext4win rm      D:\image.ext4 /data/a.txt
ext4win setlabel D:\image.ext4 DATA

# Journal
ext4win recover D:\image.ext4
```

Kode keluar: `0` sukses, `1` I/O/pemakaian, `2` error ext4, `3` tidak didukung.

### Sumber ext4

| Spec | Arti |
|---|---|
| `D:\image.ext4` | File image ext4 biasa |
| `part:0:4` | Disk 0, partisi 4 (Windows, butuh Administrator) |
| `part:auto` | Pilih otomatis partisi ext4 terbesar (Windows) |
| `disk:0` | Seluruh `\\.\PhysicalDrive0` (Windows) |
| `raw:PATH:OFFSET:SIZE` | Berkas/device dengan offset dan ukuran byte |
| `\\.\PhysicalDrive0` | Device fisik langsung (Windows) |

`part:` dan `disk:` melakukan probe magic ext4 sebelum membuka filesystem.
Gunakan `--allow-unverified` hanya untuk diagnostik. Offset dan ukuran dalam
byte, mendukung awalan `0x`.

Untuk image yang berisi tabel partisi atau container:

```powershell
ext4win info image-disk.img --offset 1048576 --size 1073741824
ext4win info "raw:C:\disk.img:1048576:1073741824"
```

## Perintah baca

| Perintah | Fungsi |
|---|---|
| `info <sumber>` | Superblock: UUID, label, ukuran, fitur, journal |
| `partitions` | Daftar partisi Linux/ext4 yang terdeteksi |
| `doctor <sumber>` | Diagnostik akses, journal, state, dan izin tulis |
| `ls <sumber> [path] [-l]` | Daftar isi direktori |
| `cat <sumber> <path>` | Cetak isi file ke stdout (biner aman) |
| `stat <sumber> <path>` | Inode, mode, ukuran, link, extent, mtime |
| `tree <sumber> [path]` | Pohon direktori (`--depth N`) |
| `extract <sumber> <path> <dir>` | Ekstrak file/direktori ke Windows |
| `readlink <sumber> <path>` | Cetak target symlink |
| `recover <sumber>` | Replay journal JBD2 yang tertunda |

`ls -l` menampilkan mode, uid:gid, ukuran, waktu, dan target symlink. `extract`
melewati symlink, menolak nama tidak aman, dan tidak menimpa path di luar folder
tujuan.

## Perintah tulis

| Perintah | Fungsi |
|---|---|
| `mkdir <sumber> <path>` | Buat direktori (mode 0755) |
| `put <sumber> <lokal> <tujuan>` | Salin file dari Windows (buat/truncate) |
| `write <sumber> <path>` | Tulis stdin ke file (buat/truncate) |
| `rm <sumber> <path>` | Hapus file atau direktori kosong |
| `mv <sumber> <asal> <tujuan>` | Pindahkan/ganti nama; `--force` untuk replace |
| `link <sumber> <target> <baru>` | Hard link |
| `symlink <sumber> <target> <baru>` | Symlink |
| `truncate <sumber> <path> <n>` | Ubah ukuran file |
| `setlabel <sumber> <label>` | Ubah label volume (maks. 16 byte) |
| `recover <sumber>` | Replay journal lalu commit state bersih |

Semua perintah tulis membuka filesystem dengan `ext4_mount_rw`, yang menolak
fitur tidak didukung, state error, orphan inode, dan journal yang tidak aman.
Engine C melakukan replay JBD2 bila perlu dan menulis metadata lewat transaksi
journal.

## Partisi fisik dan keselamatan

CLI native mengakses raw disk langsung, sehingga **butuh Administrator**:

```powershell
# PowerShell sebagai Administrator
ext4win partitions
ext4win doctor part:0:4 --check-write
ext4win info   part:0:4
ext4win ls     part:0:4 /
ext4win put    part:0:4 C:\file.txt /file.txt
```

Menulis ke device fisik menampilkan peringatan dan meminta `YES`. Untuk skrip
non-interaktif gunakan `--force` atau set `EXT4WIN_ASSUME_YES=1`; keduanya hanya
melewati konfirmasi, bukan pemeriksaan keselamatan.

Langkah yang disarankan:

1. Backup data dan catat UUID/offset partisi.
2. Lepaskan drive letter volume di disk yang sama (jangan lepas `C:` atau
   volume pagefile):

   ```powershell
   Get-Partition -DiskNumber 0
   Remove-PartitionAccessPath -DiskNumber 0 -PartitionNumber 1 -AccessPath "E:\"
   ```

3. Pastikan partisi tidak sedang di-mount Linux.
4. Jalankan operasi baca terlebih dahulu, lalu `doctor` sebelum menulis.
5. Setelah selesai, boot Linux dan jalankan `sudo e2fsck -fn /dev/sdXN`.

Batasan penting:

- Blok data ditulis langsung (ordered mode); metadata memakai JBD2. Crash dapat
  menghilangkan operasi terakhir, tetapi integritas metadata diuji dengan
  `e2fsck`.
- Backup superblock/GDT di grup lain tidak diperbarui.
- Journal external, `ASYNC_COMMIT`, `FAST_COMMIT`, quota, MMP, dan fitur yang
  belum didukung ditolak.
- HTree ditulis sebagai direktori linear (flag index dihapus) sampai di-index
  ulang dengan `e2fsck -D`.
- Detail validasi partisi asli: [`docs/VALIDATION.md`](docs/VALIDATION.md).

## Build CLI

Prasyarat: Windows + VS2022 Build Tools dengan komponen **Desktop development
with C++**. Tidak perlu CMake atau NuGet.

```powershell
powershell -ExecutionPolicy Bypass -File cli\build-cli.ps1 -Version 0.2.5
```

Output default: `cli\bin\ext4win.exe`.

Script memakai `vswhere` dan `VsDevCmd.bat` untuk menemukan MSVC x64, lalu
mengompilasi:

- `cli/*.c` — CLI, block device, parser MBR/EBR/GPT;
- `ext4core/src/ext4_core.c`, `ext4_write.c`, `ext4_crc32c.c` — engine ext4.

Build lokal tanpa Windows dapat diuji dengan GCC:

```bash
gcc -std=c11 -O2 -Wall -Wextra -D_FILE_OFFSET_BITS=64 -D_POSIX_C_SOURCE=200809L \
    -Iext4core/include -Icli \
    cli/ext4win.c cli/common.c cli/inspect.c cli/readcmd.c cli/writecmd.c \
    cli/blockdev.c cli/parttable.c \
    ext4core/src/ext4_core.c ext4core/src/ext4_write.c ext4core/src/ext4_crc32c.c \
    -o ext4win
```

## GUI, driver, dan MSI

- **`Ext4WinControl.exe`** — panel WinForms untuk service driver, scan volume,
  mount, policy tulis, dan uninstall. Sumber: [`app/`](app/). Build rilis
  membundel driver ke dalam EXE dan mengekstraknya ke
  `%ProgramData%\ext4win\driver` saat pertama dijalankan.
- **`ext4drv.sys`** — driver kernel WDM eksperimental. Build + signing sudah
  berhasil; validasi runtime kernel masih pending. Sumber: [`driver/`](driver/).
- **MSI + setup EXE** — dibangun dengan WiX v6 dari `installer/Product.wxs`.
  CI selalu membangun driver, memasukkannya ke MSI, lalu membungkus MSI ke
  `ext4win-Setup-<versi>-x64.exe`.

Build MSI lokal:

```powershell
dotnet tool install --global wix --version 6.0.2
powershell -ExecutionPolicy Bypass -File installer\build-msi.ps1 `
  -Version 0.2.5 `
  -AppExe app\bin\Ext4WinControl.exe `
  -CleanupExe app\bin\Ext4WinCleanup.exe `
  -ReadmeFile app\README.md `
  -LicenseFile LICENSE `
  -CliExe cli\bin\ext4win.exe `
  -DriverDir driver\out

powershell -ExecutionPolicy Bypass -File installer\build-setup.ps1 `
  -Msi dist\ext4win-Setup-0.2.5-x64.msi `
  -Output dist\ext4win-Setup-0.2.5-x64.exe
```

Aplikasi harus dibangun dengan `-DriverDir driver\out` agar `ext4drv.sys`,
`ext4drv.inf`, dan `ext4drv.cer` tertanam di EXE.

## Status

| Komponen | Status |
|---|---|
| Engine ext4 C (`ext4core`) | Selesai; baca/tulis, extent, checksum, JBD2 replay/commit |
| CLI native `ext4win.exe` | Selesai; image + raw device, perintah baca/tulis |
| Parser MBR/EBR/GPT + probe ext4 | Selesai |
| Uji tulis partisi fisik | CLI native belum diuji di partisi fisik |
| Driver kernel WDM read/write | Build + signing OK; runtime kernel belum divalidasi |
| GUI + MSI | Build CI OK; install/uninstall belum diuji runtime |
| Harness native `ext4ctl` | Baca/tulis engine diuji manual pada image ext4 |

Rincian validasi ada di [`docs/VALIDATION.md`](docs/VALIDATION.md).

## Struktur proyek

```text
cli/                CLI native C11 + block device + parser partisi
  ext4win.c         dispatch perintah, bantuan, versi
  common.c          sumber, konfirmasi, mount, util inode
  inspect.c         info, partitions, doctor, journal/features
  readcmd.c         ls, cat, stat, tree, extract, readlink, recover
  writecmd.c        mkdir, put, write, rm, mv, link, symlink, setlabel, truncate
  blockdev.c        image + raw Windows/Linux, read-modify-write sektor
  parttable.c       MBR, EBR, GPT, probe magic ext4
  build-cli.ps1     build MSVC via vswhere/VsDevCmd

ext4core/           engine ext4 portabel C
  include/          ext4_core.h, ext4_types.h, ext4_blkdev.h, ext4_crc32c.h
  src/              ext4_core.c, ext4_write.c, ext4_crc32c.c

app/                aplikasi kontrol WinForms + installer
installer/          WiX Product.wxs + build-msi.ps1
driver/             driver kernel WDM eksperimental
tests/              harness native ext4ctl.c
scripts/            skrip fsck boot Linux
docs/               arsitektur, keselamatan, validasi
```

## Pengembangan dan pengujian

Tidak ada dependensi runtime tambahan. `ext4core` diuji lewat harness native
`tests/ext4ctl.c`, yang bisa dibangun dengan MSVC:

```powershell
cl /nologo /W4 /Iext4core\include tests\ext4ctl.c `
  ext4core\src\ext4_core.c ext4core\src\ext4_write.c `
  ext4core\src\ext4_crc32c.c /Fe:tests\ext4ctl.exe
```

Contoh pemakaian harness:

```powershell
tests\ext4ctl.exe image.ext4 info
tests\ext4ctl.exe image.ext4 ls /
tests\ext4ctl.exe image.ext4 mkdir /data
```

Build engine C di Linux memakai GCC dengan `_FILE_OFFSET_BITS=64` dan
`_POSIX_C_SOURCE=200809L`. Setiap uji tulis harus diakhiri `e2fsck -fn` pada
image/partisi yang sama dari Linux.

## Rilis

Workflow `.github/workflows/release.yml` membangun aplikasi, CLI native, dan
driver uji secara wajib, lalu menghasilkan MSI, setup EXE, dan checksum
SHA-256. Aset rilis:

- `ext4win-Setup-<versi>-x64.exe` — bootstrapper satu klik (disarankan);
- `ext4win-Setup-<versi>-x64.msi` — paket MSI;
- `Ext4WinControl-portable.exe` — aplikasi portable dengan driver tertanam;
- `ext4win-portable-<versi>-x64.zip` — aplikasi + CLI + folder `driver\`;
- `ext4win.exe` — CLI native;
- `ext4win-driver-<versi>-x64.zip` — driver uji + INF + sertifikat;
- `LICENSE`;
- `SHA256SUMS.txt`.

Tag rilis hanya dibuat atas permintaan eksplisit. Versi saat ini `0.2.5`.

### Uninstall versi lama gagal

Jika uninstall versi lama berhenti dengan pesan `Ext4WinBroker.exe` atau
`There is a problem with this Windows Installer package`, hentikan service
broker lama lalu ulangi uninstall. Jalankan PowerShell sebagai Administrator:

```powershell
sc.exe stop ext4win-broker
sc.exe delete ext4win-broker
taskkill /f /im Ext4WinBroker.exe
```

Setup `0.2.5` dan `Ext4WinCleanup.exe` terbaru melakukan pembersihan ini
otomatis saat upgrade/uninstall. Untuk pengguna versi lama, jalankan
`ext4win-Setup-0.2.5-x64.exe` agar broker dibersihkan sebelum MSI lama
di-uninstall.

### Update atau uninstall gagal karena driver berjalan (error 1722)

Jika upgrade/uninstall berhenti dengan `Error 1722` dan
`%ProgramData%\ext4win-cleanup.log` berisi `Access to the path 'ext4drv.sys'
is denied`, driver `ext4drv` masih berjalan. Setup `0.2.5` dan
`Ext4WinCleanup.exe` versi ini menghentikannya otomatis lewat `sc.exe`.
Untuk versi lama, hentikan driver dulu sebagai Administrator:

```powershell
sc.exe stop ext4drv
sc.exe query ext4drv
```

Tunggu `STATE : 1  STOPPED`, lalu jalankan setup/uninstall lagi. Jika driver
tidak bisa berhenti, restart Windows dan jalankan setup sebelum membuka
Ext4Win Control.

## Lisensi

Apache License 2.0. Lihat [`LICENSE`](LICENSE).
