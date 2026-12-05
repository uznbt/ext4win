#ifndef EXT4_CORE_H
#define EXT4_CORE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "ext4_types.h"
#include "ext4_blkdev.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EXT4_OK                  0
#define EXT4_ERR_IO             -1
#define EXT4_ERR_CORRUPT        -2
#define EXT4_ERR_NOT_SUPPORTED  -3
#define EXT4_ERR_NOT_FOUND      -4
#define EXT4_ERR_NOT_DIR        -5
#define EXT4_ERR_NOMEM          -6
#define EXT4_ERR_INVAL          -7
#define EXT4_ERR_EXISTS         -8
#define EXT4_ERR_NO_SPACE       -9
#define EXT4_ERR_NOT_EMPTY     -10
#define EXT4_ERR_READ_ONLY     -11
#define EXT4_ERR_LOOP          -12

typedef struct ext4_fs {
    ext4_blkdev_t       *dev;
    /* Device asli saat journal writer aktif (fs->dev menjadi wrapper yang
     * menahan metadata belum di-commit). NULL bila journal tidak aktif. */
    ext4_blkdev_t       *dev_orig;
    ext4_blkdev_t        journal_dev;
    void                *journal;   /* journal_writer_t (internal ext4_write.c) */
    ext4_super_block_t   sb;
    uint32_t             block_size;
    uint32_t             inode_size;
    uint32_t             desc_size;
    uint32_t             groups_count;
    uint64_t             gdt_block;
    bool                 is_64bit;
    bool                 has_metadata_csum;
    uint32_t             csum_seed;
    ext4_group_desc_t   *groups;

    /* State khusus mode tulis (dialokasikan oleh ext4_mount). */
    bool                 writable;
    /* Error tulis pertama sejak mount R/W; EXT4_OK bila belum ada.
     * ext4_unmount() memakainya untuk memilih VALID_FS atau ERROR_FS. */
    int                  write_error;
    /* Superblock diubah langsung oleh pemanggil (mis. label volume).
     * ext4_commit() harus menulisnya walau tidak ada bitmap/journal tertunda. */
    bool                 sb_dirty;
    uint8_t             *sb_raw;
    uint8_t             *gdt_raw;
    uint8_t            **block_bitmaps;
    uint8_t            **inode_bitmaps;
    uint8_t             *dirty_block_bitmaps;
    uint8_t             *dirty_inode_bitmaps;
    uint32_t             last_alloc_group;
} ext4_fs_t;

typedef int (*ext4_dir_cb)(void *ctx, uint32_t ino, uint8_t file_type, const char *name, uint8_t name_len);

int ext4_mount(ext4_fs_t *fs, ext4_blkdev_t *dev);
int ext4_mount_rw(ext4_fs_t *fs, ext4_blkdev_t *dev);
void ext4_unmount(ext4_fs_t *fs);

int ext4_read_inode(ext4_fs_t *fs, uint32_t ino, ext4_inode_t *inode);
int ext4_write_inode(ext4_fs_t *fs, uint32_t ino, const ext4_inode_t *inode);
int ext4_extent_map(ext4_fs_t *fs, const ext4_inode_t *inode, uint32_t iblock, uint64_t *pblock);
int ext4_read_file(ext4_fs_t *fs, const ext4_inode_t *inode, uint64_t offset, void *buf, uint32_t len, uint32_t *read_bytes);
int ext4_dir_lookup(ext4_fs_t *fs, const ext4_inode_t *dir, const char *name, uint32_t *out_ino, uint8_t *out_type);
int ext4_dir_iterate(ext4_fs_t *fs, const ext4_inode_t *dir, ext4_dir_cb cb, void *ctx);
int ext4_resolve_path(ext4_fs_t *fs, const char *path, uint32_t *out_ino, ext4_inode_t *out_inode);
/* Susun path absolut dengan mengikuti symlink pada semua komponen kecuali
 * komponen terakhir. Komponen terakhir dipertahankan apa adanya agar pemanggil
 * masih dapat membuka reparse point itu sendiri (FILE_OPEN_REPARSE_POINT).
 * Target absolut dihitung dari root volume, target relatif dari direktori
 * induk symlink; "." dan ".." dinormalisasi. Maksimal 40 symlink diikuti.
 * out_path harus menampung minimal 2 byte dan selalu diawali '/'. */
int ext4_resolve_intermediate(ext4_fs_t *fs, const char *path,
                              char *out_path, uint32_t out_size);

/* Operasi tulis (hanya tersedia jika ext4_mount_rw berhasil). */
int ext4_write_file(ext4_fs_t *fs, uint32_t ino, uint64_t offset,
                    const void *buf, uint32_t len, uint32_t *written);
