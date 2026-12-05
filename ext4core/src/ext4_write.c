/*
 * ext4_write.c - engine tulis ext4 portable (user mode + kernel mode).
 *
 * Cakupan:
 *  - alokasi/pelepasan blok dan inode (bitmap, group descriptor, superblock)
 *  - rebuild extent tree (depth 0..5) + tail checksum metadata_csum
 *  - tambah/hapus/rebuild direktori linear (HTree diubah menjadi linear)
 *  - create/write/truncate/unlink/rmdir/rename
 *  - checksum superblock, GDT, bitmap, inode, tail direktori/extent
 *
 * Batasan:
 *  - replay JBD2 dijalankan otomatis saat mount rw (superblock v1/v2,
 *    tag legacy 32/64-bit, checksum v2/v3, revoke, escape, wrap-around).
 *  - engine belum membuat transaksi JBD2 baru, jadi penulisan metadata
 *    belum atomik: crash di tengah operasi dapat membuat filesystem tidak
 *    konsisten. Selalu backup / gunakan image uji.
 *  - meta_bg, sparse_super2, bigalloc, quota, project, MMP, inline_data,
 *    encrypt, casefold, dan GDT_CSUM lama ditolak untuk mode tulis.
 */

#include "ext4_core.h"
#include "ext4_crc32c.h"
#include <string.h>

#if defined(_KERNEL_MODE) || defined(NTDDK)
#include <ntifs.h>
#define EXT4_WALLOC(sz) ExAllocatePool2(POOL_FLAG_NON_PAGED, (sz), '4txW')
#define EXT4_WFREE(ptr) ExFreePoolWithTag((ptr), '4txW')
static uint32_t ext4_now_unix(void) {
    LARGE_INTEGER t;
    ULONG secs = 0;
    KeQuerySystemTime(&t);
    if (!RtlTimeToSecondsSince1970(&t, &secs)) {
        return 0;
    }
    return (uint32_t)secs;
}
#else
#include <stdlib.h>
#include <time.h>
#define EXT4_WALLOC(sz) malloc(sz)
#define EXT4_WFREE(ptr) free(ptr)
static uint32_t ext4_now_unix(void) {
    time_t t = time(NULL);
    return (uint32_t)t;
}
#endif

/* ------------------------------------------------------------------ LE I/O */

static uint16_t rd16(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void wr16(void *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr32(void *p, uint32_t v) { memcpy(p, &v, 4); }

static uint32_t be32(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8) | (uint32_t)b[3];
}

static uint32_t align4(uint32_t v) { return (v + 3U) & ~3U; }

/* --------------------------------------------------------------- utilities */

static ext4_blkdev_t *dev_direct(ext4_fs_t *fs) {
    if (!fs) return NULL;
    return fs->dev_orig ? fs->dev_orig : fs->dev;
}

static int dev_read(ext4_fs_t *fs, uint64_t off, void *buf, uint32_t len) {
    if (!fs || !fs->dev || !fs->dev->read) return EXT4_ERR_INVAL;
    return (fs->dev->read(fs->dev, off, buf, len) == 0) ? EXT4_OK : EXT4_ERR_IO;
}

static int dev_write(ext4_fs_t *fs, uint64_t off, const void *buf, uint32_t len) {
    if (!fs || !fs->dev || !fs->dev->write) return EXT4_ERR_READ_ONLY;
    return (fs->dev->write(fs->dev, off, buf, len) == 0) ? EXT4_OK : EXT4_ERR_IO;
}

static int dev_flush(ext4_fs_t *fs) {
    if (!fs || !fs->dev) return EXT4_ERR_INVAL;
    if (fs->dev->flush && fs->dev->flush(fs->dev) != 0) return EXT4_ERR_IO;
    return EXT4_OK;
}

/* Akses langsung ke device, melewati wrapper journal. Dipakai untuk blok
 * journal, checkpoint, data file (ordered mode), dan update state superblock
 * yang harus segera durable. */
static int dev_read_direct(ext4_fs_t *fs, uint64_t off, void *buf, uint32_t len) {
    ext4_blkdev_t *dev = dev_direct(fs);
    if (!dev || !dev->read) return EXT4_ERR_INVAL;
    return (dev->read(dev, off, buf, len) == 0) ? EXT4_OK : EXT4_ERR_IO;
}

static int dev_write_direct(ext4_fs_t *fs, uint64_t off, const void *buf, uint32_t len) {
    ext4_blkdev_t *dev = dev_direct(fs);
    if (!dev || !dev->write) return EXT4_ERR_READ_ONLY;
    return (dev->write(dev, off, buf, len) == 0) ? EXT4_OK : EXT4_ERR_IO;
}

static int dev_flush_direct(ext4_fs_t *fs) {
    ext4_blkdev_t *dev = dev_direct(fs);
    if (!dev) return EXT4_ERR_INVAL;
    if (dev->flush && dev->flush(dev) != 0) return EXT4_ERR_IO;
    return EXT4_OK;
}

/* Data file ditulis langsung (ordered mode): blok data tidak perlu masuk
 * journal, hanya metadata yang harus atomik. */
static int dev_write_data(ext4_fs_t *fs, uint64_t off, const void *buf, uint32_t len) {
    return dev_write_direct(fs, off, buf, len);
}

static uint64_t inode_get_size(const ext4_inode_t *inode) {
    return (uint64_t)inode->i_size_lo | ((uint64_t)inode->i_size_high << 32);
}

static void inode_set_size(ext4_inode_t *inode, uint64_t size) {
    inode->i_size_lo = (uint32_t)size;
    inode->i_size_high = (uint32_t)(size >> 32);
}

static uint64_t inode_get_blocks(const ext4_inode_t *inode) {
    return (uint64_t)inode->i_blocks_lo | ((uint64_t)inode->i_blocks_high << 32);
}

static void inode_set_blocks(ext4_inode_t *inode, uint64_t blocks) {
    inode->i_blocks_lo = (uint32_t)blocks;
    inode->i_blocks_high = (uint16_t)(blocks >> 32);
}

static bool inode_is_dir(const ext4_inode_t *inode) {
    return (inode->i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR;
}

static bool inode_is_reg(const ext4_inode_t *inode) {
    return (inode->i_mode & EXT4_S_IFMT) == EXT4_S_IFREG;
}

static uint8_t inode_file_type(const ext4_inode_t *inode) {
    switch (inode->i_mode & EXT4_S_IFMT) {
    case EXT4_S_IFREG: return EXT4_FT_REG_FILE;
    case EXT4_S_IFDIR: return EXT4_FT_DIR;
    case EXT4_S_IFLNK: return EXT4_FT_SYMLINK;
    default:           return EXT4_FT_UNKNOWN;
    }
}

static uint64_t total_blocks(const ext4_fs_t *fs) {
    uint64_t hi = fs->is_64bit ? fs->sb.s_blocks_count_hi : 0;
    return ((uint64_t)hi << 32) | fs->sb.s_blocks_count_lo;
}

static uint64_t sb_get_free_blocks(const ext4_fs_t *fs) {
    uint64_t hi = fs->is_64bit ? fs->sb.s_free_blocks_count_hi : 0;
    return ((uint64_t)hi << 32) | fs->sb.s_free_blocks_count_lo;
}

static void sb_set_free_blocks(ext4_fs_t *fs, uint64_t value) {
    fs->sb.s_free_blocks_count_lo = (uint32_t)value;
    fs->sb.s_free_blocks_count_hi = fs->is_64bit ? (uint32_t)(value >> 32) : 0;
}

static uint64_t gd_block_bitmap(const ext4_group_desc_t *gd, bool is64) {
    uint64_t hi = is64 ? gd->bg_block_bitmap_hi : 0;
    return ((uint64_t)hi << 32) | gd->bg_block_bitmap_lo;
}

static uint64_t gd_inode_bitmap(const ext4_group_desc_t *gd, bool is64) {
    uint64_t hi = is64 ? gd->bg_inode_bitmap_hi : 0;
    return ((uint64_t)hi << 32) | gd->bg_inode_bitmap_lo;
}

static uint64_t gd_inode_table(const ext4_group_desc_t *gd, bool is64) {
    uint64_t hi = is64 ? gd->bg_inode_table_hi : 0;
    return ((uint64_t)hi << 32) | gd->bg_inode_table_lo;
}

static uint32_t gd_free_blocks(const ext4_group_desc_t *gd, bool is64) {
    uint32_t hi = is64 ? gd->bg_free_blocks_count_hi : 0;
    return ((uint32_t)hi << 16) | gd->bg_free_blocks_count_lo;
}

static void gd_set_free_blocks(ext4_group_desc_t *gd, uint32_t v, bool is64) {
    gd->bg_free_blocks_count_lo = (uint16_t)v;
    if (is64) gd->bg_free_blocks_count_hi = (uint16_t)(v >> 16);
}

static uint32_t gd_free_inodes(const ext4_group_desc_t *gd, bool is64) {
    uint32_t hi = is64 ? gd->bg_free_inodes_count_hi : 0;
    return ((uint32_t)hi << 16) | gd->bg_free_inodes_count_lo;
}

static void gd_set_free_inodes(ext4_group_desc_t *gd, uint32_t v, bool is64) {
    gd->bg_free_inodes_count_lo = (uint16_t)v;
    if (is64) gd->bg_free_inodes_count_hi = (uint16_t)(v >> 16);
}

static uint32_t gd_used_dirs(const ext4_group_desc_t *gd, bool is64) {
    uint32_t hi = is64 ? gd->bg_used_dirs_count_hi : 0;
    return ((uint32_t)hi << 16) | gd->bg_used_dirs_count_lo;
}

static void gd_set_used_dirs(ext4_group_desc_t *gd, uint32_t v, bool is64) {
    gd->bg_used_dirs_count_lo = (uint16_t)v;
    if (is64) gd->bg_used_dirs_count_hi = (uint16_t)(v >> 16);
}

static uint32_t gd_itable_unused(const ext4_group_desc_t *gd, bool is64) {
    uint32_t hi = is64 ? gd->bg_itable_unused_hi : 0;
    return ((uint32_t)hi << 16) | gd->bg_itable_unused_lo;
}

static void gd_set_itable_unused(ext4_group_desc_t *gd, uint32_t v, bool is64) {
    gd->bg_itable_unused_lo = (uint16_t)v;
    if (is64) gd->bg_itable_unused_hi = (uint16_t)(v >> 16);
}

/* --------------------------------------------------------------- checksums */

static uint32_t inode_csum_seed(const ext4_fs_t *fs, uint32_t ino, uint32_t generation) {
    uint32_t seed = ext4_crc32c(fs->csum_seed, &ino, 4);
    return ext4_crc32c(seed, &generation, 4);
}

static uint32_t inode_csum(const ext4_fs_t *fs, uint32_t ino, const uint8_t *raw, uint32_t size) {
    uint32_t generation = rd32(raw + 0x64);
    uint32_t crc = inode_csum_seed(fs, ino, generation);
    static const uint8_t zero2[2] = { 0, 0 };

    crc = ext4_crc32c(crc, raw, 0x7C);
    crc = ext4_crc32c(crc, zero2, 2);
    crc = ext4_crc32c(crc, raw + 0x7E, EXT4_GOOD_OLD_INODE_SIZE - 0x7E);

    if (size > EXT4_GOOD_OLD_INODE_SIZE) {
        uint16_t extra_isize = rd16(raw + 0x80);
        crc = ext4_crc32c(crc, raw + EXT4_GOOD_OLD_INODE_SIZE, 0x82 - EXT4_GOOD_OLD_INODE_SIZE);
        if (extra_isize >= 4) {
            crc = ext4_crc32c(crc, zero2, 2);
            crc = ext4_crc32c(crc, raw + 0x84, size - 0x84);
        } else {
            crc = ext4_crc32c(crc, raw + 0x82, size - 0x82);
        }
    }
    return crc;
}

static void inode_fill_csum(ext4_fs_t *fs, uint32_t ino, uint8_t *raw) {
    if (!fs->has_metadata_csum) return;
    wr16(raw + 0x7C, 0);
    if (fs->inode_size >= 0x84) wr16(raw + 0x82, 0);
    uint32_t csum = inode_csum(fs, ino, raw, fs->inode_size);
    wr16(raw + 0x7C, (uint16_t)csum);
    if (fs->inode_size >= 0x84 && rd16(raw + 0x80) >= 4) {
        wr16(raw + 0x82, (uint16_t)(csum >> 16));
    }
}

static uint16_t group_desc_csum(const ext4_fs_t *fs, uint32_t group, const uint8_t *raw) {
    uint32_t crc;
    static const uint8_t zero2[2] = { 0, 0 };

    if (fs->has_metadata_csum) {
        crc = ext4_crc32c(fs->csum_seed, &group, 4);
    } else {
        /* GDT_CSUM lama memakai seed UUID; mode tulis menolak varian ini. */
        crc = ext4_crc32c(~0U, fs->sb.s_uuid, sizeof(fs->sb.s_uuid));
    }
    crc = ext4_crc32c(crc, raw, 0x1E);
    crc = ext4_crc32c(crc, zero2, 2);
    uint32_t desc = fs->desc_size;
    if (desc > 0x20) {
        crc = ext4_crc32c(crc, raw + 0x20, desc - 0x20);
    }
    return (uint16_t)crc;
}

static void superblock_fill_csum(ext4_fs_t *fs) {
    if (!fs->has_metadata_csum) return;
    wr32(fs->sb_raw + 0x3FC, 0);
    uint32_t crc = ext4_crc32c(~0U, fs->sb_raw, 0x3FC);
    wr32(fs->sb_raw + 0x3FC, crc);
    fs->sb.s_checksum = crc;
}

static void dir_set_tail(ext4_fs_t *fs, uint32_t ino, uint32_t generation, uint8_t *block) {
    if (!fs->has_metadata_csum) return;
    uint32_t off = fs->block_size - 12;
    wr32(block + off, 0);
    wr16(block + off + 4, 12);
    block[off + 6] = 0;
    block[off + 7] = EXT4_DIR_ENTRY_TAIL_MAGIC;
    uint32_t seed = inode_csum_seed(fs, ino, generation);
    uint32_t csum = ext4_crc32c(seed, block, off);
    wr32(block + off + 8, csum);
}

/* ------------------------------------------------------------ journal gate */

static int journal_is_clean(ext4_fs_t *fs, bool *clean) {
    *clean = true;
    if (!(fs->sb.s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL)) {
        return EXT4_OK;
    }
    if ((fs->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) ||
        (fs->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_JOURNAL_DEV)) {
        *clean = false;
        return EXT4_OK;
    }
    uint32_t inum = fs->sb.s_journal_inum ? fs->sb.s_journal_inum : EXT4_JOURNAL_INO;
    if (inum < 1 || inum > fs->sb.s_inodes_count) {
        *clean = false;
        return EXT4_OK;
    }
    ext4_inode_t jinode;
    int err = ext4_read_inode(fs, inum, &jinode);
    if (err != EXT4_OK) return err;
    if (inode_get_size(&jinode) < fs->block_size) {
        *clean = false;
        return EXT4_OK;
    }
    uint64_t pblock = 0;
    err = ext4_extent_map(fs, &jinode, 0, &pblock);
    if (err != EXT4_OK) {
        *clean = false;
        return EXT4_OK;
    }
    uint8_t jhead[0x20];
    err = dev_read(fs, pblock * fs->block_size, jhead, sizeof(jhead));
    if (err != EXT4_OK) return err;
    uint32_t magic = be32(jhead);
    uint32_t type = be32(jhead + 4);
    uint32_t start = be32(jhead + 0x1C);
    if (magic != EXT4_JBD2_MAGIC ||
        (type != EXT4_JBD2_SUPERBLOCK_V1 && type != EXT4_JBD2_SUPERBLOCK_V2) ||
        start != 0) {
        *clean = false;
    }
    return EXT4_OK;
}

/* ---------------------------------------------------------- replay JBD2 */

typedef struct {
    ext4_inode_t inode;
    uint32_t     block_size;
    uint32_t     maxlen;
    uint32_t     first;
    uint32_t     start_block;
    uint32_t     start_sequence;
    uint32_t     head_block;
    uint32_t     tag_bytes;
    uint32_t     csum_seed;
    uint8_t      uuid[16];
    bool         is_64bit;
    bool         has_csum;
    bool         csum3;
} journal_cfg_t;

typedef struct {
    uint64_t block;
    uint32_t seq;
    bool     used;
} revoke_slot_t;

typedef struct {
    revoke_slot_t *slots;
    uint32_t       cap;
    uint32_t       count;
} revoke_map_t;

typedef struct {
    bool     committed;
    bool     corrupt;
    uint32_t end_block;
    uint32_t blocks;
} journal_txn_t;

typedef int (*journal_tag_cb)(void *ctx, const uint8_t *tag, uint64_t target,
                              uint16_t flags, uint32_t data_block);
typedef int (*journal_revoke_cb)(void *ctx, uint32_t seq, uint8_t *block);

static void wbe32(void *p, uint32_t v) {
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)(v >> 24);
    b[1] = (uint8_t)(v >> 16);
    b[2] = (uint8_t)(v >> 8);
    b[3] = (uint8_t)v;
}

static uint64_t be64(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return ((uint64_t)b[0] << 56) | ((uint64_t)b[1] << 48) |
           ((uint64_t)b[2] << 40) | ((uint64_t)b[3] << 32) |
           ((uint64_t)b[4] << 24) | ((uint64_t)b[5] << 16) |
           ((uint64_t)b[6] << 8) | (uint64_t)b[7];
}

/* Perbandingan tid yang tahan wrap 32-bit (seperti tid_gt di Linux). */
static bool tid_gt(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) > 0;
}

static uint32_t journal_wrap(const journal_cfg_t *cfg, uint64_t block) {
    uint64_t span = (uint64_t)cfg->maxlen - cfg->first;
    if (block >= cfg->maxlen && span != 0) {
        block = cfg->first + (block - cfg->maxlen) % span;
    }
    return (uint32_t)block;
}

static int journal_block_phys(ext4_fs_t *fs, const journal_cfg_t *cfg,
                              uint32_t jblock, uint64_t *pblock) {
    /* cfg->maxlen == 0 saat superblock journal belum dibaca. */
    if (cfg->maxlen != 0 && jblock >= cfg->maxlen) return EXT4_ERR_CORRUPT;
    return ext4_extent_map(fs, &cfg->inode, jblock, pblock);
}

static int journal_read_block(ext4_fs_t *fs, const journal_cfg_t *cfg,
                              uint32_t jblock, void *buf) {
    uint64_t pblock = 0;
    int err = journal_block_phys(fs, cfg, jblock, &pblock);
    if (err != EXT4_OK) return err;
    return dev_read_direct(fs, pblock * (uint64_t)cfg->block_size, buf,
                           cfg->block_size);
}

static int journal_write_block(ext4_fs_t *fs, const journal_cfg_t *cfg,
                               uint32_t jblock, const void *buf) {
    uint64_t pblock = 0;
    int err = journal_block_phys(fs, cfg, jblock, &pblock);
    if (err != EXT4_OK) return err;
    return dev_write_direct(fs, pblock * (uint64_t)cfg->block_size, buf,
                            cfg->block_size);
}

/* Hitung crc32c dengan field 4 byte di zero_off dinolkan sementara. */
static uint32_t journal_csum_zeroed(uint32_t seed, uint8_t *buf,
                                    uint32_t zero_off, uint32_t len) {
    uint8_t saved[4];
    memcpy(saved, buf + zero_off, sizeof(saved));
    memset(buf + zero_off, 0, sizeof(saved));
    uint32_t csum = ext4_crc32c(seed, buf, len);
    memcpy(buf + zero_off, saved, sizeof(saved));
    return csum;
}

