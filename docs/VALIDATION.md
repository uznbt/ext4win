# Validasi pada partisi ext4 asli

Dokumen ini mencatat uji baca/tulis pertama engine userspace `ext4ref` pada
**partisi Linux asli**, bukan image. Tujuannya agar hasilnya bisa direproduksi
dan agar risiko yang masih tersisa jelas.

Tanggal uji: **2026-10-27**
Status akhir: **dua tulis berhasil (langsung sebagai Administrator dan lewat
broker sebagai user biasa), audit userspace bersih, dan `e2fsck -fn` sudah
dijalankan secara valid dari initramfs CachyOS sebelum root di-mount
(2026-10-27 22:25). Tidak ada error konsistensi; hanya satu saran optimasi
extent tree pada inode 2273492 di luar area tulis ext4win.**

---

## 1. Lingkungan

| Item | Nilai |
|---|---|
| OS | Windows 11 (build 10.0.26200) |
| Shell | PowerShell 5.1, elevasi lewat UAC |
| Engine | `ext4ref` (Python, userspace) |
| Mode akses | raw I/O ke `\\.\PhysicalDrive0` (elevated) dan lewat service broker / named pipe (user biasa) |
| Unit test | 90 test OK (termasuk 18 test broker) |

Dari sisi Windows tidak tersedia `mke2fs`/`e2fsck` (WSL terpasang tanpa distro).
Mesin juga memiliki CachyOS terpasang di partisi target; e2fsck **tidak boleh**
dijalankan dari sistem itu saat root `/` masih ter-mount. Verifikasi harus dari
Linux dengan partisi target tidak ter-mount: live USB, atau initramfs CachyOS
sebelum root di-mount.

---

## 2. Partisi target

| Item | Nilai |
|---|---|
| Spec | `part:0:4` |
| Disk | `\\.\PhysicalDrive0`, GPT |
| Offset partisi | `150614310912` byte |
| Ukuran partisi | `43185602560` byte (40,2 GiB) |
| GUID partisi | Linux filesystem |
| UUID ext4 | `d61889ca48a14a0eb367f3bb4c68814b` |
| Label volume | `Linux` |
| Distro | CachyOS |
| Block size | 4096 |
| Jumlah blok | 10.543.360 |
| Jumlah inode | 2.637.824 (256 byte/inode) |
| Group | 322 |
| Journal | inode 8, 256 MB, bersih (`s_start == 0`) |
| Fitur | `has_journal`, `ext_attr`, `resize_inode`, `dir_index`, `orphan_file`, `filetype`, `extents`, `64bit`, `flex_bg`, `csum_seed`, `sparse_super`, `large_file`, `huge_file`, `dir_nlink`, `extra_isize`, `metadata_csum` |

Journal inode 8 memiliki 2 extent; extent pertama:

```
logical=0  length=32768  physical=5275648
```

Blok journal berada **di luar** 512 MB pertama partisi. Karena itu dry-run
memakai JBD2 superblock sintetis di blok tersebut.

---

## 3. Backup 512 MB pertama

Backup penuh 40,2 GB tidak praktis: `C:` dan `D:` berada di disk fisik yang sama
dengan partisi target, dan ruang bebas tidak cukup. Perubahan pertama hanya
menyentuh grup 0, jadi backup **512 MB pertama** dipakai.

| Item | Nilai |
|---|---|
| File | `backups\ext4win_part4_first512mb.bin` (root proyek) |
| Ukuran | 536.870.912 byte (512 MiB) |
| SHA-256 | `ccfe1a72fe9138b07526d9e1800537b8e733ccd1f496540aa4c0fe5ca23b013d` |
| Magic ext4 | `53ef` pada offset 1024+0x38 |

Verifikasi: partisi dibaca dua kali dan dibandingkan dengan hash file backup.
Ketiganya sama. Tepat sebelum menulis, 512 MB pertama dibaca ulang dan hash-nya
masih sama dengan backup.

> Backup ini **hanya mencakup 512 MB pertama**. Jangan menggunakannya untuk
> memulihkan kerusakan di luar area tersebut. Setelah ada penulisan lain,
> backup ini juga menjadi kedaluwarsa.

### Backup kedua (sebelum uji broker)

Karena uji tulis pertama mengubah 8 blok, backup baru diambil **sebelum** uji
tulis lewat broker:

| Item | Nilai |
|---|---|
| File | `backups\ext4win_part4_before_broker_20261027.bin` |
| Ukuran | 536.870.912 byte (512 MiB) |
| SHA-256 | `9fa692cbd2d4d05153a22de1f19e947c2f733fc08a24c962bb1a63988de1e8ea` |
| Dibuat | 2026-10-27, lewat broker sebagai user biasa, sebelum uji tulis kedua |

Backup ini dibaca **lewat broker** dan hash dari pipe dibandingkan dengan hash
file. Keduanya sama. Dibandingkan dengan backup pertama, hanya 8 blok berikut
yang berbeda (hasil uji tulis pertama):

```
[0, 1, 1031, 1047, 1063, 1118, 9255, 9283]
```

Superblock pada backup kedua: UUID `d61889ca48a14a0eb367f3bb4c68814b`,
free blocks `2792315`, free inodes `1891792`, journal clean.

> Backup kedua menjadi acuan pemulihan kondisi **sebelum uji broker**. Setelah
> uji broker, backup ini juga kedaluwarsa untuk perubahan berikutnya.

---

## 4. Dry-run pada sparse image 40 GB

Sebelum menyentuh disk, dibuat image sparse 40 GB:

```
%TEMP%\opencode\ext4win_dryrun.img
```

Isinya:

- 512 MB pertama disalin dari backup;
- sisa file sparse (tidak mengalokasikan ruang);
- JBD2 superblock sintetis di blok fisik `5275648` dengan `s_start = 0`
  (journal bersih), karena blok journal asli berada di luar backup.

Ruang teralokasi hanya sekitar 512 MB + 64 KB. Dry-run menjalankan `put` yang
sama seperti rencana uji nyata.

### Bug yang ditemukan dry-run

Dry-run pertama menemukan **checksum bitmap inode tidak cocok**. Penyebabnya:
GDT 64-byte menyimpan checksum bitmap 32-bit, dengan low 16 bit di `0x18/0x1A`
dan high 16 bit di `0x38/0x3A`. Writer hanya menulis low 16 bit. Kernel dan
e2fsck akan menolak checksum tersebut.

Perbaikan: `writer._write_gdt` sekarang menulis kedua bagian. Regression test
`TestGdt64BitmapChecksum` ditambahkan.

Bug lain yang ditemukan dan diperbaiki selama validasi:

| Bug | Perbaikan |
|---|---|
| Offset field inode salah (`i_gid`, `i_links_count`, `i_blocks_lo`, `i_flags`) | Offset disesuaikan dengan `struct ext4_inode` |
| Checksum inode/dirent/extent tidak memasukkan `i_generation` | Seed per-inode `crc32c(gen, crc32c(ino, s_csum_seed))` |
| HTree dibaca dari blok fisik langsung | Blok child dipetakan lewat extent (blok logis) |
| `dx_count`/`dx_child` salah offset | `dx_count` di `entries_offset+2`, child 0-based di `entries_offset+4` |

Setelah perbaikan, dry-run ulang menghasilkan:

