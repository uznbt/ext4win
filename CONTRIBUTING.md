# Berkontribusi ke ext4win

Terima kasih sudah tertarik membantu. Proyek ini menyentuh filesystem dan
driver kernel, jadi keselamatan data lebih penting daripada kecepatan
menggabungkan perubahan.

## Sebelum mulai

1. Baca [`docs/SAFETY.md`](docs/SAFETY.md) dan
   [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md).
2. Jangan pernah menguji tulis pada partisi Linux yang sedang dipakai. Gunakan
   VHD/VM disposable dengan test signing.
3. Jangan mengarahkan `WriteVolumeUuid` ke UUID partisi live CachyOS
   `d61889ca48a14a0eb367f3bb4c68814b` atau UUID nol. Kode menolak keduanya,
   tetapi jangan menjadikannya target uji.
4. Jangan menjalankan `e2fsck` pada filesystem yang sedang di-mount; hasilnya
   tidak valid dan berisiko merusak data.

## Lingkungan pengembangan

| Kebutuhan | Dipakai untuk |
|---|---|
| Windows 10/11 x64 | Raw I/O, broker, driver, aplikasi, MSI |
| VS2022 Build Tools (C++) | Build CLI native `ext4win.exe` |
| Python 3.11 (diuji 3.11.9) | Test suite dan engine referensi; bukan runtime CLI |
| .NET Framework 4.x | Build aplikasi WinForms dengan `csc.exe` |
| VS2022 Build Tools + WDK 10.0.26100 | Build driver kernel |
| WiX Toolset 6.0.2 | Build MSI |
| WinFsp 2.1+ | Mount read-only di File Explorer |

Engine Python memakai standard library. Hindari menambah dependensi baru tanpa
diskusi di issue terlebih dahulu. `winfspy` hanya dibutuhkan untuk adapter
WinFsp dan bersifat opsional untuk pengembangan inti.

CLI pengguna wajib tetap native C dan tidak boleh membutuhkan Python. Build CLI:

```powershell
powershell -ExecutionPolicy Bypass -File cli\build-cli.ps1
```

## Menjalankan test

```powershell
python -m unittest discover -s tests -v
```

Suite penuh saat ini **138 test** dan membutuhkan sekitar 6 menit. Untuk iterasi
cepat, jalankan modul yang relevan:

```powershell
python -m unittest tests.test_write -v
python -m unittest tests.test_journal -v
python -m unittest tests.test_core_write -v
```

Perubahan driver wajib disertai hasil uji user-mode dan, bila memungkinkan,
hasil validasi di VHD/VM. Jangan mengklaim validasi runtime kernel tanpa bukti
log.

## Gaya kode

- Ikuti gaya di sekitar berkas: C11 untuk CLI, C99 untuk `ext4core`, WDM/C
  untuk driver, Python 3.11 dengan `from __future__ import annotations` untuk
  test/referensi, dan .NET Framework 4.x untuk aplikasi.
- Jangan menambah framework, paket, atau toolchain baru tanpa alasan yang jelas.
- Pertahankan komentar yang menjelaskan alasan, bukan mengulang kode.
- Teks UI dan dokumentasi berbahasa Indonesia; kode dan nama simbol mengikuti
  konvensi masing-masing bahasa.
- Jangan mencampur refactor besar dengan perubahan perilaku dalam satu PR.

## Yang tidak boleh di-commit

Build output dan data uji besar sudah di-ignore. Jangan paksa menambahkannya:

- `driver/x64/`, `driver/build/`, `driver/out/`
- `app/bin/`, `cli/bin/`, `dist/`
- `backups/`
- `*.wixpdb`, `*.sys`, `*.msi`, `*.exe` hasil build
- image/VHD uji dan log berisi path pribadi atau serial perangkat

## Alur pull request

1. Fork repo dan buat branch dari `main`, misalnya `fix/journal-replay`.
2. Buat perubahan kecil dan fokus; sertakan test untuk perilaku baru.
3. Perbarui dokumentasi yang terdampak (`README.md`, `docs/`,
   `app/README.md`, `driver/README.md`).
4. Pastikan `python -m unittest discover -s tests -v` lulus dan
   `cli\build-cli.ps1` berhasil bila mengubah CLI/engine C.
5. Buka PR dan isi checklist template. Jelaskan apa yang berubah, mengapa, dan
   bagaimana cara mengujinya.
6. Untuk perubahan driver atau jalur tulis, sertakan bukti dari VHD/VM dan
   sebutkan versi Windows/WDK yang dipakai.

Maintainer dapat meminta test tambahan atau validasi sebelum merge. PR yang
menyentuh jalur tulis tanpa bukti uji akan ditahan.

## Melaporkan bug

Buka issue dengan:

- versi ext4win/commit, versi Windows, dan versi `ext4win.exe` (bila CLI);
- perintah persis yang dijalankan;
- hasil yang diharapkan dan yang terjadi;
- log atau stack trace yang sudah disanitasi (hapus path pribadi, serial disk,
  dan UUID partisi hidup).

Jangan membuka issue publik untuk masalah keamanan. Hubungi maintainer lewat
profil GitHub [`uznbt`](https://github.com/uznbt) untuk pelaporan privat.

## Lisensi kontribusi

Dengan mengirim pull request, Anda menyetujui kontribusi Anda dilisensikan di
bawah [Apache License 2.0](LICENSE), kecuali Anda menyatakan lain secara
tertulis.
