#include "ext4_core.h"
#include "ext4_crc32c.h"
#include <string.h>

#if defined(_KERNEL_MODE) || defined(NTDDK)
#include <ntifs.h>
#define EXT4_ALLOC(sz) ExAllocatePool2(POOL_FLAG_NON_PAGED, (sz), '4txE')
#define EXT4_FREE(ptr) ExFreePoolWithTag((ptr), '4txE')
#else
#include <stdlib.h>
#define EXT4_ALLOC(sz) malloc(sz)
#define EXT4_FREE(ptr) free(ptr)
#endif

int ext4_mount(ext4_fs_t *fs, ext4_blkdev_t *dev) {
    if (!fs || !dev || !dev->read) {
        return EXT4_ERR_INVAL;
    }
    memset(fs, 0, sizeof(*fs));
    fs->dev = dev;

    /* Simpan superblock mentah agar field yang tidak dikenal tetap utuh. */
    fs->sb_raw = (uint8_t *)EXT4_ALLOC(EXT4_SUPER_SIZE);
    if (!fs->sb_raw) {
        return EXT4_ERR_NOMEM;
    }
    if (dev->read(dev, EXT4_SUPER_OFFSET, fs->sb_raw, EXT4_SUPER_SIZE) != 0) {
        EXT4_FREE(fs->sb_raw);
        fs->sb_raw = NULL;
        return EXT4_ERR_IO;
    }
    memcpy(&fs->sb, fs->sb_raw, sizeof(fs->sb));

    if (fs->sb.s_magic != EXT4_SUPER_MAGIC) {
        EXT4_FREE(fs->sb_raw);
        fs->sb_raw = NULL;
        return EXT4_ERR_CORRUPT;
    }

    /* Tolak feature yang belum didukung */
    uint32_t rejected = EXT4_FEATURE_INCOMPAT_INLINE_DATA |
                        EXT4_FEATURE_INCOMPAT_ENCRYPT |
                        EXT4_FEATURE_INCOMPAT_CASEFOLD;
    if (fs->sb.s_feature_incompat & rejected) {
        return EXT4_ERR_NOT_SUPPORTED;
    }

    fs->block_size = 1024U << fs->sb.s_log_block_size;
    fs->inode_size = (fs->sb.s_rev_level == 0) ? EXT4_GOOD_OLD_INODE_SIZE : fs->sb.s_inode_size;
    fs->is_64bit = (fs->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) != 0;
    fs->desc_size = fs->is_64bit ? (fs->sb.s_desc_size ? fs->sb.s_desc_size : 64) : 32;
    fs->gdt_block = (fs->block_size == 1024) ? 2 : 1;
    fs->has_metadata_csum = (fs->sb.s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) != 0;

    if (fs->has_metadata_csum) {
        if (fs->sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_CSUM_SEED) {
            fs->csum_seed = fs->sb.s_checksum_seed;
        } else {
            fs->csum_seed = ext4_crc32c(~0U, fs->sb.s_uuid, sizeof(fs->sb.s_uuid));
        }
    }

    uint64_t total_blocks = ((uint64_t)fs->sb.s_blocks_count_hi << 32) | fs->sb.s_blocks_count_lo;
    if (fs->sb.s_blocks_per_group == 0) {
        return EXT4_ERR_CORRUPT;
    }
    fs->groups_count = (uint32_t)((total_blocks - fs->sb.s_first_data_block + fs->sb.s_blocks_per_group - 1) / fs->sb.s_blocks_per_group);

    /* Baca Group Descriptor Table */
    uint32_t gdt_bytes = fs->groups_count * fs->desc_size;
    fs->gdt_raw = (uint8_t *)EXT4_ALLOC(gdt_bytes);
    if (!fs->gdt_raw) {
        EXT4_FREE(fs->sb_raw);
        fs->sb_raw = NULL;
        return EXT4_ERR_NOMEM;
    }

    if (dev->read(dev, fs->gdt_block * fs->block_size, fs->gdt_raw, gdt_bytes) != 0) {
        EXT4_FREE(fs->gdt_raw);
        fs->gdt_raw = NULL;
        EXT4_FREE(fs->sb_raw);
        fs->sb_raw = NULL;
        return EXT4_ERR_IO;
    }

    fs->groups = (ext4_group_desc_t *)EXT4_ALLOC(fs->groups_count * sizeof(ext4_group_desc_t));
    if (!fs->groups) {
        EXT4_FREE(fs->gdt_raw);
        fs->gdt_raw = NULL;
        EXT4_FREE(fs->sb_raw);
        fs->sb_raw = NULL;
        return EXT4_ERR_NOMEM;
    }

    for (uint32_t i = 0; i < fs->groups_count; i++) {
        uint8_t *src = fs->gdt_raw + i * fs->desc_size;
        memset(&fs->groups[i], 0, sizeof(ext4_group_desc_t));
        memcpy(&fs->groups[i], src, (fs->desc_size < sizeof(ext4_group_desc_t)) ? fs->desc_size : sizeof(ext4_group_desc_t));
    }

    fs->writable = false;
    fs->last_alloc_group = 0;
    return EXT4_OK;
}