```
sb_checksum   : True
bad_gdt       : []
free_counts   : 2792315 1891792 (sama dengan jumlah GDT)
bitmap_block  : low/high cocok
bitmap_inode  : low/high cocok
root_csum     : True
new_inode     : 892 csum=True gen=0 size=77
readback      : True
root_dir_tail : True
changed_blocks: [0, 1, 1031, 1047, 1063, 1118, 9255, 9283]
```

---

## 5. Uji tulis nyata

> Catatan: validasi awal di bagian ini memakai engine referensi Python. CLI
> native `ext4win.exe` memakai `ext4core` yang sama dan sudah diuji pada image
> (baca/tulis + `e2fsck -fn`), tetapi validasi tulis partisi fisik dengan
> `ext4win.exe` belum dijalankan.

Perintah inti:

```powershell
python -m ext4ref put part:0:4 <probe> /ext4win-test.txt --force
```

Probe:

```
Hello from ext4ref dry-run on real CachyOS metadata!
Baris kedua: 1234567890
```

| Item | Nilai |
|---|---|
| Ukuran | 77 byte |
| SHA-256 probe | `29793aa26ee321c57bdc6dfcf9dafc14d9758d7b291dacae0e2c2d8c719c42f0` |
| Path ext4 | `/ext4win-test.txt` |
| Inode | 892 |
| Mode | `-rw-r--r--` (0o100644) |
| Generation | 0 |
| Data block | 9283 |
| Pre-check hash | sama dengan backup (`ccfe...013d`) |

### Perubahan metadata

Hanya **8 blok** yang berubah pada 512 MB pertama:

```
[0, 1, 1031, 1047, 1063, 1118, 9255, 9283]
```

| Blok | Isi |
|---|---|
| 0 | Superblock (free count, state) |
| 1 | Group descriptor table |
| 1031 | Block bitmap grup 0 |
| 1047 | Inode bitmap grup 0 |
| 1063 | Inode table grup 0 — blok inode root (ino 2) |
| 1118 | Inode table grup 0 — blok inode 892 |
| 9255 | Blok data direktori root |
| 9283 | Blok data file baru |

Free count:

| | Sebelum | Sesudah |
|---|---|---|
| Blok bebas | 2.792.316 | 2.792.315 |
| Inode bebas | 1.891.793 | 1.891.792 |

### Hasil audit

```
sb_checksum   : True
bad_gdt       : []
free_counts   : 2792315 1891792 (konsisten dengan GDT)
bitmap_block  : 0x44a8 0x89b7 == expected
bitmap_inode  : 0xd3cd 0x74f3 == expected
root_csum     : True
new_inode     : 892 csum=True gen=0 size=77
readback      : True
root_dir_tail : True
inode_bit     : True
data_block    : 9283 used True
```

Verifikasi CLI setelah tulis:

- `info part:0:4` → `journal: clean`, `needs_recovery: False`;
- `ls -l /` → `ext4win-test.txt` 77 B, inode 892;
- `cat` → isi identik dengan probe;
- `doctor --check-write` → `bisa ditulis: ya`.

---

## 6. Verifikasi e2fsck dan batasannya

### `e2fsck -fn` (sudah dijalankan, bersih)

Percobaan pertama 2026-10-27 dijalankan dari CachyOS yang sedang berjalan,
dengan partisi target ter-mount sebagai root `/`. e2fsck memperingatkan bahwa
filesystem sedang dimount dan melewati journal recovery; outputnya **tidak
valid** dan tidak boleh dipakai untuk menyimpulkan korupsi.

Percobaan valid dijalankan dari **initramfs systemd CachyOS sebelum root
di-mount**, memakai `fsck.mode=force fsck.repair=no` (lihat bagian 6.1). Log
journal:

```text
e2fsck 1.47.4 (6-Mar-2025)
Pass 1: Checking inodes, blocks, and sizes
Inode 2273492 extent tree (at level 1) could be shorter.  Optimize? no
Pass 2: Checking directory structure
Pass 3: Checking directory connectivity
Pass 4: Checking reference counts
Pass 5: Checking group summary information
Linux: 746709/2637824 files (0.6% non-contiguous), 7910952/10543360 blocks
```

Interpretasi:

- Kelima pass selesai; tidak ada error bitmap, free count, direktori,
  referensi inode, atau ringkasan grup.
- `Inode 2273492 extent tree ... Optimize? no` adalah **saran optimasi
  non-fatal**, bukan korupsi. Inode 2273492 berada jauh di luar area yang
  ditulis ext4win (inode 892/901, blok ≤ 9284, grup 0). Dengan
  `fsck.repair=no`, e2fsck menjawab `no` dan tidak mengubah apa pun.
- Boot lanjut normal; `systemd-fsck` tidak melaporkan kegagalan atau
  emergency, sehingga exit status e2fsck tidak menunjukkan error yang belum
  diperbaiki.
- `fsck.fat` pada `/dev/sda1` (ESP) juga bersih. Peringatan
  `exFAT-fs (sda5): Volume was not properly unmounted` berasal dari partisi
  exFAT lain, bukan dari partisi ext4 target; itu bukan bagian validasi ini.

Jika ingin mengulang dari live USB:

```bash
# Boot dari live USB, JANGAN mount partisi target.
lsblk -f
# Pastikan sda4 tidak punya MOUNTPOINTS. Jika ter-auto-mount:
sudo umount /dev/sda4

# Periksa berdasarkan nama device atau UUID:
sudo e2fsck -fn /dev/sda4
# atau:
sudo e2fsck -fn /dev/disk/by-uuid/d61889ca-48a1-4a0e-b367-f3bb4c68814b
```

Simpan output lengkap (foto atau salin ke USB lain / partisi lain), lalu
bandingkan. Jika masih ada error saat partisi benar-benar tidak ter-mount,
**jangan** langsung `e2fsck -fy`; catat output dan analisis dulu.

### Membuat fsck otomatis saat reboot (tanpa edit GRUB manual)

Parameter kernel bisa dibuat permanen dari Linux, jadi tidak perlu mengetik
ulang baris `linux` di menu GRUB setiap reboot. Script bantu:
[`scripts/cachyos-fsck-boot.sh`](../scripts/cachyos-fsck-boot.sh) menjalankan
langkah di bawah lewat `enable`, `status`, dan `disable`. Cek dulu tipe
initramfs:

```bash
grep '^HOOKS=' /etc/mkinitcpio.conf
```

#### Jika HOOKS memuat `systemd`

Initramfs berbasis systemd memakai `systemd-fsck` dan menghormati
`fsck.repair=no` (diterjemahkan menjadi `e2fsck -n`). Tambahkan parameter ke
`/etc/default/grub`:

```bash
sudo cp -a /etc/default/grub /etc/default/grub.bak.ext4win
sudo nano /etc/default/grub
```

Sesuaikan baris yang sudah ada; jangan hapus `rw` atau parameter lain. Contoh:

```text
GRUB_CMDLINE_LINUX_DEFAULT="rw nowatchdog nvme_load=YES fsck.mode=force fsck.repair=no systemd.show_status=yes plymouth.enable=0"
```

Regenerate dan verifikasi:

```bash
sudo grub-mkconfig -o /boot/grub/grub.cfg
grep -n 'fsck.mode' /boot/grub/grub.cfg
```

Reboot. `fsck.mode=force` memaksa pemeriksaan penuh **setiap boot**;
`fsck.repair=no` membuatnya read-only (`-n`). Jika ada error, boot dapat
berhenti di emergency — itu justru sinyal yang dicari. Jangan langsung
menjalankan `e2fsck -fy`.