static int journal_load_cfg(ext4_fs_t *fs, journal_cfg_t *cfg, uint8_t *buf,
                            bool *dirty) {
    memset(cfg, 0, sizeof(*cfg));
    *dirty = false;

    if (!(fs->sb.s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL))
        return EXT4_ERR_NOT_SUPPORTED;
    if (fs->sb.s_journal_dev != 0 || fs->sb.s_journal_inum == 0)
        return EXT4_ERR_NOT_SUPPORTED;

    uint32_t inum = fs->sb.s_journal_inum;
    if (inum < 1 || inum > fs->sb.s_inodes_count) return EXT4_ERR_CORRUPT;
    int err = ext4_read_inode(fs, inum, &cfg->inode);
    if (err != EXT4_OK) return err;

    cfg->block_size = fs->block_size;
    uint64_t jsize = inode_get_size(&cfg->inode);
    if (jsize < fs->block_size) return EXT4_ERR_CORRUPT;

    err = journal_read_block(fs, cfg, 0, buf);
    if (err != EXT4_OK) return err;

    uint32_t magic = be32(buf);
    uint32_t type = be32(buf + 4);
    if (magic != EXT4_JBD2_MAGIC) return EXT4_ERR_CORRUPT;
    if (type != EXT4_JBD2_SUPERBLOCK_V1 && type != EXT4_JBD2_SUPERBLOCK_V2)
        return EXT4_ERR_CORRUPT;

    uint32_t bs = be32(buf + EXT4_JBD2_SB_BLOCKSIZE);
    uint32_t maxlen = be32(buf + EXT4_JBD2_SB_MAXLEN);
    uint32_t first = be32(buf + EXT4_JBD2_SB_FIRST);
    uint32_t seq = be32(buf + EXT4_JBD2_SB_SEQUENCE);
    uint32_t start = be32(buf + EXT4_JBD2_SB_START);

    if (bs != fs->block_size) return EXT4_ERR_CORRUPT;
    if (maxlen < 2 || first < 1 || first >= maxlen) return EXT4_ERR_CORRUPT;
    if ((uint64_t)maxlen * fs->block_size > jsize) return EXT4_ERR_CORRUPT;
    if (start != 0 && (start < first || start >= maxlen))
        return EXT4_ERR_CORRUPT;

    cfg->maxlen = maxlen;
    cfg->first = first;
    cfg->start_block = start;
    cfg->start_sequence = seq;

    if (type == EXT4_JBD2_SUPERBLOCK_V2) {
        uint32_t fcompat = be32(buf + EXT4_JBD2_SB_FEAT_COMPAT);
        uint32_t fincompat = be32(buf + EXT4_JBD2_SB_FEAT_INCOMPAT);
        uint32_t frocompat = be32(buf + EXT4_JBD2_SB_FEAT_ROCOMPAT);
        uint32_t nrusers = be32(buf + EXT4_JBD2_SB_NR_USERS);

        if (nrusers > 1) return EXT4_ERR_NOT_SUPPORTED;
        /* Checksum v1 (compat) tidak didukung. */
        if (fcompat & EXT4_JBD2_FEATURE_COMPAT_CHECKSUM)
            return EXT4_ERR_NOT_SUPPORTED;
        if (frocompat != 0) return EXT4_ERR_NOT_SUPPORTED;

        uint32_t known = EXT4_JBD2_FEATURE_INCOMPAT_REVOKE |
                         EXT4_JBD2_FEATURE_INCOMPAT_64BIT |
                         EXT4_JBD2_FEATURE_INCOMPAT_CSUM_V2 |
                         EXT4_JBD2_FEATURE_INCOMPAT_CSUM_V3;
        if (fincompat & ~known) return EXT4_ERR_NOT_SUPPORTED;

        bool csum2 = (fincompat & EXT4_JBD2_FEATURE_INCOMPAT_CSUM_V2) != 0;
        bool csum3 = (fincompat & EXT4_JBD2_FEATURE_INCOMPAT_CSUM_V3) != 0;
        if (csum2 && csum3) return EXT4_ERR_NOT_SUPPORTED;

        cfg->is_64bit = (fincompat & EXT4_JBD2_FEATURE_INCOMPAT_64BIT) != 0;
        cfg->has_csum = csum2 || csum3;
        cfg->csum3 = csum3;

        if (cfg->has_csum) {
            if (buf[EXT4_JBD2_SB_CHECKSUM_TYPE] != EXT4_JBD2_CRC32C_CHKSUM)
                return EXT4_ERR_NOT_SUPPORTED;
            uint32_t stored = be32(buf + EXT4_JBD2_SB_CHECKSUM);
            uint32_t calc = journal_csum_zeroed(~0U, buf,
                                                EXT4_JBD2_SB_CHECKSUM,
                                                EXT4_JBD2_SB_SIZE);
            if (stored != calc) return EXT4_ERR_CORRUPT;
        }
    }

    cfg->csum_seed = ext4_crc32c(~0U, buf + EXT4_JBD2_SB_UUID, 16);
    memcpy(cfg->uuid, buf + EXT4_JBD2_SB_UUID, sizeof(cfg->uuid));
    if (type == EXT4_JBD2_SUPERBLOCK_V2) {
        cfg->head_block = be32(buf + EXT4_JBD2_SB_HEAD);
    }
    if (cfg->head_block < first || cfg->head_block >= maxlen) {
        cfg->head_block = first;
    }

    if (cfg->csum3) {
        cfg->tag_bytes = 16;
    } else {
        uint32_t tag = 12;
        if (cfg->has_csum) tag += 2; /* checksum v2 */
        cfg->tag_bytes = cfg->is_64bit ? tag : tag - 4;
    }

    *dirty = (start != 0);
    return EXT4_OK;
}

static int journal_needs_replay(ext4_fs_t *fs, bool *dirty) {
    uint8_t *buf = (uint8_t *)EXT4_WALLOC(fs->block_size);
    if (!buf) return EXT4_ERR_NOMEM;
    journal_cfg_t cfg;
    int err = journal_load_cfg(fs, &cfg, buf, dirty);
    EXT4_WFREE(buf);
    return err;
}

static uint16_t journal_tag_flags(const journal_cfg_t *cfg, const uint8_t *tag) {
    if (cfg->csum3) return (uint16_t)(be32(tag + 4) & 0xFFFFU);
    return (uint16_t)(((uint16_t)tag[6] << 8) | tag[7]);
}

static uint64_t journal_tag_block(const journal_cfg_t *cfg, const uint8_t *tag) {
    uint64_t block = be32(tag);
    if (cfg->is_64bit) block |= ((uint64_t)be32(tag + 8)) << 32;
    return block;
}

static int journal_parse_descriptor(const journal_cfg_t *cfg, uint8_t *block,
                                    uint32_t first_data, uint32_t *next_data,
                                    uint32_t *tag_count,
                                    journal_tag_cb cb, void *ctx) {
    uint32_t limit = cfg->block_size - (cfg->has_csum ? 4U : 0U);
    uint32_t off = 12;
    uint32_t data = first_data;
    uint32_t count = 0;
    bool last = false;

    while (off + cfg->tag_bytes <= limit) {
        const uint8_t *tag = block + off;
        uint16_t flags = journal_tag_flags(cfg, tag);
        uint32_t used = cfg->tag_bytes;

        if (!(flags & EXT4_JBD2_FLAG_SAME_UUID)) used += 16;
        if (off + used > limit) return EXT4_ERR_CORRUPT;

        uint64_t target = journal_tag_block(cfg, tag);
        if (cb) {
            int err = cb(ctx, tag, target, flags, data);
            if (err != EXT4_OK) return err;
        }

        data = journal_wrap(cfg, (uint64_t)data + 1);
        off += used;
        count++;
        if (flags & EXT4_JBD2_FLAG_LAST_TAG) {
            last = true;
            break;
        }
    }

    if (count == 0 || !last) return EXT4_ERR_CORRUPT;
    *next_data = data;
    if (tag_count) *tag_count = count;
    return EXT4_OK;
}

static int journal_scan_txn(ext4_fs_t *fs, journal_cfg_t *cfg, uint8_t *buf,
                            uint32_t start, uint32_t seq, journal_txn_t *out) {
    uint32_t block = start;
    uint32_t visited = 0;
    bool bad = false;

    memset(out, 0, sizeof(*out));
    out->end_block = start;

    for (;;) {
        if (visited >= cfg->maxlen) {
            out->end_block = block;
            return EXT4_OK;
        }

        int err = journal_read_block(fs, cfg, block, buf);
        if (err != EXT4_OK) return err;

        if (be32(buf) != EXT4_JBD2_MAGIC || be32(buf + 8) != seq) {
            out->end_block = block;
            return EXT4_OK;
        }

        uint32_t type = be32(buf + 4);
        visited++;

        if (type == EXT4_JBD2_DESCRIPTOR_BLOCK) {
            if (cfg->has_csum) {
                uint32_t stored = be32(buf + cfg->block_size - 4);
                uint32_t calc = journal_csum_zeroed(cfg->csum_seed, buf,
                                                    cfg->block_size - 4,
                                                    cfg->block_size);
                if (stored != calc) bad = true;
            }
            uint32_t next = journal_wrap(cfg, (uint64_t)block + 1);
            uint32_t tags = 0;
            err = journal_parse_descriptor(cfg, buf, next, &next, &tags,
                                           NULL, NULL);
            if (err != EXT4_OK) {
                /* Ekor tidak lengkap/rusak dianggap akhir log. */
                out->end_block = block;
                return EXT4_OK;
            }
            block = next;
            visited += tags;
            continue;
        }

        if (type == EXT4_JBD2_REVOKE_BLOCK) {
            if (cfg->has_csum) {
                uint32_t stored = be32(buf + cfg->block_size - 4);
                uint32_t calc = journal_csum_zeroed(cfg->csum_seed, buf,
                                                    cfg->block_size - 4,
                                                    cfg->block_size);
                if (stored != calc) bad = true;
            }
            block = journal_wrap(cfg, (uint64_t)block + 1);
            continue;
        }

        if (type == EXT4_JBD2_COMMIT_BLOCK) {
            if (cfg->has_csum) {
                uint32_t stored = be32(buf + 0x10);
                uint32_t calc = journal_csum_zeroed(cfg->csum_seed, buf, 0x10,
                                                    cfg->block_size);
                if (stored != calc) {
                    /* Commit tidak sah: transaksi ini dan sesudahnya diabaikan. */
                    out->end_block = block;
                    return EXT4_OK;
                }
            }
            out->committed = true;
            out->corrupt = bad;
            out->blocks = visited;
            out->end_block = journal_wrap(cfg, (uint64_t)block + 1);
            return EXT4_OK;
        }

        out->end_block = block;
        return EXT4_OK;
    }
}

static int journal_scan_log(ext4_fs_t *fs, journal_cfg_t *cfg, uint8_t *buf,
                            uint32_t *end_transaction, uint32_t *head_block) {
    uint32_t seq = cfg->start_sequence;
    uint32_t block = cfg->start_block;
    uint32_t head = cfg->start_block;
    uint32_t walked = 0;

    for (;;) {
        if (walked >= cfg->maxlen) break;

        journal_txn_t txn;
        int err = journal_scan_txn(fs, cfg, buf, block, seq, &txn);
        if (err != EXT4_OK) return err;
        if (txn.corrupt) return EXT4_ERR_CORRUPT;
        if (!txn.committed) {
            *end_transaction = seq;
            *head_block = block;
            return EXT4_OK;
        }

        walked += txn.blocks;
        block = txn.end_block;
        head = txn.end_block;
        seq++;
    }

    *end_transaction = seq;
    *head_block = head;
    return EXT4_OK;
}

static uint32_t revoke_hash(uint64_t block, uint32_t cap) {
    block ^= block >> 33;
    block *= 0xFF51AFD7ED558CCDULL;
    block ^= block >> 33;
    return (uint32_t)block & (cap - 1);
}

static int revoke_map_grow(revoke_map_t *map) {
    uint32_t newcap = map->cap ? map->cap * 2 : 64;
    revoke_slot_t *slots = (revoke_slot_t *)EXT4_WALLOC(newcap * sizeof(*slots));
    if (!slots) return EXT4_ERR_NOMEM;
    memset(slots, 0, newcap * sizeof(*slots));

    for (uint32_t i = 0; i < map->cap; i++) {
        if (!map->slots[i].used) continue;
        uint32_t j = revoke_hash(map->slots[i].block, newcap);
        while (slots[j].used) j = (j + 1) & (newcap - 1);
        slots[j] = map->slots[i];
    }

    if (map->slots) EXT4_WFREE(map->slots);
    map->slots = slots;
    map->cap = newcap;
    return EXT4_OK;
}

static int revoke_map_add(revoke_map_t *map, uint64_t block, uint32_t seq) {
    if (map->cap == 0 || (map->count + 1) * 4 >= map->cap * 3) {
        int err = revoke_map_grow(map);
        if (err != EXT4_OK) return err;
    }

    uint32_t i = revoke_hash(block, map->cap);
    for (;;) {
        if (!map->slots[i].used) {
            map->slots[i].used = true;
            map->slots[i].block = block;
            map->slots[i].seq = seq;
            map->count++;
            return EXT4_OK;
        }
        if (map->slots[i].block == block) {
            if (tid_gt(seq, map->slots[i].seq)) map->slots[i].seq = seq;
            return EXT4_OK;
        }
        i = (i + 1) & (map->cap - 1);
    }
}

static bool revoke_map_hit(const revoke_map_t *map, uint64_t block, uint32_t seq) {
    if (!map->cap) return false;
    uint32_t i = revoke_hash(block, map->cap);
    for (uint32_t probes = 0; probes < map->cap; probes++) {
        if (!map->slots[i].used) return false;
        if (map->slots[i].block == block)
            return !tid_gt(seq, map->slots[i].seq);
        i = (i + 1) & (map->cap - 1);
    }
    return false;
}

typedef struct {
    journal_cfg_t *cfg;
    revoke_map_t  *map;
} journal_revoke_ctx_t;

static int journal_collect_revoke_block(void *ctx, uint32_t seq, uint8_t *block) {
    journal_revoke_ctx_t *rc = (journal_revoke_ctx_t *)ctx;
    uint32_t limit = rc->cfg->block_size - (rc->cfg->has_csum ? 4U : 0U);
    uint32_t rcount = be32(block + 12);
    if (rcount < 16 || rcount > limit) return EXT4_ERR_CORRUPT;

    uint32_t off = 16;
    uint32_t rec = rc->cfg->is_64bit ? 8U : 4U;
    while (off + rec <= rcount) {
        uint64_t target = rc->cfg->is_64bit ? be64(block + off)
                                            : (uint64_t)be32(block + off);
        int err = revoke_map_add(rc->map, target, seq);
        if (err != EXT4_OK) return err;
        off += rec;
    }
    return EXT4_OK;
}

static int journal_walk_txn(ext4_fs_t *fs, journal_cfg_t *cfg, uint8_t *buf,
                            uint32_t *block_io, uint32_t seq,
                            journal_tag_cb tag_cb, void *tag_ctx,
                            journal_revoke_cb revoke_cb, void *revoke_ctx) {
    uint32_t block = *block_io;
    uint32_t visited = 0;

    for (;;) {
        if (visited >= cfg->maxlen) return EXT4_ERR_CORRUPT;

        int err = journal_read_block(fs, cfg, block, buf);
        if (err != EXT4_OK) return err;
        if (be32(buf) != EXT4_JBD2_MAGIC || be32(buf + 8) != seq)
            return EXT4_ERR_CORRUPT;

        uint32_t type = be32(buf + 4);
        visited++;

        if (type == EXT4_JBD2_DESCRIPTOR_BLOCK) {
            uint32_t next = journal_wrap(cfg, (uint64_t)block + 1);
            uint32_t tags = 0;
            err = journal_parse_descriptor(cfg, buf, next, &next, &tags,
                                           tag_cb, tag_ctx);
            if (err != EXT4_OK) return err;
            visited += tags;
            block = next;
        } else if (type == EXT4_JBD2_REVOKE_BLOCK) {
            if (revoke_cb) {
                err = revoke_cb(revoke_ctx, seq, buf);
                if (err != EXT4_OK) return err;
            }
            block = journal_wrap(cfg, (uint64_t)block + 1);
        } else if (type == EXT4_JBD2_COMMIT_BLOCK) {
            *block_io = journal_wrap(cfg, (uint64_t)block + 1);
            return EXT4_OK;
        } else {
            return EXT4_ERR_CORRUPT;
        }
    }
}

typedef struct {
    ext4_fs_t     *fs;
    journal_cfg_t *cfg;
    uint8_t       *data;
    revoke_map_t  *map;
    uint32_t       seq;
    uint32_t       replayed;
    uint32_t       revoked;
} journal_replay_ctx_t;

static bool journal_tag_csum_ok(const journal_cfg_t *cfg, const uint8_t *tag,
                                const uint8_t *data, uint32_t seq) {
    if (!cfg->has_csum) return true;
    uint8_t seq_be[4];
    wbe32(seq_be, seq);
    uint32_t crc = ext4_crc32c(cfg->csum_seed, seq_be, sizeof(seq_be));
    crc = ext4_crc32c(crc, data, cfg->block_size);
    if (cfg->csum3) return be32(tag + 12) == crc;
    uint16_t stored = (uint16_t)(((uint16_t)tag[4] << 8) | tag[5]);
    return stored == (uint16_t)crc;
}

static int journal_replay_tag(void *ctx, const uint8_t *tag, uint64_t target,
                              uint16_t flags, uint32_t data_block) {
    journal_replay_ctx_t *rc = (journal_replay_ctx_t *)ctx;

    if (target >= total_blocks(rc->fs)) return EXT4_ERR_CORRUPT;
    if (revoke_map_hit(rc->map, target, rc->seq)) {
        rc->revoked++;
        return EXT4_OK;
    }

    int err = journal_read_block(rc->fs, rc->cfg, data_block, rc->data);
    if (err != EXT4_OK) return err;
    if (!journal_tag_csum_ok(rc->cfg, tag, rc->data, rc->seq))
        return EXT4_ERR_CORRUPT;
    if (flags & EXT4_JBD2_FLAG_ESCAPE) wbe32(rc->data, EXT4_JBD2_MAGIC);

    err = dev_write(rc->fs, target * (uint64_t)rc->cfg->block_size,
                    rc->data, rc->cfg->block_size);
    if (err != EXT4_OK) return err;
    rc->replayed++;
    return EXT4_OK;
}

static int journal_mark_clean(ext4_fs_t *fs, journal_cfg_t *cfg, uint8_t *buf,
                              uint32_t end_transaction, uint32_t head_block) {
    int err = journal_read_block(fs, cfg, 0, buf);
    if (err != EXT4_OK) return err;
    if (be32(buf) != EXT4_JBD2_MAGIC) return EXT4_ERR_CORRUPT;

    wbe32(buf + EXT4_JBD2_SB_START, 0);
    wbe32(buf + EXT4_JBD2_SB_SEQUENCE, end_transaction + 1U);
    if (be32(buf + 4) == EXT4_JBD2_SUPERBLOCK_V2) {
        wbe32(buf + EXT4_JBD2_SB_HEAD, head_block);
    }
    if (cfg->has_csum) {
        wbe32(buf + EXT4_JBD2_SB_CHECKSUM, 0);
        uint32_t csum = ext4_crc32c(~0U, buf, EXT4_JBD2_SB_SIZE);
        wbe32(buf + EXT4_JBD2_SB_CHECKSUM, csum);
    }

    err = journal_write_block(fs, cfg, 0, buf);
    if (err != EXT4_OK) return err;
    return dev_flush(fs);
}

static int journal_replay(ext4_fs_t *fs) {
    journal_cfg_t cfg;
    uint8_t *meta = NULL;
    uint8_t *data = NULL;
    revoke_map_t map;
    int err = EXT4_OK;
    bool dirty = false;
    uint32_t end_transaction = 0;
    uint32_t head_block = 0;

    memset(&map, 0, sizeof(map));

    meta = (uint8_t *)EXT4_WALLOC(fs->block_size);
    data = (uint8_t *)EXT4_WALLOC(fs->block_size);
    if (!meta || !data) {
        err = EXT4_ERR_NOMEM;
        goto out;
    }

    err = journal_load_cfg(fs, &cfg, meta, &dirty);
    if (err != EXT4_OK) goto out;
    if (!dirty) goto out;

    err = journal_scan_log(fs, &cfg, meta, &end_transaction, &head_block);
    if (err != EXT4_OK) goto out;

    if (tid_gt(end_transaction, cfg.start_sequence)) {
        journal_revoke_ctx_t rctx;
        rctx.cfg = &cfg;
        rctx.map = &map;

        uint32_t seq = cfg.start_sequence;
        uint32_t block = cfg.start_block;
        while (tid_gt(end_transaction, seq)) {
            err = journal_walk_txn(fs, &cfg, meta, &block, seq, NULL, NULL,
                                   journal_collect_revoke_block, &rctx);
            if (err != EXT4_OK) goto out;
            seq++;
        }

        journal_replay_ctx_t pctx;
        memset(&pctx, 0, sizeof(pctx));
        pctx.fs = fs;
        pctx.cfg = &cfg;
        pctx.data = data;
        pctx.map = &map;

        seq = cfg.start_sequence;
        block = cfg.start_block;
        while (tid_gt(end_transaction, seq)) {
            pctx.seq = seq;
            err = journal_walk_txn(fs, &cfg, meta, &block, seq,
                                   journal_replay_tag, &pctx, NULL, NULL);
            if (err != EXT4_OK) goto out;
            seq++;
        }

        err = dev_flush(fs);
        if (err != EXT4_OK) goto out;
    }

    err = journal_mark_clean(fs, &cfg, meta, end_transaction, head_block);

out:
    if (map.slots) EXT4_WFREE(map.slots);
    if (meta) EXT4_WFREE(meta);
    if (data) EXT4_WFREE(data);
    return err;
}

/* ---------------------------------------------------------- journal writer */

/*
 * Semua penulisan metadata selama satu transaksi ditahan di memori
 * (journal_writer_t). ext4_commit() menulis satu transaksi JBD2
 * (descriptor + data + commit), melakukan checkpoint ke lokasi asli, lalu
 * membersihkan journal superblock. Blok data file memakai dev_write_data()
 * sehingga ditulis langsung (ordered mode) dan tidak memenuhi journal.
 *
 * Urutan commit sengaja dibuat:
 *   1. journal superblock: s_start = awal transaksi (flush)
 *   2. descriptor + data + commit block (flush)
 *   3. checkpoint metadata ke lokasi asli (flush)
 *   4. journal superblock bersih: s_start = 0, sequence + 1 (flush)
 * Crash di antara langkah 2 dan 4 akan di-replay saat mount berikutnya.
 */

typedef struct {
    uint64_t block;
    uint8_t *data;
} jw_block_t;

typedef struct {
    journal_cfg_t cfg;
    bool          failed;
    uint32_t      seq;
    uint32_t      head;
    jw_block_t   *blocks;
    uint32_t      count;
    uint32_t      cap;
    uint8_t      *meta;
    uint8_t      *esc;
} journal_writer_t;

static int jw_commit(ext4_fs_t *fs);

static journal_writer_t *jw_of(ext4_fs_t *fs) {
    return (journal_writer_t *)fs->journal;
}

static jw_block_t *jw_find(journal_writer_t *jw, uint64_t block) {
    for (uint32_t i = 0; i < jw->count; i++) {
        if (jw->blocks[i].block == block) return &jw->blocks[i];
    }
    return NULL;
}

static int jw_reserve(journal_writer_t *jw) {
    if (jw->count < jw->cap) return EXT4_OK;
    uint32_t cap = jw->cap ? jw->cap * 2 : 32;
    jw_block_t *blocks = (jw_block_t *)EXT4_WALLOC(cap * sizeof(*blocks));
    if (!blocks) return EXT4_ERR_NOMEM;
    if (jw->count) memcpy(blocks, jw->blocks, jw->count * sizeof(*blocks));
    if (jw->blocks) EXT4_WFREE(jw->blocks);
    jw->blocks = blocks;
    jw->cap = cap;
    return EXT4_OK;
}

static int jw_buffer_block(ext4_fs_t *fs, journal_writer_t *jw, uint64_t block,
                           const uint8_t *src, uint32_t off, uint32_t len) {
    uint32_t bs = fs->block_size;
    jw_block_t *ent = jw_find(jw, block);
    if (!ent) {
        int err = jw_reserve(jw);
        if (err != EXT4_OK) {
            jw->failed = true;
            return err;
        }
        ent = &jw->blocks[jw->count];
        ent->block = block;
        ent->data = (uint8_t *)EXT4_WALLOC(bs);
        if (!ent->data) {
            jw->failed = true;
            return EXT4_ERR_NOMEM;
        }
        if (off == 0 && len == bs) {
            memcpy(ent->data, src, bs);
        } else {
            err = dev_read_direct(fs, block * (uint64_t)bs, ent->data, bs);
            if (err != EXT4_OK) {
                EXT4_WFREE(ent->data);
                ent->data = NULL;
                jw->failed = true;
                return err;
            }
            memcpy(ent->data + off, src, len);
        }
        jw->count++;
        return EXT4_OK;
    }
    memcpy(ent->data + off, src, len);
    return EXT4_OK;
}