void ext4_unmount(ext4_fs_t *fs) {
    if (!fs) {
        return;
    }

    /* Finalisasi hanya untuk mount R/W yang berhasil. Jalur gagal mount dan
     * replay memanggil ext4_unmount() dengan writable=false. */
    if (fs->writable) {
        int err = fs->write_error;
        if (err == EXT4_OK) {
            err = ext4_commit(fs);
        }
        if (err == EXT4_OK) {
            (void)ext4_set_state(fs, EXT4_VALID_FS);
        } else {
            fs->write_error = err;
            (void)ext4_set_state(fs, EXT4_ERROR_FS);
        }
        fs->writable = false;
    }

    ext4_journal_shutdown(fs);
    if (fs->block_bitmaps) {
        for (uint32_t i = 0; i < fs->groups_count; i++) {
            if (fs->block_bitmaps[i]) {
                EXT4_FREE(fs->block_bitmaps[i]);
            }
        }
        EXT4_FREE(fs->block_bitmaps);
        fs->block_bitmaps = NULL;
    }
    if (fs->inode_bitmaps) {
        for (uint32_t i = 0; i < fs->groups_count; i++) {
            if (fs->inode_bitmaps[i]) {
                EXT4_FREE(fs->inode_bitmaps[i]);
            }
        }
        EXT4_FREE(fs->inode_bitmaps);
        fs->inode_bitmaps = NULL;
    }
    if (fs->dirty_block_bitmaps) {
        EXT4_FREE(fs->dirty_block_bitmaps);
        fs->dirty_block_bitmaps = NULL;
    }
    if (fs->dirty_inode_bitmaps) {
        EXT4_FREE(fs->dirty_inode_bitmaps);
        fs->dirty_inode_bitmaps = NULL;
    }
    if (fs->groups) {
        EXT4_FREE(fs->groups);
        fs->groups = NULL;
    }
    if (fs->gdt_raw) {
        EXT4_FREE(fs->gdt_raw);
        fs->gdt_raw = NULL;
    }
    if (fs->sb_raw) {
        EXT4_FREE(fs->sb_raw);
        fs->sb_raw = NULL;
    }
    fs->writable = false;
}

int ext4_read_inode(ext4_fs_t *fs, uint32_t ino, ext4_inode_t *inode) {
    if (!fs || !inode || ino < 1 || ino > fs->sb.s_inodes_count) {
        return EXT4_ERR_INVAL;
    }

    uint32_t group = (ino - 1) / fs->sb.s_inodes_per_group;
    uint32_t index = (ino - 1) % fs->sb.s_inodes_per_group;
    if (group >= fs->groups_count) {
        return EXT4_ERR_CORRUPT;
    }

    uint64_t itable = ((uint64_t)fs->groups[group].bg_inode_table_hi << 32) | fs->groups[group].bg_inode_table_lo;
    uint64_t offset = itable * fs->block_size + (uint64_t)index * fs->inode_size;

    memset(inode, 0, sizeof(*inode));
    uint32_t to_copy = (fs->inode_size < sizeof(ext4_inode_t)) ? fs->inode_size : sizeof(ext4_inode_t);
    uint8_t *raw = (uint8_t *)EXT4_ALLOC(fs->inode_size);
    if (!raw) {
        return EXT4_ERR_NOMEM;
    }

    if (fs->dev->read(fs->dev, offset, raw, fs->inode_size) != 0) {
        EXT4_FREE(raw);
        return EXT4_ERR_IO;
    }

    memcpy(inode, raw, to_copy);
    EXT4_FREE(raw);
    return EXT4_OK;
}