Setelah verifikasi selesai, kembalikan konfigurasi:

```bash
sudo cp -a /etc/default/grub.bak.ext4win /etc/default/grub
sudo grub-mkconfig -o /boot/grub/grub.cfg
```

#### Jika HOOKS memakai `udev` (tanpa `systemd`)

Hook `fsck` mkinitcpio menjalankan `fsck -Ta -f` (preen/auto-repair) dan
**mengabaikan** `fsck.repair=no`. Jangan mengandalkan parameter itu untuk
pemeriksaan read-only. Gunakan `break=premount` agar berhenti sebelum root
di-mount, lalu jalankan e2fsck manual:

```text
GRUB_CMDLINE_LINUX_DEFAULT="rw nowatchdog nvme_load=YES fsck.mode=skip break=premount systemd.show_status=yes plymouth.enable=0"
```

Setelah regenerate dan reboot, di shell initramfs:

```bash
lsblk -f
e2fsck -fn /dev/disk/by-uuid/d61889ca-48a1-4a0e-b367-f3bb4c68814b
```

lalu `exit` untuk melanjutkan boot. Ini tetap tidak perlu mengetik ulang baris
kernel di GRUB. Hapus `break=premount` dan `fsck.mode=skip` setelah selesai.

> Catatan: `fsck.mode=force` tanpa `break=premount` pada initramfs busybox
> **bukan** pemeriksaan read-only. Jika filesystem kotor, hook tersebut bisa
> memperbaiki error yang dianggap aman sebelum output diperiksa.

Yang diharapkan: tidak ada error, tidak ada prompt, dan ringkasan bersih.
Jika e2fsck menemukan error:

1. **Jangan** langsung `e2fsck -fy` pada data penting.
2. Catat output lengkap.
3. Jika kerusakan hanya di 512 MB pertama **dan belum ada perubahan dari Linux
   sejak backup**, restore backup 512 MB (hash di atas) lalu ulangi.
4. Jika kerusakan di luar area backup, pulihkan dari backup penuh/snapshot.
5. Setelah CachyOS pernah boot, backup 512 MB menjadi kedaluwarsa; jangan
   restore tanpa analisis karena bisa membatalkan metadata Linux yang lebih baru.

### Backup superblock/GDT

Writer hanya menulis primary superblock dan GDT. Primary sudah lolos e2fsck,
tetapi backup superblock/GDT di grup lain masih menggambarkan kondisi sebelum
tulis dan tidak diperiksa ulang oleh e2fsck. Jika nanti e2fsck mengeluh tentang
backup superblock, jalankan `e2fsck -fy` atau `mke2fs -n` sesuai anjuran
e2fsck.

### Journal

Engine Python (`ext4ref`) tidak melakukan commit/replay jbd2; jalur Python hanya
aman pada journal bersih (`s_start == 0`). Journal kotor, `needs_recovery`, dan
external journal tetap ditolak di jalur Python.

Engine C (`ext4core/src/ext4_write.c`) melakukan replay JBD2 otomatis saat
mount R/W dan menulis transaksi JBD2 baru untuk metadata; lihat §11.7.
Engine Python (`ext4ref`) tetap menulis metadata langsung dan hanya aman pada
journal bersih. Uji crash writer C memakai injeksi kegagalan tulis dan
`e2fsck -fy` (lihat §11.7), bukan power-loss VM.

---

## 7. Berkas sementara & pembersihan

