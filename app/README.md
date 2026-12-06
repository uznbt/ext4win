# ext4win Control — aplikasi kontrol driver

Panel kontrol WinForms untuk driver kernel `ext4drv`. Aplikasi ini **bukan**
driver dan bukan pengganti `e2fsck`/backup; ia hanya mengatur service driver,
mount point Windows, dan policy tulis di registry.

> **Status: sumber + build script selesai; belum dikompilasi/diuji runtime di
> lingkungan pengembangan Linux ini.** Validasi runtime driver tetap mengikuti
> [`../driver/README.md`](../driver/README.md) dan
> [`../docs/VALIDATION.md`](../docs/VALIDATION.md).

## Fitur

| Tab | Fungsi |
|---|---|
| **Status** | Status service `ext4drv`, test signing, `ImagePath`, policy tulis; setup otomatis, install/update, start, stop, uninstall, pasang sertifikat uji. |
| **Mount** | Daftar volume Windows, scan superblock ext4, baca UUID/label/block size, mount ke drive letter, unmount, buka Explorer. |
| **Tulis** | Set `AllowWrite=1` + `WriteVolumeUuid`, ambil UUID dari volume terpilih, cabut izin tulis. |
| **Log** | Log aksi dan output `sc.exe`/`mountvol.exe`/`fsutil.exe`/`certutil.exe`; juga ditulis ke `%ProgramData%\ext4win\control.log`. |

Mode baca/tulis **tidak** dipilih lewat tombol mount. Driver membaca policy saat
mount; jika `AllowWrite=1` dan UUID cocok, volume dibuka R/W. Jika tidak, volume
tetap read-only. Setelah mengubah policy, unmount lalu mount ulang.

## Build

Prasyarat: Windows 10/11 dan .NET Framework 4.x (sudah tersedia sebagai
`csc.exe`). Tidak perlu Visual Studio.

```powershell
cd "C:\Users\<user>\Documents\Proyek Bawaan"
powershell -ExecutionPolicy Bypass -File app\build-app.ps1
```

Output default:

- `app\bin\Ext4WinControl.exe` — aplikasi utama;
- `app\bin\Ext4WinCleanup.exe` — helper uninstall yang dipakai MSI untuk
  menghentikan service dan membersihkan data driver.

Jalankan dengan double-click atau:

```powershell
app\bin\Ext4WinControl.exe
```

Manifest meminta `requireAdministrator`, jadi Windows akan menampilkan UAC.

## Instalasi otomatis (Windows Settings)

Installer menyalin aplikasi dan LICENSE ke `%ProgramFiles%\ext4win`, membuat
shortcut Start Menu, dan mendaftarkan `ext4win Control` di
**Settings > Apps > Installed apps**:

```powershell
powershell -ExecutionPolicy Bypass -File app\install.ps1
```

atau double-click `app\install.cmd`. Installer meminta UAC sendiri.

Untuk sekaligus memasang driver uji:

```powershell
powershell -ExecutionPolicy Bypass -File app\install.ps1 -InstallDriver -EnableTestSigning
```

- `-InstallDriver` menyalin driver + sertifikat, mengimpor sertifikat ke
  `LocalMachine\Root` dan `TrustedPublisher`, lalu membuat service `ext4drv`.
- `-EnableTestSigning` menjalankan `bcdedit /set testsigning on` bila test
  signing belum aktif; reboot diperlukan sebelum driver bisa dijalankan.
- Tanpa `-InstallDriver`, driver dipasang lewat tombol **Setup Otomatis** di
  aplikasi.

Uninstall dari Windows Settings: **Settings > Apps > Installed apps > ext4win
Control > Uninstall**. Uninstaller menolak jika masih ada volume ext4
ter-mount, lalu mencabut policy tulis, menghentikan dan menghapus service,
menghapus data driver, shortcut, dan folder aplikasi. Sertifikat uji di
certificate store tidak dihapus. Uninstaller juga bisa dijalankan manual lewat
`app\uninstall.cmd` atau `app\uninstall.ps1`.

## Instalasi setup EXE (disarankan)

Release GitHub menyediakan bootstrapper satu file:

```text
ext4win-Setup-0.2.5-x64.exe
```

Double-click file tersebut. EXE mengekstrak MSI yang tertanam ke folder
temporer, menjalankan `msiexec /i`, lalu menampilkan wizard instalasi Windows.
Setelah selesai, buka **ext4win Control**; pada run pertama aplikasi menawarkan
**Setup ext4win** untuk mengaktifkan test signing, mengimpor sertifikat uji, dan
membuat service `ext4drv`.

Driver selalu ikut di dalam setup EXE dan MSI; tidak ada langkah build manual
yang diperlukan pengguna.

## Instalasi MSI

Release GitHub juga menyediakan MSI per-machine:

```powershell
msiexec /i ext4win-Setup-0.2.5-x64.msi
```

