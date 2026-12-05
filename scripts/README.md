# Script bantu CachyOS

## Windows: mount read-only lewat WinFsp

Partisi ext4 CachyOS (`part:0:4`) bisa muncul sebagai drive Windows tanpa
Administrator. WinFsp menyediakan driver filesystem bertanda tangan; proses
Python hanya membaca blok lewat service broker.

| File | Keterangan |
|---|---|
| `ext4win-winfsp.cmd` | Launcher manual (jendela terlihat). Default drive `Z:`. |
| `ext4win-winfsp-hidden.cmd` | Versi tanpa jendela; dipakai auto-start. |
| `ext4win-winfsp-startup.vbs` | Penjalan tersembunyi untuk shortcut Startup. |
| `install-winfsp-autostart.ps1` | Pasang/lepas shortcut auto-start saat login. |
| `ext4win-winfsp-stop.ps1` | Hentikan mount yang sedang berjalan. |

Pemakaian manual:

```bat
scripts\ext4win-winfsp.cmd
scripts\ext4win-winfsp.cmd E:
```

Pasang auto-start (tanpa Administrator):

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install-winfsp-autostart.ps1
```

Lepas auto-start:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\install-winfsp-autostart.ps1 -Uninstall
```

Catatan:

- Drive bersifat **read-only**. Windows menolak write dengan
  `STATUS_MEDIA_WRITE_PROTECTED`.
- Log auto-start: `%TEMP%\ext4win-winfsp.log`.
- Auto-start memakai `Z:` tetap. Jika `Z:` sedang dipakai, mount gagal dan
  pesan tercatat di log; jalankan launcher manual dengan huruf lain.
- Service `ext4win-broker` harus berjalan. Auto-start mencoba ulang beberapa
  kali selama broker belum siap.

## `cachyos-fsck-boot.sh`

Mengatur GRUB CachyOS agar `e2fsck` read-only berjalan **sebelum root
di-mount** saat reboot, tanpa mengetik ulang baris kernel di menu GRUB.

Salin script ke CachyOS, lalu jalankan:

```bash
sudo bash cachyos-fsck-boot.sh enable
sudo reboot
```

`enable` mendeteksi tipe initramfs:

- `HOOKS` memuat `systemd`: menambahkan
  `fsck.mode=force fsck.repair=no systemd.show_status=yes plymouth.enable=0`.
  `systemd-fsck` menjalankan `e2fsck -f -n` sebelum root di-mount.
- `HOOKS` hanya `udev`: menambahkan
  `fsck.mode=skip break=premount systemd.show_status=yes plymouth.enable=0`.
  Reboot berhenti di shell initramfs sebelum root di-mount. Jalankan
  `e2fsck -fn /dev/disk/by-uuid/<UUID>`, lalu `exit`. Ini read-only; hook
  `fsck` busybox tidak menghormati `fsck.repair=no`.

Cek status:

```bash
sudo bash cachyos-fsck-boot.sh status
```

Kembalikan konfigurasi:

```bash
sudo bash cachyos-fsck-boot.sh disable
```

Catatan:

- Script hanya mengubah `/etc/default/grub` dan `/boot/grub/grub.cfg`;
  partisi ext4 tidak disentuh.
- Nilai asli `GRUB_CMDLINE_LINUX_DEFAULT` disimpan di
  `/etc/default/grub.ext4win.state`; `disable` mengembalikannya. Perubahan
  manual pada nilai itu setelah `enable` akan ikut dikembalikan.
- `enable` tidak menghapus `quiet splash loglevel=3`. Hapus manual jika output
  fsck kurang terlihat saat boot verifikasi.
- Setelah `e2fsck` bersih, hapus file uji dari Linux, lalu jalankan `disable`.
- `fsck.repair=no` tidak menggantikan backup. Jangan menjalankan
  `e2fsck -fy` sebelum output error dianalisis.