| Path | Fungsi | Tindakan |
|---|---|---|
| `backups\ext4win_part4_first512mb.bin` | Backup 512 MB sebelum tulis pertama | Sudah lolos `e2fsck -fn`; simpan sebagai arsip (boleh dihapus jika ruang mendesak) |
| `backups\ext4win_part4_before_broker_20261027.bin` | Backup 512 MB sebelum tulis lewat broker | Sudah lolos `e2fsck -fn`; simpan sebagai arsip (boleh dihapus jika ruang mendesak) |
| `%TEMP%\opencode\ext4win_dryrun.img` | Dry-run sparse 40 GB | Boleh dihapus (mengembalikan ~512 MB) |
| `%TEMP%\opencode\ext4win_realwrite.py` | Script uji nyata | Simpan sebagai referensi |
| `%TEMP%\opencode\ext4win_dryrun.py` | Script dry-run | Simpan sebagai referensi |
| `%TEMP%\opencode\brokerbuild\` | Binary build, smoke test, script backup/audit broker | Boleh dihapus setelah arsip docs |
| `/ext4win-test.txt` di partisi | File uji tulis langsung | Sudah dihapus; diverifikasi tidak ada pada 2026-10-29 |
| `/ext4win-broker-test.txt` di partisi | File uji tulis lewat broker | Sudah dihapus; diverifikasi tidak ada pada 2026-10-29 |

Menghapus file uji (perintah ini sudah dijalankan; kedua file tidak ada lagi):

```bash
sudo rm /ext4win-test.txt /ext4win-broker-test.txt
sudo e2fsck -fn /dev/<partisi>
```

---

## 8. Reproduksi

Urutan yang dipakai:

1. `python -m unittest discover -s tests -v` → 90 test OK.
2. `python -m ext4ref partitions` → identifikasi `part:0:4`.
3. `python -m ext4ref doctor part:0:4 --check-write` → journal clean.
4. Backup 512 MB + verifikasi SHA-256.
5. Dry-run pada sparse image 40 GB.
6. Pre-check hash 512 MB pertama.
7. `put ... --force` (langsung, elevated).
8. Baca balik + audit checksum + bandingkan blok.
9. Instal broker (satu kali UAC) + uji read-only tanpa admin.
10. Backup 512 MB kedua **lewat broker**, bandingkan hash.
11. `put ... --broker --force` sebagai user biasa.
12. Baca balik + audit checksum + bandingkan blok.
13. Uji concurrency (reader paralel + writer-lock).
14. `e2fsck -fn` dari initramfs CachyOS sebelum root di-mount
    (**selesai 2026-10-27; bersih**).

---

## 9. Uji broker tanpa Administrator

### 9.1 Instalasi dan keamanan

| Item | Nilai |
|---|---|
| Service | `ext4win-broker` |
| Status | `Running`, StartMode `Auto` |
| Akun service | `LocalSystem` |
| Binary | `C:\ProgramData\ext4win\Ext4WinBroker.exe` |
| Config | `C:\ProgramData\ext4win\broker.ini` |
| Log | `C:\ProgramData\ext4win\broker.log` |
| Pipe | `\\.\pipe\ext4win-broker` |
| Allowlist | `\\.\PhysicalDrive0` offset `150614310912` size `43185602560` (disk 0 part 4) |
| SID user | `S-1-5-21-3798980332-1335546069-4247453470-1000` |

Instalasi memakai satu UAC. Verifikasi ACL:

- `broker.ini`: user `(R)`; SYSTEM/Administrators full;
- `Ext4WinBroker.exe`: user `(RX)`; SYSTEM/Administrators full;
- direktori `C:\ProgramData\ext4win`: user `(OI)(CI)(RX)`;
- percobaan `Add-Content` ke `broker.ini` sebagai user biasa ditolak
  (`Access to the path ... is denied`);
- pipe menolak `NT AUTHORITY\NETWORK` (deny rule).

Semua perintah berikut dijalankan dari PowerShell **non-admin**:

```powershell
python -m ext4ref info  part:0:4 --broker
python -m ext4ref ls    part:0:4 / --broker
python -m ext4ref cat   part:0:4 /etc/hostname --broker
python -m ext4ref doctor part:0:4 --broker
```

Hasil: `journal: clean`, `needs_recovery: False`, `metadata_csum: True`,
`bisa ditulis: ya`. `cat /etc/hostname` mengembalikan `cachyos-x25`.

### 9.2 Concurrency

- 12 koneksi reader paralel (ThreadPool) berhasil, semua membaca data yang
  sama.
- 8 proses `python -m ext4ref ls part:0:4 / --broker` paralel berhasil
  (masing-masing 21 baris).
- Writer-lock: writer tertahan selama dua reader masih terbuka, lalu selesai
  setelah reader ditutup, tanpa error.
- Pipe memakai 16 instance; client retry 5 detik saat instance sedang sibuk.

### 9.3 Tulis lewat broker

Probe 156 byte ditulis sebagai user biasa:

```powershell
python -m ext4ref put part:0:4 <probe> /ext4win-broker-test.txt --broker --force
```

| Item | Nilai |
|---|---|
| File | `/ext4win-broker-test.txt` |
| Ukuran | 156 byte |
| SHA-256 probe | `b7a9207f3f50bdc3bd942a4fe4eee9628b73402b70a2d2c16cc353997ff5ac3d` |
| Inode | 901 |
| Blok data | 9284 |
| Blok inode table | 1119 |
| Blok direktori root | 9255 |
| Free blocks setelah tulis | 2792314 |
| Free inodes setelah tulis | 1891791 |

Audit setelah tulis (dibaca lewat broker):

```
sb_checksum   : True
bad_gdt       : []
free_counts   : 2792314 1891791 (GDT 2792314 1891791)
free_ok       : True
bitmap_block  : bad=[]
bitmap_inode  : bad=[]
root_csum     : True dir_tail=True
new_inode     : 901 csum=True gen=0 size=156 links=1
readback      : True (156 byte)
probe_sha256  : b7a9207f3f50bdc3bd942a4fe4eee9628b73402b70a2d2c16cc353997ff5ac3d
new_extents   : [(0, 9284, 1, False)]
within_512mb  : True
live_sha256   : 817abd83be02f95180178f768cf33beba2e9a7c1cfb6f33ce8b0d0c921af8baa
changed_blocks: [0, 1, 1031, 1047, 1063, 1119, 9255, 9284]
changed_count : 8
all_in_backup : True
```

Perubahan hanya 8 blok (superblock, GDT, dua bitmap, inode table, root dir,
blok data), semuanya di dalam backup 512 MB. SHA-256 512 MB pertama setelah
tulis: `817abd83be02f95180178f768cf33beba2e9a7c1cfb6f33ce8b0d0c921af8baa`.

### 9.4 Bug yang ditemukan dan diperbaiki

| Bug | Perbaikan |
|---|---|
| Respons penolakan handshake hanya 8 byte, client mengharapkan format hello lengkap | `WriteHandshakeError` mengirim status + sector + max_chunk + pesan |
| Empat CLI bersamaan gagal `ERROR_PIPE_BUSY` | pipe multi-instance (16) + retry client 5 detik |
| Race saat service membuat ulang instance pipe | retry `FILE_NOT_FOUND`/`INVALID_PARAMETER` |
| `icacls "*$sid:(...)"` dianggap referensi variabel drive oleh PowerShell | ganti ke `*${sid}:(...)` |
| Deny ACL `NETWORK` ditambahkan setelah allow | deny dipindah ke urutan pertama |
| Request unaligned ke device bisa gagal | validasi alignment + read-modify-write per sector |

### 9.5 Mount lewat broker (belum tervalidasi)

Percobaan:

```powershell
python -m ext4ref mount part:0:4 Z: --broker --read-only
```

Timeout setelah 180 detik. Tidak ada proses Python tersisa, `Z:` tidak
ter-mount, `active.json` tetap `{}`, dan staging `mounts\z\root` kosong.
Penyebabnya bukan broker: `extract_ext4_to_dir` memanggil `fs.walk("/")` untuk
seluruh filesystem sebelum menerapkan filter path, sehingga partisi 40 GB
memerlukan traversal sangat panjang. Folder staging yang tersisa sudah
dibersihkan.

Kesimpulan: jalur baca/tulis CLI lewat broker **tervalidasi**; `mount --broker`
pada partisi besar belum. Mount staging sebaiknya dipakai untuk image atau
filesystem kecil sampai traversal bisa dipangkas berdasarkan `extract_paths`.

## 10. Mount read-only WinFsp (2026-10-29)

### 10.1 Lingkungan

- Windows 11 Pro build 26200, Secure Boot nonaktif, sesi **tanpa**
  Administrator.
- WinFsp 2.1.25156 (`C:\Program Files (x86)\WinFsp`), service
  `WinFsp.Launcher` berjalan `Automatic`.
- Python 3.11.9 user-scope + `winfspy` 0.8.4 (wheel cp311).
- Target: `part:0:4` (CachyOS 40,2 GB, ext4, journal bersih) dibaca lewat
  service broker `LocalSystem`.

Mount:

```powershell
python -m ext4ref winfsp part:0:4 Z: --broker --no-open
```

### 10.2 Hasil

| Uji | Hasil |
|---|---|
| Drive muncul | `Z:` terlihat di `Get-PSDrive` dan File Explorer |
| Listing root | 20 entri (`bin`, `boot`, `etc`, `home`, `usr`, `var`, ...) |
| Baca teks | `Z:\etc\hostname` = `cachyos-x25`; `os-release` terbaca |
| Listing `/usr/bin` pertama | 3466 entri, **9,36 s** |
| Listing `/usr/bin` kedua | **1,25 s** |
| Copy `Z:\usr\bin\ls` | 195.312 byte, SHA-256 `99214a51...f655a40f1` |
| Hash vs baca langsung | **identik** |
| Copy `libLLVMSupport.a` (18,5 MB) | 0,86 s (**21,52 MB/s**), hash identik |
| Baca langsung file yang sama | 0,63 s (**29,32 MB/s**), hash identik |
| Tulis `Z:\ext4win-write-test.txt` | ditolak `The media is write protected.` |
| Konkurensi adapter | 16 worker × 3 iterasi, **3,72 s**, tanpa deadlock |
| Auto-start login | shortcut Startup menjalankan `pythonw`, `Z:` muncul, hostname terbaca |

Hash `libLLVMSupport.a`:
`acce604243d437db39beb853cd70f04c992e1fddf6c40b17984cfdf83a888e32`.

Semua operasi tulis ditolak pada lapisan FSP
(`STATUS_MEDIA_WRITE_PROTECTED`), dan device dibuka `writable=False`; tidak ada
perubahan blok pada partisi. Karena itu tidak ada e2fsck baru yang diperlukan
untuk mount read-only ini.

Pemeriksaan GRUB (read-only): `/etc/default/grub` hanya memuat
`nowatchdog nvme_load=YES quiet splash loglevel=3`; tidak ada `fsck.mode`,
`systemd.show_status`, atau `plymouth.enable` di `/boot/grub/grub.cfg`.
Konfigurasi boot sudah kembali normal setelah validasi e2fsck.

### 10.3 Bug yang ditemukan dan diperbaiki

| Bug | Perbaikan |
|---|---|
| Callback WinFsp paralel memakai satu pipe broker sinkron → request/response tercampur dan deadlock; PowerShell bahkan tidak bisa start karena drive menggantung | `_io_lock` pada `BrokerPartitionDevice` menyerialisasi transaksi pipe; `_fs_lock` (RLock) menyerialisasi akses `Ext4FS` dan cache |
| `read_directory` memindai ulang seluruh direktori untuk setiap batch marker (O(n²); `/usr/bin` 180 s) | Cache listing + marker `bisect` + indeks nama O(1) di `Ext4FS.lookup` |
| Log auto-start kosong | tambah `-u` pada `pythonw` di `ext4win-winfsp-hidden.cmd` |
| Shell macet total saat mount deadlock | Pemulihan: hentikan `python.exe`/`pythonw.exe` lewat Task Manager atau `taskkill`; reboot juga aman karena read-only |

### 10.4 Batasan

- Ini **bukan driver ext4 kernel**. WinFsp menyediakan antarmuka filesystem;
  pembacaan blok tetap lewat engine userspace `ext4ref`/broker.
- Read-only. Untuk menulis gunakan CLI (`put`/`mkdir`/`rm`) dengan broker,
  bukan drive WinFsp.
- `Get-Volume` tidak menampilkan drive WinFsp; gunakan `Get-PSDrive` atau
  Explorer.
- Listing pertama direktori besar masih beberapa detik karena resolusi
  symlink; listing berikutnya memakai cache.
- Drive memakai huruf tetap `Z:` pada auto-start. Jika `Z:` sudah dipakai,
  mount gagal dan pesan tercatat di `%TEMP%\ext4win-winfsp.log`.
- WinFsp adalah driver kernel pihak ketiga yang bertanda tangan dan dipasang
  sekali dengan Administrator. Akses harian tidak memerlukan elevasi, tetapi
  driver tetap berjalan di kernel.

---

## 11. Driver kernel WDM — persiapan validasi (2026-11-02)

Bagian ini mencatat status driver kernel `ext4drv`, bukan engine userspace.
Validasi runtime **belum dijalankan**; yang sudah selesai adalah build,
penandatanganan uji, harness user-mode, dan fixture VHD scratch.

### 11.1 Yang sudah selesai

| Item | Hasil |
|---|---|
| Toolchain | VS2022 Build Tools 17.14.42 + WDK 10.0.26100.6584 |
| Build driver | `MSBuild driver\ext4drv.vcxproj` sukses (`0 Error(s)`) |
| Output | `driver\x64\Release\ext4drv\ext4drv.sys`, `ext4drv.cat`, `ext4drv.cer` |
| Penandatanganan | katalog ditandatangani `WDKTestCert Fauzan B. Tamam` (SHA-256) |
| Engine user-mode | `tests\ext4ctl.exe` lulus matriks tulis |
| Unit test | **138 test OK** (~360 detik), termasuk 3 test fixture VHD dan 21 test replay JBD2 |
| Hardlink/symlink engine | 8 test `TestHardlinkSymlink` + 1 test `TestDirSymlinkConversion` (3 konfigurasi block/inode/checksum) |
| File > 4 GiB | 1 test `TestLargeSparseFile` (volume sparse 5 GiB, file 4 GiB + 12345 byte) |
| Fixture scratch | `tests\scratch_vhd.py` membuat VHD fixed + MBR + partisi ext4 1 MiB |
| Verifier | `tests\ext4verify.py`, `tests\verify_scratch_rw.py` |
| Script runtime | `tests\validate_driver.ps1` (RO → RW → detach → verifikasi), termasuk hardlink |
| Aplikasi kontrol | `app\Ext4WinControl.cs` + `app\build-app.ps1`; setup otomatis, install/start/stop/uninstall, mount, policy tulis. Dikompilasi sukses di CI v0.2.1; runtime belum diuji |
| Installer/uninstaller | `app\install.ps1`, `app\uninstall.ps1`, `app\install.cmd`, `app\uninstall.cmd`; daftar di Settings > Apps, uninstall service + data + shortcut. Sumber selesai; runtime belum diuji |
| MSI + CI | `installer\Product.wxs`, `installer\build-msi.ps1`, `app\Ext4WinCleanup.cs`, `.github\workflows\release.yml`; workflow v0.2.1 berhasil membangun EXE, MSI (dengan driver), dan driver zip di runner Windows. Install/uninstall MSI belum diuji runtime |

Driver yang dibangun sudah memakai kebijakan tulis berlapis:

- default read-only;
- R/W hanya jika `AllowWrite=1` **dan** `WriteVolumeUuid` cocok dengan
  `s_uuid` volume;
- selalu mount read-only dulu;
- mount R/W menandai `s_state=0`; unmount mengembalikan `VALID`/`ERROR_FS`;
- mount R/W me-replay JBD2 otomatis bila journal kotor/`needs_recovery`, lalu
  membersihkan `INCOMPAT_RECOVER`;
- commit metadata memakai transaksi JBD2 (descriptor + data + commit, flush,
  checkpoint, lalu journal dibersihkan); data file memakai ordered mode;
- mount menulis `s_state=0`; unmount menulis `VALID_FS` atau `ERROR_FS`.

### 11.2 Yang belum dijalankan

Runtime driver belum pernah dimuat karena:

1. sesi saat ini **bukan Administrator**;
2. `bcdedit` tidak bisa dijalankan tanpa elevasi;
3. test signing belum aktif dan mengaktifkannya memerlukan **reboot**;
4. tidak ada VM/ISO/hypervisor siap pakai di mesin ini.

Jadi klaim berikut **belum boleh dibuat**: driver bisa mount, bisa baca,
bisa tulis, atau lolos `e2fsck` setelah operasi kernel.

### 11.3 Prosedur validasi runtime

Jalankan dari PowerShell Administrator:

```powershell
# 1. aktifkan test signing (sekali), lalu reboot
powershell -ExecutionPolicy Bypass -File tests\validate_driver.ps1 -EnableTestSigning
# reboot

