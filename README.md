<div align="center">

<img src="docs/assets/banner.svg" alt="ext4win — ext4 filesystem access for Windows" width="100%">

# ext4win

**Akses filesystem ext4 dari Windows — userspace, broker, WinFsp, dan driver kernel.**

<a href="LICENSE"><img alt="License: Apache 2.0" src="https://img.shields.io/badge/license-Apache--2.0-blue.svg"></a>
<a href="#menjalankan-unit-test"><img alt="Tests: 138 passing" src="https://img.shields.io/badge/tests-138%20passing-brightgreen.svg"></a>
<a href="#mulai-cepat"><img alt="Platform: Windows 10/11 x64" src="https://img.shields.io/badge/platform-Windows%2010%2F11%20x64-0078D4.svg"></a>
<a href="#mulai-cepat"><img alt="Python 3.11" src="https://img.shields.io/badge/python-3.11-3776AB.svg"></a>
<a href="https://github.com/uznbt/ext4win/releases"><img alt="Release" src="https://img.shields.io/github/v/release/uznbt/ext4win?label=release&amp;color=3fb950"></a>

[Instalasi](#mulai-cepat) · [Status](#status) · [Daftar isi](#daftar-isi) · [Kontribusi](CONTRIBUTING.md) · [Lisensi](#lisensi)

</div>

ext4win membuka partisi ext4 dari Windows: inspeksi read-only, tulis file lewat
engine userspace atau broker tanpa Administrator, mount read-only di File
Explorer lewat WinFsp, dan driver kernel WDM untuk akses langsung. Proyek ini
mengutamakan keselamatan data: mode tulis default OFF, guard UUID, dan validasi
ketat sebelum menyentuh partisi asli.

> [!WARNING]
> **Mode tulis default OFF.** Aktifkan hanya untuk VHD/VM disposable dengan
> `AllowWrite=1` dan `WriteVolumeUuid` yang cocok. Jangan pernah mengarahkan
> `WriteVolumeUuid` ke partisi Linux yang sedang dipakai. UUID partisi live
> CachyOS (`d61889ca48a14a0eb367f3bb4c68814b`) dan UUID nol selalu ditolak.
> Baca [`docs/SAFETY.md`](docs/SAFETY.md) sebelum menulis.

## Daftar isi

- [Mulai cepat](#mulai-cepat)
- [Status](#status)
- [Status Komponen](#status-komponen)
- [Menjalankan Unit Test](#menjalankan-unit-test)
- [Akses Partisi Linux Asli (Userspace)](#akses-partisi-linux-asli-userspace)
- [Tanpa Administrator: Broker Service](#tanpa-administrator-broker-service)
- [Mount Read-Only di File Explorer (WinFsp)](#mount-read-only-di-file-explorer-winfsp)
- [CLI ext4win (Image & Partisi)](#cli-ext4win-image--partisi)
- [Struktur Proyek](#struktur-proyek)
- [Kompilasi Driver Kernel (M2/M3)](#kompilasi-driver-kernel-m2m3)
- [Aplikasi Kontrol Driver (GUI)](#aplikasi-kontrol-driver-gui)
- [Rilis](#rilis)
- [Kontribusi](#kontribusi)
- [Lisensi](#lisensi)

## Mulai cepat

### Installer MSI (disarankan)

Unduh dari [rilis terbaru](https://github.com/uznbt/ext4win/releases/latest),
lalu jalankan:

```powershell
msiexec /i ext4win-Control-0.2.1-x64.msi
```

MSI memasang aplikasi ke `%ProgramFiles%\ext4win`, membuat shortcut Start Menu
dan Desktop, serta mendaftarkannya di **Settings > Apps**. Driver uji ikut
disalin bila tersedia di paket; buka aplikasi dan klik **Setup Otomatis** untuk
mengaktifkan test signing, mengimpor sertifikat, dan membuat service.

### Portable / CLI

```powershell
git clone https://github.com/uznbt/ext4win.git
cd ext4win

# Inspeksi image atau partisi (read-only)
python -m ext4ref info part:0:4
python -m ext4ref ls   part:0:4 /
python -m ext4ref cat  part:0:4 /etc/hostname
```

Operasi tulis ke partisi fisik membutuhkan Administrator atau broker service.
Lihat [Akses Partisi Linux Asli](#akses-partisi-linux-asli-userspace) dan
[Broker Service](#tanpa-administrator-broker-service).

### Persyaratan

| Kebutuhan | Dipakai untuk |
|---|---|
| Windows 10/11 x64 | Aplikasi, raw I/O, driver, MSI |
| Python 3.11 (diuji 3.11.9) | CLI `ext4ref`, broker client, adapter WinFsp |
| .NET Framework 4.x | Build aplikasi WinForms (`csc.exe`) |
| VS2022 Build Tools + WDK 10.0.26100 | Build driver kernel |
| WiX Toolset 6.0.2 | Build MSI |
| WinFsp 2.1+ | Mount read-only di File Explorer |

## Status

| Milestone | Status | Bukti / catatan |
|---|---|---|
| **M0/M1** — engine userspace Python | Selesai | 138 test OK; baca/tulis, extent, journal bersih, HTree de-index |
| **M1.5** — partisi Linux asli | Tervalidasi | Tulis/baca balik di CachyOS 40,2 GB; `e2fsck -fn` bersih ([detail](docs/VALIDATION.md)) |
| **Broker service** | Tervalidasi | Raw I/O tanpa Administrator lewat named pipe ([detail](broker/README.md)) |
| **WinFsp read-only** | Tervalidasi | Mount drive letter read-only di File Explorer |
| **M2** — driver WDM read-only | Sebagian | Build + test signing OK; runtime kernel belum divalidasi |
| **M3** — driver read/write | Sebagian | JBD2, hardlink, symlink, file > 4 GiB; runtime kernel pending |
| **GUI + MSI** | Sebagian | EXE/MSI/driver zip v0.2.1 dari CI; install/uninstall belum diuji runtime |

<details>
<summary><strong>Detail status per milestone</strong></summary>

- **M0 & M1 (engine userspace Python): selesai & teruji** — seluruh suite
  **138 test OK** (~360 detik).
- **Akses partisi Linux asli: sudah divalidasi baca/tulis** pada partisi ext4
  nyata (CachyOS, 40,2 GB, `metadata_csum` + `64bit` + journal bersih). File
  uji ditulis ke partisi asli, dibaca balik, dan seluruh checksum metadata
  diverifikasi. Detail: [`docs/VALIDATION.md`](docs/VALIDATION.md).
  **`e2fsck -fn` sudah dijalankan secara valid** dari initramfs CachyOS sebelum
  root di-mount (2026-10-27): kelima pass selesai tanpa error konsistensi. Ada
  satu saran optimasi extent tree pada inode 2273492 di luar area tulis
  ext4win. Helper:
  [`scripts/cachyos-fsck-boot.sh`](scripts/cachyos-fsck-boot.sh). Kedua file
  uji sudah dihapus (diverifikasi 2026-10-29 lewat mount read-only).
- **Akses tanpa Administrator (broker service): selesai & tervalidasi** —
  service `ext4win-broker` berjalan sebagai `LocalSystem` dan melayani
  baca/tulis lewat named pipe. Setelah satu kali instalasi/UAC, semua perintah
  `ext4ref ... --broker` berjalan sebagai user biasa. Detail dan batas
  keamanan: [`broker/README.md`](broker/README.md).
- **Mount read-only di File Explorer (WinFsp): selesai & tervalidasi** — WinFsp
  2.1.25156 (driver kernel bertanda tangan) + adapter `ext4ref` menampilkan
  partisi CachyOS sebagai drive Windows (`Z:`) tanpa Administrator. Browse
  direktori, baca file, dan copy ke Windows berhasil; semua operasi tulis
  ditolak `STATUS_MEDIA_WRITE_PROTECTED`. Launcher:
  [`scripts/ext4win-winfsp.cmd`](scripts/ext4win-winfsp.cmd).
- **M2 (engine C `ext4core` + driver kernel WDM read-only): build + signing
  selesai (2026-11-02), runtime belum divalidasi** — WDK 10.0.26100 + VS2022
  Build Tools sudah terpasang; `ext4drv.sys` dan katalog test-signed berhasil
  dibangun. Mount kernel belum pernah dijalankan karena test signing, reboot,
  dan VHD scratch/VM belum tersedia.
- **M3 (driver kernel read/write): implementasi + validasi user-mode selesai;
  validasi kernel belum** — replay JBD2 sudah diimplementasi dan diuji di
  engine C; hardlink, symlink, dan file > 4 GiB sudah diimplementasi/diuji di
  engine C; driver mendukung `FileLinkInformation` (hardlink path absolut dan
  relatif) dan mengekspos symlink sebagai reparse point
  (`FSCTL_GET_REPARSE_POINT`). `mklink` kini bisa membuat symlink file lewat
  `FSCTL_SET_REPARSE_POINT` (tag `IO_REPARSE_TAG_SYMLINK`), sementara
  `FSCTL_DELETE_REPARSE_POINT` mengubahnya kembali menjadi file kosong.
  `CreateFile` biasa (tanpa `FILE_OPEN_REPARSE_POINT`) mengikuti symlink lewat
  `STATUS_REPARSE`, jadi baca/tulis menuju target seperti Windows asli. Symlink
  pada komponen tengah path (mis. `dirlink\file.txt`) diikuti oleh resolver
  engine, termasuk target relatif/absolut dan `..`, juga pada tujuan
  rename/hardlink. `mklink /D` mengubah direktori kosong menjadi symlink pada
  inode yang sama. Target lintas volume belum didukung. **Replay dan commit
  JBD2 sudah diimplementasi dan diuji user-mode** (superblock v1/v2, tag
  32/64-bit, checksum v2/v3, revoke, escape, wrap-around, transaksi
  multi-descriptor). Metadata ditulis lewat transaksi JBD2; blok data file
  memakai ordered mode. Validasi runtime kernel masih pending.

</details>

---

## Status Komponen

| Komponen | Bahasa | Status |
|---|---|---|
| Parser superblock + feature flags + checksum | Python & C | Selesai |
| Group descriptor + checksum | Python & C | Selesai |
| Inode (128/256 byte) + checksum | Python & C | Selesai |
| Extent tree (depth 0/1/2) — baca | Python & C | Selesai |
| Block map klasik (direct/indirect) — baca | Python & C | Selesai |
| Direktori linear — baca/tulis | Python & C | Selesai |
| HTree — baca | Python | Selesai |
| HTree — tulis | Python | Selesai (de-index otomatis saat menulis) |
| Baca file, resolve path, fast/slow symlink (baca) | Python & C | Selesai |
| Operasi tulis (alokasi blok & inode, extent rebuild, dir add/remove) | Python & C | Selesai |
| Hardlink (link count, lintas direktori) | C (engine + driver) | Engine teruji; driver absolut/relatif, runtime belum |
| Symlink (`target <= 60 B` fast, lebih panjang slow extent; komponen tengah path) | C | Engine teruji; driver: GET/SET/DELETE reparse point, `mklink` file + `/D`, ganti target, traversal komponen tengah; runtime kernel belum |
| File sparse > 4 GiB (`i_size_high`, hole, pwrite di atas 4 GiB) | C (engine) | Teruji user-mode; runtime driver belum |
| Tulis ke partisi fisik (`part:DISK:PART`, `part:auto`, `raw:...`) | Python | Selesai (Administrator, atau broker tanpa admin) |
| Broker raw I/O tanpa Administrator (service + named pipe) | C# + Python | Selesai; baca/tulis pada partisi asli tervalidasi |
| Deteksi partisi Linux + probe magic ext4 | Python | Selesai |
| Mount drive letter (staging + `subst` + sync dua arah) | Python | Selesai |
| Mount read-only di File Explorer (WinFsp + broker) | Python | Selesai; browse/copy tervalidasi |
| Journal bersih (`clean`/`none`) — tulis metadata langsung | Python | Selesai |
| Replay JBD2 saat mount R/W (journal kotor, `RECOVER`) | C | Selesai; diuji user-mode |
| Commit JBD2 sisi tulis (descriptor/data/commit/checkpoint) | C | Selesai; diuji user-mode |
| Journal external | C | Ditolak (`STATUS_NOT_SUPPORTED`) |
| Image builder untuk fixture test (mini-mkfs) | Python | Selesai |
| Engine portable C (`ext4core/`) | C99 | Selesai |
| Driver kernel Windows WDM (`ext4drv.sys`) | C (WDK) | Build + signing OK; runtime belum divalidasi |
| Tulis dari kernel Windows (dengan commit JBD2) | C (WDK) | Kode + uji user-mode OK; runtime kernel pending |
| Aplikasi kontrol GUI (setup otomatis, service, mount, policy tulis, uninstall) | C# WinForms + PowerShell | Build CI v0.2.1 OK; runtime belum diuji |
| Installer MSI (WiX v6) | XML + PowerShell | Build CI v0.2.1 OK; install/uninstall belum diuji |

---

## Menjalankan Unit Test

```powershell
python -m unittest discover -s tests -v
```

Saat ini **138 test** mencakup baca, tulis, extent, checksum, journal bersih/kotor,
replay JBD2 (legacy/csum v2/v3, 32/64-bit, revoke, wrap-around),
HTree de-index, offset image, deteksi partisi, raw device, inisialisasi grup
`uninit_bg`, `doctor`, CLI, hardlink, symlink fast/slow, symlink di komponen
tengah path, konversi file kosong dan direktori kosong
menjadi symlink dan sebaliknya, penggantian target symlink, file sparse > 4 GiB,
config/resolve/protokol broker (fake pipe), serta fixture VHD scratch.
`tests/test_regression.py` mengunci bug metadata yang ditemukan saat validasi
partisi asli: offset field inode, seed checksum per-inode (`i_generation`), tail
direktori/extent, dan checksum bitmap GDT 64-byte (low + high 16 bit).

---

## Akses Partisi Linux Asli (Userspace)

Jalankan PowerShell **sebagai Administrator** (klik kanan → *Run as Administrator*).
Tutup semua aplikasi yang memakai disk Linux dan pastikan partisinya **tidak
sedang di-mount** oleh Linux.

```powershell
# 1. Daftar partisi Linux/ext4 yang terdeteksi
python -m ext4ref partitions

# 2. Diagnostik sebelum menulis (admin, volume ter-mount, journal, izin tulis)
python -m ext4ref doctor part:0:2
python -m ext4ref doctor part:0:2 --check-write

# 3. Inspeksi (read-only)
python -m ext4ref info  part:0:2
python -m ext4ref ls    part:0:2 /
python -m ext4ref cat   part:0:2 /etc/hostname

# 4. Tulis (butuh konfirmasi atau --force)
python -m ext4ref mkdir part:0:2 /folder --force
python -m ext4ref put   part:0:2 C:\test.txt /folder/test.txt --force
python -m ext4ref rm    part:0:2 /folder/test.txt --force

# 5. Mount ke drive letter Windows (staging + sync)
python -m ext4ref mount   part:0:2 Z: --force
python -m ext4ref unmount Z:
```

Format sumber yang didukung:

| Spec | Arti |
|---|---|
| `D:\image.ext4` | File image ext4 biasa |
| `part:0:2` | Disk 0, partisi 2 (offset dibaca dari tabel partisi) |
| `part:auto` | Pilih otomatis partisi ext4 terbesar |
| `raw:\\.\PhysicalDrive0:1048576:1073741824` | Device + offset + ukuran (byte) |
| `disk:0` | Seluruh `\\.\PhysicalDrive0` mulai offset 0 |

`part:auto` dan `part:DISK:PART` memverifikasi magic ext4 (`0xEF53`) sebelum
dibuka. Gunakan `--allow-unverified` hanya untuk diagnostik.

### Konfirmasi tulis ke device fisik

Menulis ke partisi asli selalu meminta konfirmasi:

- Interaktif: ketik `YES`.
- Non-interaktif: tambahkan `--force` atau set `EXT4WIN_ASSUME_YES=1`.
- Gunakan `--read-only` pada `mount` jika hanya ingin membaca.

Jika Windows menolak menulis karena masih ada volume ter-mount di disk yang
sama, lepaskan drive letter volume tersebut lebih dulu ( **jangan** lepaskan
volume sistem `C:` atau volume pagefile):

```powershell
Get-Partition -DiskNumber 0
# Contoh: lepaskan drive letter E: pada partisi 1
Remove-PartitionAccessPath -DiskNumber 0 -PartitionNumber 1 -AccessPath "E:\"
```

Setelah selesai menulis, boot ke Linux dan jalankan:

```bash
sudo e2fsck -fn /dev/sdXN
```

### Validasi pada partisi asli

Uji tulis pertama dilakukan pada partisi ext4 asli (disk 0, partisi 4, CachyOS
40,2 GB) dengan prosedur:

1. Backup 512 MB pertama partisi + verifikasi SHA-256 dua arah.
2. Dry-run pada sparse image 40 GB yang dibangun dari backup + JBD2 superblock
   sintetis, untuk menguji jalur tulis dengan metadata asli.
3. Pre-check hash 512 MB pertama tepat sebelum menulis.
4. `put part:0:4 <file> /ext4win-test.txt --force`.
5. Baca balik, audit superblock/GDT/bitmap/inode/dir tail, dan bandingkan blok
   yang berubah terhadap backup.

Hasil: file 77 byte terbaca identik, semua checksum valid, free count konsisten,
dan hanya 8 blok berubah (superblock, GDT, dua bitmap, inode table, blok
direktori root, blok data). Rincian lengkap ada di
[`docs/VALIDATION.md`](docs/VALIDATION.md).

Uji tulis kedua dilakukan **lewat broker sebagai user biasa** setelah backup baru
512 MB: `/ext4win-broker-test.txt` (156 byte, inode 901, blok data 9284). Baca
balik identik, checksum/GDT/bitmap/dir tail valid, free count konsisten, dan
hanya 8 blok berubah — semuanya di dalam backup 512 MB. Uji concurrency (12
reader paralel, 8 CLI paralel, writer-lock) juga lulus.

**Verifikasi:** `e2fsck -fn` sudah dijalankan dari initramfs CachyOS sebelum
root di-mount dan tidak menemukan error konsistensi. Kedua file uji sudah
dihapus (diverifikasi 2026-10-29 lewat mount read-only). Jangan jalankan e2fsck
dari sistem yang sedang memakai partisi itu (mis. root `/`); hasilnya tidak
valid karena e2fsck tidak bisa me-replay journal.

### Batasan penting

- **Journal**: engine C melakukan **replay JBD2 otomatis** saat mount R/W bila
  journal kotor atau `needs_recovery` aktif, lalu menulis transaksi JBD2 baru
  untuk setiap commit metadata (descriptor + data + commit, flush, checkpoint,
  lalu journal dibersihkan). Blok data file ditulis langsung dengan ordered mode
  dan tidak masuk journal. Engine Python (`ext4ref`) tetap hanya mengizinkan
  journal bersih (`journal: clean`) atau tanpa journal (`journal: none`).
  Journal external, `ASYNC_COMMIT`, `FAST_COMMIT`, dan checksum v1 ditolak.
  Uji crash dengan injeksi kegagalan tulis + `e2fsck -fy` sudah bersih, tetapi
  power-loss nyata di VM dan validasi kernel belum dilakukan. `s_state` tidak
  valid, orphan, MMP, quota, dan project quota tetap ditolak.
- **`uninit_bg`**: grup kosong dengan `BLOCK_UNINIT`/`INODE_UNINIT` (selain grup
  0) diinisialisasi otomatis saat blok/inode pertama dialokasikan. Grup 0
  berstatus `BLOCK_UNINIT` tetap ditolak karena berisi metadata dan data inode.
- **Fitur yang ditolak untuk tulis (jalur Python/broker)**: `sparse_super2`,
  `meta_bg`, `bigalloc`, `inline_data`, project quota, serta journal
  kotor/external. Engine C me-replay journal internal yang didukung; journal
  external dan format JBD2 yang tidak didukung tetap ditolak.
- **HTree**: direktori ber-index (`dir_index`) ditulis dengan mengubahnya
  menjadi direktori linear (flag `EXT4_INDEX_FL` dihapus). Ini valid untuk ext4,
  tetapi performa lookup direktori besar menurun sampai di-index ulang
  (`e2fsck -D`).
- **Bukan kernel mount**: `mount` memakai folder staging + `subst` + sinkronisasi
  dua arah, bukan filesystem driver kernel. Untuk mount read-only langsung,
  gunakan `winfsp` (lihat bagian WinFsp). Jangan menutup proses `mount` secara
  paksa sebelum `unmount`. Implementasi staging saat ini menelusuri seluruh
  filesystem untuk ekstraksi, sehingga mount partisi 40 GB bisa sangat lama dan
  membutuhkan ruang disk besar; gunakan `info`/`ls`/`cat`/`extract` atau
  `winfsp` untuk partisi besar.
- **Tidak atomic untuk data**: metadata dijamin lewat transaksi JBD2, tetapi
  penulisan ulang blok data lama dilakukan langsung (ordered mode). Crash dapat
  membuat isi file mengikuti data baru sementara metadata lama, atau operasi
  terakhir hilang; integritas metadata tetap lolos `e2fsck`. Selalu backup.
- **`e2fsck -fn` sudah dijalankan** dari initramfs CachyOS sebelum root
  di-mount; tidak ada error konsistensi. Satu saran optimasi extent tree
  (inode 2273492) berada di luar area tulis ext4win.
- **Backup superblock/GDT tidak diperbarui**: writer hanya menulis primary
  superblock/GDT. Primary sudah lolos e2fsck, tetapi backup superblock/GDT di
  grup lain masih kondisi lama. Jalankan `e2fsck -fy`/`tune2fs` hanya jika
  diperlukan.
- **Kernel driver (M2/M3)**: kode sudah dibangun dan ditandatangani, tetapi
  mount/baca/tulis dari kernel **belum pernah dijalankan**. Hardlink didukung
  lewat `FileLinkInformation` untuk path absolut maupun relatif
  (`RootDirectory` + nama relatif, volume harus sama); direktori dan nama
  konflik ditolak. Symlink diekspos sebagai reparse point
  (`IO_REPARSE_TAG_SYMLINK`, `FILE_SUPPORTS_REPARSE_POINTS`): atribut file,
  `FileAttributeTagInformation`, tag direktori, `FSCTL_GET_REPARSE_POINT`,
  `FSCTL_SET_REPARSE_POINT`, dan `FSCTL_DELETE_REPARSE_POINT` sudah
  diimplementasikan. `mklink` bisa membuat symlink **file** dari Windows bila
  file tujuan sudah ada dalam keadaan kosong (0 byte, tanpa hardlink); inode
  yang sama dikonversi menjadi symlink sehingga handle tetap valid. `mklink /D`
  mengubah direktori **kosong** menjadi symlink pada inode yang sama: blok
  direktori dibebaskan, link count induk dan `used_dirs_count` diturunkan.
  Sebaliknya `fsutil reparsepoint delete` mengubah symlink (nlink 1) menjadi
  file kosong pada inode yang sama; untuk symlink hasil `mklink /D` hasilnya
  adalah file kosong, bukan direktori. Target relatif disimpan apa adanya;
  target absolut hanya diterima jika berada di volume ext4 yang sama dan
  disimpan sebagai path absolut ext4. Penggantian target symlink yang sudah
  ada (nlink 1) menulis target baru pada inode yang sama dan membebaskan blok
  slow lama; symlink ber-hardlink ditolak `STATUS_ACCESS_DENIED`. Target
  lintas volume/UNC dan payload tidak valid ditolak
  `STATUS_NOT_SUPPORTED`/`STATUS_IO_REPARSE_DATA_INVALID`.
  Target absolut ext4 dinormalisasi menjadi path relatif terhadap direktori
  induk symlink saat dibaca supaya tidak membutuhkan drive letter. `CreateFile`
  biasa (tanpa `FILE_OPEN_REPARSE_POINT`) mengikuti symlink final lewat
  `STATUS_REPARSE`, sehingga baca, overwrite, dan tulis menuju target berjalan
  seperti Windows asli; `FILE_OPEN_REPARSE_POINT` tetap membuka symlink itu
  sendiri. Menulis data/truncate langsung pada inode symlink tetap ditolak
  `STATUS_ACCESS_DENIED`; delete/rename/atribut pada symlink diizinkan.
  Symlink pada komponen tengah path (mis. `dirlink\file.txt`) diikuti oleh
  `ext4_resolve_intermediate()` sebelum create/rename/hardlink; target
  relatif/absolut, `.`/`..`, dan rantai sampai 40 link didukung, sedangkan
  komponen terakhir tetap dikembalikan sebagai `STATUS_REPARSE`. Bila path
  berakhir dengan separator (`dirlink\`), reparse membawa `Reserved` 2 byte
  agar I/O manager menambahkan separator saat mengulang create; suffix nama
  non-final tidak pernah dikirim karena sudah diselesaikan engine.
  Jangan mengarahkan `WriteVolumeUuid` ke `part:0:4` sampai
  `tests\validate_driver.ps1` dan `e2fsck -fn` lulus pada VHD scratch.

---

## Tanpa Administrator: Broker Service

Agar tidak perlu elevasi setiap kali mengakses raw disk, instal broker **sekali**
(butuh UAC):

```powershell
# PowerShell as Administrator
powershell -ExecutionPolicy Bypass -File broker\install-broker.ps1 -Source part:0:4
```

Setelah itu PowerShell biasa bisa dipakai:

```powershell
python -m ext4ref partitions --broker
python -m ext4ref doctor part:0:4 --broker
python -m ext4ref info   part:0:4 --broker
python -m ext4ref ls     part:0:4 / --broker
python -m ext4ref cat    part:0:4 /etc/hostname --broker

python -m ext4ref put    part:0:4 C:\file.txt /file.txt --broker --force
python -m ext4ref mkdir  part:0:4 /folder --broker --force
python -m ext4ref rm     part:0:4 /folder/file.txt --broker --force
```

Cara kerja singkat:

- service `ext4win-broker` berjalan sebagai `LocalSystem`;
- installer me-resolve device/offset/size saat elevated dan menulis allowlist ke
  `C:\ProgramData\ext4win\broker.ini` (user hanya bisa membaca);
- client Python membuka `\\.\pipe\ext4win-broker`; handshake harus cocok persis
  dengan allowlist;
- pipe hanya untuk SID user pemasang + SYSTEM/Administrators, dan menolak
  `NETWORK`;
- banyak reader boleh bersamaan, writer eksklusif;
- `--force` tetap hanya melewati konfirmasi, bukan pemeriksaan keselamatan.

Batasan dan troubleshooting lengkap ada di [`broker/README.md`](broker/README.md).
`mount --broker` belum tervalidasi pada partisi 40 GB karena keterbatasan
staging (lihat batasan di atas); perintah baca/tulis CLI sudah tervalidasi.

---

## Mount Read-Only di File Explorer (WinFsp)

Cara paling nyaman untuk melihat isi partisi ext4 dari Windows: WinFsp
menyediakan driver filesystem kernel yang bertanda tangan, sedangkan proses
Python hanya melayani operasi baca memakai engine `ext4ref` (langsung atau
lewat broker).

```powershell
# Sekali saja: WinFsp (butuh UAC) dan Python 3.11 + winfspy (user-scope)
# python -m pip install --user winfspy

# Setiap kali: mount read-only, tanpa Administrator
python -m ext4ref winfsp part:0:4 Z: --broker

# Atau memakai launcher
scripts\ext4win-winfsp.cmd
```

Drive `Z:` langsung bisa dibuka di File Explorer. Semua operasi tulis
(`write`, `set_file_size`, `rename`, `delete`, `set_basic_info`) ditolak dengan
`STATUS_MEDIA_WRITE_PROTECTED`; volume juga dibuat dengan `read_only_volume=1`.

Pasang auto-start saat login (tanpa Administrator):

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install-winfsp-autostart.ps1
```

Lepas auto-start:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install-winfsp-autostart.ps1 -Uninstall
```

Catatan:

- WinFsp bukan driver ext4: ia menyediakan antarmuka filesystem Windows,
  sedangkan pembacaan blok tetap dilakukan engine `ext4ref`.
- Cocok untuk inspeksi dan copy read-only. Untuk menulis, gunakan CLI
  (`put`/`mkdir`/`rm`) dengan `--broker --force`, bukan drive WinFsp.
- `Get-Volume` tidak menampilkan drive WinFsp; gunakan `Get-PSDrive` atau
  File Explorer.
- Log auto-start: `%TEMP%\ext4win-winfsp.log`.

---

## CLI ext4win (Image & Partisi)

```powershell
# Baca informasi volume
python -m ext4ref info    D:\image.ext4

# Navigasi & baca
python -m ext4ref ls      D:\image.ext4 /
python -m ext4ref cat     D:\image.ext4 /etc/hostname
python -m ext4ref tree    D:\image.ext4 /
python -m ext4ref extract D:\image.ext4 /home/user C:\temp\out

# Manipulasi & tulis
python -m ext4ref mkdir   D:\image.ext4 /data
python -m ext4ref put     D:\image.ext4 C:\dokumen.txt /data/dokumen.txt
python -m ext4ref rm      D:\image.ext4 /data/dokumen.txt

# Mount ke File Manager Windows (drive letter)
python -m ext4ref mount   demo.ext4 Z:
python -m ext4ref unmount Z:
```

Saat `mount` dijalankan, File Explorer terbuka menampilkan drive `Z:\`. Perubahan
dari File Manager disinkronkan kembali ke image/partisi ext4; `unmount` melakukan
sinkronisasi terakhir sebelum melepas drive.

---

## Struktur Proyek

```
ext4ref/            Engine ext4 referensi (Python, read & write)
  crc32c.py         crc32c Castagnoli
  superblock.py     Superblock + feature flags
  groupdesc.py      Group descriptor
  inode.py          Inode + checksum
  extent.py         Extent tree (baca & encode)
  blockmap.py       Block map klasik (indirect)
  dir.py            Directory entry + HTree (baca)
  writer.py         Mesin tulis (alokasi, extent rebuild, dir linear/HTree de-index)
  fs.py             API tingkat tinggi (path, read, write, list, journal check)
  device.py         BlockDevice (image/offset) + RawPartitionDevice (Windows raw I/O)
  partition.py      Deteksi partisi Linux + probe ext4 + volume ter-mount
  source.py         Resolusi spec part:/raw:/disk:/image
  broker.py         Client broker: config, resolve, named pipe, retry
  mounter.py        Mount drive letter (staging + subst + sync)
  winfsp_fs.py      Adapter read-only WinFsp (File Explorer)
  cli.py            CLI multi-perintah

broker/             Service raw disk broker (tanpa Administrator)
  Ext4WinBroker.cs  Service, protokol E4BR v1, raw I/O, ACL, reader/writer lock
  install-broker.ps1   Kompilasi + allowlist + ACL + instalasi service
  uninstall-broker.ps1 Hapus service (opsional hapus data)
  resolve_source.py    Resolve part:/raw: saat installer elevated
  README.md            Arsitektur, keamanan, pemakaian, troubleshooting

app/                Aplikasi kontrol WinForms + installer
  Ext4WinControl.cs Panel kontrol service, mount, policy tulis, log
  build-app.ps1     Build dengan csc.exe (.NET Framework 4.x)
  install.ps1       Install ke Program Files + entri Settings > Apps
  uninstall.ps1     Hapus service, data driver, shortcut, registry
  install.cmd       Launcher installer (double-click)
  uninstall.cmd     Launcher uninstaller (double-click)

ext4core/           Engine portabel C (tanpa dependensi OS)
  include/          Header: ext4_types.h, ext4_core.h, ext4_blkdev.h, ext4_crc32c.h
  src/              ext4_core.c, ext4_write.c, ext4_crc32c.c

driver/             Driver kernel Windows WDM (M2/M3; runtime belum divalidasi)
  src/driver.c      Mount, CREATE, READ/WRITE, SET_INFO, CLEANUP, CLOSE,
                    QUERY_INFO, DIR_CTRL, hardlink (FileLinkInformation),
                    symlink reparse (FSCTL_GET/SET_REPARSE_POINT)
  src/ext4drv.h     VCB, FCB, CCB, locking & bridging
  ext4drv.vcxproj   Project Visual Studio / MSBuild
  ext4drv.inf       File instalasi driver

tools/mkfs_ext4.py  Image builder untuk test fixture
tests/              Unit test suite (test_ext4, test_write, test_core_write,
                    test_journal, test_partition, test_mount, test_uninit,
                    test_regression, test_broker) + harness ext4ctl & VHD scratch
docs/               Dokumentasi arsitektur, roadmap, keselamatan, validasi
```

---

## Kompilasi Driver Kernel (M2/M3)

Buka Developer Command Prompt for Visual Studio 2022 (dengan WDK terpasang):

```powershell
cd driver
msbuild ext4drv.vcxproj /p:Configuration=Release /p:Platform=x64
```

Output yang dihasilkan: `x64\Release\ext4drv.sys`, `x64\Release\ext4drv.cer`,
`x64\Release\ext4drv.inf`, dan katalog `x64\Release\ext4drv\ext4drv.cat`.
Build juga bisa dilakukan dari root proyek dengan `driver\build-driver.cmd`
(tanpa signing).

Driver **belum diuji runtime**. Detail instalasi, test-signing, batas hardlink/
symlink, dan prosedur validasi VHD ada di [`driver/README.md`](driver/README.md)
serta [`docs/VALIDATION.md`](docs/VALIDATION.md) bagian 11.

## Aplikasi Kontrol Driver (GUI)

`app\bin\Ext4WinControl.exe` adalah panel kontrol WinForms untuk:
- install/update, start, stop, dan uninstall service `ext4drv`, plus impor
  sertifikat uji;
- menampilkan status test signing, `ImagePath`, dan policy tulis;
- scan volume ext4 (UUID, label, block size), mount/unmount drive letter, dan
  membuka Explorer;
- mengatur `AllowWrite` + `WriteVolumeUuid` dengan pengaman UUID partisi live
  dan UUID nol.

Build (butuh Windows + .NET Framework 4.x, tanpa Visual Studio):

```powershell
powershell -ExecutionPolicy Bypass -File app\build-app.ps1
app\bin\Ext4WinControl.exe
```

Instal ke Windows agar muncul di **Settings > Apps > Installed apps**:

```powershell
powershell -ExecutionPolicy Bypass -File app\install.ps1
```

atau double-click `app\install.cmd`. Installer menyalin aplikasi ke
`%ProgramFiles%\ext4win`, membuat shortcut, dan mendaftarkan uninstaller.

Alternatifnya, pasang MSI dari release:

```powershell
msiexec /i ext4win-Control-0.2.1-x64.msi
```

MSI memasang aplikasi, driver uji (bila tersedia di paket), LICENSE, shortcut,
dan entri Settings > Apps. MSI **tidak** mengaktifkan test signing atau membuat
service; buka aplikasi lalu klik **Setup Otomatis**. Uninstall lewat Settings >
Apps memakai helper yang menolak uninstall jika masih ada volume ext4
ter-mount. Jangan mencampur instalasi MSI dengan `app\install.ps1` pada mesin
yang sama.

Untuk sekaligus memasang driver uji:

```powershell
powershell -ExecutionPolicy Bypass -File app\install.ps1 -InstallDriver -EnableTestSigning
```

Tanpa opsi itu, driver dipasang lewat tombol **Setup Otomatis** di aplikasi.
Setup Otomatis menawarkan aktivasi test signing, mengimpor sertifikat uji,
menyalin driver, dan membuat service; reboot diperlukan jika test signing baru
diaktifkan.

Aplikasi meminta Administrator lewat manifest. Mode tulis tetap default OFF dan
hanya berlaku untuk UUID VHD/partisi uji setelah konfirmasi. Detail:
[`app/README.md`](app/README.md).

Uninstall lewat **Settings > Apps > Installed apps > ext4win Control** akan
mencabut policy tulis, menghapus service dan data driver, shortcut, serta folder
aplikasi. Uninstaller menolak jika masih ada volume ext4 ter-mount. Tombol
**Uninstall driver** di tab Status hanya melepas service/driver. Sertifikat uji
di certificate store tidak dihapus otomatis.

### Build MSI lokal

MSI membutuhkan WiX Toolset v6:

```powershell
dotnet tool install --global wix --version 6.0.2
powershell -ExecutionPolicy Bypass -File installer\build-msi.ps1 `
  -Version 0.2.1 `
  -AppExe app\bin\Ext4WinControl.exe `
  -CleanupExe app\bin\Ext4WinCleanup.exe `
  -ReadmeFile app\README.md
```

Tambahkan `-DriverDir driver\out` jika ingin memasukkan `ext4drv.sys`,
`ext4drv.inf`, dan `ext4drv.cer` ke MSI.

## Rilis

GitHub Actions (`.github/workflows/release.yml`) membangun artefak Windows saat
tag `v*` di-push, atau lewat **Actions > Build Windows release > Run workflow**.
Artefak yang dihasilkan:

| File | Isi |
|---|---|
| `Ext4WinControl.exe` | Aplikasi kontrol portable |
| `ext4win-Control-<versi>-x64.msi` | Installer per-machine, shortcut, entri Settings > Apps |
| `ext4win-driver-<versi>-x64.zip` | `ext4drv.sys` + `.inf` + `.cer` hasil build WDK, bila build driver berhasil |
| `LICENSE` | Teks lisensi Apache 2.0 |
| `SHA256SUMS.txt` | Checksum SHA-256 |

Workflow memakai `csc.exe` .NET Framework untuk aplikasi, WiX untuk MSI, dan
WDK di runner Windows untuk driver. Jika instalasi WDK gagal, workflow tetap
membuat EXE + MSI berisi aplikasi saja; driver bisa dibangun lokal dengan
`driver\build-driver.cmd` atau `msbuild`.

Rilis tersedia di
[GitHub Releases](https://github.com/uznbt/ext4win/releases). Rilis pertama
dengan binary Windows adalah
[v0.2.1](https://github.com/uznbt/ext4win/releases/tag/v0.2.1). Driver di zip
adalah build uji yang ditandatangani sertifikat sementara runner; jangan
menganggapnya sebagai driver produksi. Selalu uji di VM/VHD dengan test signing.

---

## Kontribusi

Kontribusi terbuka untuk siapa saja. Baca [`CONTRIBUTING.md`](CONTRIBUTING.md)
untuk prasyarat, aturan keselamatan, cara menjalankan test, dan alur pull
request.

- Gunakan [GitHub Issues](https://github.com/uznbt/ext4win/issues) untuk bug dan
  usulan fitur.
- Jangan menguji tulis pada partisi hidup; gunakan VHD/VM disposable.
- Jangan membuka issue publik untuk masalah keamanan.

## Lisensi

Dirilis di bawah [Apache License 2.0](LICENSE). Anda bebas memakai, mengubah,
dan mendistribusikan ulang selama ketentuan lisensi dipenuhi. Kontribusi yang
dikirim ke proyek ini dianggap dilisensikan dengan ketentuan yang sama.

WinFsp, WDK, dan komponen pihak ketiga lain memiliki lisensi masing-masing dan
tidak termasuk dalam lisensi ini.