MSI rilis memasang `Ext4WinControl.exe`, `Ext4WinCleanup.exe`, `ext4win.exe`
(CLI native), README, LICENSE, shortcut Start Menu/Desktop, dan file
`driver\ext4drv.sys`, `ext4drv.inf`, serta `ext4drv.cer` di bawah
`%ProgramFiles%\ext4win`. MSI tidak mengaktifkan test signing dan tidak membuat
service; buka aplikasi lalu ikuti prompt **Setup ext4win** atau klik
**Setup Otomatis**. Driver dipasang sebagai service filesystem, bukan lewat
INF/PnP.

`Ext4WinControl-portable.exe` adalah varian tanpa instalasi. EXE itu juga
membawa driver tertanam dan mengekstraknya ke
`%ProgramData%\ext4win\driver`, tetapi tidak membuat shortcut atau entri
Settings. Untuk paket lengkap aplikasi + CLI + folder `driver\`, gunakan
`ext4win-portable-0.2.5-x64.zip`.

CLI native bisa langsung dipakai setelah MSI terpasang:

```powershell
& "$env:ProgramFiles\ext4win\ext4win.exe" --version
& "$env:ProgramFiles\ext4win\ext4win.exe" info D:\image.ext4
& "$env:ProgramFiles\ext4win\ext4win.exe" ls -l D:\image.ext4 /
```

Untuk akses partisi fisik, jalankan PowerShell sebagai Administrator. Detail
perintah ada di [`../README.md`](../README.md).

Uninstall lewat **Settings > Apps** menjalankan `Ext4WinCleanup.exe` sebelum
file dihapus. Helper itu:

- menolak uninstall jika masih ada drive ext4 ter-mount;
- mencabut `AllowWrite`/`WriteVolumeUuid`;
- menghentikan dan menghapus service `ext4drv`;
- menghapus `%ProgramData%\ext4win`, shortcut, dan entri installer script lama;
- **tidak** menghapus sertifikat uji dari certificate store.

Jika uninstall MSI gagal, cek `%ProgramData%\ext4win-cleanup.log`, unmount semua
volume ext4, lalu ulangi dari Settings > Apps.

Jika log berisi `Access to the path 'ext4drv.sys' is denied` atau muncul
`Error 1722`, driver masih berjalan. Versi `0.2.5` menghentikannya otomatis.
Untuk versi lama, jalankan `sc.exe stop ext4drv` sebagai Administrator, tunggu
`STATE : 1  STOPPED`, lalu ulangi update/uninstall. Alternatifnya, restart
Windows dan jalankan setup sebelum membuka aplikasi.

Jangan mencampur MSI dengan `install.ps1`/`uninstall.ps1` pada mesin yang sama;
keduanya memakai folder dan entri Settings yang sama.

## Alur pemakaian

1. Siapkan driver bertanda tangan. Setup EXE dan MSI rilis sudah membawa
   `driver\ext4drv.sys`, `ext4drv.inf`, dan `ext4drv.cer`; aplikasi portable
   mengekstrak driver tertanam ke `%ProgramData%\ext4win\driver`. Untuk build
   lokal, pakai output MSBuild/WDK yang sudah ditandatangani
   (`driver\x64\Release\ext4drv\ext4drv.sys`), bukan `driver\build-driver.cmd`
   yang menghasilkan `.sys` unsigned.
2. Buka aplikasi. Jika service `ext4drv` belum ada, aplikasi menawarkan
   **Setup ext4win** sekali; pilih **Yes** untuk menjalankan setup otomatis.
   Setup otomatis akan:
   - menawarkan aktivasi test signing (perlu reboot) bila belum aktif;
   - mengimpor sertifikat uji ke `LocalMachine\Root` dan
     `LocalMachine\TrustedPublisher`;
   - menyalin driver ke `%ProgramData%\ext4win\driver\ext4drv.sys`;
   - membuat service filesystem `ext4drv` dan menjalankannya bila test signing
     sudah aktif.
   Jika `ext4drv.cer` tidak ada di sebelah driver, aplikasi meminta lokasi file
   `.cer` sebelum melanjutkan. Jika test signing baru diaktifkan, reboot lalu
   klik **Start**. Jika muncul **error 577** saat start, test signing belum
   aktif pada boot tersebut; jalankan `bcdedit /set testsigning on` sebagai
   Administrator, restart Windows, lalu klik **Start** lagi.
3. Tombol **Setup Otomatis** dan **Install / Update** tetap tersedia di tab
   **Status** untuk instalasi manual. Tombol **Sertifikat uji...** bisa dipakai
   terpisah.
4. Buka tab **Mount** → **Scan ext4** → pilih volume → pilih drive letter →
   **Mount**. Aplikasi memakai `mountvol.exe` dan menunggu `fsutil` melaporkan
   filesystem `ext4`.
5. Untuk mode tulis: tab **Tulis** → **Ambil dari volume terpilih** → centang
   pernyataan → **Terapkan** → unmount/remount.
6. Untuk melepas driver: unmount semua volume ext4 → tab **Status** →
   **Uninstall driver**. Aplikasi mencabut policy tulis, menghentikan dan
   menghapus service `ext4drv`, lalu menghapus file di
   `%ProgramData%\ext4win\driver`. Sertifikat uji di certificate store **tidak**
   dihapus.

### Uninstall manual

Jika aplikasi dipasang lewat `install.ps1` dan tidak bisa di-uninstall dari
Settings, jalankan sebagai Administrator:

```powershell
sc.exe stop ext4drv
sc.exe delete ext4drv
Remove-Item -Recurse -Force "$env:ProgramData\ext4win" -ErrorAction SilentlyContinue
Remove-Item -Recurse -Force "$env:ProgramFiles\ext4win" -ErrorAction SilentlyContinue
Remove-Item 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\ext4win' `
  -Recurse -Force -ErrorAction SilentlyContinue