# 2. validasi lengkap pada VHD scratch
powershell -ExecutionPolicy Bypass -File tests\validate_driver.ps1
```

Script akan:

1. memasang sertifikat uji ke `Root` dan `TrustedPublisher`;
2. membuat VHD scratch (~17 MB, UUID acak, journal bersih) di
   `C:\ProgramData\ext4drv-validation`;
3. membuat service `ext4drv` (`type= filesystem`, demand start);
4. mount **RO**, membaca `hello.txt`, `big.bin`, `dir\nested.txt`, dan
   memastikan write ditolak;
5. melepas VHD, mengekstrak partisi, dan membandingkan SHA-256 dengan image
   awal (harus identik);
6. mengaktifkan `AllowWrite` + `WriteVolumeUuid` **hanya untuk UUID scratch**;
7. mount **RW**, lalu create/append/rename, truncate+grow, sparse write,
   delete file, dan delete direktori;
8. melepas VHD, mengekstrak partisi, lalu menjalankan
   `tests\verify_scratch_rw.py --mode rw`: checksum metadata, free count,
   direktori, isi file, dan `s_state` harus valid.

Jika gagal di tengah jalan, `finally` akan melepas mount point, menghapus
policy tulis, menghentikan service, dan (kecuali `-KeepArtifacts`) menghapus
workdir.

### 11.4 Kriteria lulus

- `fsutil fsinfo volumeinfo S:` melaporkan `EXT4`;
- pembacaan RO identik dengan fixture;
- percobaan tulis saat RO gagal dan tidak membuat file;
- hash partisi setelah RO sama persis dengan `partition_sha256`;
- operasi RW menghasilkan isi yang diharapkan;
- `ext4verify` tidak menemukan error checksum/counter/direktori;
- superblock setelah unmount R/W: `state_valid=True`, `needs_recovery=False`;
- tidak ada perubahan pada disk/partisi lain (khususnya `Z:`).

### 11.5 Hardlink dan symlink (2026-11-03; reparse point GET/SET/DELETE + STATUS_REPARSE + `mklink /D` 2026-11-09)

Keduanya diimplementasikan di engine C portabel sehingga dipakai harness
`tests\ext4ctl.exe` dan driver WDM.

**Hardlink**

- `ext4_link(fs, parent_ino, name, target_ino)` dan `ext4_link_path(src, dst)`
  menambah entry direktori lalu menaikkan `i_links_count` target; unlink
  menurunkan count dan baru membebaskan inode saat mencapai nol.
- Menolak direktori, target yang sudah dihapus (`i_links_count == 0`/`i_dtime`),
  nama yang sudah ada, dan link count >= 65000.
- Driver: `FileLinkInformation` dan `FileLinkInformationEx` →
  `Ext4SetLinkInformation()`. Jika `RootDirectory == NULL`, `FileName` adalah
  path absolut; jika tidak, driver mengambil FCB direktori dari handle
  (`ObReferenceObjectByHandle`), memastikan volume sama, lalu menggabungkan
  path direktori dengan nama relatif. Handle volume lain ditolak
  `STATUS_NOT_SAME_DEVICE`.
- `tests\validate_driver.ps1` fase RW membuat hardlink lewat
  `fsutil.exe hardlink create`, membaca alias, menghapus alias, memastikan
  sumber masih ada, lalu menguji hardlink relatif dari direktori kerja dan
  hardlink dengan tujuan `dirlink\...`.

**Symlink**

- `ext4_symlink()` menerima target 1..4096 byte. Target <= 60 byte disimpan
  sebagai fast symlink di `i_block` dengan `i_blocks == 0`; target lebih panjang
  memakai extent dan blok data.
- `ext4_readlink()`/`ext4_readlink_path()` mengembalikan target dan menolak
  inode yang bukan symlink. Rename dan hapus memakai jalur file biasa; delete
  fast symlink tidak mencoba membaca extent tree.
- `ext4_convert_symlink_path()` mengubah file reguler **kosong** menjadi
  symlink tanpa mengganti inode: `i_mode` menjadi `S_IFLNK|0777`, ukuran diisi
  panjang target, `i_blocks` dinolkan, dan tipe entry direktori diubah menjadi
  `EXT4_FT_SYMLINK`. Syaratnya `size == 0`, `nlink == 1`, `i_blocks == 0`, bukan
  direktori, dan bukan `inline_data`; target `<= 60` byte memakai fast symlink,
  lebih panjang memakai extent. Inode dipertahankan sehingga handle yang
  terbuka tetap valid.
- `ext4_convert_dir_symlink_path()` mengubah direktori **kosong** menjadi
  symlink pada inode yang sama (`mklink /D`). Syaratnya: bukan root,
  `nlink == 2`, bukan `inline_data`, bukan HTree, dan `ext4_dir_is_empty()`
  benar. Blok direktori dibebaskan lewat `free_inode_data()`, link count induk
  diturunkan, `bg_used_dirs_count` grup dikurangi, lalu mode/ukuran/blok diisi
  seperti fast/slow symlink dan tipe entry direktori menjadi
  `EXT4_FT_SYMLINK`. Direktori tidak kosong → `EXT4_ERR_NOT_EMPTY`, root →
  `EXT4_ERR_INVAL`. Karena penanda asal direktori tidak tersimpan di format
  ext4, `FSCTL_DELETE_REPARSE_POINT` pada symlink hasil `mklink /D`
  mengembalikannya menjadi file kosong, bukan direktori.
- `ext4_replace_symlink_path()` mengganti target symlink yang sudah ada pada
  inode yang sama. Hanya symlink `nlink == 1`; blok slow lama dibebaskan lewat
  `free_inode_data()`, lalu target baru ditulis sebagai fast/slow symlink.
  Dipakai `FSCTL_SET_REPARSE_POINT` saat handle yang dibuka adalah symlink.
- Driver mengekspos symlink sebagai reparse point Windows:
  `FILE_ATTRIBUTE_REPARSE_POINT`, `IO_REPARSE_TAG_SYMLINK`,
  `FileAttributeTagInformation`, tag pada kelas `FileId*Extd*`, dan
  `FSCTL_GET_REPARSE_POINT`. Target absolut dinormalisasi menjadi path relatif
  terhadap direktori induk symlink; target relatif dipakai apa adanya dengan
  `SYMLINK_FLAG_RELATIVE`.
- `FSCTL_SET_REPARSE_POINT` menerima `IO_REPARSE_TAG_SYMLINK` sehingga
  `mklink` bisa membuat symlink file dan `mklink /D` symlink direktori. Target
  relatif disimpan apa adanya (separator `/`); target absolut hanya diterima
  bila berada di volume ext4 yang sama (dibandingkan lewat
  `IoVolumeDeviceToDosName`) dan disimpan sebagai path absolut ext4 tanpa huruf
  drive. Untuk FCB direktori, driver memanggil
  `ext4_convert_dir_symlink_path()`; untuk FCB symlink, driver memanggil
  `ext4_replace_symlink_path()`. `Ext4UpdateFcbSizes()` langsung memperbarui
  `IsDirectory`/ukuran dari inode hasil operasi. Target lintas volume/UNC
  ditolak `STATUS_NOT_SUPPORTED`, payload tidak valid ditolak
  `STATUS_IO_REPARSE_DATA_INVALID`. `FileFsAttributeInformation` mengiklankan
  `FILE_SUPPORTS_REPARSE_POINTS`.
- `FSCTL_DELETE_REPARSE_POINT` menerima input tepat
  `REPARSE_DATA_BUFFER_HEADER_SIZE` dengan tag symlink dan
  `ReparseDataLength == 0`, lalu memanggil `ext4_revert_symlink_path()`:
  blok slow symlink dibebaskan, `i_mode` kembali `S_IFREG|0666`, ukuran/blok
  nol, dan tipe entry direktori `EXT4_FT_REG_FILE`, tanpa mengganti inode.
  Hanya symlink `nlink == 1`; symlink ber-hardlink ditolak
  `STATUS_ACCESS_DENIED`. Tag salah → `STATUS_IO_REPARSE_TAG_MISMATCH`,
  payload/panjang salah → `STATUS_IO_REPARSE_DATA_INVALID`, volume RO →
  `STATUS_MEDIA_WRITE_PROTECTED`.
- `CreateFile` biasa tanpa `FILE_OPEN_REPARSE_POINT` pada symlink final
  mengembalikan `STATUS_REPARSE` dengan `REPARSE_DATA_BUFFER` di
  `Irp->Tail.Overlay.AuxiliaryBuffer`. I/O manager mengulang create pada target
  (relatif terhadap direktori induk symlink), sehingga baca, overwrite, dan
  tulis menuju target berjalan seperti Windows asli. `FILE_CREATE` tidak
  di-reparse agar tetap `STATUS_OBJECT_NAME_COLLISION`. Handle
  `FILE_OPEN_REPARSE_POINT` tetap membuka symlink itu sendiri dan boleh membawa
  akses tulis untuk `fsutil reparsepoint delete`; `IRP_MJ_WRITE`/truncate pada
  inode symlink tetap ditolak `STATUS_ACCESS_DENIED`.
- Open untuk write data/truncate langsung pada inode symlink ditolak
  `STATUS_ACCESS_DENIED`; delete, rename, dan atribut tetap diizinkan. Ini
  mencegah isi target symlink tertimpa sebagai data file.
- `ext4_resolve_intermediate()` mengikuti symlink pada semua komponen path
  kecuali komponen terakhir. Target relatif dihitung dari direktori induk
  symlink, target absolut dari root volume, `.`/`..` dinormalisasi, dan
  maksimal 40 symlink diikuti (`EXT4_ERR_LOOP`). Driver memanggilnya untuk
  create, rename, dan hardlink; `NOT_FOUND`/`NOT_DIR` pada komponen tengah
  dipetakan ke `STATUS_OBJECT_PATH_NOT_FOUND`, loop ke
  `STATUS_REPARSE_POINT_NOT_RESOLVED`. Komponen terakhir tetap dipertahankan
  agar `FILE_OPEN_REPARSE_POINT` dan `STATUS_REPARSE` final tidak berubah.
- Build ulang 2026-11-09: `msbuild driver\ext4drv.vcxproj
  /p:Configuration=Release /p:Platform=x64` sukses dan menandatangani ulang
  `ext4drv.sys`/katalog. Artefak final: `driver\x64\Release\ext4drv.sys`
  79.704 byte, SHA-256
  `51d1d3829a80ee2dcd60108f7dbd99ce0c551a44886639ed877cf83ab625b36c`,
  katalog SHA-256 `7931a29a44cbc934a969395fb6ba99c30cde8dff98bc33062af18fea77449bf7`.
  Sertifikat uji belum dipercaya mesin ini (`UntrustedRoot`), jadi status
  `Get-AuthenticodeSignature` adalah `UnknownError`; ini normal sampai
  sertifikat dipasang di Trusted Root VM uji. Suite userspace menjadi
  **138 test OK** (termasuk 21 test replay JBD2): fixture VHD berisi symlink
  relatif (`link-hello.txt`),
  absolut (`dir\link-nested.txt`), dan symlink direktori (`dirlink -> dir`);
  `validate_driver.ps1` menambahkan pembacaan `dirlink\nested.txt`,
  rename/hardlink dengan tujuan `dirlink\...`, serta `mklink /D` + query
  reparse point untuk validasi runtime nanti. Ini tetap bukan validasi runtime
  kernel.

**Test userspace**

`tests\test_core_write.py::TestHardlinkSymlink` menjalankan 8 test pada tiga
konfigurasi (`1024/256/no-csum`, `1024/128/csum`, `4096/256/csum`):

- link count 3, alias lintas direktori, unlink bertahap sampai inode hilang;
- penolakan konflik nama, direktori, dan target yang tidak ada;
- symlink cepat, tepat 60 byte, dan lambat (dua blok untuk `bs=1024`), termasuk
  cek flag extent/`i_blocks`, rename, dan hapus;
- penolakan target kosong/terlalu panjang dan `readlink` pada file biasa;
- konversi file kosong menjadi symlink: nomor inode tetap, `i_mode`, ukuran,
  `i_blocks`, isi target fast/slow, dan tipe entry direktori;
- penolakan konversi untuk file tidak kosong, direktori, dan file dengan
  hardlink (`nlink > 1`);
- `dellink`: symlink fast/slow kembali menjadi file reguler kosong pada inode
  yang sama, blok slow dibebaskan, tipe entry direktori berubah, dan file hasil
  konversi bisa ditulis lagi;
- penolakan `dellink` untuk file biasa, direktori, path tidak ada, dan symlink
  ber-hardlink. Perintah harness baru: `tests\ext4ctl.exe dellink <path>`.

`tests\test_core_write.py::TestSymlinkTraversal` menambahkan 1 test untuk
symlink di komponen tengah path: target relatif/absolut, `..`, chain, root,
slow symlink, target berakhir `/`, symlink final yang dipertahankan, path
tidak ada, komponen bukan direktori, dan loop 40 link. Perintah harness baru:
`tests\ext4ctl.exe resolve <path>`.

`tests\test_core_write.py::TestDirSymlinkConversion` menambahkan 1 test untuk
`mklink /D`: direktori kosong dikonversi menjadi symlink pada inode yang sama
(target fast dan slow), blok direktori dibebaskan (`i_blocks == 0` untuk fast,
blok data untuk slow), `used_dirs_count` dan link count induk konsisten,
traversal melalui symlink hasil konversi bekerja, dan penolakan untuk
direktori tidak kosong, file, path hilang, serta root. Perintah harness baru:
`tests\ext4ctl.exe setdirlink <path> <target>`.

`tests\test_core_write.py::TestSymlinkReplacement` menambahkan 1 test untuk
penggantian target symlink: fast→fast, fast→slow, dan slow→fast pada inode
yang sama, blok slow lama dibebaskan, serta penolakan untuk file biasa, path
hilang, target kosong, dan symlink ber-hardlink. Perintah harness baru:
`tests\ext4ctl.exe relink <path> <target>`.

Seluruh suite setelah increment ini: **138 test OK**. Ini tetap **bukan**
validasi runtime kernel: hardlink dan symlink driver baru teruji setelah
`tests\validate_driver.ps1` dijalankan.

### 11.6 File > 4 GiB (2026-11-03)

Fixture `ext4ref/mkfs.py` sekarang bisa membuat image sparse
(`ImageBuilder(..., sparse=True)`). Di Windows file ditandai
`FSCTL_SET_SPARSE` sebelum `truncate`, sehingga volume uji 5 GiB hanya memakai
ruang untuk blok metadata/data yang benar-benar ditulis. Test baru
`tests\test_core_write.py::TestLargeSparseFile`:

- membuat volume 80 grup x 16384 blok x 4096 byte = **5 GiB**;
- membuat `/big.bin`, `truncate` ke **4 GiB + 12345 byte** (hole);
- `pwrite` 12 byte pada offset **4 GiB + 8192**;
- memeriksa `i_size_high`, `i_blocks == 8` (satu blok data), `pread` data,
  `pread` hole, dan `Ext4FS.read_file_range` pada offset > 4 GiB;
- menjalankan `ext4verify.verify_image()` untuk checksum, extent, bitmap, dan
  konsistensi metadata.

Harness `tests\ext4ctl.exe` mendapat perintah `pread <path> <offset> <length>`.
Verifier sekarang memakai `_FileImage` (membaca potongan file sesuai kebutuhan,
bukan `f.read()` seluruh image) dan untuk file > 64 MiB hanya membaca byte awal
dan akhir, bukan seluruh isi. Suite lengkap: **138 test OK** (~360 detik).

Ini juga **bukan** validasi runtime driver kernel; driver belum diuji menulis
file > 4 GiB pada VHD scratch.

### 11.7 Replay dan commit JBD2 engine C (replay 2026-11-10; commit writer 2026-12-05)

Engine C sekarang me-replay journal JBD2 saat mount R/W. Harness `tests\ext4ctl.exe`
mendapat perintah baru:

```powershell
tests\ext4ctl.exe image.img recover
```

Perintah itu membuka image R/W (memicu replay bila perlu), lalu unmount.
Fixture JBD2 mentah ditulis oleh `tests\journal_fixture.py`; test permanen ada di
`tests\test_core_journal.py` (21 test):

| Kelompok | Cakupan |
|---|---|
| Format log | superblock journal v1/v2, tag legacy 32-bit dan 64-bit |
| Checksum | `CSUM_V2`, `CSUM_V3`, descriptor/revoke/commit/tag checksum, superblock journal |
| Isi transaksi | satu tag, multi-tag + `SAME_UUID`, `ESCAPE` (magic JBD2 di data), dua transaksi berurutan |
| Posisi log | wrap-around, transaksi tanpa commit (tail tidak diputar) |
| Revoke | revoke membatalkan tulisan transaksi lebih lama; tidak membatalkan tulisan setelahnya |
| State | journal bersih + `RECOVER`, journal kotor tanpa transaksi, journal bersih no-op |
| metadata_csum | replay pada filesystem `metadata_csum` + `CSUM_V3`, checksum tetap valid |
| Penolakan | tag/commit/superblock journal checksum rusak, `FAST_COMMIT`, `ASYNC_COMMIT`, checksum v1, `s_nr_users > 1`, journal external, journal inode hilang |

Setelah replay berhasil diverifikasi:

- data transaksi yang committed muncul di image (dan revoke dihormati);
- journal superblock direset: `s_start = 0`, `s_sequence = end_transaction + 1`,
  `s_head` diisi, checksum journal diperbarui;
- `INCOMPAT_RECOVER` dihapus dan `VALID_FS` dikembalikan pada superblock ext4;
- `verify_image()` (checksum superblock/GDT/inode/bitmap/direktori) lulus;
- commit checksum yang rusak diperlakukan sebagai transaksi belum committed
  (bukan error fatal), sedangkan descriptor/revoke yang rusak menghasilkan
  `CORRUPT` dan journal dibiarkan kotor.

#### Commit JBD2 sisi tulis (2026-12-05)

Writer transaksi ada di `ext4core/src/ext4_write.c`. Metadata yang ditulis
selama satu operasi ditahan di memori (`journal_writer_t`); `ext4_commit()`
menulis journal superblock (`s_start`), descriptor + data + commit block,
flush, checkpoint ke lokasi asli, flush, lalu journal superblock bersih
(`s_start=0`, sequence + 1, `s_head`). Blok data file memakai
`dev_write_data()` sehingga tidak masuk journal (ordered mode).

Hasil uji user-mode dengan `tests/ext4ctl` yang dibangun GCC di Linux:

| Uji | Hasil |
|---|---|
| Round-trip 1K/4K, journal csum v2/v3 dan tanpa csum, `metadata_csum`+`64bit` | create/write/append/truncate/mkdir/link/symlink/mv; `e2fsck -fn` bersih |
| Multi-descriptor | image 20 GiB blok 1K: satu transaksi 165 blok metadata = 2 descriptor (124+41 tag); dengan csum v3 = 3 descriptor (62+62+41); `e2fsck -fn` bersih |
| Wrap-around | 300 transaksi pada journal 4 MiB (1024 blok); journal berputar dan 300 file tetap ada; `e2fsck -fn` bersih |
| Tanpa journal | `^has_journal`: create/write/mkdir, state clean, `e2fsck -fn` bersih |
| Crash injeksi | `EXT4CTL_FAIL_WRITES=N` (N=0..36) dan `EXT4CTL_FAIL_AT=N` (satu write gagal): `e2fsck -fy` selalu berhasil; `e2fsck -fn` setelahnya bersih. Data akhir salah satu dari lama/kosong/baru, tidak ada metadata rusak |
| State | mount R/W menulis `s_state=0`; unmount bersih menulis `VALID_FS`; kegagalan tulis menulis `ERROR_FS` (terlihat sebagai `not clean with errors`) |

Catatan: `e2fsck -fy` dapat mengembalikan exit code 1 pada kasus crash karena
superblock memang `not clean`/`with errors`; setelah fsck, `e2fsck -fn`
kembali 0. Ini berbeda dari inkonsistensi metadata.

Ini **belum** validasi kernel: replay dan commit dijalankan oleh `ext4ctl`
user-mode, bukan oleh `ext4drv.sys`. Uji power-loss nyata (VM snapshot) juga
belum dilakukan.

### 11.8 Risiko yang masih terbuka

- Uji crash baru memakai injeksi kegagalan tulis di user-mode; power-loss
  nyata saat write (VM snapshot) belum dilakukan. Karena data file ditulis
  langsung (ordered mode), crash saat menulis ulang blok lama dapat membuat
  isi file mengikuti data baru dengan metadata lama; integritas metadata tetap
  lolos `e2fsck`, tetapi isi data bisa bukan hasil operasi terakhir.
- Orphan handling belum ada: `s_last_orphan`/`ORPHAN_PRESENT` masih ditolak,
  sehingga filesystem yang meninggalkan orphan setelah crash tidak bisa
  di-mount R/W oleh driver ini.
- Belum ada `e2fsck` nyata atas hasil tulis driver; verifier Python adalah
  pengganti sementara, bukan bukti e2fsck-compatible.
- Belum ada uji runtime kernel untuk hardlink. Hardlink absolut, relatif, dan
  tujuan melalui symlink direktori sudah diimplementasikan dan dimuat di
  `validate_driver.ps1`, tetapi belum pernah dijalankan karena blokir test
  signing/VM. Symlink sudah diekspos sebagai
  reparse point (FSCTL GET/SET/DELETE + `STATUS_REPARSE` + metadata), dan
  `validate_driver.ps1` memeriksa atribut reparse/target pada fixture scratch,
  membaca melalui symlink, membuat symlink file lewat `mklink`, menulis lewat
  symlink ke target, serta menjalankan `fsutil reparsepoint delete`; semuanya
  belum pernah dijalankan.
- Belum ada uji runtime kernel untuk symlink di komponen tengah path; resolver
  engine-nya sudah diuji user-mode, tetapi `validate_driver.ps1` belum pernah
  dijalankan. `mklink /D` sudah diimplementasikan dan diuji di engine
  user-mode, termasuk kuery reparse point di script, tetapi belum pernah
  dijalankan di kernel. `FSCTL_DELETE_REPARSE_POINT` pada symlink hasil
  `mklink /D` menghasilkan file kosong (bukan direktori) karena format ext4
  tidak menyimpan asal direktori. Penggantian target symlink sudah
  diimplementasikan dan diuji user-mode, tetapi belum pernah dijalankan di
  kernel. Suffix nama setelah symlink non-final diselesaikan engine;
  trailing separator dikembalikan sebagai reparse dengan `Reserved` 2 byte,
  tetapi belum pernah diuji runtime.
- Belum ada uji runtime kernel untuk file > 4 GiB.
- Belum ada uji xattr/ACL.
- Test signing + driver uji hanya boleh di mesin/VM disposable.

**Jangan** mengarahkan `WriteVolumeUuid` ke partisi CachyOS
(`d61889ca48a14a0eb367f3bb4c68814b`) sampai semua kriteria di atas lulus pada
scratch image dan hasilnya diperiksa dengan `e2fsck` dari Linux.