static int jw_read(ext4_blkdev_t *dev, uint64_t off, void *buf, uint32_t len) {
    ext4_fs_t *fs = (ext4_fs_t *)dev->ctx;
    journal_writer_t *jw = jw_of(fs);
    if (!jw || jw->count == 0) {
        return (dev_read_direct(fs, off, buf, len) == EXT4_OK) ? 0 : -1;
    }

    uint8_t *out = (uint8_t *)buf;
    uint32_t bs = fs->block_size;
    while (len) {
        uint64_t block = off / bs;
        uint32_t boff = (uint32_t)(off % bs);
        uint32_t chunk = bs - boff;
        if (chunk > len) chunk = len;

        jw_block_t *ent = jw_find(jw, block);
        if (ent) {
            memcpy(out, ent->data + boff, chunk);
        } else if (dev_read_direct(fs, off, out, chunk) != EXT4_OK) {
            return -1;
        }
        off += chunk;
        out += chunk;
        len -= chunk;
    }
    return 0;
}

static int jw_write(ext4_blkdev_t *dev, uint64_t off, const void *buf, uint32_t len) {
    ext4_fs_t *fs = (ext4_fs_t *)dev->ctx;
    journal_writer_t *jw = jw_of(fs);
    if (!jw) {
        return (dev_write_direct(fs, off, buf, len) == EXT4_OK) ? 0 : -1;
    }
    if (jw->failed) return -1;

    const uint8_t *in = (const uint8_t *)buf;
    uint32_t bs = fs->block_size;
    while (len) {
        uint64_t block = off / bs;
        uint32_t boff = (uint32_t)(off % bs);
        uint32_t chunk = bs - boff;
        if (chunk > len) chunk = len;

        int err = jw_buffer_block(fs, jw, block, in, boff, chunk);
        if (err != EXT4_OK) return -1;
        off += chunk;
        in += chunk;
        len -= chunk;
    }
    return 0;
}

static int jw_flush(ext4_blkdev_t *dev) {
    ext4_fs_t *fs = (ext4_fs_t *)dev->ctx;
    journal_writer_t *jw = jw_of(fs);
    if (!jw) return (dev_flush_direct(fs) == EXT4_OK) ? 0 : -1;
    return (jw_commit(fs) == EXT4_OK) ? 0 : -1;
}

static void jw_drop_blocks(journal_writer_t *jw) {
    for (uint32_t i = 0; i < jw->count; i++) {
        if (jw->blocks[i].data) EXT4_WFREE(jw->blocks[i].data);
        jw->blocks[i].data = NULL;
    }
    jw->count = 0;
}

static int jw_write_super(ext4_fs_t *fs, journal_writer_t *jw,
                          uint32_t start, uint32_t seq, uint32_t head) {
    int err = journal_read_block(fs, &jw->cfg, 0, jw->meta);
    if (err != EXT4_OK) return err;
    if (be32(jw->meta) != EXT4_JBD2_MAGIC) return EXT4_ERR_CORRUPT;

    wbe32(jw->meta + EXT4_JBD2_SB_START, start);
    wbe32(jw->meta + EXT4_JBD2_SB_SEQUENCE, seq);
    if (be32(jw->meta + 4) == EXT4_JBD2_SUPERBLOCK_V2) {
        wbe32(jw->meta + EXT4_JBD2_SB_HEAD, head);
    }
    if (jw->cfg.has_csum) {
        wbe32(jw->meta + EXT4_JBD2_SB_CHECKSUM, 0);
        uint32_t csum = ext4_crc32c(~0U, jw->meta, EXT4_JBD2_SB_SIZE);
        wbe32(jw->meta + EXT4_JBD2_SB_CHECKSUM, csum);
    }

    err = journal_write_block(fs, &jw->cfg, 0, jw->meta);
    if (err != EXT4_OK) return err;
    return dev_flush_direct(fs);
}

static uint32_t jw_tag_csum(const journal_cfg_t *cfg, uint32_t seq,
                            const uint8_t *data) {
    uint8_t seq_be[4];
    wbe32(seq_be, seq);
    uint32_t crc = ext4_crc32c(cfg->csum_seed, seq_be, sizeof(seq_be));
    return ext4_crc32c(crc, data, cfg->block_size);
}

static int jw_commit(ext4_fs_t *fs) {
    journal_writer_t *jw = jw_of(fs);
    if (!jw) return dev_flush_direct(fs);
    if (jw->failed) return EXT4_ERR_IO;
    if (jw->count == 0) return dev_flush_direct(fs);

    uint32_t bs = fs->block_size;
    uint32_t span = jw->cfg.maxlen - jw->cfg.first;
    uint32_t limit = bs - (jw->cfg.has_csum ? 4U : 0U);
    uint32_t tag_bytes = jw->cfg.tag_bytes;
    if (tag_bytes == 0 || limit <= 12U + 16U) return EXT4_ERR_NOT_SUPPORTED;

    uint32_t tags_per_desc = (limit - 12U - 16U) / tag_bytes;
    if (tags_per_desc == 0) return EXT4_ERR_NOT_SUPPORTED;
    uint32_t desc_blocks = (jw->count + tags_per_desc - 1) / tags_per_desc;
    uint64_t needed = (uint64_t)jw->count + desc_blocks + 1U;
    if (needed > span) return EXT4_ERR_NO_SPACE;

    uint32_t seq = jw->seq;
    uint32_t pos = jw->head;
    int err = jw_write_super(fs, jw, pos, seq, pos);
    if (err != EXT4_OK) goto fail;

    uint32_t index = 0;
    while (index < jw->count) {
        uint32_t chunk = jw->count - index;
        if (chunk > tags_per_desc) chunk = tags_per_desc;

        memset(jw->meta, 0, bs);
        wbe32(jw->meta, EXT4_JBD2_MAGIC);
        wbe32(jw->meta + 4, EXT4_JBD2_DESCRIPTOR_BLOCK);
        wbe32(jw->meta + 8, seq);

        uint32_t off = 12;
        for (uint32_t i = 0; i < chunk; i++) {
            jw_block_t *ent = &jw->blocks[index + i];
            uint16_t flags = 0;
            bool escape = be32(ent->data) == EXT4_JBD2_MAGIC;
            const uint8_t *data = ent->data;
            if (escape) {
                memcpy(jw->esc, ent->data, bs);
                wbe32(jw->esc, 0);
                data = jw->esc;
            }
            if (i != 0) flags |= EXT4_JBD2_FLAG_SAME_UUID;
            if (i == chunk - 1) flags |= EXT4_JBD2_FLAG_LAST_TAG;
            if (escape) flags |= EXT4_JBD2_FLAG_ESCAPE;

            uint32_t csum = 0;
            if (jw->cfg.has_csum) csum = jw_tag_csum(&jw->cfg, seq, data);

            uint8_t *tag = jw->meta + off;
            if (jw->cfg.csum3) {
                wbe32(tag, (uint32_t)ent->block);
                wbe32(tag + 4, flags);
                wbe32(tag + 8, (uint32_t)(ent->block >> 32));
                wbe32(tag + 12, csum);
            } else {
                wbe32(tag, (uint32_t)ent->block);
                if (jw->cfg.has_csum) {
                    tag[4] = (uint8_t)(csum >> 8);
                    tag[5] = (uint8_t)csum;
                }
                tag[6] = (uint8_t)(flags >> 8);
                tag[7] = (uint8_t)flags;
                if (jw->cfg.is_64bit) {
                    wbe32(tag + 8, (uint32_t)(ent->block >> 32));
                }
            }
            off += tag_bytes;
            if (i == 0) {
                memcpy(jw->meta + off, jw->cfg.uuid, sizeof(jw->cfg.uuid));
                off += sizeof(jw->cfg.uuid);
            }
        }

        if (jw->cfg.has_csum) {
            wbe32(jw->meta + bs - 4, 0);
            uint32_t csum = ext4_crc32c(jw->cfg.csum_seed, jw->meta, bs);
            wbe32(jw->meta + bs - 4, csum);
        }

        err = journal_write_block(fs, &jw->cfg, pos, jw->meta);
        if (err != EXT4_OK) goto fail;
        pos = journal_wrap(&jw->cfg, (uint64_t)pos + 1);

        for (uint32_t i = 0; i < chunk; i++) {
            jw_block_t *ent = &jw->blocks[index + i];
            const uint8_t *data = ent->data;
            if (be32(ent->data) == EXT4_JBD2_MAGIC) {
                memcpy(jw->esc, ent->data, bs);
                wbe32(jw->esc, 0);
                data = jw->esc;
            }
            err = journal_write_block(fs, &jw->cfg, pos, data);
            if (err != EXT4_OK) goto fail;
            pos = journal_wrap(&jw->cfg, (uint64_t)pos + 1);
        }
        index += chunk;
    }

    memset(jw->meta, 0, bs);
    wbe32(jw->meta, EXT4_JBD2_MAGIC);
    wbe32(jw->meta + 4, EXT4_JBD2_COMMIT_BLOCK);
    wbe32(jw->meta + 8, seq);
    if (jw->cfg.has_csum) {
        jw->meta[12] = EXT4_JBD2_CRC32C_CHKSUM;
        jw->meta[13] = 4;
        wbe32(jw->meta + 0x10, 0);
        uint32_t csum = ext4_crc32c(jw->cfg.csum_seed, jw->meta, bs);
        wbe32(jw->meta + 0x10, csum);
    }
    err = journal_write_block(fs, &jw->cfg, pos, jw->meta);
    if (err != EXT4_OK) goto fail;
    pos = journal_wrap(&jw->cfg, (uint64_t)pos + 1);

    err = dev_flush_direct(fs);
    if (err != EXT4_OK) goto fail;

    for (uint32_t i = 0; i < jw->count; i++) {
        err = dev_write_direct(fs, jw->blocks[i].block * (uint64_t)bs,
                               jw->blocks[i].data, bs);
        if (err != EXT4_OK) goto fail;
    }
    err = dev_flush_direct(fs);
    if (err != EXT4_OK) goto fail;

    err = jw_write_super(fs, jw, 0, seq + 1U, pos);
    if (err != EXT4_OK) goto fail;

    jw_drop_blocks(jw);
    jw->seq = seq + 1U;
    jw->head = pos;
    return EXT4_OK;

fail:
    jw->failed = true;
    return err;
}

static int journal_writer_init(ext4_fs_t *fs) {
    journal_writer_t *jw =
        (journal_writer_t *)EXT4_WALLOC(sizeof(*jw));
    if (!jw) return EXT4_ERR_NOMEM;
    memset(jw, 0, sizeof(*jw));

    uint8_t *tmp = (uint8_t *)EXT4_WALLOC(fs->block_size);
    if (!tmp) {
        EXT4_WFREE(jw);
        return EXT4_ERR_NOMEM;
    }
    bool dirty = false;
    int err = journal_load_cfg(fs, &jw->cfg, tmp, &dirty);
    EXT4_WFREE(tmp);
    if (err != EXT4_OK) {
        EXT4_WFREE(jw);
        return err;
    }
    if (dirty) {
        EXT4_WFREE(jw);
        return EXT4_ERR_CORRUPT;
    }

    jw->meta = (uint8_t *)EXT4_WALLOC(fs->block_size);
    jw->esc = (uint8_t *)EXT4_WALLOC(fs->block_size);
    if (!jw->meta || !jw->esc) {
        if (jw->meta) EXT4_WFREE(jw->meta);
        if (jw->esc) EXT4_WFREE(jw->esc);
        EXT4_WFREE(jw);
        return EXT4_ERR_NOMEM;
    }
    jw->seq = jw->cfg.start_sequence;
    jw->head = jw->cfg.head_block;

    fs->journal = jw;
    fs->dev_orig = fs->dev;
    fs->journal_dev.ctx = fs;
    fs->journal_dev.read = jw_read;
    fs->journal_dev.write = jw_write;
    fs->journal_dev.flush = jw_flush;
    fs->dev = &fs->journal_dev;
    return EXT4_OK;
}

void ext4_journal_shutdown(ext4_fs_t *fs) {
    if (!fs) return;
    journal_writer_t *jw = jw_of(fs);
    if (!jw) return;

    /* Jangan commit sisa transaksi bila sudah ada error tulis: checkpoint
     * metadata yang menunjuk data gagal tulis justru memperburuk keadaan.
     * Biarkan journal kotor agar mount berikutnya/e2fsck yang memulihkan. */
    if (!jw->failed && fs->write_error == EXT4_OK && jw->count != 0) {
        (void)jw_commit(fs);
    }
    jw_drop_blocks(jw);
    if (jw->blocks) EXT4_WFREE(jw->blocks);
    if (jw->meta) EXT4_WFREE(jw->meta);
    if (jw->esc) EXT4_WFREE(jw->esc);
    EXT4_WFREE(jw);

    fs->journal = NULL;
    if (fs->dev_orig) fs->dev = fs->dev_orig;
    fs->dev_orig = NULL;
}

/* --------------------------------------------------------------- mount R/W */

static int rw_feature_gate(const ext4_fs_t *fs) {
    uint32_t incompat = fs->sb.s_feature_incompat;
    uint32_t ro = fs->sb.s_feature_ro_compat;

    if ((incompat & (EXT4_FEATURE_INCOMPAT_META_BG |
                     EXT4_FEATURE_INCOMPAT_MMP |
                     EXT4_FEATURE_INCOMPAT_INLINE_DATA |
                     EXT4_FEATURE_INCOMPAT_ENCRYPT |
                     EXT4_FEATURE_INCOMPAT_CASEFOLD |
                     EXT4_FEATURE_INCOMPAT_JOURNAL_DEV)) ||
        (ro & (EXT4_FEATURE_RO_COMPAT_READONLY |
               EXT4_FEATURE_RO_COMPAT_QUOTA |
               EXT4_FEATURE_RO_COMPAT_BIGALLOC |
               EXT4_FEATURE_RO_COMPAT_PROJECT |
               EXT4_FEATURE_RO_COMPAT_VERITY |
               EXT4_FEATURE_RO_COMPAT_ORPHAN_PRESENT)) ||
        (fs->sb.s_feature_compat & EXT4_FEATURE_COMPAT_SPARSE_SUPER2) ||
        ((ro & EXT4_FEATURE_RO_COMPAT_GDT_CSUM) &&
         !(ro & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM)) ||
        !(incompat & EXT4_FEATURE_INCOMPAT_EXTENTS) ||
        fs->desc_size > 64) {
        return EXT4_ERR_NOT_SUPPORTED;
    }
    return EXT4_OK;
}

int ext4_mount_rw(ext4_fs_t *fs, ext4_blkdev_t *dev) {
    if (!fs || !dev || !dev->write) return EXT4_ERR_READ_ONLY;
    int err = ext4_mount(fs, dev);
    if (err != EXT4_OK) return err;

    err = rw_feature_gate(fs);
    if (err != EXT4_OK) goto fail;

    bool has_journal =
        (fs->sb.s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL) != 0;
    uint32_t incompat = fs->sb.s_feature_incompat;

    if (!has_journal && (incompat & EXT4_FEATURE_INCOMPAT_RECOVER)) {
        err = EXT4_ERR_NOT_SUPPORTED;
        goto fail;
    }

    bool dirty = false;
    if (has_journal) {
        err = journal_needs_replay(fs, &dirty);
        if (err != EXT4_OK) goto fail;
    }

    bool refreshed = false;
    if (dirty || (incompat & EXT4_FEATURE_INCOMPAT_RECOVER)) {
        err = journal_replay(fs);
        if (err != EXT4_OK) goto fail;

        /* Replay dapat menulis blok superblock, jadi muat ulang state. */
        ext4_unmount(fs);
        err = ext4_mount(fs, dev);
        if (err != EXT4_OK) return err;

        err = rw_feature_gate(fs);
        if (err != EXT4_OK) goto fail;

        has_journal =
            (fs->sb.s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL) != 0;
        incompat = fs->sb.s_feature_incompat;
        refreshed = true;
    }

    if (fs->sb.s_state & EXT4_ERROR_FS) {
        err = EXT4_ERR_NOT_SUPPORTED;
        goto fail;
    }
    if (fs->sb.s_last_orphan != 0) {
        err = EXT4_ERR_NOT_SUPPORTED;
        goto fail;
    }

    if (incompat & EXT4_FEATURE_INCOMPAT_RECOVER) {
        incompat &= ~EXT4_FEATURE_INCOMPAT_RECOVER;
        fs->sb.s_feature_incompat = incompat;
        wr32(fs->sb_raw + 0x60, incompat);
        refreshed = true;
    }
    /* Tanpa journal, state tidak bersih berarti perlu fsck; jangan buka R/W.
     * Dengan journal, replay di atas sudah menangani pemulihan. */
    if (!(fs->sb.s_state & EXT4_VALID_FS) && !has_journal) {
        err = EXT4_ERR_NOT_SUPPORTED;
        goto fail;
    }
    if (refreshed) {
        superblock_fill_csum(fs);
        err = dev_write(fs, EXT4_SUPER_OFFSET, fs->sb_raw, EXT4_SUPER_SIZE);
        if (err != EXT4_OK) goto fail;
        err = dev_flush(fs);
        if (err != EXT4_OK) goto fail;
    }

    bool clean = false;
    err = journal_is_clean(fs, &clean);
    if (err != EXT4_OK) goto fail;
    if (!clean) {
        err = EXT4_ERR_NOT_SUPPORTED;
        goto fail;
    }

    if (fs->groups_count == 0 || (fs->groups[0].bg_flags & EXT4_BG_BLOCK_UNINIT)) {
        err = EXT4_ERR_NOT_SUPPORTED;
        goto fail;
    }

    fs->block_bitmaps = (uint8_t **)EXT4_WALLOC(fs->groups_count * sizeof(uint8_t *));
    fs->inode_bitmaps = (uint8_t **)EXT4_WALLOC(fs->groups_count * sizeof(uint8_t *));
    fs->dirty_block_bitmaps = (uint8_t *)EXT4_WALLOC(fs->groups_count);
    fs->dirty_inode_bitmaps = (uint8_t *)EXT4_WALLOC(fs->groups_count);
    if (!fs->block_bitmaps || !fs->inode_bitmaps ||
        !fs->dirty_block_bitmaps || !fs->dirty_inode_bitmaps) {
        err = EXT4_ERR_NOMEM;
        goto fail;
    }
    memset(fs->block_bitmaps, 0, fs->groups_count * sizeof(uint8_t *));
    memset(fs->inode_bitmaps, 0, fs->groups_count * sizeof(uint8_t *));
    memset(fs->dirty_block_bitmaps, 0, fs->groups_count);
    memset(fs->dirty_inode_bitmaps, 0, fs->groups_count);

    /* Journal bersih: mulai writer. Semua metadata sejak titik ini ditahan
     * di memori sampai ext4_commit() menulis transaksi JBD2. Filesystem
     * tanpa journal tetap memakai penulisan langsung. */
    if (has_journal) {
        err = journal_writer_init(fs);
        if (err != EXT4_OK) goto fail;
    }

    fs->writable = true;

    /* Tandai volume sedang di-mount R/W: VALID_FS harus clear selama mount.
     * ext4_unmount() akan menulis VALID_FS (atau ERROR_FS bila ada error). */
    err = ext4_set_state(fs, 0);
    if (err != EXT4_OK) goto fail;
    return EXT4_OK;

fail:
    ext4_unmount(fs);
    return err;
}

/* ------------------------------------------------------------ superblock IO */

int ext4_set_state(ext4_fs_t *fs, uint16_t state) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;
    fs->sb.s_state = state;
    wr16(fs->sb_raw + 0x3A, state);
    superblock_fill_csum(fs);
    /* State harus langsung durable (mis. s_state=0 saat mount R/W) dan tidak
     * boleh ikut tertahan di transaksi journal yang belum di-commit. */
    int err = dev_write_direct(fs, EXT4_SUPER_OFFSET, fs->sb_raw, EXT4_SUPER_SIZE);
    if (err != EXT4_OK) {
        fs->write_error = err;
        return err;
    }
    err = dev_flush_direct(fs);
    if (err != EXT4_OK) fs->write_error = err;
    return err;
}

/* ------------------------------------------------------------ bitmap cache */

static bool group_has_super(const ext4_fs_t *fs, uint32_t group) {
    if (!(fs->sb.s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER)) return true;
    if (group == 0 || group == 1) return true;
    for (uint32_t base = 3; base <= 7; base += 2) {
        uint64_t v = base;
        while (v < group) v *= base;
        if (v == group) return true;
    }
    return false;
}

static bool range_hits(uint64_t start, uint64_t count, uint64_t lo, uint64_t hi) {
    if (count == 0) return false;
    return start < hi && (start + count) > lo;
}

static bool is_metadata_block(const ext4_fs_t *fs, uint64_t block) {
    uint64_t total = total_blocks(fs);
    if (block < fs->sb.s_first_data_block || block >= total) return true;

    uint32_t gdt_blocks = (uint32_t)(((uint64_t)fs->groups_count * fs->desc_size +
                                      fs->block_size - 1) / fs->block_size);
    uint32_t itable_blocks = (uint32_t)(((uint64_t)fs->sb.s_inodes_per_group * fs->inode_size +
                                         fs->block_size - 1) / fs->block_size);

    for (uint32_t g = 0; g < fs->groups_count; g++) {
        uint64_t base = (uint64_t)fs->sb.s_first_data_block + (uint64_t)g * fs->sb.s_blocks_per_group;
        if (group_has_super(fs, g)) {
            uint64_t count = 1 + gdt_blocks + fs->sb.s_reserved_gdt_blocks;
            if (range_hits(base, count, block, block + 1)) return true;
        }
        const ext4_group_desc_t *gd = &fs->groups[g];
        if (gd_block_bitmap(gd, fs->is_64bit) == block) return true;
        if (gd_inode_bitmap(gd, fs->is_64bit) == block) return true;
        uint64_t itable = gd_inode_table(gd, fs->is_64bit);
        if (range_hits(itable, itable_blocks, block, block + 1)) return true;
    }
    return false;
}

