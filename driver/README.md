# Driver kernel ext4 (M2/M3)

> **Status: kode M2 read-only dan M3 read/write selesai dibangun serta
> test-signed (build terakhir 2026-11-09; symlink GET/SET/DELETE reparse point +
> STATUS_REPARSE + traversal komponen tengah + `mklink /D`). Commit JBD2 sisi
> tulis ditambahkan 2026-12-05 dan diuji di engine C user-mode; driver belum
> dibangun ulang di lingkungan Linux ini. Runtime kernel BELUM divalidasi.**
>
> Uji driver hanya boleh dilakukan di VM atau VHD scratch yang disposable
> dengan test signing aktif. Jangan memuat driver yang belum tersertifikasi
> WHQL di mesin produksi, dan jangan mengarahkan `WriteVolumeUuid` ke partisi
> Linux asli sebelum `tests\validate_driver.ps1` serta `e2fsck -fn` lulus.

Isi direktori ini:

| File / Folder | Keterangan |
|---|---|
| `src/driver.c` | Implementasi WDM filesystem driver: mount, dispatch, IRP, read/write, hardlink |
| `src/ext4drv.h` | Definisi struktur VCB, FCB, CCB, locking resource, dan bridging blkdev |
| `ext4drv.vcxproj` | Project WDK / MSBuild untuk Visual Studio 2022 |
| `ext4drv.inf` | Driver installation file |
| `build-driver.cmd` | Compile/link cepat tanpa signing ke `build\ext4drv.sys` |

---

## Yang sudah diimplementasikan

### M2 — read-only

- [x] **Registrasi & Unload**: `DriverEntry` mendaftarkan filesystem
  (`IoRegisterFileSystem`), `Ext4Unload` membersihkan resource
  (`IoUnregisterFileSystem`).
- [x] **Mount Volume**: `IRP_MN_MOUNT_VOLUME` memvalidasi superblock magic
  `0xEF53`, membaca GDT, inisialisasi VCB, dan menghubungkan device block.
- [x] **Dispatch CREATE**: resolusi path hirarkis, alokasi FCB & CCB,
  `SectionObjectPointers` untuk Cache Manager.
- [x] **CLEANUP & CLOSE**: pelepasan cache map (`CcUninitializeCacheMap`),
  pelacakan handle, dealokasi FCB/CCB.
- [x] **READ**: non-cached/paging I/O lewat `ext4_read_file` dan cached read
  lewat `CcCopyRead`.
- [x] **QUERY_INFORMATION**: `FileStandardInformation`, `FileBasicInformation`,
  `FileInternalInformation`, `FilePositionInformation`.
- [x] **DIRECTORY_CONTROL**: konversi entri ext4 ke
  `FILE_BOTH_DIR_INFORMATION` untuk `dir`/Explorer.

### M3 — read/write

- [x] `WRITE`, `SET_INFORMATION` (delete/rename/set EOF/hardlink),
  `FLUSH_BUFFERS`, `SHUTDOWN`, `SET_VOLUME_INFORMATION`.
- [x] Alokasi blok/inode memakai engine `ext4core/src/ext4_write.c` yang sama
  dengan harness user-mode.
- [x] Sparse write/truncate grow (hole), extent tree depth > 0, de-index HTree.
- [x] File > 4 GiB di engine C (fixture sparse 5 GiB, `i_size_high`, pwrite
  di atas 4 GiB); runtime driver untuk file besar belum diuji.
- [x] Kebijakan tulis berlapis: default read-only; R/W hanya jika
  `AllowWrite=1` **dan** `WriteVolumeUuid` cocok dengan `s_uuid` volume.
  Policy dibaca ulang setiap mount.
- [x] Mount R/W menandai `s_state=0`; unmount mengembalikan `VALID`/`ERROR_FS`.
- [x] **Hardlink** lewat `FileLinkInformation` dan `FileLinkInformationEx`
  (`Ext4SetLinkInformation`).
- [x] **Symlink sebagai reparse point**: atribut reparse, tag pada query dan
  enumerasi direktori, `FSCTL_GET_REPARSE_POINT` (target absolut dinormalisasi
  menjadi path relatif), `FSCTL_SET_REPARSE_POINT` untuk membuat symlink file
  lewat `mklink`, symlink direktori lewat `mklink /D`, serta mengganti target
  symlink yang sudah ada, dan `FSCTL_DELETE_REPARSE_POINT` untuk
  mengembalikannya menjadi file kosong;
  `FileFsAttributeInformation` mengiklankan `FILE_SUPPORTS_REPARSE_POINTS`.