static int ext4_extent_walk(ext4_fs_t *fs, const uint8_t *node_data, uint32_t iblock, uint64_t *pblock) {
    const ext4_extent_header_t *eh = (const ext4_extent_header_t *)node_data;
    if (eh->eh_magic != EXT4_EXT_MAGIC) {
        return EXT4_ERR_CORRUPT;
    }

    if (eh->eh_depth == 0) {
        const ext4_extent_t *ext = (const ext4_extent_t *)(node_data + sizeof(ext4_extent_header_t));
        for (uint16_t i = 0; i < eh->eh_entries; i++, ext++) {
            if (iblock >= ext->ee_block && iblock < ext->ee_block + ext->ee_len) {
                *pblock = (((uint64_t)ext->ee_start_hi) << 32 | ext->ee_start_lo) + (iblock - ext->ee_block);
                return EXT4_OK;
            }
        }
        return EXT4_ERR_NOT_FOUND;
    }

    /* Node internal: cari index */
    const ext4_extent_idx_t *idx = (const ext4_extent_idx_t *)(node_data + sizeof(ext4_extent_header_t));
    const ext4_extent_idx_t *target = NULL;
    for (uint16_t i = 0; i < eh->eh_entries; i++, idx++) {
        if (iblock >= idx->ei_block) {
            target = idx;
        } else {
            break;
        }
    }
    if (!target) {
        return EXT4_ERR_NOT_FOUND;
    }

    uint64_t next_block = (((uint64_t)target->ei_leaf_hi) << 32) | target->ei_leaf_lo;
    uint8_t *child = (uint8_t *)EXT4_ALLOC(fs->block_size);
    if (!child) {
        return EXT4_ERR_NOMEM;
    }

    if (fs->dev->read(fs->dev, next_block * fs->block_size, child, fs->block_size) != 0) {
        EXT4_FREE(child);
        return EXT4_ERR_IO;
    }

    int ret = ext4_extent_walk(fs, child, iblock, pblock);
    EXT4_FREE(child);
    return ret;
}

int ext4_extent_map(ext4_fs_t *fs, const ext4_inode_t *inode, uint32_t iblock, uint64_t *pblock) {
    if (!fs || !inode || !pblock) {
        return EXT4_ERR_INVAL;
    }

    if (inode->i_flags & EXT4_EXTENTS_FL) {
        return ext4_extent_walk(fs, inode->i_block, iblock, pblock);
    }

    /* Blok map klasik (direct/indirect sederhana) */
    const uint32_t *blocks = (const uint32_t *)inode->i_block;
    if (iblock < 12) {
        uint32_t phys = blocks[iblock];
        if (phys == 0) return EXT4_ERR_NOT_FOUND;
        *pblock = phys;
        return EXT4_OK;
    }

    /* Single indirect */
    uint32_t per_block = fs->block_size / 4;
    if (iblock < 12 + per_block) {
        uint32_t ind_phys = blocks[12];
        if (ind_phys == 0) return EXT4_ERR_NOT_FOUND;
        uint32_t *ind = (uint32_t *)EXT4_ALLOC(fs->block_size);
        if (!ind) return EXT4_ERR_NOMEM;
        if (fs->dev->read(fs->dev, (uint64_t)ind_phys * fs->block_size, ind, fs->block_size) != 0) {
            EXT4_FREE(ind);
            return EXT4_ERR_IO;
        }
        uint32_t phys = ind[iblock - 12];
        EXT4_FREE(ind);
        if (phys == 0) return EXT4_ERR_NOT_FOUND;
        *pblock = phys;
        return EXT4_OK;
    }

    return EXT4_ERR_NOT_SUPPORTED;
}

