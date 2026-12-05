# Arsitektur

## Lapisan

```
+--------------------------------------------------+
| Aplikasi Windows (Explorer, cmd, dll)            |
+--------------------------------------------------+
| I/O Manager  ->  IRP                             |
+--------------------------------------------------+
| ext4drv.sys (WDM filesystem driver)              |
|   - volume mount / verify                        |
|   - dispatch CREATE/READ/WRITE/DIRECTORY_CONTROL |
|   - cache manager (Cc*)                          |
|   - FCB / CCB, locking                           |
+--------------------------------------------------+
| ext4core (C, portable, tanpa dependensi kernel)  |
|   - superblock, GDT, inode, extent, dir, bitmap  |
|   - journal (jbd2) replay                           |
|   - checksum crc32c                              |
+--------------------------------------------------+
| blkdev (abstraksi baca/tulis blok)               |
|   kernel: IRP ke volume disk                     |
|   userspace: file / raw device                   |
+--------------------------------------------------+
```

Prinsip: **`ext4core` tidak boleh tahu apa-apa soal Windows.** Semua I/O lewat
interface `struct ext4_blkdev` (read/write block + flush). Dengan begitu engine yang
sama bisa diuji di Linux/Windows userspace, lalu dipakai driver tanpa perubahan.

## Alur mount

1. I/O Manager mengirim `IRP_MJ_FILE_SYSTEM_CONTROL` / `IRP_MN_MOUNT_VOLUME`.
2. Driver membuka volume, membaca 1024 byte di offset 1024.
3. Cek `s_magic == 0xEF53`. Jika bukan, `STATUS_UNRECOGNIZED_VOLUME`.
4. Cek feature `INCOMPAT` yang tidak didukung -> tolak mount (jangan menebak).
5. Jika `INCOMPAT_RECOVER` (journal perlu replay): pada mode read-only tolak,
   pada mode write jalankan replay dulu.
6. Baca GDT, verifikasi checksum, buat `Vcb` (Volume Control Block).
7. `IoCreateDevice` + `IoRegisterFileSystem`, pasang `Vpb->DeviceObject`.
8. Root directory (`inode 2`) dipakai untuk `IRP_MN_QUERY_VOLUME_INFORMATION`.

## Objek utama

| Objek | Isi |
|---|---|
| `VCB` | superblock, GDT, block size, feature, flag read-only, lock |
| `FCB` | inode number, inode cache, extent cache, resource |
| `CCB` | nama file, posisi direktori, share access |
| `EXT4_BUF` | buffer blok + state dirty + nomor blok |

## Dispatch yang wajib

| IRP | Fungsi |
|---|---|
| `IRP_MJ_CREATE` | resolve path, buka FCB, cek akses |
| `IRP_MJ_CLEANUP` | lepas handle |
| `IRP_MJ_CLOSE` | lepas FCB terakhir |
| `IRP_MJ_READ` | map logical block -> physical, `CcCopyRead` |
| `IRP_MJ_WRITE` | alokasi jika perlu, `CcCopyWrite`, tandai dirty |
| `IRP_MJ_QUERY_INFORMATION` | ukuran, timestamp, atribut |
| `IRP_MJ_SET_INFORMATION` | rename, delete, set EOF, timestamp |
| `IRP_MJ_DIRECTORY_CONTROL` | `DIRECTORY_QUERY` (enumerasi), `NOTIFY_CHANGE` |
| `IRP_MJ_FLUSH_BUFFERS` | flush cache + journal commit |
| `IRP_MJ_FILE_SYSTEM_CONTROL` | mount, verify, unlock, user FS request |

## Konsistensi & locking

- `MainResource` (exclusive) untuk perubahan metadata.
- `PagingIoResource` (shared) untuk baca/tulis data lewat cache manager.
- Urutan lock: VCB -> FCB -> buffer. Tidak boleh ada siklus.
- Semua update metadata yang terlihat oleh user **targetnya** dibungkus transaksi
  jbd2. Status saat ini: replay sudah diimplementasi, commit belum; metadata
  masih ditulis langsung.

## Journal

ext4 memakai jbd2. Target implementasi write support:

1. Saat mount, jika `RECOVER` diset, replay journal sampai transaksi terakhir.
2. Setiap operasi yang mengubah metadata: tulis descriptor + metadata + commit
   block, `flush`, baru checkpoint ke lokasi aslinya.
3. `IRP_MJ_FLUSH_BUFFERS` harus memaksa commit sebelum kembali.

**Status (2026-11-10):** langkah 1 sudah selesai di engine C untuk journal
internal (superblock v1/v2, tag 32/64-bit, checksum v2/v3, revoke, escape,
wrap-around), diuji 21 test user-mode. Langkah 2 dan 3 belum diimplementasi.
Tanpa commit, crash saat write tetap bisa meninggalkan filesystem tidak
konsisten dan `e2fsck` akan meminta intervensi manual.

## Batasan yang diterima di M2

- Read-only.
- Feature yang didukung: `filetype`, `extents`, `64bit`, `flex_bg`, `metadata_csum`,
  `sparse_super`, `large_file`, `dir_index`, `extra_isize`.
- Ditolak: `bigalloc`, `inline_data`, `encrypt`, `verity`, `casefold`.
- Tidak ada write, tidak ada journal replay.

## Kenapa Python dulu

Bug paling mahal ada di logika on-disk (extent split, checksum, bitmap), bukan di
bagian Windows. Menguji itu di userspace memungkinkan:

- fixture image dibuat dan dibandingkan dengan `e2fsck`/`dumpe2fs`,
- fuzzing cepat,
- port ke C bisa diverifikasi baris per baris terhadap implementasi referensi.
