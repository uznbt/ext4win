## Ringkasan

<!-- Apa yang berubah dan mengapa? -->

## Jenis perubahan

- [ ] Perbaikan bug
- [ ] Fitur baru
- [ ] Dokumentasi
- [ ] Build, CI, atau installer
- [ ] Refactor tanpa perubahan perilaku

## Cara menguji

<!-- Perintah, langkah, dan lingkungan: versi Windows, WDK. -->

## Checklist

- [ ] `.\cli\build-cli.ps1` berhasil bila CLI/engine C berubah
- [ ] Test baru ditambahkan untuk perubahan perilaku
- [ ] Dokumentasi terdampak diperbarui
- [ ] Tidak ada build output, binary, VHD, atau data sensitif yang di-commit
- [ ] Perubahan jalur tulis/driver diuji di VHD/VM disposable, bukan partisi hidup
- [ ] Tidak menargetkan UUID partisi live CachyOS atau UUID nol