int ext4_read_file(ext4_fs_t *fs, const ext4_inode_t *inode, uint64_t offset, void *buf, uint32_t len, uint32_t *read_bytes) {
    if (!fs || !inode || !buf || !read_bytes) {
        return EXT4_ERR_INVAL;
    }

    uint64_t size = ((uint64_t)inode->i_size_high << 32) | inode->i_size_lo;
    *read_bytes = 0;

    /* Fast symlink: target disimpan langsung di i_block (maksimum 60 byte,
     * termasuk target tepat 60 byte). */
    if ((inode->i_mode & EXT4_S_IFMT) == EXT4_S_IFLNK &&
        inode->i_blocks_lo == 0 && inode->i_blocks_high == 0 &&
        size <= sizeof(inode->i_block)) {
        if (offset >= size) return EXT4_OK;
        if (offset + len > size) len = (uint32_t)(size - offset);
        memcpy(buf, (const char *)inode->i_block + offset, len);
        *read_bytes = len;
        return EXT4_OK;
    }

    if (offset >= size) {
        return EXT4_OK;
    }
    if (offset + len > size) {
        len = (uint32_t)(size - offset);
    }

    uint8_t *out = (uint8_t *)buf;
    uint32_t remaining = len;

    while (remaining > 0) {
        uint32_t iblock = (uint32_t)(offset / fs->block_size);
        uint32_t blk_off = (uint32_t)(offset % fs->block_size);
        uint32_t chunk = fs->block_size - blk_off;
        if (chunk > remaining) chunk = remaining;

        uint64_t pblock = 0;
        int err = ext4_extent_map(fs, inode, iblock, &pblock);
        if (err == EXT4_OK) {
            if (fs->dev->read(fs->dev, pblock * fs->block_size + blk_off, out, chunk) != 0) {
                return EXT4_ERR_IO;
            }
        } else if (err == EXT4_ERR_NOT_FOUND) {
            /* Sparse hole */
            memset(out, 0, chunk);
        } else {
            return err;
        }

        offset += chunk;
        out += chunk;
        remaining -= chunk;
        *read_bytes += chunk;
    }

    return EXT4_OK;
}