static int init_block_bitmap(ext4_fs_t *fs, uint32_t group, uint8_t **out) {
    if (group == 0) return EXT4_ERR_NOT_SUPPORTED;

    uint8_t *bm = (uint8_t *)EXT4_WALLOC(fs->block_size);
    if (!bm) return EXT4_ERR_NOMEM;
    memset(bm, 0, fs->block_size);

    uint64_t base = (uint64_t)fs->sb.s_first_data_block + (uint64_t)group * fs->sb.s_blocks_per_group;
    uint64_t total = total_blocks(fs);
    uint32_t free_count = 0;

    for (uint32_t i = 0; i < fs->sb.s_blocks_per_group; i++) {
        uint64_t block = base + i;
        bool used = (block >= total) || is_metadata_block(fs, block);
        if (used) {
            bm[i >> 3] |= (uint8_t)(1U << (i & 7));
        } else {
            free_count++;
        }
    }

    ext4_group_desc_t *gd = &fs->groups[group];
    uint32_t old_free = gd_free_blocks(gd, fs->is_64bit);
    gd_set_free_blocks(gd, free_count, fs->is_64bit);
    sb_set_free_blocks(fs, sb_get_free_blocks(fs) + free_count - old_free);
    gd->bg_flags &= (uint16_t)~EXT4_BG_BLOCK_UNINIT;
    fs->dirty_block_bitmaps[group] = 1;
    fs->block_bitmaps[group] = bm;
    *out = bm;
    return EXT4_OK;
}

static int load_block_bitmap(ext4_fs_t *fs, uint32_t group, uint8_t **out) {
    if (group >= fs->groups_count) return EXT4_ERR_INVAL;
    if (fs->block_bitmaps[group]) {
        *out = fs->block_bitmaps[group];
        return EXT4_OK;
    }
    ext4_group_desc_t *gd = &fs->groups[group];
    if (gd->bg_flags & EXT4_BG_BLOCK_UNINIT) {
        return init_block_bitmap(fs, group, out);
    }
    uint8_t *bm = (uint8_t *)EXT4_WALLOC(fs->block_size);
    if (!bm) return EXT4_ERR_NOMEM;
    int err = dev_read(fs, gd_block_bitmap(gd, fs->is_64bit) * fs->block_size, bm, fs->block_size);
    if (err != EXT4_OK) {
        EXT4_WFREE(bm);
        return err;
    }
    fs->block_bitmaps[group] = bm;
    *out = bm;
    return EXT4_OK;
}

static int init_inode_bitmap(ext4_fs_t *fs, uint32_t group, uint8_t **out) {
    ext4_group_desc_t *gd = &fs->groups[group];
    uint8_t *bm = (uint8_t *)EXT4_WALLOC(fs->block_size);
    if (!bm) return EXT4_ERR_NOMEM;
    memset(bm, 0, fs->block_size);

    uint32_t itable_blocks = (uint32_t)(((uint64_t)fs->sb.s_inodes_per_group * fs->inode_size +
                                         fs->block_size - 1) / fs->block_size);
    uint8_t *zero = (uint8_t *)EXT4_WALLOC(fs->block_size);
    if (!zero) {
        EXT4_WFREE(bm);
        return EXT4_ERR_NOMEM;
    }
    memset(zero, 0, fs->block_size);

    uint64_t itable = gd_inode_table(gd, fs->is_64bit);
    for (uint32_t i = 0; i < itable_blocks; i++) {
        int err = dev_write(fs, (itable + i) * fs->block_size, zero, fs->block_size);
        if (err != EXT4_OK) {
            EXT4_WFREE(zero);
            EXT4_WFREE(bm);
            return err;
        }
    }
    EXT4_WFREE(zero);

    uint32_t start_ino = group * fs->sb.s_inodes_per_group + 1;
    uint32_t end_ino = start_ino + fs->sb.s_inodes_per_group - 1;
    if (end_ino > fs->sb.s_inodes_count) end_ino = fs->sb.s_inodes_count;
    uint32_t free_count = 0;

    for (uint32_t index = 0; index < fs->sb.s_inodes_per_group; index++) {
        uint32_t ino = start_ino + index;
        bool used = (ino > fs->sb.s_inodes_count) || (ino < fs->sb.s_first_ino);
        if (used) {
            bm[index >> 3] |= (uint8_t)(1U << (index & 7));
        } else {
            free_count++;
        }
    }

    uint32_t old_free = gd_free_inodes(gd, fs->is_64bit);
    gd_set_free_inodes(gd, free_count, fs->is_64bit);
    fs->sb.s_free_inodes_count += free_count - old_free;
    gd->bg_flags &= (uint16_t)~EXT4_BG_INODE_UNINIT;
    gd_set_itable_unused(gd, 0, fs->is_64bit);
    fs->dirty_inode_bitmaps[group] = 1;
    fs->inode_bitmaps[group] = bm;
    *out = bm;
    return EXT4_OK;
}

static int load_inode_bitmap(ext4_fs_t *fs, uint32_t group, uint8_t **out) {
    if (group >= fs->groups_count) return EXT4_ERR_INVAL;
    if (fs->inode_bitmaps[group]) {
        *out = fs->inode_bitmaps[group];
        return EXT4_OK;
    }
    ext4_group_desc_t *gd = &fs->groups[group];
    if (gd->bg_flags & EXT4_BG_INODE_UNINIT) {
        return init_inode_bitmap(fs, group, out);
    }
    uint8_t *bm = (uint8_t *)EXT4_WALLOC(fs->block_size);
    if (!bm) return EXT4_ERR_NOMEM;
    int err = dev_read(fs, gd_inode_bitmap(gd, fs->is_64bit) * fs->block_size, bm, fs->block_size);
    if (err != EXT4_OK) {
        EXT4_WFREE(bm);
        return err;
    }
    fs->inode_bitmaps[group] = bm;
    *out = bm;
    return EXT4_OK;
}

/* ------------------------------------------------------ alloc/free blocks */

int ext4_alloc_block(ext4_fs_t *fs, uint64_t *out_block) {
    if (!fs || !fs->writable || !out_block) return EXT4_ERR_READ_ONLY;
    uint64_t total = total_blocks(fs);
    uint32_t bpg = fs->sb.s_blocks_per_group;

    for (uint32_t n = 0; n < fs->groups_count; n++) {
        uint32_t g = (fs->last_alloc_group + n) % fs->groups_count;
        ext4_group_desc_t *gd = &fs->groups[g];
        if (gd_free_blocks(gd, fs->is_64bit) == 0) continue;

        uint8_t *bm = NULL;
        int err = load_block_bitmap(fs, g, &bm);
        if (err != EXT4_OK) return err;

        uint64_t base = (uint64_t)fs->sb.s_first_data_block + (uint64_t)g * bpg;
        for (uint32_t i = 0; i < bpg; i++) {
            uint64_t block = base + i;
            if (block >= total) break;
            uint8_t mask = (uint8_t)(1U << (i & 7));
            if (!(bm[i >> 3] & mask)) {
                bm[i >> 3] |= mask;
                fs->dirty_block_bitmaps[g] = 1;
                gd_set_free_blocks(gd, gd_free_blocks(gd, fs->is_64bit) - 1, fs->is_64bit);
                sb_set_free_blocks(fs, sb_get_free_blocks(fs) - 1);
                fs->last_alloc_group = g;
                *out_block = block;
                return EXT4_OK;
            }
        }
        /* Counter usang: hitung ulang dari bitmap. */
        uint32_t free_count = 0;
        for (uint32_t i = 0; i < bpg && base + i < total; i++) {
            if (!(bm[i >> 3] & (1U << (i & 7)))) free_count++;
        }
        uint32_t old_free = gd_free_blocks(gd, fs->is_64bit);
        gd_set_free_blocks(gd, free_count, fs->is_64bit);
        sb_set_free_blocks(fs, sb_get_free_blocks(fs) + free_count - old_free);
    }
    return EXT4_ERR_NO_SPACE;
}

int ext4_free_block(ext4_fs_t *fs, uint64_t block) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;
    uint64_t total = total_blocks(fs);
    if (block < fs->sb.s_first_data_block || block >= total) return EXT4_ERR_INVAL;

    uint32_t bpg = fs->sb.s_blocks_per_group;
    uint32_t group = (uint32_t)((block - fs->sb.s_first_data_block) / bpg);
    uint32_t index = (uint32_t)((block - fs->sb.s_first_data_block) % bpg);
    if (group >= fs->groups_count) return EXT4_ERR_INVAL;

    uint8_t *bm = NULL;
    int err = load_block_bitmap(fs, group, &bm);
    if (err != EXT4_OK) return err;

    uint8_t mask = (uint8_t)(1U << (index & 7));
    if (!(bm[index >> 3] & mask)) return EXT4_ERR_CORRUPT;

    bm[index >> 3] &= (uint8_t)~mask;
    fs->dirty_block_bitmaps[group] = 1;
    ext4_group_desc_t *gd = &fs->groups[group];
    gd_set_free_blocks(gd, gd_free_blocks(gd, fs->is_64bit) + 1, fs->is_64bit);
    sb_set_free_blocks(fs, sb_get_free_blocks(fs) + 1);
    return EXT4_OK;
}

int ext4_alloc_inode(ext4_fs_t *fs, uint32_t *out_ino) {
    if (!fs || !fs->writable || !out_ino) return EXT4_ERR_READ_ONLY;
    uint32_t ipg = fs->sb.s_inodes_per_group;

    for (uint32_t g = 0; g < fs->groups_count; g++) {
        ext4_group_desc_t *gd = &fs->groups[g];
        if (gd_free_inodes(gd, fs->is_64bit) == 0) continue;

        uint8_t *bm = NULL;
        int err = load_inode_bitmap(fs, g, &bm);
        if (err != EXT4_OK) return err;

        uint32_t start_ino = g * ipg + 1;
        for (uint32_t index = 0; index < ipg; index++) {
            uint32_t ino = start_ino + index;
            if (ino > fs->sb.s_inodes_count) break;
            if (ino < fs->sb.s_first_ino) continue;
            uint8_t mask = (uint8_t)(1U << (index & 7));
            if (!(bm[index >> 3] & mask)) {
                bm[index >> 3] |= mask;
                fs->dirty_inode_bitmaps[g] = 1;
                gd_set_free_inodes(gd, gd_free_inodes(gd, fs->is_64bit) - 1, fs->is_64bit);
                fs->sb.s_free_inodes_count--;
                *out_ino = ino;
                return EXT4_OK;
            }
        }
    }
    return EXT4_ERR_NO_SPACE;
}

int ext4_free_inode(ext4_fs_t *fs, uint32_t ino) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;
    if (ino < 1 || ino > fs->sb.s_inodes_count) return EXT4_ERR_INVAL;

    uint32_t ipg = fs->sb.s_inodes_per_group;
    uint32_t group = (ino - 1) / ipg;
    uint32_t index = (ino - 1) % ipg;
    if (group >= fs->groups_count) return EXT4_ERR_INVAL;

    uint8_t *bm = NULL;
    int err = load_inode_bitmap(fs, group, &bm);
    if (err != EXT4_OK) return err;

    uint8_t mask = (uint8_t)(1U << (index & 7));
    if (!(bm[index >> 3] & mask)) return EXT4_ERR_CORRUPT;

    bm[index >> 3] &= (uint8_t)~mask;
    fs->dirty_inode_bitmaps[group] = 1;
    ext4_group_desc_t *gd = &fs->groups[group];
    gd_set_free_inodes(gd, gd_free_inodes(gd, fs->is_64bit) + 1, fs->is_64bit);
    fs->sb.s_free_inodes_count++;

    uint64_t itable = gd_inode_table(gd, fs->is_64bit);
    uint64_t offset = itable * fs->block_size + (uint64_t)index * fs->inode_size;
    uint8_t *zero = (uint8_t *)EXT4_WALLOC(fs->inode_size);
    if (!zero) return EXT4_ERR_NOMEM;
    memset(zero, 0, fs->inode_size);
    err = dev_write(fs, offset, zero, fs->inode_size);
    EXT4_WFREE(zero);
    return err;
}

/* ------------------------------------------------------------- inode R/W */

static int inode_location(ext4_fs_t *fs, uint32_t ino, uint64_t *offset) {
    if (ino < 1 || ino > fs->sb.s_inodes_count) return EXT4_ERR_INVAL;
    uint32_t group = (ino - 1) / fs->sb.s_inodes_per_group;
    uint32_t index = (ino - 1) % fs->sb.s_inodes_per_group;
    if (group >= fs->groups_count) return EXT4_ERR_CORRUPT;
    uint64_t itable = gd_inode_table(&fs->groups[group], fs->is_64bit);
    *offset = itable * fs->block_size + (uint64_t)index * fs->inode_size;
    return EXT4_OK;
}

static int read_inode_raw(ext4_fs_t *fs, uint32_t ino, uint8_t *raw) {
    uint64_t offset = 0;
    int err = inode_location(fs, ino, &offset);
    if (err != EXT4_OK) return err;
    return dev_read(fs, offset, raw, fs->inode_size);
}

static int write_inode_raw(ext4_fs_t *fs, uint32_t ino, uint8_t *raw) {
    uint64_t offset = 0;
    int err = inode_location(fs, ino, &offset);
    if (err != EXT4_OK) return err;
    inode_fill_csum(fs, ino, raw);
    return dev_write(fs, offset, raw, fs->inode_size);
}

int ext4_write_inode(ext4_fs_t *fs, uint32_t ino, const ext4_inode_t *inode) {
    if (!fs || !fs->writable || !inode) return EXT4_ERR_READ_ONLY;
    uint8_t *raw = (uint8_t *)EXT4_WALLOC(fs->inode_size);
    if (!raw) return EXT4_ERR_NOMEM;
    int err = read_inode_raw(fs, ino, raw);
    if (err != EXT4_OK) {
        memset(raw, 0, fs->inode_size);
    }
    uint32_t copy = (fs->inode_size < sizeof(ext4_inode_t)) ? fs->inode_size : (uint32_t)sizeof(ext4_inode_t);
    memcpy(raw, inode, copy);
    err = write_inode_raw(fs, ino, raw);
    EXT4_WFREE(raw);
    return err;
}

static int write_new_inode(ext4_fs_t *fs, uint32_t ino, const ext4_inode_t *inode) {
    uint8_t *raw = (uint8_t *)EXT4_WALLOC(fs->inode_size);
    if (!raw) return EXT4_ERR_NOMEM;
    memset(raw, 0, fs->inode_size);
    uint32_t copy = (fs->inode_size < sizeof(ext4_inode_t)) ? fs->inode_size : (uint32_t)sizeof(ext4_inode_t);
    memcpy(raw, inode, copy);
    int err = write_inode_raw(fs, ino, raw);
    EXT4_WFREE(raw);
    return err;
}

/* ---------------------------------------------------------------- commit */

int ext4_commit(ext4_fs_t *fs) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;
    if (!fs->gdt_raw || !fs->sb_raw) return EXT4_ERR_INVAL;
    if (fs->write_error != EXT4_OK) return fs->write_error;

    bool bitmaps_dirty = false;
    for (uint32_t g = 0; g < fs->groups_count; g++) {
        if (fs->dirty_block_bitmaps[g] || fs->dirty_inode_bitmaps[g]) {
            bitmaps_dirty = true;
            break;
        }
    }
    journal_writer_t *jw = jw_of(fs);
    if (!bitmaps_dirty && !fs->sb_dirty && (!jw || jw->count == 0)) {
        /* Tidak ada metadata tertunda. Tetap flush agar pemanggil
         * ext4_flush() mendapat jaminan data sudah durable. */
        return dev_flush(fs);
    }

    int err = EXT4_OK;

    /* 1. Bitmap blok dan inode. */
    for (uint32_t g = 0; g < fs->groups_count; g++) {
        ext4_group_desc_t *gd = &fs->groups[g];
        if (fs->dirty_block_bitmaps[g] && fs->block_bitmaps[g]) {
            err = dev_write(fs, gd_block_bitmap(gd, fs->is_64bit) * fs->block_size,
                            fs->block_bitmaps[g], fs->block_size);
            if (err != EXT4_OK) goto fail;
        }
        if (fs->dirty_inode_bitmaps[g] && fs->inode_bitmaps[g]) {
            err = dev_write(fs, gd_inode_bitmap(gd, fs->is_64bit) * fs->block_size,
                            fs->inode_bitmaps[g], fs->block_size);
            if (err != EXT4_OK) goto fail;
        }
    }

    /* 2. Recompute bg_itable_unused untuk grup yang bitmap inode-nya berubah. */
    for (uint32_t g = 0; g < fs->groups_count; g++) {
        if (!fs->dirty_inode_bitmaps[g] || !fs->inode_bitmaps[g]) continue;
        uint32_t start_ino = g * fs->sb.s_inodes_per_group + 1;
        uint32_t valid = fs->sb.s_inodes_per_group;
        if (start_ino + valid - 1 > fs->sb.s_inodes_count) {
            valid = fs->sb.s_inodes_count - start_ino + 1;
        }
        uint32_t unused = 0;
        for (uint32_t i = valid; i > 0; i--) {
            uint32_t index = i - 1;
            if (fs->inode_bitmaps[g][index >> 3] & (1U << (index & 7))) break;
            unused++;
        }
        gd_set_itable_unused(&fs->groups[g], unused, fs->is_64bit);
    }

    /* 3. Group descriptor table + checksum. */
    for (uint32_t g = 0; g < fs->groups_count; g++) {
        ext4_group_desc_t *gd = &fs->groups[g];
        uint8_t *raw = fs->gdt_raw + (uint64_t)g * fs->desc_size;

        wr16(raw + 0x0C, (uint16_t)gd_free_blocks(gd, fs->is_64bit));
        wr16(raw + 0x0E, (uint16_t)gd_free_inodes(gd, fs->is_64bit));
        wr16(raw + 0x10, (uint16_t)gd_used_dirs(gd, fs->is_64bit));
        wr16(raw + 0x12, gd->bg_flags);
        wr16(raw + 0x1C, (uint16_t)gd_itable_unused(gd, fs->is_64bit));

        if (fs->desc_size >= 64) {
            wr16(raw + 0x2C, (uint16_t)(gd_free_blocks(gd, fs->is_64bit) >> 16));
            wr16(raw + 0x2E, (uint16_t)(gd_free_inodes(gd, fs->is_64bit) >> 16));
            wr16(raw + 0x30, (uint16_t)(gd_used_dirs(gd, fs->is_64bit) >> 16));
            wr16(raw + 0x32, (uint16_t)(gd_itable_unused(gd, fs->is_64bit) >> 16));
        }

        if (fs->has_metadata_csum) {
            if (fs->dirty_block_bitmaps[g] && fs->block_bitmaps[g]) {
                uint32_t nbytes = fs->sb.s_blocks_per_group / 8;
                uint32_t csum = ext4_crc32c(fs->csum_seed, fs->block_bitmaps[g], nbytes);
                wr16(raw + 0x18, (uint16_t)csum);
                if (fs->desc_size >= 64) wr16(raw + 0x38, (uint16_t)(csum >> 16));
            }
            if (fs->dirty_inode_bitmaps[g] && fs->inode_bitmaps[g]) {
                uint32_t nbytes = fs->sb.s_inodes_per_group / 8;
                uint32_t csum = ext4_crc32c(fs->csum_seed, fs->inode_bitmaps[g], nbytes);
                wr16(raw + 0x1A, (uint16_t)csum);
                if (fs->desc_size >= 64) wr16(raw + 0x3A, (uint16_t)(csum >> 16));
            }
        }

        wr16(raw + 0x1E, 0);
        uint16_t csum = group_desc_csum(fs, g, raw);
        wr16(raw + 0x1E, csum);
        gd->bg_checksum = csum;
    }

    uint32_t gdt_bytes = fs->groups_count * fs->desc_size;
    err = dev_write(fs, fs->gdt_block * fs->block_size, fs->gdt_raw, gdt_bytes);
    if (err != EXT4_OK) goto fail;

    /* 4. Superblock (terakhir, setelah counter dan GDT konsisten). */
    wr32(fs->sb_raw + 0x0C, fs->sb.s_free_blocks_count_lo);
    wr32(fs->sb_raw + 0x10, fs->sb.s_free_inodes_count);
    wr16(fs->sb_raw + 0x3A, fs->sb.s_state);
    wr32(fs->sb_raw + 0x30, ext4_now_unix());
    if (fs->is_64bit) {
        wr32(fs->sb_raw + 0x158, fs->sb.s_free_blocks_count_hi);
    }
    superblock_fill_csum(fs);

    err = dev_write(fs, EXT4_SUPER_OFFSET, fs->sb_raw, EXT4_SUPER_SIZE);
    if (err != EXT4_OK) goto fail;

    /* Jangan hapus dirty flag sebelum transaksi journal benar-benar
     * ter-commit dan ter-checkpoint. Bila flush gagal, writer menolak
     * penulisan berikutnya dan unmount menandai ERROR_FS. */
    err = dev_flush(fs);
    if (err != EXT4_OK) goto fail;

    memset(fs->dirty_block_bitmaps, 0, fs->groups_count);
    memset(fs->dirty_inode_bitmaps, 0, fs->groups_count);
    fs->sb_dirty = false;
    return EXT4_OK;

fail:
    fs->write_error = err;
    return err;
}

int ext4_flush(ext4_fs_t *fs) {
    return ext4_commit(fs);
}

/* --------------------------------------------------------------- extents */

typedef struct {
    uint32_t logical;
    uint32_t length;
    uint64_t physical;
    bool     unwritten;
} extent_rec_t;

typedef struct {
    extent_rec_t *items;
    uint32_t      count;
    uint32_t      capacity;
} extent_list_t;

typedef struct {
    uint32_t logical;
    uint64_t leaf;
} extent_idx_t;

static void extent_list_init(extent_list_t *list) {
    memset(list, 0, sizeof(*list));
}

static void extent_list_free(extent_list_t *list) {
    if (list->items) EXT4_WFREE(list->items);
    memset(list, 0, sizeof(*list));
}

