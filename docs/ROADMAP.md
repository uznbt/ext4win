# Roadmap

Fokus proyek: CLI native `ext4win.exe` yang mandiri, engine C portabel, lalu
driver kernel untuk integrasi File Explorer.

## Selesai — Engine C (`ext4core`)

- Parser superblock, group descriptor, inode, extent tree, dan block map klasik.
- Verifikasi dan pembaruan checksum crc32c (`metadata_csum`, GDT, inode, bitmap,
  direktori).
- Direktori linear dan HTree; penulisan men-de-index HTree menjadi linear.
- Alokasi/pelepasan blok dan inode, extent split/rebuild, init grup
  `uninit_bg`.
- Commit dan replay JBD2 internal: superblock v1/v2, tag 32/64-bit, checksum
  v2/v3, revoke, escape, wrap-around. Journal external, `ASYNC_COMMIT`, dan
  `FAST_COMMIT` ditolak.
- Penolakan fitur berisiko: `bigalloc`, `inline_data`, quota, project quota,
  MMP, orphan, `meta_bg`, `sparse_super2`.

## Selesai — CLI native

- `info`, `partitions`, `doctor`, `ls`, `cat`, `stat`, `tree`, `extract`,
  `readlink`, `recover`.
- `mkdir`, `put`, `write`, `rm`, `mv`, `link`, `symlink`, `truncate`,
  `setlabel`.
- Sumber image, `--offset`/`--size`, `part:DISK:PART`, `part:auto`, `disk:N`,
  dan `raw:PATH:OFFSET:SIZE`.
- Parser MBR/EBR/GPT, probe magic ext4, raw Windows device I/O, dan pembacaan
  sektor 512/4096 byte.
- Read-only secara default; tulis ke device fisik meminta konfirmasi atau
  `--force`.

## Selesai — Build dan distribusi

- `cli/build-cli.ps1` membangun `ext4win.exe` dengan MSVC.
- CI membangun aplikasi, CLI, MSI, dan artefak rilis; `ext4win.exe` ikut di MSI
  dan aset rilis.
- Aplikasi kontrol WinForms dan installer manual tersedia.

## Berikutnya — Validasi tulis partisi fisik

**Status: belum dijalankan untuk CLI native.**

- Siapkan partisi/VHD ext4 disposable, lepas semua volume Windows di disk yang
  sama, lalu jalankan sebagai Administrator.
- Uji `doctor --check-write`, `put`, `mkdir`, `mv`, `truncate`, `rm`, dan
  `recover`.
- Setelah setiap tahap, lepas device dan jalankan `e2fsck -fn` dari Linux.
- Uji crash consistency dengan snapshot VM: hentikan paksa saat write, lalu
  `e2fsck -f`.
- Jangan mengklaim dukungan tulis partisi fisik sampai prosedur ini lulus.

## Berikutnya — Validasi runtime driver kernel

**Status: build + signing selesai; runtime belum divalidasi.**

- Aktifkan test signing di VM disposable dan reboot.
- Pasang `ext4drv.sys`, mount **RO**, verifikasi baca dan penolakan write.
- Aktifkan `AllowWrite` + `WriteVolumeUuid` hanya untuk UUID scratch, lalu uji
  create/append/rename/truncate/sparse/hardlink/symlink/delete.
- Unmount, lepas VHD, lalu verifikasi dengan `e2fsck -fn` dan bandingkan isi
  fixture.
- Uji install/uninstall MSI dan aplikasi kontrol di mesin bersih.

## Hardening dan fitur lanjut

- Update backup superblock/GDT di grup lain setelah tulis.
- Orphan handling.
- HTree hash dan re-index cepat untuk direktori besar.
- xattr, ACL, sparse file, dan dukungan fitur ext4 tambahan.
- Fuzzing image dan matriks kompatibilitas `e2fsck`.
- Enkripsi dan verity tetap di luar cakupan.
