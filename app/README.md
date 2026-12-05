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
| **Status** | Status service `ext4drv`, test signing, `ImagePath`, policy tulis; install/update, start, stop, uninstall, pasang sertifikat uji. |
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

Output default: `app\bin\Ext4WinControl.exe`.

Jalankan dengan double-click atau:

```powershell
app\bin\Ext4WinControl.exe
```

Manifest meminta `requireAdministrator`, jadi Windows akan menampilkan UAC.

## Alur pemakaian

1. Build driver lebih dulu (lihat `driver/README.md`) sehingga
   `driver\x64\Release\ext4drv\ext4drv.sys` ada. Pakai output MSBuild/WDK yang
   sudah ditandatangani, bukan `driver\build-driver.cmd` yang menghasilkan
   `.sys` unsigned.
2. Aktifkan test signing (sekali), lalu reboot:

   ```powershell
   bcdedit /set testsigning on
   ```

3. Buka aplikasi → tab **Status** → **Sertifikat uji...** → pilih
   `driver\x64\Release\ext4drv.cer`. Aplikasi mengimpor sertifikat ke
   `LocalMachine\Root` dan `LocalMachine\TrustedPublisher` memakai
   `certutil.exe`. Hanya lakukan pada VM/komputer uji.
4. Pilih file `.sys`, klik **Install / Update**. Aplikasi:
   - menyalin driver ke `%ProgramData%\ext4win\driver\ext4drv.sys`;
   - menyalin `ext4drv.cer` di sebelah driver (jika ada) ke folder instalasi;
   - menghapus service lama (jika ada);
   - membuat service filesystem `ext4drv` dengan `sc.exe`;
   - menjalankan service dan menunggu status `Running`.
5. Buka tab **Mount** → **Scan ext4** → pilih volume → pilih drive letter →
   **Mount**. Aplikasi memakai `mountvol.exe` dan menunggu `fsutil` melaporkan
   filesystem `ext4`.
6. Untuk mode tulis: tab **Tulis** → **Ambil dari volume terpilih** → centang
   pernyataan → **Terapkan** → unmount/remount.
7. Untuk melepas driver: unmount semua volume ext4 → tab **Status** →
   **Uninstall**. Aplikasi mencabut policy tulis, menghentikan dan menghapus
   service `ext4drv`, lalu menghapus file di `%ProgramData%\ext4win\driver`.
   Sertifikat uji di certificate store **tidak** dihapus.

### Uninstall manual

Jika aplikasi tidak bisa dipakai, jalankan sebagai Administrator:

```powershell
sc.exe stop ext4drv
sc.exe delete ext4drv
Remove-Item -Recurse -Force "$env:ProgramData\ext4win\driver" -ErrorAction SilentlyContinue
```

Sertifikat uji tidak dihapus oleh perintah di atas. Hapus manual dari
`certlm.msc` jika sudah tidak diperlukan.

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
- Aplikasi belum diuji di Windows nyata dari lingkungan ini. Jika `csc.exe`
  melaporkan error kompilasi, kirimkan outputnya untuk diperbaiki.