static int extent_list_reserve(extent_list_t *list, uint32_t need) {
    if (need <= list->capacity) return EXT4_OK;
    uint32_t cap = list->capacity ? list->capacity * 2 : 8;
    while (cap < need) cap *= 2;
    extent_rec_t *items = (extent_rec_t *)EXT4_WALLOC((size_t)cap * sizeof(extent_rec_t));
    if (!items) return EXT4_ERR_NOMEM;
    if (list->items) {
        memcpy(items, list->items, (size_t)list->count * sizeof(extent_rec_t));
        EXT4_WFREE(list->items);
    }
    list->items = items;
    list->capacity = cap;
    return EXT4_OK;
}

static int extent_list_append(extent_list_t *list, const extent_rec_t *rec) {
    int err = extent_list_reserve(list, list->count + 1);
    if (err != EXT4_OK) return err;
    list->items[list->count++] = *rec;
    return EXT4_OK;
}

static int extent_list_find(const extent_list_t *list, uint32_t logical) {
    for (uint32_t i = 0; i < list->count; i++) {
        const extent_rec_t *e = &list->items[i];
        if (logical >= e->logical && logical < e->logical + e->length) return (int)i;
    }
    return -1;
}

static int extent_list_insert(extent_list_t *list, extent_rec_t rec) {
    if (rec.length == 0) return EXT4_ERR_INVAL;

    uint32_t pos = 0;
    while (pos < list->count && list->items[pos].logical < rec.logical) pos++;

    if (pos > 0) {
        extent_rec_t *prev = &list->items[pos - 1];
        if (rec.logical < prev->logical + prev->length) return EXT4_ERR_CORRUPT;
    }
    if (pos < list->count) {
        extent_rec_t *next = &list->items[pos];
        if (next->logical < rec.logical + rec.length) return EXT4_ERR_CORRUPT;
    }

    int err = extent_list_reserve(list, list->count + 1);
    if (err != EXT4_OK) return err;
    if (pos < list->count) {
        memmove(&list->items[pos + 1], &list->items[pos],
                (size_t)(list->count - pos) * sizeof(extent_rec_t));
    }
    list->items[pos] = rec;
    list->count++;

    /* Gabungkan dengan tetangga jika berurutan dan fisik bersambung. */
    if (pos > 0) {
        extent_rec_t *prev = &list->items[pos - 1];
        extent_rec_t *cur = &list->items[pos];
        if (prev->logical + prev->length == cur->logical &&
            prev->physical + prev->length == cur->physical &&
            prev->unwritten == cur->unwritten &&
            prev->length + cur->length <= 32768) {
            prev->length += cur->length;
            memmove(cur, cur + 1, (size_t)(list->count - pos - 1) * sizeof(extent_rec_t));
            list->count--;
            pos--;
        }
    }
    if (pos + 1 < list->count) {
        extent_rec_t *cur = &list->items[pos];
        extent_rec_t *next = &list->items[pos + 1];
        if (cur->logical + cur->length == next->logical &&
            cur->physical + cur->length == next->physical &&
            cur->unwritten == next->unwritten &&
            cur->length + next->length <= 32768) {
            cur->length += next->length;
            memmove(next, next + 1, (size_t)(list->count - pos - 2) * sizeof(extent_rec_t));
            list->count--;
        }
    }
    return EXT4_OK;
}

static int collect_extent_node(ext4_fs_t *fs, const uint8_t *node, extent_list_t *list,
                               uint32_t depth_guard) {
    if (depth_guard > 5) return EXT4_ERR_CORRUPT;
    uint16_t magic = rd16(node);
    uint16_t entries = rd16(node + 2);
    uint16_t max_entries = rd16(node + 4);
    uint16_t depth = rd16(node + 6);
    if (magic != EXT4_EXT_MAGIC || entries > max_entries || depth > 5) return EXT4_ERR_CORRUPT;
    if (12 + (uint32_t)entries * 12 > fs->block_size) return EXT4_ERR_CORRUPT;

    if (depth == 0) {
        for (uint16_t i = 0; i < entries; i++) {
            const uint8_t *p = node + 12 + (uint32_t)i * 12;
            uint32_t logical = rd32(p);
            uint16_t raw_len = rd16(p + 4);
            bool unwritten = raw_len > 32768;
            uint32_t len = unwritten ? (uint32_t)(raw_len - 32768) : raw_len;
            if (len == 0) return EXT4_ERR_CORRUPT;
            extent_rec_t rec;
            rec.logical = logical;
            rec.length = len;
            rec.physical = ((uint64_t)rd16(p + 6) << 32) | rd32(p + 8);
            rec.unwritten = unwritten;
            int err = extent_list_append(list, &rec);
            if (err != EXT4_OK) return err;
        }
        return EXT4_OK;
    }

    uint8_t *child = (uint8_t *)EXT4_WALLOC(fs->block_size);
    if (!child) return EXT4_ERR_NOMEM;
    for (uint16_t i = 0; i < entries; i++) {
        const uint8_t *p = node + 12 + (uint32_t)i * 12;
        uint64_t leaf = ((uint64_t)rd16(p + 8) << 32) | rd32(p + 4);
        int err = dev_read(fs, leaf * fs->block_size, child, fs->block_size);
        if (err == EXT4_OK) {
            err = collect_extent_node(fs, child, list, depth_guard + 1);
        }
        if (err != EXT4_OK) {
            EXT4_WFREE(child);
            return err;
        }
    }
    EXT4_WFREE(child);
    return EXT4_OK;
}

static int collect_extents(ext4_fs_t *fs, const ext4_inode_t *inode, extent_list_t *list) {
    extent_list_init(list);
    if (!(inode->i_flags & EXT4_EXTENTS_FL)) return EXT4_ERR_NOT_SUPPORTED;
    return collect_extent_node(fs, inode->i_block, list, 0);
}

static int collect_tree_blocks_node(ext4_fs_t *fs, const uint8_t *node,
                                    uint64_t *blocks, uint32_t *count,
                                    uint32_t capacity, uint32_t depth_guard) {
    if (depth_guard > 5) return EXT4_ERR_CORRUPT;
    uint16_t magic = rd16(node);
    uint16_t entries = rd16(node + 2);
    uint16_t max_entries = rd16(node + 4);
    uint16_t depth = rd16(node + 6);
    if (magic != EXT4_EXT_MAGIC || entries > max_entries || depth > 5) return EXT4_ERR_CORRUPT;

    if (depth == 0) return EXT4_OK;

    uint8_t *child = (uint8_t *)EXT4_WALLOC(fs->block_size);
    if (!child) return EXT4_ERR_NOMEM;
    for (uint16_t i = 0; i < entries; i++) {
        const uint8_t *p = node + 12 + (uint32_t)i * 12;
        uint64_t leaf = ((uint64_t)rd16(p + 8) << 32) | rd32(p + 4);
        if (*count < capacity) blocks[(*count)++] = leaf;
        int err = dev_read(fs, leaf * fs->block_size, child, fs->block_size);
        if (err == EXT4_OK) {
            err = collect_tree_blocks_node(fs, child, blocks, count, capacity, depth_guard + 1);
        }
        if (err != EXT4_OK) {
            EXT4_WFREE(child);
            return err;
        }
    }
    EXT4_WFREE(child);
    return EXT4_OK;
}

static int collect_tree_blocks(ext4_fs_t *fs, const ext4_inode_t *inode,
                               uint64_t **out_blocks, uint32_t *out_count) {
    *out_blocks = NULL;
    *out_count = 0;
    if (!(inode->i_flags & EXT4_EXTENTS_FL)) return EXT4_OK;

    uint16_t depth = rd16(inode->i_block + 6);
    if (depth == 0) return EXT4_OK;

    /* Estimasi kapasitas: cukup besar untuk depth 5 (jarang terjadi). */
    uint32_t cap = 4096;
    uint64_t *blocks = (uint64_t *)EXT4_WALLOC((size_t)cap * sizeof(uint64_t));
    if (!blocks) return EXT4_ERR_NOMEM;
    uint32_t count = 0;
    int err = collect_tree_blocks_node(fs, inode->i_block, blocks, &count, cap, 0);
    if (err != EXT4_OK) {
        EXT4_WFREE(blocks);
        return err;
    }
    *out_blocks = blocks;
    *out_count = count;
    return EXT4_OK;
}

static void encode_extent(uint8_t *p, const extent_rec_t *e) {
    uint16_t raw_len = (uint16_t)(e->unwritten ? (e->length + 32768) : e->length);
    wr32(p, e->logical);
    wr16(p + 4, raw_len);
    wr16(p + 6, (uint16_t)(e->physical >> 32));
    wr32(p + 8, (uint32_t)e->physical);
}

static void encode_index(uint8_t *p, const extent_idx_t *idx) {
    wr32(p, idx->logical);
    wr32(p + 4, (uint32_t)idx->leaf);
    wr16(p + 8, (uint16_t)(idx->leaf >> 32));
    wr16(p + 10, 0);
}

static int build_extent_tree(ext4_fs_t *fs, uint32_t ino, uint32_t generation,
                             const extent_list_t *list, uint8_t root[60],
                             uint64_t **out_tree, uint32_t *out_tree_count) {
    *out_tree = NULL;
    *out_tree_count = 0;
    memset(root, 0, 60);

    if (list->count == 0) {
        wr16(root, EXT4_EXT_MAGIC);
        wr16(root + 2, 0);
        wr16(root + 4, 4);
        wr16(root + 6, 0);
        return EXT4_OK;
    }

    if (list->count <= 4) {
        wr16(root, EXT4_EXT_MAGIC);
        wr16(root + 2, (uint16_t)list->count);
        wr16(root + 4, 4);
        wr16(root + 6, 0);
        for (uint32_t i = 0; i < list->count; i++) {
            encode_extent(root + 12 + i * 12, &list->items[i]);
        }
        return EXT4_OK;
    }

    uint32_t tail = fs->has_metadata_csum ? 4 : 0;
    uint32_t capacity = (fs->block_size - 12 - tail) / 12;
    if (capacity < 4) return EXT4_ERR_NOT_SUPPORTED;
    uint32_t seed = inode_csum_seed(fs, ino, generation);

    uint32_t max_blocks = list->count / 4 + 32;
    uint64_t *tree = (uint64_t *)EXT4_WALLOC((size_t)max_blocks * sizeof(uint64_t));
    if (!tree) return EXT4_ERR_NOMEM;
    uint32_t tree_count = 0;

    uint32_t chunk_count = (list->count + capacity - 1) / capacity;
    extent_idx_t *indexes = (extent_idx_t *)EXT4_WALLOC((size_t)chunk_count * sizeof(extent_idx_t));
    uint8_t *block = (uint8_t *)EXT4_WALLOC(fs->block_size);
    if (!indexes || !block) {
        EXT4_WFREE(tree);
        if (indexes) EXT4_WFREE(indexes);
        if (block) EXT4_WFREE(block);
        return EXT4_ERR_NOMEM;
    }

    int err = EXT4_OK;
    for (uint32_t i = 0; i < chunk_count; i++) {
        uint32_t first = i * capacity;
        uint32_t count = list->count - first;
        if (count > capacity) count = capacity;

        uint64_t phys = 0;
        err = ext4_alloc_block(fs, &phys);
        if (err != EXT4_OK) goto build_fail;

        memset(block, 0, fs->block_size);
        wr16(block, EXT4_EXT_MAGIC);
        wr16(block + 2, (uint16_t)count);
        wr16(block + 4, (uint16_t)capacity);
        wr16(block + 6, 0);
        for (uint32_t j = 0; j < count; j++) {
            encode_extent(block + 12 + j * 12, &list->items[first + j]);
        }
        if (fs->has_metadata_csum) {
            uint32_t tail_off = 12 + capacity * 12;
            uint32_t csum = ext4_crc32c(seed, block, tail_off);
            wr32(block + tail_off, csum);
        }
        err = dev_write(fs, phys * fs->block_size, block, fs->block_size);
        if (err != EXT4_OK) goto build_fail;

        tree[tree_count++] = phys;
        indexes[i].logical = list->items[first].logical;
        indexes[i].leaf = phys;
    }

    uint32_t idx_count = chunk_count;
    uint16_t depth = 1;
    while (idx_count > 4) {
        uint32_t next_count = (idx_count + capacity - 1) / capacity;
        extent_idx_t *next = (extent_idx_t *)EXT4_WALLOC((size_t)next_count * sizeof(extent_idx_t));
        if (!next) {
            err = EXT4_ERR_NOMEM;
            goto build_fail;
        }
        for (uint32_t i = 0; i < next_count; i++) {
            uint32_t first = i * capacity;
            uint32_t count = idx_count - first;
            if (count > capacity) count = capacity;

            uint64_t phys = 0;
            err = ext4_alloc_block(fs, &phys);
            if (err != EXT4_OK) {
                EXT4_WFREE(next);
                goto build_fail;
            }
            if (tree_count >= max_blocks) {
                EXT4_WFREE(next);
                err = EXT4_ERR_NOMEM;
                goto build_fail;
            }

            memset(block, 0, fs->block_size);
            wr16(block, EXT4_EXT_MAGIC);
            wr16(block + 2, (uint16_t)count);
            wr16(block + 4, (uint16_t)capacity);
            wr16(block + 6, depth);
            for (uint32_t j = 0; j < count; j++) {
                encode_index(block + 12 + j * 12, &indexes[first + j]);
            }
            if (fs->has_metadata_csum) {
                uint32_t tail_off = 12 + capacity * 12;
                uint32_t csum = ext4_crc32c(seed, block, tail_off);
                wr32(block + tail_off, csum);
            }
            err = dev_write(fs, phys * fs->block_size, block, fs->block_size);
            if (err != EXT4_OK) {
                EXT4_WFREE(next);
                goto build_fail;
            }
            tree[tree_count++] = phys;
            next[i].logical = indexes[first].logical;
            next[i].leaf = phys;
        }
        EXT4_WFREE(indexes);
        indexes = next;
        idx_count = next_count;
        depth++;
    }

    wr16(root, EXT4_EXT_MAGIC);
    wr16(root + 2, (uint16_t)idx_count);
    wr16(root + 4, 4);
    wr16(root + 6, depth);
    for (uint32_t i = 0; i < idx_count; i++) {
        encode_index(root + 12 + i * 12, &indexes[i]);
    }

    EXT4_WFREE(indexes);
    EXT4_WFREE(block);
    *out_tree = tree;
    *out_tree_count = tree_count;
    return EXT4_OK;

build_fail:
    for (uint32_t i = 0; i < tree_count; i++) {
        ext4_free_block(fs, tree[i]);
    }
    EXT4_WFREE(tree);
    EXT4_WFREE(indexes);
    EXT4_WFREE(block);
    return err;
}

static int set_inode_extents(ext4_fs_t *fs, uint32_t ino, ext4_inode_t *inode,
                             const extent_list_t *list) {
    uint64_t *old_tree = NULL;
    uint32_t old_count = 0;
    int err = collect_tree_blocks(fs, inode, &old_tree, &old_count);
    if (err != EXT4_OK) return err;

    uint64_t *new_tree = NULL;
    uint32_t new_count = 0;
    uint8_t root[60];
    err = build_extent_tree(fs, ino, inode->i_generation, list, root, &new_tree, &new_count);
    if (err != EXT4_OK) {
        if (old_tree) EXT4_WFREE(old_tree);
        return err;
    }

    memcpy(inode->i_block, root, 60);
    uint64_t data_blocks = 0;
    for (uint32_t i = 0; i < list->count; i++) data_blocks += list->items[i].length;
    uint64_t total = data_blocks + new_count;
    if (inode->i_flags & EXT4_HUGE_FILE_FL) {
        inode_set_blocks(inode, total);
    } else {
        inode_set_blocks(inode, total * fs->block_size / 512);
    }

    err = ext4_write_inode(fs, ino, inode);
    if (err != EXT4_OK) {
        for (uint32_t i = 0; i < new_count; i++) ext4_free_block(fs, new_tree[i]);
        if (old_tree) EXT4_WFREE(old_tree);
        if (new_tree) EXT4_WFREE(new_tree);
        return err;
    }

    for (uint32_t i = 0; i < old_count; i++) {
        (void)ext4_free_block(fs, old_tree[i]);
    }
    if (old_tree) EXT4_WFREE(old_tree);
    if (new_tree) EXT4_WFREE(new_tree);
    return EXT4_OK;
}

static void touch_inode(ext4_inode_t *inode) {
    uint32_t now = ext4_now_unix();
    inode->i_mtime = now;
    inode->i_ctime = now;
}

/* ---------------------------------------------------------- data write */

static int zero_block(ext4_fs_t *fs, uint64_t phys) {
    uint8_t *zero = (uint8_t *)EXT4_WALLOC(fs->block_size);
    if (!zero) return EXT4_ERR_NOMEM;
    memset(zero, 0, fs->block_size);
    int err = dev_write_data(fs, phys * fs->block_size, zero, fs->block_size);
    EXT4_WFREE(zero);
    return err;
}

static int do_write_data(ext4_fs_t *fs, uint32_t ino, ext4_inode_t *inode,
                         uint64_t offset, const uint8_t *buf, uint32_t len) {
    if (len == 0) return EXT4_OK;

    extent_list_t list;
    int err = collect_extents(fs, inode, &list);
    if (err != EXT4_OK) return err;

    uint32_t bs = fs->block_size;
    uint32_t first = (uint32_t)(offset / bs);
    uint32_t last = (uint32_t)((offset + len - 1) / bs);
    uint32_t nblocks = last - first + 1;

    uint64_t *mapping = (uint64_t *)EXT4_WALLOC((size_t)nblocks * sizeof(uint64_t));
    bool *is_new = (bool *)EXT4_WALLOC((size_t)nblocks * sizeof(bool));
    if (!mapping || !is_new) {
        if (mapping) EXT4_WFREE(mapping);
        if (is_new) EXT4_WFREE(is_new);
        extent_list_free(&list);
        return EXT4_ERR_NOMEM;
    }

    /* Konversi extent unwritten yang tersentuh menjadi written, dan nol-kan
     * blok di luar rentang tulis agar tidak membocorkan data lama. */
    for (uint32_t i = 0; i < list.count; i++) {
        extent_rec_t *e = &list.items[i];
        if (!e->unwritten) continue;
        if (e->logical + e->length <= first || e->logical > last) continue;
        for (uint32_t j = 0; j < e->length; j++) {
            uint32_t logical = e->logical + j;
            if (logical < first || logical > last) {
                err = zero_block(fs, e->physical + j);
                if (err != EXT4_OK) goto write_fail;
            }
        }
        e->unwritten = false;
    }

    for (uint32_t i = 0; i < nblocks; i++) {
        uint32_t logical = first + i;
        int idx = extent_list_find(&list, logical);
        if (idx < 0) {
            uint64_t phys = 0;
            err = ext4_alloc_block(fs, &phys);
            if (err != EXT4_OK) goto write_fail;
            extent_rec_t rec;
            rec.logical = logical;
            rec.length = 1;
            rec.physical = phys;
            rec.unwritten = false;
            err = extent_list_insert(&list, rec);
            if (err != EXT4_OK) {
                (void)ext4_free_block(fs, phys);
                goto write_fail;
            }
            mapping[i] = phys;
            is_new[i] = true;
        } else {
            extent_rec_t *e = &list.items[idx];
            mapping[i] = e->physical + (logical - e->logical);
            is_new[i] = false;
        }
    }

    uint8_t *block = (uint8_t *)EXT4_WALLOC(bs);
    if (!block) {
        err = EXT4_ERR_NOMEM;
        goto write_fail;
    }

    for (uint32_t i = 0; i < nblocks; i++) {
        uint32_t logical = first + i;
        uint64_t base = (uint64_t)logical * bs;
        uint32_t low = 0;
        uint32_t high = bs;
        if (offset > base) low = (uint32_t)(offset - base);
        if (offset + len < base + bs) high = (uint32_t)(offset + len - base);
        if (high < low) high = low;

        if (is_new[i]) {
            memset(block, 0, bs);
        } else {
            err = dev_read(fs, mapping[i] * bs, block, bs);
            if (err != EXT4_OK) {
                EXT4_WFREE(block);
                goto write_fail;
            }
        }
        if (buf && high > low) {
            uint64_t src_off = base + low - offset;
            memcpy(block + low, buf + src_off, high - low);
        }
        err = dev_write_data(fs, mapping[i] * bs, block, bs);
        if (err != EXT4_OK) {
            EXT4_WFREE(block);
            goto write_fail;
        }
    }
    EXT4_WFREE(block);

    uint64_t end = offset + len;
    if (end > inode_get_size(inode)) inode_set_size(inode, end);
    touch_inode(inode);

    err = set_inode_extents(fs, ino, inode, &list);
    if (err != EXT4_OK) goto write_fail_nofree;

    EXT4_WFREE(mapping);
    EXT4_WFREE(is_new);
    extent_list_free(&list);
    return ext4_commit(fs);

write_fail:
    for (uint32_t i = 0; i < nblocks; i++) {
        if (is_new && is_new[i]) (void)ext4_free_block(fs, mapping[i]);
    }
write_fail_nofree:
    if (mapping) EXT4_WFREE(mapping);
    if (is_new) EXT4_WFREE(is_new);
    extent_list_free(&list);
    return err;
}

int ext4_write_file(ext4_fs_t *fs, uint32_t ino, uint64_t offset,
                    const void *buf, uint32_t len, uint32_t *written) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;
    if (written) *written = 0;
    if (len > 0 && !buf) return EXT4_ERR_INVAL;
    if (offset + len < offset) return EXT4_ERR_INVAL;

    ext4_inode_t inode;
    int err = ext4_read_inode(fs, ino, &inode);
    if (err != EXT4_OK) return err;
    if (inode_is_dir(&inode)) return EXT4_ERR_NOT_SUPPORTED;
    if (!inode_is_reg(&inode)) return EXT4_ERR_NOT_SUPPORTED;
    if (inode.i_flags & EXT4_INLINE_DATA_FL) return EXT4_ERR_NOT_SUPPORTED;

    err = do_write_data(fs, ino, &inode, offset, (const uint8_t *)buf, len);
    if (err == EXT4_OK && written) *written = len;
    return err;
}