int ext4_dir_iterate(ext4_fs_t *fs, const ext4_inode_t *dir, ext4_dir_cb cb, void *ctx) {
    if (!fs || !dir || !cb) {
        return EXT4_ERR_INVAL;
    }
    if ((dir->i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) {
        return EXT4_ERR_NOT_DIR;
    }

    uint64_t dir_size = ((uint64_t)dir->i_size_high << 32) | dir->i_size_lo;
    uint32_t num_blocks = (uint32_t)((dir_size + fs->block_size - 1) / fs->block_size);

    uint8_t *blk = (uint8_t *)EXT4_ALLOC(fs->block_size);
    if (!blk) {
        return EXT4_ERR_NOMEM;
    }

    for (uint32_t iblock = 0; iblock < num_blocks; iblock++) {
        uint64_t pblock = 0;
        if (ext4_extent_map(fs, dir, iblock, &pblock) != EXT4_OK) {
            continue;
        }

        if (fs->dev->read(fs->dev, pblock * fs->block_size, blk, fs->block_size) != 0) {
            EXT4_FREE(blk);
            return EXT4_ERR_IO;
        }

        uint32_t offset = 0;
        while (offset + 8 <= fs->block_size) {
            const ext4_dir_entry_2_t *de = (const ext4_dir_entry_2_t *)(blk + offset);
            if (de->rec_len < 8 || offset + de->rec_len > fs->block_size) {
                break;
            }

            if (de->inode != 0 && de->name_len > 0) {
                char name_buf[256];
                memcpy(name_buf, de->name, de->name_len);
                name_buf[de->name_len] = '\0';

                int stop = cb(ctx, de->inode, de->file_type, name_buf, de->name_len);
                if (stop) {
                    EXT4_FREE(blk);
                    return EXT4_OK;
                }
            }
            offset += de->rec_len;
        }
    }

    EXT4_FREE(blk);
    return EXT4_OK;
}

typedef struct {
    const char *target;
    size_t      target_len;
    uint32_t    found_ino;
    uint8_t     found_type;
} lookup_ctx_t;

static int lookup_cb(void *ctx, uint32_t ino, uint8_t file_type, const char *name, uint8_t name_len) {
    lookup_ctx_t *l = (lookup_ctx_t *)ctx;
    if (name_len == l->target_len && memcmp(name, l->target, name_len) == 0) {
        l->found_ino = ino;
        l->found_type = file_type;
        return 1; /* Hentikan iterasi */
    }
    return 0;
}

int ext4_dir_lookup(ext4_fs_t *fs, const ext4_inode_t *dir, const char *name, uint32_t *out_ino, uint8_t *out_type) {
    if (!name || !out_ino) {
        return EXT4_ERR_INVAL;
    }

    lookup_ctx_t ctx;
    ctx.target = name;
    ctx.target_len = strlen(name);
    ctx.found_ino = 0;
    ctx.found_type = EXT4_FT_UNKNOWN;

    int ret = ext4_dir_iterate(fs, dir, lookup_cb, &ctx);
    if (ret != EXT4_OK) return ret;

    if (ctx.found_ino == 0) {
        return EXT4_ERR_NOT_FOUND;
    }

    *out_ino = ctx.found_ino;
    if (out_type) *out_type = ctx.found_type;
    return EXT4_OK;
}

int ext4_resolve_path(ext4_fs_t *fs, const char *path, uint32_t *out_ino, ext4_inode_t *out_inode) {
    if (!fs || !path || !out_ino || !out_inode) {
        return EXT4_ERR_INVAL;
    }

    uint32_t curr_ino = EXT4_ROOT_INO;
    ext4_inode_t curr_inode;
    int err = ext4_read_inode(fs, curr_ino, &curr_inode);
    if (err != EXT4_OK) return err;

    const char *p = path;
    while (*p == '/' || *p == '\\') p++;

    if (*p == '\0') {
        *out_ino = curr_ino;
        *out_inode = curr_inode;
        return EXT4_OK;
    }

    char comp[256];
    while (*p) {
        size_t len = 0;
        while (*p && *p != '/' && *p != '\\') {
            if (len < sizeof(comp) - 1) comp[len++] = *p;
            p++;
        }
        comp[len] = '\0';
        while (*p == '/' || *p == '\\') p++;

        if (len == 0 || (len == 1 && comp[0] == '.')) {
            continue;
        }

        uint32_t next_ino = 0;
        uint8_t next_type = 0;
        err = ext4_dir_lookup(fs, &curr_inode, comp, &next_ino, &next_type);
        if (err != EXT4_OK) return err;

        err = ext4_read_inode(fs, next_ino, &curr_inode);
        if (err != EXT4_OK) return err;
        curr_ino = next_ino;
    }

    *out_ino = curr_ino;
    *out_inode = curr_inode;
    return EXT4_OK;
}

int ext4_resolve_intermediate(ext4_fs_t *fs, const char *path,
                              char *out_path, uint32_t out_size) {
    char *pending = NULL;
    char *next_pending = NULL;
    char *target = NULL;
    char comp[256];
    uint32_t resolved_len = 1;
    uint32_t links = 0;
    uint32_t curr_ino = EXT4_ROOT_INO;
    ext4_inode_t curr_inode;
    int err;

    if (!fs || !path || !out_path || out_size < 2) return EXT4_ERR_INVAL;

    pending = (char *)EXT4_ALLOC(out_size);
    next_pending = (char *)EXT4_ALLOC(out_size);
    target = (char *)EXT4_ALLOC(out_size);
    if (!pending || !next_pending || !target) {
        err = EXT4_ERR_NOMEM;
        goto out;
    }

    err = ext4_read_inode(fs, curr_ino, &curr_inode);
    if (err != EXT4_OK) goto out;

    {
        const char *p = path;
        size_t len;

        while (*p == '/' || *p == '\\') p++;
        len = strlen(p);
        if (len >= out_size) {
            err = EXT4_ERR_INVAL;
            goto out;
        }
        memcpy(pending, p, len + 1);
    }

    out_path[0] = '/';
    out_path[1] = '\0';

    for (;;) {
        char *p = pending;
        char *rest;
        size_t len = 0;
        size_t rest_len;

        if (*p == '\0') break;

        while (p[len] && p[len] != '/' && p[len] != '\\') {
            if (len >= sizeof(comp) - 1) {
                err = EXT4_ERR_INVAL;
                goto out;
            }
            comp[len] = p[len];
            len++;
        }
        comp[len] = '\0';

        rest = p + len;
        while (*rest == '/' || *rest == '\\') rest++;
        rest_len = strlen(rest);

        if (len == 1 && comp[0] == '.') {
            if (rest_len + 1 > out_size) {
                err = EXT4_ERR_INVAL;
                goto out;
            }
            memmove(pending, rest, rest_len + 1);
            continue;
        }
        if (len == 2 && comp[0] == '.' && comp[1] == '.') {
            if (rest_len + 1 > out_size) {
                err = EXT4_ERR_INVAL;
                goto out;
            }
            memmove(pending, rest, rest_len + 1);
            if (resolved_len > 1) {
                while (resolved_len > 1 && out_path[resolved_len - 1] != '/') {
                    resolved_len--;
                }
                if (resolved_len > 1) resolved_len--;
                out_path[resolved_len] = '\0';
            }
            err = ext4_resolve_path(fs, out_path, &curr_ino, &curr_inode);
            if (err != EXT4_OK) goto out;
            continue;
        }

        /* Komponen terakhir tidak diikuti: pemanggil yang memutuskan apakah
         * symlink final perlu dibuka sebagai reparse point atau targetnya. */
        if (rest_len == 0) {
            uint32_t extra = (resolved_len > 1) ? 1 : 0;

            if ((size_t)resolved_len + extra + len + 1 > out_size) {
                err = EXT4_ERR_INVAL;
                goto out;
            }
            if (extra) out_path[resolved_len++] = '/';
            memcpy(out_path + resolved_len, comp, len);
            resolved_len += (uint32_t)len;
            out_path[resolved_len] = '\0';
            break;
        }

        {
            uint32_t next_ino = 0;
            uint8_t next_type = 0;
            ext4_inode_t next_inode;

            err = ext4_dir_lookup(fs, &curr_inode, comp, &next_ino,
                                  &next_type);
            if (err != EXT4_OK) goto out;
            err = ext4_read_inode(fs, next_ino, &next_inode);
            if (err != EXT4_OK) goto out;

            if ((next_inode.i_mode & EXT4_S_IFMT) == EXT4_S_IFLNK) {
                uint32_t target_len = 0;
                const char *t;
                size_t tlen;
                size_t off;
                bool absolute;

                links++;
                if (links > 40) {
                    err = EXT4_ERR_LOOP;
                    goto out;
                }

                err = ext4_readlink(fs, next_ino, target, out_size,
                                    &target_len);
                if (err != EXT4_OK) goto out;

                t = target;
                absolute = (*t == '/' || *t == '\\');
                if (absolute) {
                    while (*t == '/' || *t == '\\') t++;
                    resolved_len = 1;
                    out_path[0] = '/';
                    out_path[1] = '\0';
                    curr_ino = EXT4_ROOT_INO;
                    err = ext4_read_inode(fs, curr_ino, &curr_inode);
                    if (err != EXT4_OK) goto out;
                }

                tlen = strlen(t);
                if (!absolute && tlen == 0) {
                    err = EXT4_ERR_INVAL;
                    goto out;
                }

                if (tlen == 0) {
                    /* Target absolut "/" saja: lanjutkan dari root. */
                    if (rest_len + 1 > out_size) {
                        err = EXT4_ERR_INVAL;
                        goto out;
                    }
                    memcpy(next_pending, rest, rest_len + 1);
                } else {
                    off = tlen;
                    if (rest_len > 0) off++;
                    if (off + rest_len >= out_size) {
                        err = EXT4_ERR_INVAL;
                        goto out;
                    }
                    memcpy(next_pending, t, tlen);
                    if (rest_len > 0) next_pending[tlen] = '/';
                    memcpy(next_pending + off, rest, rest_len + 1);
                }

                {
                    char *swap = pending;
                    pending = next_pending;
                    next_pending = swap;
                }
                continue;
            }

            if ((next_inode.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) {
                err = EXT4_ERR_NOT_DIR;
                goto out;
            }

            {
                uint32_t extra = (resolved_len > 1) ? 1 : 0;

                if ((size_t)resolved_len + extra + len + 1 > out_size) {
                    err = EXT4_ERR_INVAL;
                    goto out;
                }
                if (extra) out_path[resolved_len++] = '/';
                memcpy(out_path + resolved_len, comp, len);
                resolved_len += (uint32_t)len;
                out_path[resolved_len] = '\0';
            }
            curr_ino = next_ino;
            curr_inode = next_inode;

            memmove(pending, rest, rest_len + 1);
            continue;
        }
    }

    err = EXT4_OK;

out:
    if (pending) EXT4_FREE(pending);
    if (next_pending) EXT4_FREE(next_pending);
    if (target) EXT4_FREE(target);
    return err;
}