```

Jika dipasang lewat MSI, jangan pakai perintah di atas; gunakan
**Settings > Apps** atau:

```powershell
msiexec /x ext4win-Setup-0.2.5-x64.msi
```

Sertifikat uji tidak dihapus oleh perintah di atas. Hapus manual dari
`certlm.msc` jika sudah tidak diperlukan.

Jika uninstall versi lama gagal dengan `Ext4WinBroker.exe` atau pesan
`There is a problem with this Windows Installer package`, hentikan service
broker lama lalu ulangi uninstall:

```powershell
sc.exe stop ext4win-broker
sc.exe delete ext4win-broker
taskkill /f /im Ext4WinBroker.exe
```

Setup `0.2.5` dan `Ext4WinCleanup.exe` terbaru membersihkan service lama ini
otomatis.

## Pengaman

- `AllowWrite` default tidak ada; aplikasi tidak menyalakannya otomatis.
- UUID partisi Linux live proyek ini
  (`d61889ca48a14a0eb367f3bb4c68814b`) **ditolak** untuk policy tulis.
- UUID nol (`00000000-0000-0000-0000-000000000000`) juga ditolak karena bisa
  cocok dengan banyak volume yang tidak diberi UUID.
- Jika registry (diedit manual) menunjuk UUID live tersebut, aplikasi menolak
  semua mount sampai policy dicabut. Ini mencegah volume live ter-mount R/W
  tanpa melalui tombol Scan.
- Perubahan policy menulis ke
  `HKLM\SYSTEM\CurrentControlSet\Services\ext4drv` dan menghapus nilai lama di
  subkey `Parameters` agar tidak ada policy bayangan.
- Semua aksi destruktif (install/update, stop, uninstall, unmount, aktifkan
  tulis) meminta konfirmasi. Install/update, stop, dan uninstall ditolak jika
  masih ada drive yang melaporkan filesystem `ext4`.
- Uninstall mencabut `AllowWrite`/`WriteVolumeUuid` lebih dulu, lalu menghapus
  service dan file driver. Sertifikat uji di `LocalMachine\Root` dan
  `LocalMachine\TrustedPublisher` tetap ada dan harus dihapus manual bila perlu.
- Impor sertifikat uji juga meminta konfirmasi dan hanya boleh dilakukan pada
  VM/komputer uji. Sertifikat uji yang dipercaya dapat memuat driver yang
  ditandatangani dengan kunci tersebut; jangan impor sertifikat asing.
- **Setup Otomatis** hanya mengubah test signing setelah konfirmasi eksplisit.
  Reboot diperlukan sebelum driver bisa dimuat; aplikasi tidak melakukan reboot
  otomatis.

## Batasan

- Aplikasi hanya mengontrol driver; belum ada file browser/editor di dalamnya.
  Setelah mount, gunakan Windows Explorer.
- Scan ext4 membaca superblock mentah dari volume. Volume yang sedang di-mount
  oleh filesystem lain bisa gagal dibaca; unmount dulu lalu scan ulang.
- `mountvol /p` bisa gagal jika masih ada handle terbuka. Tutup Explorer/file
  yang memakai drive tersebut.
- Policy tulis hanya mencocokkan UUID. Clone/backup dengan UUID yang sama
  dianggap volume yang sama oleh driver. Pastikan VHD uji memakai UUID unik
  dan jangan pernah menyalin UUID partisi live.
- Driver belum divalidasi runtime kernel. Jangan gunakan pada partisi Linux
  produksi; selalu pakai VHD/partisi uji dan backup.
- Aplikasi, `install.ps1`, `uninstall.ps1`, dan tombol **Setup Otomatis** belum
  diuji di Windows nyata dari lingkungan ini. Jika `csc.exe` atau PowerShell
  melaporkan error, kirimkan outputnya untuk diperbaiki.