int ext4_truncate(ext4_fs_t *fs, uint32_t ino, uint64_t new_size) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;

    ext4_inode_t inode;
    int err = ext4_read_inode(fs, ino, &inode);
    if (err != EXT4_OK) return err;
    if (inode_is_dir(&inode)) return EXT4_ERR_NOT_SUPPORTED;

    uint64_t old_size = inode_get_size(&inode);
    if (new_size == old_size) return EXT4_OK;

    if (new_size > old_size) {
        inode_set_size(&inode, new_size);
        touch_inode(&inode);
        err = ext4_write_inode(fs, ino, &inode);
        if (err != EXT4_OK) return err;
        return ext4_commit(fs);
    }

    extent_list_t list;
    err = collect_extents(fs, &inode, &list);
    if (err != EXT4_OK) return err;

    uint32_t bs = fs->block_size;
    uint32_t keep = (uint32_t)((new_size + bs - 1) / bs);
    uint32_t out = 0;

    for (uint32_t i = 0; i < list.count; i++) {
        extent_rec_t e = list.items[i];
        if (e.logical >= keep) {
            for (uint32_t j = 0; j < e.length; j++) {
                (void)ext4_free_block(fs, e.physical + j);
            }
            continue;
        }
        if (e.logical + e.length > keep) {
            uint32_t cut = e.logical + e.length - keep;
            for (uint32_t j = 0; j < cut; j++) {
                (void)ext4_free_block(fs, e.physical + e.length - cut + j);
            }
            e.length -= cut;
        }
        list.items[out++] = e;
    }
    list.count = out;

    if (new_size > 0 && (new_size % bs) != 0 && keep > 0) {
        int idx = extent_list_find(&list, keep - 1);
        if (idx >= 0) {
            uint64_t phys = list.items[idx].physical + (keep - 1 - list.items[idx].logical);
            uint8_t *block = (uint8_t *)EXT4_WALLOC(bs);
            if (!block) {
                extent_list_free(&list);
                return EXT4_ERR_NOMEM;
            }
            err = dev_read(fs, phys * bs, block, bs);
            if (err == EXT4_OK) {
                memset(block + (uint32_t)(new_size % bs), 0, bs - (uint32_t)(new_size % bs));
                err = dev_write_data(fs, phys * bs, block, bs);
            }
            EXT4_WFREE(block);
            if (err != EXT4_OK) {
                extent_list_free(&list);
                return err;
            }
        }
    }

    inode_set_size(&inode, new_size);
    touch_inode(&inode);
    err = set_inode_extents(fs, ino, &inode, &list);
    extent_list_free(&list);
    if (err != EXT4_OK) return err;
    return ext4_commit(fs);
}

/* ------------------------------------------------------------- directory */

static uint32_t dir_usable(ext4_fs_t *fs) {
    return fs->block_size - (fs->has_metadata_csum ? 12U : 0U);
}

typedef struct {
    uint32_t ino;
    uint8_t  type;
    uint8_t  name_len;
    char     name[256];
} dir_rec_t;

typedef struct {
    dir_rec_t *items;
    uint32_t   count;
    uint32_t   capacity;
    uint32_t   dot_ino;
    uint32_t   dotdot_ino;
    bool       removed;
    bool       failed;
    const char *remove_name;
} dir_list_t;

static int dir_list_append(dir_list_t *list, uint32_t ino, uint8_t type,
                           const char *name, uint8_t name_len) {
    if (list->count == list->capacity) {
        uint32_t cap = list->capacity ? list->capacity * 2 : 16;
        dir_rec_t *items = (dir_rec_t *)EXT4_WALLOC((size_t)cap * sizeof(dir_rec_t));
        if (!items) return EXT4_ERR_NOMEM;
        if (list->items) {
            memcpy(items, list->items, (size_t)list->count * sizeof(dir_rec_t));
            EXT4_WFREE(list->items);
        }
        list->items = items;
        list->capacity = cap;
    }
    dir_rec_t *rec = &list->items[list->count++];
    rec->ino = ino;
    rec->type = type;
    rec->name_len = name_len;
    memcpy(rec->name, name, name_len);
    rec->name[name_len] = '\0';
    return EXT4_OK;
}

static int dir_collect_cb(void *ctx, uint32_t ino, uint8_t file_type,
                          const char *name, uint8_t name_len) {
    dir_list_t *list = (dir_list_t *)ctx;
    if (name_len == 1 && name[0] == '.') {
        list->dot_ino = ino;
        return 0;
    }
    if (name_len == 2 && name[0] == '.' && name[1] == '.') {
        list->dotdot_ino = ino;
        return 0;
    }
    if (list->remove_name && strlen(list->remove_name) == name_len &&
        memcmp(list->remove_name, name, name_len) == 0) {
        list->removed = true;
        return 0;
    }
    for (uint32_t i = 0; i < list->count; i++) {
        dir_rec_t *rec = &list->items[i];
        if (rec->name_len == name_len && memcmp(rec->name, name, name_len) == 0) {
            return 0;
        }
    }
    if (dir_list_append(list, ino, file_type, name, name_len) != EXT4_OK) {
        list->failed = true;
        return 1;
    }
    return 0;
}

static void write_dir_entry(uint8_t *block, uint32_t offset, uint16_t rec_len,
                            uint32_t ino, const char *name, uint8_t name_len,
                            uint8_t type) {
    wr32(block + offset, ino);
    wr16(block + offset + 4, rec_len);
    block[offset + 6] = name_len;
    block[offset + 7] = type;
    if (name_len) memcpy(block + offset + 8, name, name_len);
    uint32_t start = offset + 8 + name_len;
    uint32_t end = offset + rec_len;
    if (start < end) memset(block + start, 0, end - start);
}

static bool find_dir_slot(uint8_t *block, uint32_t usable, uint32_t need,
                          uint32_t *out_off, uint16_t *out_rec,
                          uint32_t *out_ino, uint8_t *out_name_len) {
    bool found = false;
    uint32_t offset = 0;
    while (offset + 8 <= usable) {
        uint32_t ino = rd32(block + offset);
        uint16_t rec_len = rd16(block + offset + 4);
        uint8_t name_len = block[offset + 6];
        if (rec_len < 8 || offset + rec_len > usable) break;
        uint32_t actual = ino ? align4(8U + name_len) : 8U;
        if (rec_len >= actual && rec_len - actual >= need) {
            found = true;
            *out_off = offset;
            *out_rec = rec_len;
            *out_ino = ino;
            *out_name_len = name_len;
        }
        offset += rec_len;
    }
    return found;
}

static uint32_t layout_block_count(ext4_fs_t *fs, const dir_rec_t *entries, uint32_t count) {
    uint32_t usable = dir_usable(fs);
    uint32_t offset = 0;
    uint32_t blocks = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t need = align4(8U + entries[i].name_len);
        if (offset + need > usable) {
            blocks++;
            offset = 0;
        }
        offset += need;
    }
    return blocks + 1;
}

static int dir_block_phys(extent_list_t *list, uint32_t logical, uint64_t *out) {
    int idx = extent_list_find(list, logical);
    if (idx < 0) return EXT4_ERR_CORRUPT;
    *out = list->items[idx].physical + (logical - list->items[idx].logical);
    return EXT4_OK;
}

static int dir_write_layout(ext4_fs_t *fs, uint32_t dir_ino, uint32_t generation,
                            const dir_rec_t *entries, uint32_t count,
                            uint32_t needed, extent_list_t *list) {
    uint32_t bs = fs->block_size;
    uint32_t usable = dir_usable(fs);
    uint8_t *block = (uint8_t *)EXT4_WALLOC(bs);
    if (!block) return EXT4_ERR_NOMEM;

    uint32_t block_index = 0;
    uint32_t offset = 0;
    uint32_t last = 0;
    uint8_t *cur = (uint8_t *)EXT4_WALLOC(bs);
    if (!cur) {
        return EXT4_ERR_NOMEM;
    }
    memset(cur, 0, bs);

    int err = EXT4_OK;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t need = align4(8U + entries[i].name_len);
        if (offset + need > usable) {
            wr16(cur + last + 4, (uint16_t)(usable - last));
            dir_set_tail(fs, dir_ino, generation, cur);
            uint64_t phys = 0;
            err = dir_block_phys(list, block_index, &phys);
            if (err == EXT4_OK) err = dev_write(fs, phys * bs, cur, bs);
            if (err != EXT4_OK) goto layout_done;
            block_index++;
            if (block_index >= needed) {
                err = EXT4_ERR_CORRUPT;
                goto layout_done;
            }
            memset(cur, 0, bs);
            offset = 0;
            last = 0;
        }
        write_dir_entry(cur, offset, (uint16_t)need, entries[i].ino, entries[i].name,
                        entries[i].name_len, entries[i].type);
        last = offset;
        offset += need;
    }

    wr16(cur + last + 4, (uint16_t)(usable - last));
    dir_set_tail(fs, dir_ino, generation, cur);
    uint64_t phys = 0;
    err = dir_block_phys(list, block_index, &phys);
    if (err == EXT4_OK) err = dev_write(fs, phys * bs, cur, bs);
    block_index++;

    if (err == EXT4_OK && block_index != needed) err = EXT4_ERR_CORRUPT;

layout_done:
    EXT4_WFREE(cur);
    return err;
}

static int dir_ensure_blocks(ext4_fs_t *fs, extent_list_t *list, uint32_t needed) {
    for (uint32_t logical = 0; logical < needed; logical++) {
        if (extent_list_find(list, logical) >= 0) continue;
        uint64_t phys = 0;
        int err = ext4_alloc_block(fs, &phys);
        if (err != EXT4_OK) return err;
        extent_rec_t rec;
        rec.logical = logical;
        rec.length = 1;
        rec.physical = phys;
        rec.unwritten = false;
        err = extent_list_insert(list, rec);
        if (err != EXT4_OK) {
            (void)ext4_free_block(fs, phys);
            return err;
        }
    }
    return EXT4_OK;
}

static void dir_trim_blocks(ext4_fs_t *fs, extent_list_t *list, uint32_t needed) {
    uint32_t out = 0;
    for (uint32_t i = 0; i < list->count; i++) {
        extent_rec_t e = list->items[i];
        if (e.logical >= needed) {
            for (uint32_t j = 0; j < e.length; j++) (void)ext4_free_block(fs, e.physical + j);
            continue;
        }
        if (e.logical + e.length > needed) {
            uint32_t cut = e.logical + e.length - needed;
            for (uint32_t j = 0; j < cut; j++) {
                (void)ext4_free_block(fs, e.physical + e.length - cut + j);
            }
            e.length -= cut;
        }
        list->items[out++] = e;
    }
    list->count = out;
}

static int dir_rebuild(ext4_fs_t *fs, uint32_t dir_ino, ext4_inode_t *dir_inode,
                       const char *add_name, uint32_t add_ino, uint8_t add_type,
                       const char *remove_name) {
    dir_list_t list;
    memset(&list, 0, sizeof(list));
    list.remove_name = remove_name;
    list.dot_ino = dir_ino;
    list.dotdot_ino = dir_ino;

    int err = ext4_dir_iterate(fs, dir_inode, dir_collect_cb, &list);
    if (err != EXT4_OK || list.failed) {
        if (list.items) EXT4_WFREE(list.items);
        return (err != EXT4_OK) ? err : EXT4_ERR_NOMEM;
    }
    if (remove_name && !list.removed) {
        if (list.items) EXT4_WFREE(list.items);
        return EXT4_ERR_NOT_FOUND;
    }

    if (add_name) {
        size_t add_len = strlen(add_name);
        for (uint32_t i = 0; i < list.count; i++) {
            if (list.items[i].name_len == add_len &&
                memcmp(list.items[i].name, add_name, add_len) == 0) {
                memmove(&list.items[i], &list.items[i + 1],
                        (size_t)(list.count - i - 1) * sizeof(dir_rec_t));
                list.count--;
                break;
            }
        }
        err = dir_list_append(&list, add_ino, add_type, add_name, (uint8_t)add_len);
        if (err != EXT4_OK) {
            if (list.items) EXT4_WFREE(list.items);
            return err;
        }
    }

    uint32_t total = list.count + 2;
    dir_rec_t *entries = (dir_rec_t *)EXT4_WALLOC((size_t)total * sizeof(dir_rec_t));
    if (!entries) {
        if (list.items) EXT4_WFREE(list.items);
        return EXT4_ERR_NOMEM;
    }
    memset(entries, 0, (size_t)total * sizeof(dir_rec_t));
    entries[0].ino = list.dot_ino ? list.dot_ino : dir_ino;
    entries[0].type = EXT4_FT_DIR;
    entries[0].name_len = 1;
    entries[0].name[0] = '.';
    entries[1].ino = list.dotdot_ino ? list.dotdot_ino : dir_ino;
    entries[1].type = EXT4_FT_DIR;
    entries[1].name_len = 2;
    entries[1].name[0] = '.';
    entries[1].name[1] = '.';
    if (list.count) {
        memcpy(&entries[2], list.items, (size_t)list.count * sizeof(dir_rec_t));
    }
    if (list.items) EXT4_WFREE(list.items);

    uint32_t needed = layout_block_count(fs, entries, total);
    extent_list_t extents;
    err = collect_extents(fs, dir_inode, &extents);
    if (err != EXT4_OK) {
        EXT4_WFREE(entries);
        return err;
    }

    err = dir_ensure_blocks(fs, &extents, needed);
    if (err == EXT4_OK) dir_trim_blocks(fs, &extents, needed);
    if (err == EXT4_OK) {
        err = dir_write_layout(fs, dir_ino, dir_inode->i_generation, entries, total,
                               needed, &extents);
    }
    EXT4_WFREE(entries);

    if (err == EXT4_OK) {
        dir_inode->i_flags &= ~EXT4_INDEX_FL;
        inode_set_size(dir_inode, (uint64_t)needed * fs->block_size);
        touch_inode(dir_inode);
        err = set_inode_extents(fs, dir_ino, dir_inode, &extents);
    }
    extent_list_free(&extents);
    return err;
}

static int dir_add_entry(ext4_fs_t *fs, uint32_t dir_ino, const char *name,
                         uint32_t ino, uint8_t type) {
    ext4_inode_t dir_inode;
    int err = ext4_read_inode(fs, dir_ino, &dir_inode);
    if (err != EXT4_OK) return err;
    if (!inode_is_dir(&dir_inode)) return EXT4_ERR_NOT_DIR;
    if (dir_inode.i_flags & EXT4_INDEX_FL) {
        return dir_rebuild(fs, dir_ino, &dir_inode, name, ino, type, NULL);
    }

    uint32_t bs = fs->block_size;
    uint32_t usable = dir_usable(fs);
    uint32_t need = align4(8U + (uint32_t)strlen(name));
    uint32_t nblocks = (uint32_t)(inode_get_size(&dir_inode) / bs);

    uint8_t *block = (uint8_t *)EXT4_WALLOC(bs);
    if (!block) return EXT4_ERR_NOMEM;

    for (uint32_t logical = 0; logical < nblocks; logical++) {
        uint64_t phys = 0;
        if (ext4_extent_map(fs, &dir_inode, logical, &phys) != EXT4_OK) continue;
        err = dev_read(fs, phys * bs, block, bs);
        if (err != EXT4_OK) {
            EXT4_WFREE(block);
            return err;
        }

        uint32_t off = 0;
        uint16_t rec = 0;
        uint32_t old_ino = 0;
        uint8_t old_name_len = 0;
        if (!find_dir_slot(block, usable, need, &off, &rec, &old_ino, &old_name_len)) continue;

        if (old_ino == 0) {
            write_dir_entry(block, off, rec, ino, name, (uint8_t)strlen(name), type);
        } else {
            uint32_t actual = align4(8U + old_name_len);
            wr16(block + off + 4, (uint16_t)actual);
            write_dir_entry(block, off + actual, (uint16_t)(rec - actual), ino, name,
                            (uint8_t)strlen(name), type);
        }
        dir_set_tail(fs, dir_ino, dir_inode.i_generation, block);
        err = dev_write(fs, phys * bs, block, bs);
        EXT4_WFREE(block);
        if (err != EXT4_OK) return err;
        touch_inode(&dir_inode);
        return ext4_write_inode(fs, dir_ino, &dir_inode);
    }

    /* Tidak ada slot: tambah blok baru. */
    uint64_t phys = 0;
    err = ext4_alloc_block(fs, &phys);
    if (err != EXT4_OK) {
        EXT4_WFREE(block);
        return err;
    }
    memset(block, 0, bs);
    write_dir_entry(block, 0, (uint16_t)usable, ino, name, (uint8_t)strlen(name), type);
    dir_set_tail(fs, dir_ino, dir_inode.i_generation, block);
    err = dev_write(fs, phys * bs, block, bs);
    EXT4_WFREE(block);
    if (err != EXT4_OK) {
        (void)ext4_free_block(fs, phys);
        return err;
    }

    extent_list_t extents;
    err = collect_extents(fs, &dir_inode, &extents);
    if (err != EXT4_OK) {
        (void)ext4_free_block(fs, phys);
        return err;
    }
    extent_rec_t rec;
    rec.logical = nblocks;
    rec.length = 1;
    rec.physical = phys;
    rec.unwritten = false;
    err = extent_list_insert(&extents, rec);
    if (err != EXT4_OK) {
        extent_list_free(&extents);
        (void)ext4_free_block(fs, phys);
        return err;
    }
    inode_set_size(&dir_inode, (uint64_t)(nblocks + 1) * bs);
    touch_inode(&dir_inode);
    err = set_inode_extents(fs, dir_ino, &dir_inode, &extents);
    extent_list_free(&extents);
    return err;
}

static int dir_remove_entry(ext4_fs_t *fs, uint32_t dir_ino, const char *name) {
    ext4_inode_t dir_inode;
    int err = ext4_read_inode(fs, dir_ino, &dir_inode);
    if (err != EXT4_OK) return err;
    if (!inode_is_dir(&dir_inode)) return EXT4_ERR_NOT_DIR;
    if (dir_inode.i_flags & EXT4_INDEX_FL) {
        return dir_rebuild(fs, dir_ino, &dir_inode, NULL, 0, 0, name);
    }

    uint32_t bs = fs->block_size;
    uint32_t usable = dir_usable(fs);
    uint32_t name_len = (uint32_t)strlen(name);
    uint32_t nblocks = (uint32_t)(inode_get_size(&dir_inode) / bs);
    uint8_t *block = (uint8_t *)EXT4_WALLOC(bs);
    if (!block) return EXT4_ERR_NOMEM;

    for (uint32_t logical = 0; logical < nblocks; logical++) {
        uint64_t phys = 0;
        if (ext4_extent_map(fs, &dir_inode, logical, &phys) != EXT4_OK) continue;
        err = dev_read(fs, phys * bs, block, bs);
        if (err != EXT4_OK) {
            EXT4_WFREE(block);
            return err;
        }

        uint32_t offset = 0;
        uint32_t prev_off = 0;
        uint16_t prev_rec = 0;
        bool have_prev = false;
        while (offset + 8 <= usable) {
            uint32_t ino = rd32(block + offset);
            uint16_t rec_len = rd16(block + offset + 4);
            uint8_t entry_name_len = block[offset + 6];
            if (rec_len < 8 || offset + rec_len > usable) break;
            if (ino != 0 && entry_name_len == name_len &&
                memcmp(block + offset + 8, name, name_len) == 0) {
                if (have_prev) {
                    wr16(block + prev_off + 4, (uint16_t)(prev_rec + rec_len));
                } else {
                    wr32(block + offset, 0);
                }
                dir_set_tail(fs, dir_ino, dir_inode.i_generation, block);
                err = dev_write(fs, phys * bs, block, bs);
                EXT4_WFREE(block);
                if (err != EXT4_OK) return err;
                touch_inode(&dir_inode);
                return ext4_write_inode(fs, dir_ino, &dir_inode);
            }
            prev_off = offset;
            prev_rec = rec_len;
            have_prev = true;
            offset += rec_len;
        }
    }

    EXT4_WFREE(block);
    return EXT4_ERR_NOT_FOUND;
}

/* Ubah tipe entri direktori tanpa mengubah nama/inode. Dipakai saat file
 * kosong dikonversi menjadi symlink; verify_image memeriksa kecocokan tipe
 * entri dengan mode inode, jadi tipe harus ikut diperbarui. */
static int dir_set_entry_type(ext4_fs_t *fs, uint32_t dir_ino,
                              const char *name, uint8_t type) {
    ext4_inode_t dir_inode;
    int err = ext4_read_inode(fs, dir_ino, &dir_inode);
    if (err != EXT4_OK) return err;
    if (!inode_is_dir(&dir_inode)) return EXT4_ERR_NOT_DIR;

    uint32_t bs = fs->block_size;
    uint32_t usable = dir_usable(fs);
    uint32_t name_len = (uint32_t)strlen(name);
    uint32_t nblocks = (uint32_t)(inode_get_size(&dir_inode) / bs);
    uint8_t *block = (uint8_t *)EXT4_WALLOC(bs);
    if (!block) return EXT4_ERR_NOMEM;

    for (uint32_t logical = 0; logical < nblocks; logical++) {
        uint64_t phys = 0;
        if (ext4_extent_map(fs, &dir_inode, logical, &phys) != EXT4_OK) continue;
        err = dev_read(fs, phys * bs, block, bs);
        if (err != EXT4_OK) break;

        uint32_t offset = 0;
        while (offset + 8 <= usable) {
            uint32_t ino = rd32(block + offset);
            uint16_t rec_len = rd16(block + offset + 4);
            uint8_t entry_name_len = block[offset + 6];
            if (rec_len < 8 || offset + rec_len > usable) break;
            if (ino != 0 && entry_name_len == name_len &&
                memcmp(block + offset + 8, name, name_len) == 0) {
                if (block[offset + 7] == type) {
                    EXT4_WFREE(block);
                    return EXT4_OK;
                }
                block[offset + 7] = type;
                dir_set_tail(fs, dir_ino, dir_inode.i_generation, block);
                err = dev_write(fs, phys * bs, block, bs);
                if (err == EXT4_OK) {
                    touch_inode(&dir_inode);
                    err = ext4_write_inode(fs, dir_ino, &dir_inode);
                }
                EXT4_WFREE(block);
                return err;
            }
            offset += rec_len;
        }
    }

    EXT4_WFREE(block);
    return (err == EXT4_OK) ? EXT4_ERR_NOT_FOUND : err;
}