int ext4_truncate(ext4_fs_t *fs, uint32_t ino, uint64_t new_size);
int ext4_create(ext4_fs_t *fs, uint32_t parent_ino, const char *name,
                uint16_t perm, bool is_dir, uint32_t *out_ino,
                ext4_inode_t *out_inode);
int ext4_link(ext4_fs_t *fs, uint32_t parent_ino, const char *name,
              uint32_t target_ino);
int ext4_symlink(ext4_fs_t *fs, uint32_t parent_ino, const char *name,
                 const char *target, uint32_t target_len, uint32_t *out_ino,
                 ext4_inode_t *out_inode);
int ext4_readlink(ext4_fs_t *fs, uint32_t ino, char *buf, uint32_t buf_size,
                  uint32_t *out_len);
int ext4_unlink(ext4_fs_t *fs, uint32_t parent_ino, const char *name, bool is_dir);
int ext4_rename(ext4_fs_t *fs, uint32_t old_parent, const char *old_name,
                uint32_t new_parent, const char *new_name, bool replace);
int ext4_dir_is_empty(ext4_fs_t *fs, uint32_t ino, bool *empty);

/* Varian berbasis path (nama UTF-8/ANSI, dipisah '/' atau '\\'). */
int ext4_create_path(ext4_fs_t *fs, const char *path, uint16_t perm,
                     bool is_dir, uint32_t *out_ino, ext4_inode_t *out_inode);
int ext4_link_path(ext4_fs_t *fs, const char *src, const char *dst);
int ext4_symlink_path(ext4_fs_t *fs, const char *target, const char *path,
                      uint32_t *out_ino, ext4_inode_t *out_inode);
/* Ubah file reguler kosong (ukuran 0, nlink 1, tanpa blok) menjadi symlink
 * pada nomor inode yang sama. Tipe entri direktori ikut diperbarui. Dipakai
 * FSCTL_SET_REPARSE_POINT agar handle Windows yang sudah terbuka tetap sah. */
int ext4_convert_symlink_path(ext4_fs_t *fs, const char *path,
                              const char *target, uint32_t target_len);
/* Ubah direktori kosong (nlink 2, tanpa entri selain "." dan "..") menjadi
 * symlink pada nomor inode yang sama. Blok direktori dibebaskan, link count
 * induk dan used_dirs_count grup diturunkan, lalu tipe entri direktori menjadi
 * EXT4_FT_SYMLINK. Dipakai FSCTL_SET_REPARSE_POINT untuk `mklink /D`. */
int ext4_convert_dir_symlink_path(ext4_fs_t *fs, const char *path,
                                  const char *target, uint32_t target_len);
/* Ganti target symlink yang sudah ada pada inode yang sama. Blok slow symlink
 * lama dibebaskan; target baru ditulis sebagai fast/slow symlink. Hanya
 * symlink dengan nlink 1 agar alias hardlink tidak ikut berubah. Dipakai
 * FSCTL_SET_REPARSE_POINT pada symlink yang sudah ada. */
int ext4_replace_symlink_path(ext4_fs_t *fs, const char *path,
                              const char *target, uint32_t target_len);
/* Kebalikan dari ext4_convert_symlink_path(): ubah symlink (nlink 1) menjadi
 * file reguler kosong pada inode yang sama, bebaskan blok target slow symlink,
 * dan perbarui tipe entri direktori. Dipakai FSCTL_DELETE_REPARSE_POINT. */
int ext4_revert_symlink_path(ext4_fs_t *fs, const char *path);
int ext4_readlink_path(ext4_fs_t *fs, const char *path, char *buf,
                       uint32_t buf_size, uint32_t *out_len);
int ext4_truncate_path(ext4_fs_t *fs, const char *path, uint64_t new_size);
int ext4_unlink_path(ext4_fs_t *fs, const char *path, bool is_dir);
int ext4_rename_path(ext4_fs_t *fs, const char *src, const char *dst, bool replace);

/* Commit metadata (bitmap, GDT, superblock) dan flush device. */
int ext4_commit(ext4_fs_t *fs);
int ext4_flush(ext4_fs_t *fs);
int ext4_set_state(ext4_fs_t *fs, uint16_t state);

/* Internal: selesaikan transaksi journal yang tertunda lalu bebaskan writer.
 * Dipanggil otomatis oleh ext4_unmount(). */
void ext4_journal_shutdown(ext4_fs_t *fs);

#ifdef __cplusplus
}
#endif

#endif /* EXT4_CORE_H */