- [x] `STATUS_REPARSE` pada CreateFile biasa (mengikuti symlink final).
- [x] Symlink di komponen tengah path (`dirlink\file.txt`) diikuti resolver
  engine (`ext4_resolve_intermediate`) untuk create, rename, dan hardlink.
  Trailing separator (`dirlink\`) dikembalikan sebagai `STATUS_REPARSE`
  dengan `Reserved = sizeof(WCHAR)`; suffix nama non-final diselesaikan
  engine sehingga tidak dikirim ke I/O manager.
- [x] Replay JBD2 otomatis saat mount R/W (superblock v1/v2, tag 32/64-bit,
  checksum v2/v3, revoke, escape, wrap-around) dan pembersihan
  `INCOMPAT_RECOVER`/`VALID_FS`. Diuji user-mode di engine C.
- [x] Commit JBD2 sisi tulis (descriptor/data/commit/checkpoint,
  multi-descriptor, wrap-around, csum v2/v3). Diuji user-mode + `e2fsck`;
  belum dijalankan dari kernel.
- [ ] Orphan handling (`s_last_orphan`/`ORPHAN_PRESENT` masih ditolak).
- [ ] Journal external; saat ini ditolak `STATUS_NOT_SUPPORTED`.

### Hardlink

- `CreateHardLinkW` dan `fsutil hardlink create` mengirim
  `FileLinkInformation`; driver memanggil `ext4_link_path()`.
- Link count inode dinaikkan/diturunkan dengan benar; alias lintas direktori
  didukung.
- **Path absolut (`RootDirectory == NULL`) dan relatif**. Untuk hardlink
  relatif, driver mengambil FCB direktori dari handle `RootDirectory`
  (`ObReferenceObjectByHandle`), memastikan volume sama, lalu menggabungkan
  path direktori dengan nama relatif. Handle volume lain ditolak
  `STATUS_NOT_SAME_DEVICE`, direktori dan nama konflik juga ditolak.
- Runtime kernel belum diuji. Fase RW `tests\validate_driver.ps1` sudah memuat
  uji hardlink absolut, melalui `dirlink`, dan relatif.

### Symlink

Engine C sudah mendukung pembuatan dan pembacaan symlink ext4:

- target `<= 60` byte: fast symlink di `i_block`, `i_blocks == 0`;
- target lebih panjang: slow symlink berbasis extent.

Driver mengekspos symlink sebagai reparse point Windows:

- `FileBasicInformation`, `FileNetworkOpenInformation`, dan enumerasi direktori
  memberi `FILE_ATTRIBUTE_REPARSE_POINT`;
- `FileAttributeTagInformation` dan kelas `FileId*Extd*DirectoryInformation`
  memberi `IO_REPARSE_TAG_SYMLINK`;
- `FSCTL_GET_REPARSE_POINT` mengembalikan `REPARSE_DATA_BUFFER` bertag
  `IO_REPARSE_TAG_SYMLINK` dengan `SYMLINK_FLAG_RELATIVE`;
- target absolut ext4 (`/usr/lib`) dinormalisasi menjadi path relatif terhadap
  direktori induk symlink (`..\usr\lib`), sehingga tidak membutuhkan drive
  letter; target relatif dipakai apa adanya.

**Membuat symlink (`mklink`)**

`FSCTL_SET_REPARSE_POINT` menerima `REPARSE_DATA_BUFFER` bertag
`IO_REPARSE_TAG_SYMLINK`. `mklink` membuat file tujuan terlebih dahulu, lalu
mengonversi file kosong itu menjadi symlink:

- file harus reguler, berukuran 0, `i_links_count == 1`, `i_blocks == 0`, dan
  bukan `inline_data`; nama harus belum ada sebagai symlink;
- inode dipertahankan, jadi handle yang sedang terbuka tetap valid; tipe entry
  direktori diubah menjadi `EXT4_FT_SYMLINK`;
- target `<= 60` byte disimpan sebagai fast symlink, target lebih panjang
  sebagai slow symlink berbasis extent;
- target relatif disimpan apa adanya dengan `/` sebagai separator;
- target absolut (mis. `S:\dir\file`) hanya diterima bila berada di volume
  ext4 yang sama. Awalan drive-letter dibuang dan target disimpan sebagai path
  absolut ext4 (`/dir/file`), sehingga tidak bergantung pada huruf drive saat
  dibaca;
- target lintas volume/UNC, target kosong, dan payload reparse yang tidak valid
  ditolak (`STATUS_NOT_SUPPORTED`/`STATUS_IO_REPARSE_DATA_INVALID`);
- `mklink /D` mengubah direktori **kosong** menjadi symlink pada inode yang
  sama: `nlink == 2`, bukan `inline_data`, bukan HTree, dan hanya berisi `.`/
  `..`. Blok direktori dibebaskan, link count induk diturunkan, dan
  `used_dirs_count` grup dikurangi. Direktori tidak kosong ditolak
  `STATUS_DIRECTORY_NOT_EMPTY`, root ditolak `STATUS_INVALID_PARAMETER`.

**Mengganti target symlink**

`FSCTL_SET_REPARSE_POINT` pada symlink yang sudah ada memanggil
`ext4_replace_symlink_path()`:

- target baru ditulis pada inode yang sama; handle tetap valid;
- blok slow symlink lama dibebaskan sebelum target baru ditulis, sehingga
  fast→slow dan slow→fast tidak meninggalkan blok yatim;
- hanya `nlink == 1`; symlink ber-hardlink ditolak
  `STATUS_ACCESS_DENIED` agar alias lain tidak berubah;
- target kosong/terlalu panjang ditolak `STATUS_IO_REPARSE_DATA_INVALID`.

**Menghapus reparse point (`fsutil reparsepoint delete`)**

`FSCTL_DELETE_REPARSE_POINT` menerima input tepat 8 byte header dengan tag
`IO_REPARSE_TAG_SYMLINK` dan `ReparseDataLength == 0`, lalu mengubah symlink
menjadi file reguler kosong pada inode yang sama:

- hanya symlink dengan `i_links_count == 1`; symlink ber-hardlink ditolak
  `STATUS_ACCESS_DENIED` agar alias lain tidak berubah;
- blok data slow symlink dibebaskan, mode menjadi `S_IFREG|0666`, ukuran dan
  blok nol, tipe entry direktori kembali `EXT4_FT_REG_FILE`;
- handle `FILE_OPEN_REPARSE_POINT` boleh membawa akses tulis (dibutuhkan
  `fsutil`), tetapi `IRP_MJ_WRITE` dan truncate tetap menolak inode symlink
  selama masih berupa symlink;
- volume read-only, tag tidak cocok, atau panjang input salah ditolak
  (`STATUS_MEDIA_WRITE_PROTECTED`/`STATUS_IO_REPARSE_TAG_MISMATCH`/
  `STATUS_IO_REPARSE_DATA_INVALID`);
- symlink hasil `mklink /D` tidak menyimpan penanda asal direktori, sehingga
  delete reparse point mengembalikannya menjadi **file kosong**, bukan
  direktori. Ini keterbatasan format, bukan bug: ext4 hanya menyimpan target
  symlink.

**Mengikuti symlink saat CreateFile**

Open normal tanpa `FILE_OPEN_REPARSE_POINT` pada symlink final mengembalikan
`STATUS_REPARSE` dengan `REPARSE_DATA_BUFFER` di
`Irp->Tail.Overlay.AuxiliaryBuffer` (tag `IO_REPARSE_TAG_SYMLINK`,
`SYMLINK_FLAG_RELATIVE`). `Reserved` bernilai 0 untuk symlink biasa dan
`sizeof(WCHAR)` bila path asli berakhir separator, sehingga I/O manager
menambahkan separator saat mengulang create pada target. Dengan begitu baca,
overwrite, dan tulis menuju target berjalan seperti
Windows asli. `FILE_OPEN_REPARSE_POINT` tetap membuka symlink itu sendiri
(dipakai `fsutil reparsepoint query/delete` dan aplikasi yang sengaja membuka
symlink). `FILE_CREATE` tidak di-reparse agar tetap menghasilkan
`STATUS_OBJECT_NAME_COLLISION`.

Open untuk write data/truncate langsung pada inode symlink ditolak
`STATUS_ACCESS_DENIED`; delete, rename, dan perubahan atribut tetap diizinkan.

**Symlink di komponen tengah path**

`dirlink\file.txt` (symlink direktori di posisi tengah) diselesaikan di engine
sebelum create/rename/hardlink: `ext4_resolve_intermediate()` mengikuti semua
komponen kecuali yang terakhir, menghitung target relatif terhadap direktori
induk symlink, target absolut terhadap root volume, menormalisasi `.`/`..`,
dan membatasi 40 symlink (loop → `STATUS_REPARSE_POINT_NOT_RESOLVED`).
Komponen terakhir tetap dipertahankan agar `FILE_OPEN_REPARSE_POINT` dan
`STATUS_REPARSE` final bekerja seperti sebelumnya. Fixture scratch memuat
`dirlink -> dir`; validasi membaca `dirlink\nested.txt`, serta memakai
`dirlink\...` sebagai tujuan rename dan hardlink (hasil dikanonikalisasi ke
`/dir/...`).

Suffix nama setelah symlink **non-final** tidak pernah sampai ke I/O manager:
resolver engine mengikuti symlink komponen tengah lebih dulu. Untuk path yang
berakhir separator (`dirlink\`), driver mengembalikan `STATUS_REPARSE` dengan
`Reserved = sizeof(WCHAR)` agar separator tetap diteruskan ke target. Dengan
begitu tidak ada lagi suffix `Reserved` yang belum ditangani pada model
resolusi saat ini.

---

## Prasyarat Build

1. Windows 10/11 x64.
2. **Visual Studio 2022** dengan workload *Desktop development with C++*.
3. **Windows Driver Kit (WDK)** versi 10.0 yang cocok dengan VS2022.
4. **VM Test** (Hyper-V / VMware / VirtualBox) atau VHD scratch disposable.

Toolchain yang dipakai saat ini: VS2022 Build Tools 17.14.42 + WDK
10.0.26100.6584.

---

## Kompilasi Driver

Buka *Developer Command Prompt for VS 2022*, lalu jalankan:

```powershell
cd driver
msbuild ext4drv.vcxproj /p:Configuration=Release /p:Platform=x64
```

Output:

- `x64\Release\ext4drv.sys` — driver test-signed;
- `x64\Release\ext4drv.cer` — sertifikat uji;
- `x64\Release\ext4drv.inf` — file instalasi;
- `x64\Release\ext4drv\ext4drv.cat` — katalog yang ditandatangani.

Untuk compile/link cepat tanpa signing:

```powershell
cmd /c driver\build-driver.cmd
# hasil: driver\build\ext4drv.sys
```

---

## Validasi Runtime

Jalankan dari PowerShell **Administrator**. Prosedur lengkap ada di
[`../docs/VALIDATION.md`](../docs/VALIDATION.md) bagian 11.

```powershell
# 1. aktifkan test signing (sekali), lalu reboot
powershell -ExecutionPolicy Bypass -File tests\validate_driver.ps1 -EnableTestSigning
# reboot

# 2. validasi lengkap pada VHD scratch
powershell -ExecutionPolicy Bypass -File tests\validate_driver.ps1
```

Script akan:

1. memasang sertifikat uji ke `Root` dan `TrustedPublisher`;
2. membuat VHD scratch (~17 MB, UUID acak, journal bersih);
3. memasang service `ext4drv` (`type= filesystem`, demand start);
4. mount **RO**, membaca fixture (termasuk symlink relatif/absolut lewat
   `fsutil reparsepoint query`), dan memastikan write ditolak;
5. melepas VHD dan membandingkan SHA-256 partisi dengan image awal;
6. mengaktifkan `AllowWrite` + `WriteVolumeUuid` hanya untuk UUID scratch;
7. mount **RW**, lalu create/append/rename, truncate+grow, sparse write,
   hardlink, `mklink` symlink file relatif/absolut, `mklink /D` symlink
   direktori (termasuk baca lewat `rw-dirlink\nested.txt`), delete file, dan
   delete direktori;
8. melepas VHD dan menjalankan `tests\verify_scratch_rw.py --mode rw`.

Saat ini langkah 1–2 belum dijalankan di mesin ini karena sesi bukan
Administrator, test signing belum aktif, dan reboot/VM belum tersedia. Karena
itu belum ada klaim bahwa driver bisa mount, membaca, atau menulis dari kernel.

---

## Instalasi Manual (VM/scratch)

### 1. Aktifkan test signing

```powershell
bcdedit /set testsigning on
Restart-Computer
```

### 2. Pasang sertifikat dan driver

```powershell
# Impor sertifikat uji yang dihasilkan build
Import-Certificate -FilePath x64\Release\ext4drv.cer `
  -CertStoreLocation Cert:\LocalMachine\Root
Import-Certificate -FilePath x64\Release\ext4drv.cer `
  -CertStoreLocation Cert:\LocalMachine\TrustedPublisher

# Buat service driver
sc.exe create ext4drv type= filesystem start= demand `
  binPath= C:\Windows\System32\drivers\ext4drv.sys
Copy-Item x64\Release\ext4drv.sys C:\Windows\System32\drivers\ext4drv.sys
sc.exe start ext4drv
```

Gunakan **Sysinternals DebugView** (opsi *Capture Kernel*) untuk memonitor
`DbgPrint`. Jangan gunakan `WriteVolumeUuid` partisi asli selama validasi
scratch belum lulus. UUID nol juga jangan dipakai: nilai itu bisa cocok dengan
banyak volume tanpa UUID. Aplikasi `app\bin\Ext4WinControl.exe` menolak UUID
partisi live dan UUID nol untuk policy tulis.