static int set_dir_dotdot(ext4_fs_t *fs, uint32_t dir_ino, uint32_t parent_ino) {
    ext4_inode_t dir_inode;
    int err = ext4_read_inode(fs, dir_ino, &dir_inode);
    if (err != EXT4_OK) return err;
    if (!inode_is_dir(&dir_inode)) return EXT4_ERR_NOT_DIR;

    uint64_t phys = 0;
    err = ext4_extent_map(fs, &dir_inode, 0, &phys);
    if (err != EXT4_OK) return err;

    uint32_t bs = fs->block_size;
    uint32_t usable = dir_usable(fs);
    uint8_t *block = (uint8_t *)EXT4_WALLOC(bs);
    if (!block) return EXT4_ERR_NOMEM;
    err = dev_read(fs, phys * bs, block, bs);
    if (err == EXT4_OK) {
        uint32_t offset = 0;
        bool found = false;
        while (offset + 8 <= usable) {
            uint32_t ino = rd32(block + offset);
            uint16_t rec_len = rd16(block + offset + 4);
            uint8_t name_len = block[offset + 6];
            if (rec_len < 8 || offset + rec_len > usable) break;
            if (ino != 0 && name_len == 2 &&
                block[offset + 8] == '.' && block[offset + 9] == '.') {
                wr32(block + offset, parent_ino);
                found = true;
                break;
            }
            offset += rec_len;
        }
        if (!found) {
            err = EXT4_ERR_CORRUPT;
        } else {
            dir_set_tail(fs, dir_ino, dir_inode.i_generation, block);
            err = dev_write(fs, phys * bs, block, bs);
        }
    }
    EXT4_WFREE(block);
    return err;
}

typedef struct {
    bool nonempty;
} dir_empty_ctx_t;

static int dir_empty_cb(void *ctx, uint32_t ino, uint8_t file_type,
                        const char *name, uint8_t name_len) {
    (void)ino; (void)file_type;
    if (name_len == 1 && name[0] == '.') return 0;
    if (name_len == 2 && name[0] == '.' && name[1] == '.') return 0;
    ((dir_empty_ctx_t *)ctx)->nonempty = true;
    return 1;
}

int ext4_dir_is_empty(ext4_fs_t *fs, uint32_t ino, bool *empty) {
    if (!fs || !empty) return EXT4_ERR_INVAL;
    ext4_inode_t inode;
    int err = ext4_read_inode(fs, ino, &inode);
    if (err != EXT4_OK) return err;
    if (!inode_is_dir(&inode)) return EXT4_ERR_NOT_DIR;

    dir_empty_ctx_t ctx;
    ctx.nonempty = false;
    err = ext4_dir_iterate(fs, &inode, dir_empty_cb, &ctx);
    if (err != EXT4_OK) return err;
    *empty = !ctx.nonempty;
    return EXT4_OK;
}

/* ------------------------------------------------------------- file ops */

static int free_inode_data(ext4_fs_t *fs, ext4_inode_t *inode) {
    bool fast_symlink =
        ((inode->i_mode & EXT4_S_IFMT) == EXT4_S_IFLNK) &&
        inode_get_blocks(inode) == 0;

    if (!fast_symlink) {
        extent_list_t list;
        int err = collect_extents(fs, inode, &list);
        if (err != EXT4_OK) return err;
        for (uint32_t i = 0; i < list.count; i++) {
            for (uint32_t j = 0; j < list.items[i].length; j++) {
                (void)ext4_free_block(fs, list.items[i].physical + j);
            }
        }
        extent_list_free(&list);

        uint64_t *tree = NULL;
        uint32_t tree_count = 0;
        err = collect_tree_blocks(fs, inode, &tree, &tree_count);
        if (err != EXT4_OK) return err;
        for (uint32_t i = 0; i < tree_count; i++) {
            (void)ext4_free_block(fs, tree[i]);
        }
        if (tree) EXT4_WFREE(tree);
    }

    memset(inode->i_block, 0, 60);
    wr16(inode->i_block, EXT4_EXT_MAGIC);
    wr16(inode->i_block + 4, 4);
    inode_set_size(inode, 0);
    inode_set_blocks(inode, 0);
    return EXT4_OK;
}

int ext4_create(ext4_fs_t *fs, uint32_t parent_ino, const char *name,
                uint16_t perm, bool is_dir, uint32_t *out_ino,
                ext4_inode_t *out_inode) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;
    if (!name) return EXT4_ERR_INVAL;
    size_t name_len = strlen(name);
    if (name_len == 0 || name_len > 255) return EXT4_ERR_INVAL;
    if (strchr(name, '/')) return EXT4_ERR_INVAL;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return EXT4_ERR_INVAL;

    ext4_inode_t parent;
    int err = ext4_read_inode(fs, parent_ino, &parent);
    if (err != EXT4_OK) return err;
    if (!inode_is_dir(&parent)) return EXT4_ERR_NOT_DIR;

    uint32_t existing = 0;
    uint8_t existing_type = 0;
    err = ext4_dir_lookup(fs, &parent, name, &existing, &existing_type);
    if (err == EXT4_OK) return EXT4_ERR_EXISTS;
    if (err != EXT4_ERR_NOT_FOUND) return err;

    uint32_t ino = 0;
    err = ext4_alloc_inode(fs, &ino);
    if (err != EXT4_OK) return err;

    ext4_inode_t inode;
    memset(&inode, 0, sizeof(inode));
    inode.i_mode = (uint16_t)((is_dir ? EXT4_S_IFDIR : EXT4_S_IFREG) | (perm & 07777));
    inode.i_links_count = is_dir ? 2 : 1;
    inode.i_flags = EXT4_EXTENTS_FL;
    inode.i_atime = inode.i_ctime = inode.i_mtime = ext4_now_unix();
    inode.i_extra_isize = (fs->inode_size > EXT4_GOOD_OLD_INODE_SIZE) ? 32 : 0;
    wr16(inode.i_block, EXT4_EXT_MAGIC);
    wr16(inode.i_block + 2, 0);
    wr16(inode.i_block + 4, 4);
    wr16(inode.i_block + 6, 0);

    uint64_t data_block = 0;
    if (is_dir) {
        err = ext4_alloc_block(fs, &data_block);
        if (err != EXT4_OK) {
            (void)ext4_free_inode(fs, ino);
            return err;
        }

        uint32_t bs = fs->block_size;
        uint32_t usable = dir_usable(fs);
        uint8_t *block = (uint8_t *)EXT4_WALLOC(bs);
        if (!block) {
            (void)ext4_free_block(fs, data_block);
            (void)ext4_free_inode(fs, ino);
            return EXT4_ERR_NOMEM;
        }
        memset(block, 0, bs);
        write_dir_entry(block, 0, 12, ino, ".", 1, EXT4_FT_DIR);
        write_dir_entry(block, 12, (uint16_t)(usable - 12), parent_ino, "..", 2, EXT4_FT_DIR);
        dir_set_tail(fs, ino, inode.i_generation, block);
        err = dev_write(fs, data_block * bs, block, bs);
        EXT4_WFREE(block);
        if (err != EXT4_OK) {
            (void)ext4_free_block(fs, data_block);
            (void)ext4_free_inode(fs, ino);
            return err;
        }

        wr16(inode.i_block + 2, 1);
        inode.i_block[12 + 0] = 0;
        inode.i_block[12 + 1] = 0;
        inode.i_block[12 + 2] = 0;
        inode.i_block[12 + 3] = 0;
        wr16(inode.i_block + 12 + 4, 1);
        wr16(inode.i_block + 12 + 6, (uint16_t)(data_block >> 32));
        wr32(inode.i_block + 12 + 8, (uint32_t)data_block);
        inode_set_size(&inode, bs);
        inode_set_blocks(&inode, bs / 512);
    }

    err = write_new_inode(fs, ino, &inode);
    if (err != EXT4_OK) {
        if (data_block) (void)ext4_free_block(fs, data_block);
        (void)ext4_free_inode(fs, ino);
        return err;
    }

    err = dir_add_entry(fs, parent_ino, name, ino,
                        is_dir ? EXT4_FT_DIR : EXT4_FT_REG_FILE);
    if (err != EXT4_OK) {
        if (data_block) (void)ext4_free_block(fs, data_block);
        (void)ext4_free_inode(fs, ino);
        return err;
    }

    err = ext4_read_inode(fs, parent_ino, &parent);
    if (err == EXT4_OK) {
        if (is_dir) parent.i_links_count++;
        touch_inode(&parent);
        err = ext4_write_inode(fs, parent_ino, &parent);
    }
    if (err == EXT4_OK && is_dir) {
        uint32_t group = (ino - 1) / fs->sb.s_inodes_per_group;
        ext4_group_desc_t *gd = &fs->groups[group];
        gd_set_used_dirs(gd, gd_used_dirs(gd, fs->is_64bit) + 1, fs->is_64bit);
    }
    if (err != EXT4_OK) return err;

    if (out_ino) *out_ino = ino;
    if (out_inode) *out_inode = inode;
    return ext4_commit(fs);
}

/* Buat hard link. Direktori tidak boleh di-hardlink (sama seperti POSIX). */
int ext4_link(ext4_fs_t *fs, uint32_t parent_ino, const char *name,
              uint32_t target_ino) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;
    if (!name) return EXT4_ERR_INVAL;
    size_t name_len = strlen(name);
    if (name_len == 0 || name_len > 255) return EXT4_ERR_INVAL;
    if (strchr(name, '/')) return EXT4_ERR_INVAL;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return EXT4_ERR_INVAL;

    ext4_inode_t parent;
    int err = ext4_read_inode(fs, parent_ino, &parent);
    if (err != EXT4_OK) return err;
    if (!inode_is_dir(&parent)) return EXT4_ERR_NOT_DIR;

    ext4_inode_t target;
    err = ext4_read_inode(fs, target_ino, &target);
    if (err != EXT4_OK) return err;
    if (inode_is_dir(&target) || target.i_links_count == 0 ||
        target.i_dtime != 0) {
        return EXT4_ERR_INVAL;
    }
    if (target.i_links_count >= 65000) return EXT4_ERR_NO_SPACE;

    uint32_t existing = 0;
    uint8_t existing_type = 0;
    err = ext4_dir_lookup(fs, &parent, name, &existing, &existing_type);
    if (err == EXT4_OK) return EXT4_ERR_EXISTS;
    if (err != EXT4_ERR_NOT_FOUND) return err;

    err = dir_add_entry(fs, parent_ino, name, target_ino,
                        inode_file_type(&target));
    if (err != EXT4_OK) return err;

    target.i_links_count++;
    target.i_ctime = ext4_now_unix();
    err = ext4_write_inode(fs, target_ino, &target);
    if (err != EXT4_OK) {
        (void)dir_remove_entry(fs, parent_ino, name);
        return err;
    }
    return ext4_commit(fs);
}

/* Buat symbolic link. Target <= 60 byte memakai fast symlink (disimpan di
 * i_block); target yang lebih panjang memakai satu extent tree biasa. */
int ext4_symlink(ext4_fs_t *fs, uint32_t parent_ino, const char *name,
                 const char *target, uint32_t target_len, uint32_t *out_ino,
                 ext4_inode_t *out_inode) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;
    if (!name || !target) return EXT4_ERR_INVAL;
    size_t name_len = strlen(name);
    if (name_len == 0 || name_len > 255) return EXT4_ERR_INVAL;
    if (strchr(name, '/')) return EXT4_ERR_INVAL;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return EXT4_ERR_INVAL;
    if (target_len == 0 || target_len > 4096) return EXT4_ERR_INVAL;

    ext4_inode_t parent;
    int err = ext4_read_inode(fs, parent_ino, &parent);
    if (err != EXT4_OK) return err;
    if (!inode_is_dir(&parent)) return EXT4_ERR_NOT_DIR;

    uint32_t existing = 0;
    uint8_t existing_type = 0;
    err = ext4_dir_lookup(fs, &parent, name, &existing, &existing_type);
    if (err == EXT4_OK) return EXT4_ERR_EXISTS;
    if (err != EXT4_ERR_NOT_FOUND) return err;

    uint32_t ino = 0;
    err = ext4_alloc_inode(fs, &ino);
    if (err != EXT4_OK) return err;

    ext4_inode_t inode;
    memset(&inode, 0, sizeof(inode));
    inode.i_mode = EXT4_S_IFLNK | 0777;
    inode.i_links_count = 1;
    inode.i_atime = inode.i_ctime = inode.i_mtime = ext4_now_unix();
    inode.i_extra_isize = (fs->inode_size > EXT4_GOOD_OLD_INODE_SIZE) ? 32 : 0;
    inode_set_size(&inode, target_len);

    bool fast = target_len <= 60;
    uint64_t *data_blocks = NULL;
    uint32_t data_count = 0;
    extent_list_t extents;
    memset(&extents, 0, sizeof(extents));

    if (fast) {
        inode.i_flags = 0;
        inode_set_blocks(&inode, 0);
        memcpy(inode.i_block, target, target_len);
        err = write_new_inode(fs, ino, &inode);
        if (err != EXT4_OK) {
            (void)ext4_free_inode(fs, ino);
            return err;
        }
    } else {
        uint32_t bs = fs->block_size;
        uint32_t nblocks = (target_len + bs - 1) / bs;
        data_blocks = (uint64_t *)EXT4_WALLOC((size_t)nblocks * sizeof(uint64_t));
        if (!data_blocks) {
            (void)ext4_free_inode(fs, ino);
            return EXT4_ERR_NOMEM;
        }

        inode.i_flags = EXT4_EXTENTS_FL;
        wr16(inode.i_block, EXT4_EXT_MAGIC);
        wr16(inode.i_block + 2, 0);
        wr16(inode.i_block + 4, 4);
        wr16(inode.i_block + 6, 0);

        uint8_t *block = (uint8_t *)EXT4_WALLOC(bs);
        if (!block) {
            EXT4_WFREE(data_blocks);
            (void)ext4_free_inode(fs, ino);
            return EXT4_ERR_NOMEM;
        }

        err = write_new_inode(fs, ino, &inode);
        if (err != EXT4_OK) {
            EXT4_WFREE(block);
            EXT4_WFREE(data_blocks);
            (void)ext4_free_inode(fs, ino);
            return err;
        }

        for (uint32_t i = 0; i < nblocks; i++) {
            uint64_t phys = 0;
            err = ext4_alloc_block(fs, &phys);
            if (err != EXT4_OK) break;
            data_blocks[data_count++] = phys;

            uint32_t offset = i * bs;
            uint32_t chunk = target_len - offset;
            if (chunk > bs) chunk = bs;
            memset(block, 0, bs);
            memcpy(block, target + offset, chunk);
            err = dev_write_data(fs, phys * bs, block, bs);
            if (err != EXT4_OK) break;
        }
        EXT4_WFREE(block);

        if (err == EXT4_OK) {
            for (uint32_t i = 0; i < data_count; i++) {
                extent_rec_t rec;
                rec.logical = i;
                rec.length = 1;
                rec.physical = data_blocks[i];
                rec.unwritten = false;
                err = extent_list_insert(&extents, rec);
                if (err != EXT4_OK) break;
            }
        }
        if (err == EXT4_OK) {
            err = set_inode_extents(fs, ino, &inode, &extents);
        }
        extent_list_free(&extents);
        if (err != EXT4_OK) {
            for (uint32_t i = 0; i < data_count; i++) {
                (void)ext4_free_block(fs, data_blocks[i]);
            }
            EXT4_WFREE(data_blocks);
            (void)ext4_free_inode(fs, ino);
            return err;
        }
        EXT4_WFREE(data_blocks);
    }

    err = dir_add_entry(fs, parent_ino, name, ino, EXT4_FT_SYMLINK);
    if (err != EXT4_OK) {
        if (!fast) {
            extent_list_t cleanup;
            if (collect_extents(fs, &inode, &cleanup) == EXT4_OK) {
                for (uint32_t i = 0; i < cleanup.count; i++) {
                    for (uint32_t j = 0; j < cleanup.items[i].length; j++) {
                        (void)ext4_free_block(fs,
                                              cleanup.items[i].physical + j);
                    }
                }
                extent_list_free(&cleanup);
            }
        }
        (void)ext4_free_inode(fs, ino);
        return err;
    }

    if (out_ino) *out_ino = ino;
    if (out_inode) *out_inode = inode;
    return ext4_commit(fs);
}

int ext4_readlink(ext4_fs_t *fs, uint32_t ino, char *buf, uint32_t buf_size,
                  uint32_t *out_len) {
    if (!fs || !buf || buf_size == 0) return EXT4_ERR_INVAL;

    ext4_inode_t inode;
    int err = ext4_read_inode(fs, ino, &inode);
    if (err != EXT4_OK) return err;
    if ((inode.i_mode & EXT4_S_IFMT) != EXT4_S_IFLNK) return EXT4_ERR_INVAL;

    uint64_t size = inode_get_size(&inode);
    if (size >= buf_size) return EXT4_ERR_NO_SPACE;

    uint32_t got = 0;
    err = ext4_read_file(fs, &inode, 0, buf, (uint32_t)size, &got);
    if (err != EXT4_OK) return err;
    buf[got] = '\0';
    if (out_len) *out_len = got;
    return EXT4_OK;
}

int ext4_unlink(ext4_fs_t *fs, uint32_t parent_ino, const char *name, bool is_dir) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;
    if (!name) return EXT4_ERR_INVAL;

    ext4_inode_t parent;
    int err = ext4_read_inode(fs, parent_ino, &parent);
    if (err != EXT4_OK) return err;
    if (!inode_is_dir(&parent)) return EXT4_ERR_NOT_DIR;

    uint32_t ino = 0;
    uint8_t type = 0;
    err = ext4_dir_lookup(fs, &parent, name, &ino, &type);
    if (err != EXT4_OK) return err;
    if (ino == EXT4_ROOT_INO) return EXT4_ERR_INVAL;

    ext4_inode_t inode;
    err = ext4_read_inode(fs, ino, &inode);
    if (err != EXT4_OK) return err;
    bool entry_is_dir = inode_is_dir(&inode);
    if (entry_is_dir != is_dir) return EXT4_ERR_INVAL;

    if (entry_is_dir) {
        bool empty = false;
        err = ext4_dir_is_empty(fs, ino, &empty);
        if (err != EXT4_OK) return err;
        if (!empty) return EXT4_ERR_NOT_EMPTY;
    }

    err = dir_remove_entry(fs, parent_ino, name);
    if (err != EXT4_OK) return err;

    if (entry_is_dir) {
        err = free_inode_data(fs, &inode);
        if (err != EXT4_OK) return err;
        err = ext4_free_inode(fs, ino);
        if (err != EXT4_OK) return err;
        err = ext4_read_inode(fs, parent_ino, &parent);
        if (err != EXT4_OK) return err;
        if (parent.i_links_count > 1) parent.i_links_count--;
        uint32_t group = (ino - 1) / fs->sb.s_inodes_per_group;
        ext4_group_desc_t *gd = &fs->groups[group];
        uint32_t used = gd_used_dirs(gd, fs->is_64bit);
        if (used > 0) gd_set_used_dirs(gd, used - 1, fs->is_64bit);
    } else {
        if (inode.i_links_count > 1) {
            inode.i_links_count--;
            inode.i_ctime = ext4_now_unix();
            err = ext4_write_inode(fs, ino, &inode);
        } else {
            err = free_inode_data(fs, &inode);
            if (err == EXT4_OK) err = ext4_free_inode(fs, ino);
        }
        if (err != EXT4_OK) return err;
        err = ext4_read_inode(fs, parent_ino, &parent);
        if (err != EXT4_OK) return err;
    }

    touch_inode(&parent);
    err = ext4_write_inode(fs, parent_ino, &parent);
    if (err != EXT4_OK) return err;
    return ext4_commit(fs);
}

int ext4_rename(ext4_fs_t *fs, uint32_t old_parent, const char *old_name,
                uint32_t new_parent, const char *new_name, bool replace) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;
    if (!old_name || !new_name) return EXT4_ERR_INVAL;
    size_t old_len = strlen(old_name);
    size_t new_len = strlen(new_name);
    if (old_len == 0 || old_len > 255 || new_len == 0 || new_len > 255) return EXT4_ERR_INVAL;
    if (strchr(old_name, '/') || strchr(new_name, '/')) return EXT4_ERR_INVAL;
    if (old_parent == new_parent && strcmp(old_name, new_name) == 0) return EXT4_OK;

    ext4_inode_t src;
    uint32_t src_ino = 0;
    uint8_t src_type = 0;
    int err = ext4_read_inode(fs, old_parent, &src);
    if (err != EXT4_OK) return err;
    if (!inode_is_dir(&src)) return EXT4_ERR_NOT_DIR;
    err = ext4_dir_lookup(fs, &src, old_name, &src_ino, &src_type);
    if (err != EXT4_OK) return err;
    err = ext4_read_inode(fs, src_ino, &src);
    if (err != EXT4_OK) return err;
    bool src_is_dir = inode_is_dir(&src);
    if (src_is_dir && src_ino == EXT4_ROOT_INO) return EXT4_ERR_INVAL;

    ext4_inode_t new_parent_inode;
    err = ext4_read_inode(fs, new_parent, &new_parent_inode);
    if (err != EXT4_OK) return err;
    if (!inode_is_dir(&new_parent_inode)) return EXT4_ERR_NOT_DIR;

    uint32_t dst_ino = 0;
    uint8_t dst_type = 0;
    err = ext4_dir_lookup(fs, &new_parent_inode, new_name, &dst_ino, &dst_type);
    if (err == EXT4_OK) {
        if (!replace) return EXT4_ERR_EXISTS;
        if (dst_ino == src_ino) return EXT4_ERR_EXISTS;

        ext4_inode_t dst;
        err = ext4_read_inode(fs, dst_ino, &dst);
        if (err != EXT4_OK) return err;
        bool dst_is_dir = inode_is_dir(&dst);
        if (dst_is_dir != src_is_dir) return EXT4_ERR_INVAL;
        if (dst_is_dir) {
            if (dst_ino == EXT4_ROOT_INO) return EXT4_ERR_INVAL;
            bool empty = false;
            err = ext4_dir_is_empty(fs, dst_ino, &empty);
            if (err != EXT4_OK) return err;
            if (!empty) return EXT4_ERR_NOT_EMPTY;
        }

        err = dir_remove_entry(fs, new_parent, new_name);
        if (err != EXT4_OK) return err;

        if (!dst_is_dir && dst.i_links_count > 1) {
            dst.i_links_count--;
            dst.i_ctime = ext4_now_unix();
            err = ext4_write_inode(fs, dst_ino, &dst);
        } else {
            err = free_inode_data(fs, &dst);
            if (err == EXT4_OK) err = ext4_free_inode(fs, dst_ino);
        }
        if (err != EXT4_OK) return err;

        if (dst_is_dir) {
            err = ext4_read_inode(fs, new_parent, &new_parent_inode);
            if (err != EXT4_OK) return err;
            if (new_parent_inode.i_links_count > 1) new_parent_inode.i_links_count--;
            err = ext4_write_inode(fs, new_parent, &new_parent_inode);
            if (err != EXT4_OK) return err;
            uint32_t group = (dst_ino - 1) / fs->sb.s_inodes_per_group;
            ext4_group_desc_t *gd = &fs->groups[group];
            uint32_t used = gd_used_dirs(gd, fs->is_64bit);
            if (used > 0) gd_set_used_dirs(gd, used - 1, fs->is_64bit);
        }
    } else if (err != EXT4_ERR_NOT_FOUND) {
        return err;
    }

    err = dir_remove_entry(fs, old_parent, old_name);
    if (err != EXT4_OK) return err;
    err = dir_add_entry(fs, new_parent, new_name, src_ino, src_type);
    if (err != EXT4_OK) return err;

    if (src_is_dir) {
        err = set_dir_dotdot(fs, src_ino, new_parent);
        if (err != EXT4_OK) return err;

        if (old_parent != new_parent) {
            ext4_inode_t oldp;
            err = ext4_read_inode(fs, old_parent, &oldp);
            if (err != EXT4_OK) return err;
            if (oldp.i_links_count > 1) oldp.i_links_count--;
            touch_inode(&oldp);
            err = ext4_write_inode(fs, old_parent, &oldp);
            if (err != EXT4_OK) return err;

            err = ext4_read_inode(fs, new_parent, &new_parent_inode);
            if (err != EXT4_OK) return err;
            new_parent_inode.i_links_count++;
            touch_inode(&new_parent_inode);
            err = ext4_write_inode(fs, new_parent, &new_parent_inode);
            if (err != EXT4_OK) return err;

            uint32_t old_group = (src_ino - 1) / fs->sb.s_inodes_per_group;
            uint32_t new_group = (src_ino - 1) / fs->sb.s_inodes_per_group;
            (void)old_group; (void)new_group;
            /* used_dirs_count tidak berubah saat direktori pindah parent. */
        }
    }

    src.i_ctime = ext4_now_unix();
    err = ext4_write_inode(fs, src_ino, &src);
    if (err != EXT4_OK) return err;

    return ext4_commit(fs);
}

