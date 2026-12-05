# Validasi

Dokumen ini mencatat bukti pengujian yang benar-benar dijalankan untuk build
native saat ini. Tidak ada klaim untuk pengujian yang belum dilakukan.

## Ringkasan status

| Komponen | Status | Bukti |
|---|---|---|
| Build CLI GCC (Linux) | Lulus | `-Wall -Wextra -Werror` |
| Build CLI MSVC (Windows) | Lulus | CI GitHub Actions |
| Baca/tulis image ext4 | Lulus | `e2fsck -fn` bersih |
| Offset image dan `raw:` | Lulus | Image sintetis |
| Parser MBR/EBR/GPT | Lulus | Image sintetis |
| Path UTF-8 | Lulus | Uji CLI image |
| `recover` journal JBD2 | Lulus | Image `mke2fs` + `e2fsck -fn` |
| Tulis partisi fisik (CLI native) | **Belum diuji** | — |
| Runtime driver kernel | **Belum diuji** | — |
| Install/uninstall MSI | **Belum diuji** | — |

## Lingkungan

- Linux: GCC, `mke2fs`, `e2fsck`, `dd`.
- Windows: GitHub Actions `windows-2022`, MSVC 2022, PowerShell 5.1.
- Versi saat validasi: `0.2.2`.

## Build CLI

Linux:

```bash
gcc -std=c11 -O2 -Wall -Wextra -Werror \
    -D_FILE_OFFSET_BITS=64 -D_POSIX_C_SOURCE=200809L \
    -Iext4core/include -Icli \
    cli/ext4win.c cli/common.c cli/inspect.c cli/readcmd.c cli/writecmd.c \
    cli/blockdev.c cli/parttable.c \
    ext4core/src/ext4_core.c ext4core/src/ext4_write.c \
    ext4core/src/ext4_crc32c.c -o ext4win
```

Windows:

```powershell
powershell -ExecutionPolicy Bypass -File cli\build-cli.ps1 -Version 0.2.2
```

CI run `47551125984` menyelesaikan build MSVC tanpa warning, menjalankan smoke
test `ext4win.exe --version` dan `--help`, lalu membangun MSI serta aset rilis.

## Baca/tulis image

Image dibuat dengan `mke2fs` (ext4, `metadata_csum`, `64bit`, journal internal).
Perintah yang diuji pada salinan image:

```text
info, ls, ls -l, cat, stat, tree, extract, readlink
mkdir, put, write, link, symlink, truncate, mv, mv --force, rm, setlabel
recover
```

Hasil:

- Isi file dan symlink terbaca kembali sama setelah operasi tulis.
- Hardlink memiliki inode yang sama; symlink target benar.
- `mv --force` mengganti tujuan.
- `truncate` memperbesar dan memperkecil file.
- Label volume berubah dan terbaca kembali.
- `e2fsck -fn` bersih setelah rangkaian operasi pada setiap image uji.

Pengujian juga mencakup path UTF-8 (nama file dan direktori non-ASCII).

## Offset dan sumber raw

- `--offset` dan `--size` diuji pada image dengan tabel partisi.
- `raw:PATH:OFFSET:SIZE` diuji untuk membaca filesystem pada offset tertentu.
- MBR, EBR (partisi logis), dan GPT diuji dengan image sintetis.
- Probe magic ext4 menolak partisi tanpa superblock ext4 yang valid.
- `part:` dan `disk:` hanya tersedia di Windows; di Linux CLI mengembalikan
  pesan untuk memakai image atau `raw:`.

## Journal dan recovery

- `recover` diuji pada image `mke2fs` dengan journal yang perlu di-replay.
- Setelah `recover`, journal bersih dan `e2fsck -fn` lulus.
- Fixture JBD2 sintetis dipakai untuk menguji replay; fixture itu sendiri tidak
  dipakai sebagai bukti `e2fsck` karena journal buatannya ditolak `e2fsck`
  meskipun dalam keadaan bersih.

Journal external, `ASYNC_COMMIT`, `FAST_COMMIT`, dan checksum journal v1 tetap
ditolak oleh engine.

## Tulis partisi fisik

CLI native **belum** dijalankan untuk menulis ke partisi fisik Windows. Yang
sudah diuji hanya image file. Karena itu:

- jangan menganggap jalur raw device tervalidasi untuk data nyata;
- gunakan VHD/VM disposable untuk uji pertama;
- jalankan PowerShell sebagai Administrator dan lepas drive letter volume di
  disk yang sama;
- setelah uji, lepas device dan jalankan `e2fsck -fn` dari Linux.

Prosedur keselamatan lengkap ada di [`SAFETY.md`](SAFETY.md).

## Driver kernel

- `ext4drv.sys` berhasil dibangun dan ditandatangani untuk pengujian.
- Service, mount RO/RW, dan operasi tulis dari kernel **belum** divalidasi.
- `AllowWrite` + `WriteVolumeUuid` sudah diimplementasikan, tetapi belum diuji
  pada VHD/VM.
- Jangan memakai driver pada partisi Linux produksi.

Validasi runtime wajib dilakukan manual pada VM/VHD disposable. Alur yang
direncanakan ada di [`ROADMAP.md`](ROADMAP.md).

## MSI dan aplikasi

- CI membangun `ext4win-Setup-<versi>-x64.msi` dan bootstrapper
  `ext4win-Setup-<versi>-x64.exe` yang membawa MSI di dalamnya.
- `ext4win.exe` tercatat di File table MSI dan ikut aset rilis beserta
  `SHA256SUMS.txt`.
- Install, uninstall, dan integrasi aplikasi kontrol dengan driver belum diuji
  pada mesin bersih.