/* ---------------------------------------------------------------- paths */

static int split_parent_path(const char *path, char **out_parent, char **out_name) {
    if (!path) return EXT4_ERR_INVAL;
    size_t len = strlen(path);
    if (len == 0 || len > 4096) return EXT4_ERR_INVAL;

    char *buf = (char *)EXT4_WALLOC(len + 1);
    if (!buf) return EXT4_ERR_NOMEM;
    memcpy(buf, path, len + 1);
    for (size_t i = 0; i < len; i++) {
        if (buf[i] == '\\') buf[i] = '/';
    }

    char *p = buf;
    while (*p == '/') p++;
    size_t plen = strlen(p);
    while (plen > 0 && p[plen - 1] == '/') p[--plen] = '\0';
    if (*p == '\0') {
        EXT4_WFREE(buf);
        return EXT4_ERR_INVAL;
    }

    char *slash = strrchr(p, '/');
    char *parent = NULL;
    char *name = NULL;
    if (!slash) {
        parent = (char *)EXT4_WALLOC(2);
        name = (char *)EXT4_WALLOC(plen + 1);
        if (parent) { parent[0] = '/'; parent[1] = '\0'; }
        if (name) memcpy(name, p, plen + 1);
    } else {
        *slash = '\0';
        const char *pp = (slash == p) ? "/" : p;
        size_t pplen = strlen(pp);
        parent = (char *)EXT4_WALLOC(pplen + 1);
        name = (char *)EXT4_WALLOC(strlen(slash + 1) + 1);
        if (parent) memcpy(parent, pp, pplen + 1);
        if (name) memcpy(name, slash + 1, strlen(slash + 1) + 1);
        *slash = '/';
    }
    EXT4_WFREE(buf);

    if (!parent || !name) {
        if (parent) EXT4_WFREE(parent);
        if (name) EXT4_WFREE(name);
        return EXT4_ERR_NOMEM;
    }
    if (strlen(name) == 0 || strlen(name) > 255 ||
        strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        EXT4_WFREE(parent);
        EXT4_WFREE(name);
        return EXT4_ERR_INVAL;
    }
    *out_parent = parent;
    *out_name = name;
    return EXT4_OK;
}

int ext4_create_path(ext4_fs_t *fs, const char *path, uint16_t perm,
                     bool is_dir, uint32_t *out_ino, ext4_inode_t *out_inode) {
    char *parent_path = NULL;
    char *name = NULL;
    int err = split_parent_path(path, &parent_path, &name);
    if (err != EXT4_OK) return err;

    uint32_t parent_ino = 0;
    ext4_inode_t parent;
    err = ext4_resolve_path(fs, parent_path, &parent_ino, &parent);
    if (err == EXT4_OK) {
        err = ext4_create(fs, parent_ino, name, perm, is_dir, out_ino, out_inode);
    }
    EXT4_WFREE(parent_path);
    EXT4_WFREE(name);
    return err;
}

int ext4_link_path(ext4_fs_t *fs, const char *src, const char *dst) {
    if (!src || !dst) return EXT4_ERR_INVAL;

    uint32_t target_ino = 0;
    ext4_inode_t target;
    int err = ext4_resolve_path(fs, src, &target_ino, &target);
    if (err != EXT4_OK) return err;

    char *parent_path = NULL;
    char *name = NULL;
    err = split_parent_path(dst, &parent_path, &name);
    if (err != EXT4_OK) return err;

    uint32_t parent_ino = 0;
    ext4_inode_t parent;
    err = ext4_resolve_path(fs, parent_path, &parent_ino, &parent);
    if (err == EXT4_OK) {
        err = ext4_link(fs, parent_ino, name, target_ino);
    }
    EXT4_WFREE(parent_path);
    EXT4_WFREE(name);
    return err;
}

int ext4_symlink_path(ext4_fs_t *fs, const char *target, const char *path,
                      uint32_t *out_ino, ext4_inode_t *out_inode) {
    if (!target) return EXT4_ERR_INVAL;
    char *parent_path = NULL;
    char *name = NULL;
    int err = split_parent_path(path, &parent_path, &name);
    if (err != EXT4_OK) return err;

    uint32_t parent_ino = 0;
    ext4_inode_t parent;
    err = ext4_resolve_path(fs, parent_path, &parent_ino, &parent);
    if (err == EXT4_OK) {
        err = ext4_symlink(fs, parent_ino, name, target,
                           (uint32_t)strlen(target), out_ino, out_inode);
    }
    EXT4_WFREE(parent_path);
    EXT4_WFREE(name);
    return err;
}

/* Konversi file reguler kosong menjadi symlink tanpa mengganti nomor inode.
 * Syarat ketat (ukuran 0, nlink 1, tanpa blok/inline data) mencegah data
 * atau hardlink lain ikut berubah. Dipakai FSCTL_SET_REPARSE_POINT. */
/* Tulis target symlink ke inode yang sudah dialokasikan. Mode, link count,
 * ukuran, dan blok ditimpa; isi i_block lama diabaikan. Pemanggil bertanggung
 * jawab membebaskan data inode lama, sebelum atau sesudah helper ini. */
static int write_symlink_inode(ext4_fs_t *fs, uint32_t ino,
                               ext4_inode_t *inode, const char *target,
                               uint32_t target_len) {
    int err;

    inode->i_mode = EXT4_S_IFLNK | 0777;
    inode->i_links_count = 1;
    inode->i_flags = 0;
    inode_set_size(inode, target_len);
    memset(inode->i_block, 0, sizeof(inode->i_block));
    inode_set_blocks(inode, 0);
    touch_inode(inode);

    if (target_len <= 60) {
        memcpy(inode->i_block, target, target_len);
        return ext4_write_inode(fs, ino, inode);
    }

    uint32_t bs = fs->block_size;
    uint32_t nblocks = (target_len + bs - 1) / bs;
    uint64_t *data_blocks =
        (uint64_t *)EXT4_WALLOC((size_t)nblocks * sizeof(uint64_t));
    uint8_t *block = (uint8_t *)EXT4_WALLOC(bs);
    extent_list_t extents;
    uint32_t data_count = 0;

    memset(&extents, 0, sizeof(extents));
    if (!data_blocks || !block) {
        if (data_blocks) EXT4_WFREE(data_blocks);
        if (block) EXT4_WFREE(block);
        return EXT4_ERR_NOMEM;
    }

    inode->i_flags = EXT4_EXTENTS_FL;
    wr16(inode->i_block, EXT4_EXT_MAGIC);
    wr16(inode->i_block + 2, 0);
    wr16(inode->i_block + 4, 4);
    wr16(inode->i_block + 6, 0);

    err = EXT4_OK;
    for (uint32_t i = 0; i < nblocks; i++) {
        uint64_t phys = 0;
        err = ext4_alloc_block(fs, &phys);
        if (err != EXT4_OK) break;
        data_blocks[data_count++] = phys;

        uint32_t offset = i * bs;
        uint32_t chunk = target_len - offset;
        if (chunk > bs) chunk = bs;
        memset(block, 0, bs);
        memcpy(block, target + offset, chunk);
        err = dev_write_data(fs, phys * bs, block, bs);
        if (err != EXT4_OK) break;
    }

    if (err == EXT4_OK) {
        for (uint32_t i = 0; i < data_count; i++) {
            extent_rec_t rec;
            rec.logical = i;
            rec.length = 1;
            rec.physical = data_blocks[i];
            rec.unwritten = false;
            err = extent_list_insert(&extents, rec);
            if (err != EXT4_OK) break;
        }
    }
    if (err == EXT4_OK) {
        err = set_inode_extents(fs, ino, inode, &extents);
    }
    extent_list_free(&extents);
    EXT4_WFREE(block);
    if (err != EXT4_OK) {
        for (uint32_t i = 0; i < data_count; i++) {
            (void)ext4_free_block(fs, data_blocks[i]);
        }
    }
    EXT4_WFREE(data_blocks);
    return err;
}

int ext4_convert_symlink_path(ext4_fs_t *fs, const char *path,
                              const char *target, uint32_t target_len) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;
    if (!path || !target) return EXT4_ERR_INVAL;
    if (target_len == 0 || target_len > 4096) return EXT4_ERR_INVAL;

    char *parent_path = NULL;
    char *name = NULL;
    int err = split_parent_path(path, &parent_path, &name);
    if (err != EXT4_OK) return err;

    uint32_t parent_ino = 0;
    ext4_inode_t parent;
    err = ext4_resolve_path(fs, parent_path, &parent_ino, &parent);
    if (err != EXT4_OK) goto out;

    uint32_t ino = 0;
    uint8_t entry_type = 0;
    err = ext4_dir_lookup(fs, &parent, name, &ino, &entry_type);
    if (err != EXT4_OK) goto out;
    if (ino == 0) {
        err = EXT4_ERR_NOT_FOUND;
        goto out;
    }

    ext4_inode_t inode;
    err = ext4_read_inode(fs, ino, &inode);
    if (err != EXT4_OK) goto out;

    if ((inode.i_mode & EXT4_S_IFMT) != EXT4_S_IFREG ||
        inode_get_size(&inode) != 0 || inode.i_links_count != 1 ||
        (inode.i_flags & EXT4_INLINE_DATA_FL)) {
        err = EXT4_ERR_INVAL;
        goto out;
    }
    if ((((uint64_t)inode.i_blocks_high << 32) | inode.i_blocks_lo) != 0) {
        err = EXT4_ERR_INVAL;
        goto out;
    }

    ext4_inode_t new_inode = inode;
    err = write_symlink_inode(fs, ino, &new_inode, target, target_len);
    if (err != EXT4_OK) goto out;

    err = dir_set_entry_type(fs, parent_ino, name, EXT4_FT_SYMLINK);
    if (err != EXT4_OK) goto out;

    err = ext4_commit(fs);

out:
    EXT4_WFREE(parent_path);
    EXT4_WFREE(name);
    return err;
}

int ext4_convert_dir_symlink_path(ext4_fs_t *fs, const char *path,
                                  const char *target, uint32_t target_len) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;
    if (!path || !target) return EXT4_ERR_INVAL;
    if (target_len == 0 || target_len > 4096) return EXT4_ERR_INVAL;

    char *parent_path = NULL;
    char *name = NULL;
    int err = split_parent_path(path, &parent_path, &name);
    if (err != EXT4_OK) return err;

    uint32_t parent_ino = 0;
    ext4_inode_t parent;
    err = ext4_resolve_path(fs, parent_path, &parent_ino, &parent);
    if (err != EXT4_OK) goto out;

    uint32_t ino = 0;
    uint8_t entry_type = 0;
    err = ext4_dir_lookup(fs, &parent, name, &ino, &entry_type);
    if (err != EXT4_OK) goto out;
    if (ino == 0 || ino == EXT4_ROOT_INO) {
        err = EXT4_ERR_INVAL;
        goto out;
    }

    ext4_inode_t inode;
    err = ext4_read_inode(fs, ino, &inode);
    if (err != EXT4_OK) goto out;

    /* Hanya direktori kosong: nlink 2 berarti belum ada subdirektori, dan
     * ext4_dir_is_empty memastikan tidak ada entri lain. Inline data dan
     * indeks HTree ditolak agar pembebasan blok tidak salah tafsir. */
    if (!inode_is_dir(&inode)) {
        err = EXT4_ERR_NOT_DIR;
        goto out;
    }
    if (inode.i_links_count != 2 ||
        (inode.i_flags & (EXT4_INLINE_DATA_FL | EXT4_INDEX_FL))) {
        err = EXT4_ERR_INVAL;
        goto out;
    }

    bool empty = false;
    err = ext4_dir_is_empty(fs, ino, &empty);
    if (err != EXT4_OK) goto out;
    if (!empty) {
        err = EXT4_ERR_NOT_EMPTY;
        goto out;
    }

    ext4_inode_t new_inode = inode;
    err = free_inode_data(fs, &new_inode);
    if (err != EXT4_OK) goto out;

    err = write_symlink_inode(fs, ino, &new_inode, target, target_len);
    if (err != EXT4_OK) goto out;

    err = dir_set_entry_type(fs, parent_ino, name, EXT4_FT_SYMLINK);
    if (err != EXT4_OK) goto out;

    /* Direktori yang dikonversi tidak lagi menyumbang link ".." ke induk. */
    err = ext4_read_inode(fs, parent_ino, &parent);
    if (err != EXT4_OK) goto out;
    if (parent.i_links_count > 1) parent.i_links_count--;
    touch_inode(&parent);
    err = ext4_write_inode(fs, parent_ino, &parent);
    if (err != EXT4_OK) goto out;

    {
        uint32_t group = (ino - 1) / fs->sb.s_inodes_per_group;
        ext4_group_desc_t *gd = &fs->groups[group];
        uint32_t used = gd_used_dirs(gd, fs->is_64bit);
        if (used > 0) gd_set_used_dirs(gd, used - 1, fs->is_64bit);
    }

    err = ext4_commit(fs);

out:
    EXT4_WFREE(parent_path);
    EXT4_WFREE(name);
    return err;
}

int ext4_replace_symlink_path(ext4_fs_t *fs, const char *path,
                              const char *target, uint32_t target_len) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;
    if (!path || !target) return EXT4_ERR_INVAL;
    if (target_len == 0 || target_len > 4096) return EXT4_ERR_INVAL;

    char *parent_path = NULL;
    char *name = NULL;
    int err = split_parent_path(path, &parent_path, &name);
    if (err != EXT4_OK) return err;

    uint32_t parent_ino = 0;
    ext4_inode_t parent;
    err = ext4_resolve_path(fs, parent_path, &parent_ino, &parent);
    if (err != EXT4_OK) goto out;

    uint32_t ino = 0;
    uint8_t entry_type = 0;
    err = ext4_dir_lookup(fs, &parent, name, &ino, &entry_type);
    if (err != EXT4_OK) goto out;
    if (ino == 0) {
        err = EXT4_ERR_NOT_FOUND;
        goto out;
    }

    ext4_inode_t inode;
    err = ext4_read_inode(fs, ino, &inode);
    if (err != EXT4_OK) goto out;

    /* Hanya symlink dengan satu nama. Hardlink symlink tidak diubah karena
     * target reparse point melekat pada inode dan akan mengubah alias lain. */
    if ((inode.i_mode & EXT4_S_IFMT) != EXT4_S_IFLNK ||
        inode.i_links_count != 1) {
        err = EXT4_ERR_INVAL;
        goto out;
    }

    ext4_inode_t old_inode = inode;
    ext4_inode_t new_inode = inode;

    /* Tulis inode baru lebih dulu; blok symlink lama baru dibebaskan setelah
     * inode baru tersimpan. Dengan urutan ini kegagalan alokasi tidak membuat
     * inode on-disk menunjuk blok yang sudah dibebaskan (paling buruk blok
     * lama sementara bocor dan diperbaiki fsck). */
    err = write_symlink_inode(fs, ino, &new_inode, target, target_len);
    if (err != EXT4_OK) goto out;

    err = free_inode_data(fs, &old_inode);
    if (err != EXT4_OK) goto out;

    err = ext4_commit(fs);

out:
    EXT4_WFREE(parent_path);
    EXT4_WFREE(name);
    return err;
}

int ext4_revert_symlink_path(ext4_fs_t *fs, const char *path) {
    if (!fs || !fs->writable) return EXT4_ERR_READ_ONLY;
    if (!path) return EXT4_ERR_INVAL;

    char *parent_path = NULL;
    char *name = NULL;
    int err = split_parent_path(path, &parent_path, &name);
    if (err != EXT4_OK) return err;

    uint32_t parent_ino = 0;
    ext4_inode_t parent;
    err = ext4_resolve_path(fs, parent_path, &parent_ino, &parent);
    if (err != EXT4_OK) goto out;

    uint32_t ino = 0;
    uint8_t entry_type = 0;
    err = ext4_dir_lookup(fs, &parent, name, &ino, &entry_type);
    if (err != EXT4_OK) goto out;
    if (ino == 0) {
        err = EXT4_ERR_NOT_FOUND;
        goto out;
    }

    ext4_inode_t inode;
    err = ext4_read_inode(fs, ino, &inode);
    if (err != EXT4_OK) goto out;

    /* Hanya symlink dengan satu nama. Hardlink symlink tidak dikonversi
     * karena akan mengubah arti alias lain yang menunjuk inode sama. */
    if ((inode.i_mode & EXT4_S_IFMT) != EXT4_S_IFLNK ||
        inode.i_links_count != 1) {
        err = EXT4_ERR_INVAL;
        goto out;
    }

    ext4_inode_t new_inode = inode;
    err = free_inode_data(fs, &new_inode);
    if (err != EXT4_OK) goto out;

    new_inode.i_mode = EXT4_S_IFREG | 0666;
    new_inode.i_links_count = 1;
    new_inode.i_flags = EXT4_EXTENTS_FL;
    inode_set_size(&new_inode, 0);
    inode_set_blocks(&new_inode, 0);
    touch_inode(&new_inode);

    err = ext4_write_inode(fs, ino, &new_inode);
    if (err != EXT4_OK) goto out;

    err = dir_set_entry_type(fs, parent_ino, name, EXT4_FT_REG_FILE);
    if (err != EXT4_OK) goto out;

    err = ext4_commit(fs);

out:
    EXT4_WFREE(parent_path);
    EXT4_WFREE(name);
    return err;
}

int ext4_readlink_path(ext4_fs_t *fs, const char *path, char *buf,
                       uint32_t buf_size, uint32_t *out_len) {
    uint32_t ino = 0;
    ext4_inode_t inode;
    int err = ext4_resolve_path(fs, path, &ino, &inode);
    if (err != EXT4_OK) return err;
    return ext4_readlink(fs, ino, buf, buf_size, out_len);
}

int ext4_truncate_path(ext4_fs_t *fs, const char *path, uint64_t new_size) {
    uint32_t ino = 0;
    ext4_inode_t inode;
    int err = ext4_resolve_path(fs, path, &ino, &inode);
    if (err != EXT4_OK) return err;
    return ext4_truncate(fs, ino, new_size);
}

int ext4_unlink_path(ext4_fs_t *fs, const char *path, bool is_dir) {
    char *parent_path = NULL;
    char *name = NULL;
    int err = split_parent_path(path, &parent_path, &name);
    if (err != EXT4_OK) return err;

    uint32_t parent_ino = 0;
    ext4_inode_t parent;
    err = ext4_resolve_path(fs, parent_path, &parent_ino, &parent);
    if (err == EXT4_OK) {
        err = ext4_unlink(fs, parent_ino, name, is_dir);
    }
    EXT4_WFREE(parent_path);
    EXT4_WFREE(name);
    return err;
}

int ext4_rename_path(ext4_fs_t *fs, const char *src, const char *dst, bool replace) {
    char *old_parent_path = NULL;
    char *old_name = NULL;
    char *new_parent_path = NULL;
    char *new_name = NULL;
    int err = split_parent_path(src, &old_parent_path, &old_name);
    if (err != EXT4_OK) return err;
    err = split_parent_path(dst, &new_parent_path, &new_name);
    if (err != EXT4_OK) {
        EXT4_WFREE(old_parent_path);
        EXT4_WFREE(old_name);
        return err;
    }

    uint32_t old_parent = 0;
    uint32_t new_parent = 0;
    ext4_inode_t tmp;
    err = ext4_resolve_path(fs, old_parent_path, &old_parent, &tmp);
    if (err == EXT4_OK) {
        err = ext4_resolve_path(fs, new_parent_path, &new_parent, &tmp);
    }
    if (err == EXT4_OK) {
        err = ext4_rename(fs, old_parent, old_name, new_parent, new_name, replace);
    }
    EXT4_WFREE(old_parent_path);
    EXT4_WFREE(old_name);
    EXT4_WFREE(new_parent_path);
    EXT4_WFREE(new_name);
    return err;
}
