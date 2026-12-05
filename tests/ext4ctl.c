/*
 * ext4ctl.c - harness user-mode untuk menguji ext4core (baca/tulis).
 *
 * Build (dari root proyek):
 *   cl /nologo /W4 /Iext4core\include tests\ext4ctl.c ^
 *      ext4core\src\ext4_core.c ext4core\src\ext4_write.c ^
 *      ext4core\src\ext4_crc32c.c /Fe:tests\ext4ctl.exe
 *
 * Penggunaan:
 *   ext4ctl <image> <perintah> [argumen...]
 *
 * Perintah baca:
 *   info
 *   ls <path>
 *   cat <path>
 *   pread <path> <offset> <length>
 *   stat <path>
 *   lookup <path>
 *   readlink <path>
 *
 * Perintah tulis:
 *   create <path>
 *   mkdir <path>
 *   write <path>          (stdin, truncate lalu tulis dari offset 0)
 *   pwrite <path> <off>   (stdin, tulis pada offset tertentu)
 *   append <path>         (stdin, tambah di akhir file)
 *   truncate <path> <size>
 *   link <src> <dst>      (hard link)
 *   symlink <target> <dst>
 *   setlink <path> <target> (ubah file kosong menjadi symlink)
 *   setdirlink <path> <target> (ubah direktori kosong menjadi symlink)
 *   dellink <path> (ubah symlink menjadi file kosong)
 *   rm <path>
 *   rmdir <path>
 *   mv <src> <dst>
 *   mvf <src> <dst>       (ganti tujuan jika ada)
 *   setlabel <label>      (ubah label volume lewat superblock)
 *   createbatch <dir> <n> (buat n file f00000.. di direktori yang ada)
 *
 * Exit code: 0 sukses, 1 kesalahan I/O/argumen, 2 kesalahan engine ext4.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#define EXT4_FSEEK(fp, off) _fseeki64((fp), (__int64)(off), SEEK_SET)
#define EXT4_FILENO(fp)     _fileno(fp)
#define EXT4_COMMIT(fd)     _commit(fd)
#define EXT4_STRTOU64(s, e, b) _strtoui64((s), (e), (b))
#define EXT4_BINARY_MODE()  do { \
        _setmode(_fileno(stdin), _O_BINARY); \
        _setmode(_fileno(stdout), _O_BINARY); \
    } while (0)
#else
#include <unistd.h>
#define EXT4_FSEEK(fp, off) fseeko((fp), (off_t)(off), SEEK_SET)
#define EXT4_FILENO(fp)     fileno(fp)
#define EXT4_COMMIT(fd)     fsync(fd)
#define EXT4_STRTOU64(s, e, b) strtoull((s), (e), (b))
#define EXT4_BINARY_MODE()  do { } while (0)
#endif

#include "ext4_core.h"

typedef struct {
    FILE *fp;
    ext4_fs_t *fs;
} file_ctx_t;

/* Fault injection untuk uji crash:
 *   EXT4CTL_FAIL_WRITES=N  hentikan semua write setelah N panggilan sukses.
 *   EXT4CTL_FAIL_AT=N      gagalkan hanya write ke-N (0-based), sisanya jalan.
 *   EXT4CTL_TRACE_WRITES=1 cetak setiap write ke stderr.
 * -1 berarti nonaktif. FAIL_AT berguna untuk menguji jalur ERROR_FS karena
 * penulisan state setelah kegagalan commit masih bisa berhasil. */
static long g_fail_writes = -1;
static long g_fail_at = -1;
static long g_write_count = 0;
static bool g_trace_writes = false;

static int file_read(ext4_blkdev_t *dev, uint64_t offset, void *buf, uint32_t len) {
    file_ctx_t *ctx = (file_ctx_t *)dev->ctx;
    if (!ctx || !ctx->fp) return -1;
    if (EXT4_FSEEK(ctx->fp, offset) != 0) return -1;
    if (len == 0) return 0;
    size_t got = fread(buf, 1, len, ctx->fp);
    return (got == len) ? 0 : -1;
}

static int file_write(ext4_blkdev_t *dev, uint64_t offset, const void *buf, uint32_t len) {
    file_ctx_t *ctx = (file_ctx_t *)dev->ctx;
    if (!ctx || !ctx->fp) return -1;
    bool fail_here = (g_fail_at >= 0 && g_write_count == g_fail_at);
    if (g_trace_writes) {
        fprintf(stderr, "write #%ld off=%llu len=%u%s\n", g_write_count,
                (unsigned long long)offset, len, fail_here ? " (fail)" : "");
    }
    if (fail_here || (g_fail_writes >= 0 && g_write_count >= g_fail_writes)) {
        g_write_count++;
        if (ctx->fs) ctx->fs->write_error = EXT4_ERR_IO;
        return -1;
    }
    g_write_count++;
    if (EXT4_FSEEK(ctx->fp, offset) != 0) {
        if (ctx->fs) ctx->fs->write_error = EXT4_ERR_IO;
        return -1;
    }
    if (len == 0) return 0;
    size_t put = fwrite(buf, 1, len, ctx->fp);
    if (put != len) {
        if (ctx->fs) ctx->fs->write_error = EXT4_ERR_IO;
        return -1;
    }
    return 0;
}

static int file_flush(ext4_blkdev_t *dev) {
    file_ctx_t *ctx = (file_ctx_t *)dev->ctx;
    if (!ctx || !ctx->fp) return -1;
    if (fflush(ctx->fp) != 0) {
        if (ctx->fs) ctx->fs->write_error = EXT4_ERR_IO;
        return -1;
    }
    if (EXT4_COMMIT(EXT4_FILENO(ctx->fp)) != 0) {
        if (ctx->fs) ctx->fs->write_error = EXT4_ERR_IO;
        return -1;
    }
    return 0;
}

static const char *err_name(int err) {
    switch (err) {
    case EXT4_OK: return "OK";
    case EXT4_ERR_IO: return "IO";
    case EXT4_ERR_CORRUPT: return "CORRUPT";
    case EXT4_ERR_NOT_SUPPORTED: return "NOT_SUPPORTED";
    case EXT4_ERR_NOT_FOUND: return "NOT_FOUND";
    case EXT4_ERR_NOT_DIR: return "NOT_DIR";
    case EXT4_ERR_NOMEM: return "NOMEM";
    case EXT4_ERR_INVAL: return "INVAL";
    case EXT4_ERR_EXISTS: return "EXISTS";
    case EXT4_ERR_NO_SPACE: return "NO_SPACE";
    case EXT4_ERR_NOT_EMPTY: return "NOT_EMPTY";
    case EXT4_ERR_READ_ONLY: return "READ_ONLY";
    case EXT4_ERR_LOOP: return "LOOP";
    default: return "UNKNOWN";
    }
}

static int fail(const char *what, int err) {
    fprintf(stderr, "%s: %s (%d)\n", what, err_name(err), err);
    return 2;
}

static int read_stdin(uint8_t **out, size_t *out_len) {
    size_t cap = 4096;
    size_t len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) return -1;
    for (;;) {
        if (len == cap) {
            size_t next = cap * 2;
            uint8_t *grown = (uint8_t *)realloc(buf, next);
            if (!grown) {
                free(buf);
                return -1;
            }
            buf = grown;
            cap = next;
        }
        size_t got = fread(buf + len, 1, cap - len, stdin);
        len += got;
        if (got == 0) {
            if (feof(stdin)) break;
            if (ferror(stdin)) {
                free(buf);
                return -1;
            }
        }
    }
    *out = buf;
    *out_len = len;
    return 0;
}

typedef struct {
    int      count;
    uint32_t dot_ino;
    uint32_t dotdot_ino;
} ls_ctx_t;

static const char *type_name(uint8_t type) {
    switch (type) {
    case EXT4_FT_REG_FILE: return "file";
    case EXT4_FT_DIR: return "dir";
    case EXT4_FT_CHRDEV: return "chr";
    case EXT4_FT_BLKDEV: return "blk";
    case EXT4_FT_FIFO: return "fifo";
    case EXT4_FT_SOCK: return "sock";
    case EXT4_FT_SYMLINK: return "link";
    default: return "?";
    }
}

static int ls_cb(void *ctx, uint32_t ino, uint8_t file_type,
                 const char *name, uint8_t name_len) {
    ls_ctx_t *ls = (ls_ctx_t *)ctx;
    if (name_len == 1 && name[0] == '.') {
        ls->dot_ino = ino;
        printf("%-10u %-5s %.*s\n", ino, type_name(file_type), (int)name_len, name);
        return 0;
    }
    if (name_len == 2 && name[0] == '.' && name[1] == '.') {
        ls->dotdot_ino = ino;
        printf("%-10u %-5s %.*s\n", ino, type_name(file_type), (int)name_len, name);
        return 0;
    }
    printf("%-10u %-5s %.*s\n", ino, type_name(file_type), (int)name_len, name);
    ls->count++;
    return 0;
}

static int cmd_info(ext4_fs_t *fs) {
    printf("block_size=%u\n", fs->block_size);
    printf("inode_size=%u\n", fs->inode_size);
    printf("desc_size=%u\n", fs->desc_size);
    printf("groups=%u\n", fs->groups_count);
    printf("blocks_count=%llu\n",
           (unsigned long long)(((uint64_t)fs->sb.s_blocks_count_hi << 32) |
                                fs->sb.s_blocks_count_lo));
    printf("free_blocks=%llu\n",
           (unsigned long long)(((uint64_t)fs->sb.s_free_blocks_count_hi << 32) |
                                fs->sb.s_free_blocks_count_lo));
    printf("inodes_count=%u\n", fs->sb.s_inodes_count);
    printf("free_inodes=%u\n", fs->sb.s_free_inodes_count);
    printf("writable=%d\n", fs->writable ? 1 : 0);
    printf("metadata_csum=%d\n", fs->has_metadata_csum ? 1 : 0);
    printf("state=0x%04x\n", fs->sb.s_state);
    printf("features_compat=0x%08x\n", fs->sb.s_feature_compat);
    printf("features_incompat=0x%08x\n", fs->sb.s_feature_incompat);
    printf("features_ro_compat=0x%08x\n", fs->sb.s_feature_ro_compat);
    return 0;
}

/* Simulasi jalur FSCTL_SET_VOLUME_INFORMATION di driver: ubah superblock
 * langsung, tandai sb_dirty, lalu commit. Memastikan ext4_commit() tidak
 * melewatkan superblock saat tidak ada bitmap/journal yang tertunda. */
static int cmd_setlabel(ext4_fs_t *fs, const char *label) {
    size_t len = strlen(label);
    if (len > sizeof(fs->sb.s_volume_name)) len = sizeof(fs->sb.s_volume_name);
    memset(fs->sb.s_volume_name, 0, sizeof(fs->sb.s_volume_name));
    memcpy(fs->sb.s_volume_name, label, len);
    uint8_t *raw = fs->sb_raw + offsetof(ext4_super_block_t, s_volume_name);
    memset(raw, 0, sizeof(fs->sb.s_volume_name));
    memcpy(raw, label, len);
    fs->sb_dirty = true;
    return ext4_commit(fs);
}

/* Buat banyak file dalam satu mount. Pada filesystem besar, inisialisasi
 * group descriptor saat commit pertama bisa menghasilkan transaksi JBD2
 * dengan lebih dari satu blok descriptor. */
static int cmd_createbatch(ext4_fs_t *fs, const char *dir, int count) {
    uint32_t parent = 0;
    ext4_inode_t pinode;
    int err = ext4_resolve_path(fs, dir, &parent, &pinode);
    if (err != EXT4_OK) return err;

    char name[32];
    for (int i = 0; i < count; i++) {
        snprintf(name, sizeof(name), "f%05d", i);
        uint32_t ino = 0;
        ext4_inode_t inode;
        err = ext4_create(fs, parent, name, 0644, false, &ino, &inode);
        if (err != EXT4_OK) return err;
    }
    return EXT4_OK;
}

static int cmd_cat(ext4_fs_t *fs, const char *path) {
    uint32_t ino = 0;
    ext4_inode_t inode;
    int err = ext4_resolve_path(fs, path, &ino, &inode);
    if (err != EXT4_OK) return fail(path, err);

    uint64_t size = ((uint64_t)inode.i_size_high << 32) | inode.i_size_lo;
    uint8_t *buf = (uint8_t *)malloc(65536);
    if (!buf) return fail("malloc", EXT4_ERR_NOMEM);

    uint64_t offset = 0;
    while (offset < size) {
        uint32_t want = 65536;
        if ((uint64_t)want > size - offset) want = (uint32_t)(size - offset);
        uint32_t got = 0;
        err = ext4_read_file(fs, &inode, offset, buf, want, &got);
        if (err != EXT4_OK) {
            free(buf);
            return fail(path, err);
        }
        if (got == 0) break;
        if (fwrite(buf, 1, got, stdout) != got) {
            free(buf);
            return fail("stdout", EXT4_ERR_IO);
        }
        offset += got;
    }
    free(buf);
    return 0;
}

static int cmd_pread(ext4_fs_t *fs, const char *path, uint64_t offset,
                     uint64_t length) {
    uint32_t ino = 0;
    ext4_inode_t inode;
    int err = ext4_resolve_path(fs, path, &ino, &inode);
    if (err != EXT4_OK) return fail(path, err);

    uint64_t size = ((uint64_t)inode.i_size_high << 32) | inode.i_size_lo;
    if (offset >= size || length == 0) return 0;
    if (length > size - offset) length = size - offset;

    uint8_t *buf = (uint8_t *)malloc(65536);
    if (!buf) return fail("malloc", EXT4_ERR_NOMEM);

    while (length > 0) {
        uint32_t want = 65536;
        if ((uint64_t)want > length) want = (uint32_t)length;
        uint32_t got = 0;
        err = ext4_read_file(fs, &inode, offset, buf, want, &got);
        if (err != EXT4_OK) {
            free(buf);
            return fail(path, err);
        }
        if (got == 0) break;
        if (fwrite(buf, 1, got, stdout) != got) {
            free(buf);
            return fail("stdout", EXT4_ERR_IO);
        }
        offset += got;
        length -= got;
    }
    free(buf);
    return 0;
}

static int cmd_stat(ext4_fs_t *fs, const char *path) {
    uint32_t ino = 0;
    ext4_inode_t inode;
    int err = ext4_resolve_path(fs, path, &ino, &inode);
    if (err != EXT4_OK) return fail(path, err);
    printf("ino=%u\n", ino);
    printf("mode=0x%04x\n", inode.i_mode);
    printf("size=%llu\n",
           (unsigned long long)(((uint64_t)inode.i_size_high << 32) | inode.i_size_lo));
    printf("links=%u\n", inode.i_links_count);
    printf("blocks=%llu\n",
           (unsigned long long)(((uint64_t)inode.i_blocks_high << 32) | inode.i_blocks_lo));
    printf("flags=0x%08x\n", inode.i_flags);
    printf("generation=%u\n", inode.i_generation);
    return 0;
}

static int cmd_lookup(ext4_fs_t *fs, const char *path) {
    uint32_t ino = 0;
    ext4_inode_t inode;
    int err = ext4_resolve_path(fs, path, &ino, &inode);
    if (err != EXT4_OK) return fail(path, err);
    printf("%u\n", ino);
    return 0;
}

static int cmd_resolve(ext4_fs_t *fs, const char *path) {
    char resolved[4097];
    uint32_t ino = 0;
    ext4_inode_t inode;
    int err = ext4_resolve_intermediate(fs, path, resolved, sizeof(resolved));
    if (err != EXT4_OK) return fail(path, err);

    printf("path=%s\n", resolved);
    if (ext4_resolve_path(fs, resolved, &ino, &inode) == EXT4_OK) {
        printf("ino=%u\n", ino);
    }
    return 0;
}

static int mount_for(const char *image, bool writable, ext4_fs_t *fs,
                     ext4_blkdev_t *dev, file_ctx_t *ctx) {
    memset(fs, 0, sizeof(*fs));
    memset(dev, 0, sizeof(*dev));
    memset(ctx, 0, sizeof(*ctx));
    ctx->fs = fs;

    ctx->fp = fopen(image, writable ? "rb+" : "rb");
    if (!ctx->fp) {
        fprintf(stderr, "gagal membuka image: %s\n", image);
        return EXT4_ERR_IO;
    }
    dev->ctx = ctx;
    dev->read = file_read;
    dev->write = writable ? file_write : NULL;
    dev->flush = file_flush;

    int err = writable ? ext4_mount_rw(fs, dev) : ext4_mount(fs, dev);
    if (err != EXT4_OK) {
        fclose(ctx->fp);
        ctx->fp = NULL;
        return err;
    }
    return EXT4_OK;
}

static void unmount_fs(ext4_fs_t *fs, file_ctx_t *ctx) {
    if (fs->writable) {
        (void)ext4_commit(fs);
    }
    ext4_unmount(fs);
    if (ctx->fp) {
        fclose(ctx->fp);
        ctx->fp = NULL;
    }
}

static int cmd_write_stdin(ext4_fs_t *fs, const char *path, bool append) {
    uint8_t *data = NULL;
    size_t len = 0;
    if (read_stdin(&data, &len) != 0) return fail("stdin", EXT4_ERR_IO);
    if (len > UINT32_MAX) {
        free(data);
        return fail("stdin", EXT4_ERR_INVAL);
    }

    uint32_t ino = 0;
    ext4_inode_t inode;
    int err = ext4_resolve_path(fs, path, &ino, &inode);
    if (err == EXT4_ERR_NOT_FOUND) {
        err = ext4_create_path(fs, path, 0644, false, &ino, &inode);
    }
    if (err != EXT4_OK) {
        free(data);
        return fail(path, err);
    }
    if ((inode.i_mode & EXT4_S_IFMT) != EXT4_S_IFREG) {
        free(data);
        return fail(path, EXT4_ERR_NOT_SUPPORTED);
    }

    uint64_t offset = 0;
    if (append) {
        offset = ((uint64_t)inode.i_size_high << 32) | inode.i_size_lo;
    } else {
        err = ext4_truncate(fs, ino, 0);
        if (err != EXT4_OK) {
            free(data);
            return fail("truncate", err);
        }
    }

    uint32_t written = 0;
    if (len > 0) {
        err = ext4_write_file(fs, ino, offset, data, (uint32_t)len, &written);
    }
    free(data);
    if (err != EXT4_OK) return fail(path, err);
    if (written != (uint32_t)len) return fail("short write", EXT4_ERR_IO);
    return 0;
}

static int cmd_pwrite(ext4_fs_t *fs, const char *path, uint64_t offset) {
    uint8_t *data = NULL;
    size_t len = 0;
    if (read_stdin(&data, &len) != 0) return fail("stdin", EXT4_ERR_IO);
    if (len > UINT32_MAX) {
        free(data);
        return fail("stdin", EXT4_ERR_INVAL);
    }
    uint32_t ino = 0;
    ext4_inode_t inode;
    int err = ext4_resolve_path(fs, path, &ino, &inode);
    if (err != EXT4_OK) {
        free(data);
        return fail(path, err);
    }
    uint32_t written = 0;
    if (len > 0) {
        err = ext4_write_file(fs, ino, offset, data, (uint32_t)len, &written);
    }
    free(data);
    if (err != EXT4_OK) return fail(path, err);
    if (written != (uint32_t)len) return fail("short write", EXT4_ERR_IO);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr,
                "penggunaan: %s <image> <perintah> [argumen...]\n"
                "perintah: info ls cat pread stat lookup resolve readlink create mkdir\n"
                "          write pwrite append truncate link symlink setlink setdirlink\n"
                "          relink rm dellink rmdir mv mvf\n",
                argv[0]);
        return 1;
    }

    EXT4_BINARY_MODE();

    const char *fail_env = getenv("EXT4CTL_FAIL_WRITES");
    if (fail_env && *fail_env) g_fail_writes = strtol(fail_env, NULL, 0);
    const char *fail_at_env = getenv("EXT4CTL_FAIL_AT");
    if (fail_at_env && *fail_at_env) g_fail_at = strtol(fail_at_env, NULL, 0);
    const char *trace_env = getenv("EXT4CTL_TRACE_WRITES");
    if (trace_env && *trace_env && strcmp(trace_env, "0") != 0)
        g_trace_writes = true;

    const char *image = argv[1];
    const char *cmd = argv[2];

    bool writable =
        strcmp(cmd, "recover") == 0 ||
        strcmp(cmd, "create") == 0 || strcmp(cmd, "mkdir") == 0 ||
        strcmp(cmd, "write") == 0 || strcmp(cmd, "pwrite") == 0 ||
        strcmp(cmd, "append") == 0 || strcmp(cmd, "truncate") == 0 ||
        strcmp(cmd, "link") == 0 || strcmp(cmd, "symlink") == 0 ||
        strcmp(cmd, "setlink") == 0 ||
        strcmp(cmd, "setdirlink") == 0 ||
        strcmp(cmd, "relink") == 0 ||
        strcmp(cmd, "dellink") == 0 ||
        strcmp(cmd, "rm") == 0 || strcmp(cmd, "rmdir") == 0 ||
        strcmp(cmd, "mv") == 0 || strcmp(cmd, "mvf") == 0 ||
        strcmp(cmd, "setlabel") == 0 || strcmp(cmd, "createbatch") == 0;

    ext4_fs_t fs;
    ext4_blkdev_t dev;
    file_ctx_t ctx;
    int err = mount_for(image, writable, &fs, &dev, &ctx);
    if (err != EXT4_OK) {
        fprintf(stderr, "mount %s: %s (%d)\n", writable ? "rw" : "ro",
                err_name(err), err);
        return 2;
    }

    int rc = 0;
    if (strcmp(cmd, "recover") == 0) {
        /* Mount rw sudah menjalankan replay JBD2; unmount akan commit state. */
        printf("recovered\n");
    } else if (strcmp(cmd, "info") == 0) {
        rc = cmd_info(&fs);
    } else if (strcmp(cmd, "setlabel") == 0 && argc >= 4) {
        err = cmd_setlabel(&fs, argv[3]);
        if (err != EXT4_OK) rc = fail("label", err);
    } else if (strcmp(cmd, "createbatch") == 0 && argc >= 5) {
        err = cmd_createbatch(&fs, argv[3], atoi(argv[4]));
        if (err != EXT4_OK) rc = fail(argv[3], err);
    } else if (strcmp(cmd, "ls") == 0 && argc >= 4) {
        uint32_t ino = 0;
        ext4_inode_t inode;
        err = ext4_resolve_path(&fs, argv[3], &ino, &inode);
        if (err != EXT4_OK) {
            rc = fail(argv[3], err);
        } else {
            ls_ctx_t ls;
            memset(&ls, 0, sizeof(ls));
            err = ext4_dir_iterate(&fs, &inode, ls_cb, &ls);
            if (err != EXT4_OK) rc = fail(argv[3], err);
            else printf("# count=%d dot=%u dotdot=%u\n", ls.count, ls.dot_ino, ls.dotdot_ino);
        }
    } else if (strcmp(cmd, "cat") == 0 && argc >= 4) {
        rc = cmd_cat(&fs, argv[3]);
    } else if (strcmp(cmd, "pread") == 0 && argc >= 6) {
        rc = cmd_pread(&fs, argv[3], EXT4_STRTOU64(argv[4], NULL, 0),
                       EXT4_STRTOU64(argv[5], NULL, 0));
    } else if (strcmp(cmd, "stat") == 0 && argc >= 4) {
        rc = cmd_stat(&fs, argv[3]);
    } else if (strcmp(cmd, "lookup") == 0 && argc >= 4) {
        rc = cmd_lookup(&fs, argv[3]);
    } else if (strcmp(cmd, "resolve") == 0 && argc >= 4) {
        rc = cmd_resolve(&fs, argv[3]);
    } else if (strcmp(cmd, "create") == 0 && argc >= 4) {
        uint32_t ino = 0;
        ext4_inode_t inode;
        err = ext4_create_path(&fs, argv[3], 0644, false, &ino, &inode);
        if (err != EXT4_OK) rc = fail(argv[3], err);
    } else if (strcmp(cmd, "mkdir") == 0 && argc >= 4) {
        uint32_t ino = 0;
        ext4_inode_t inode;
        err = ext4_create_path(&fs, argv[3], 0755, true, &ino, &inode);
        if (err != EXT4_OK) rc = fail(argv[3], err);
    } else if (strcmp(cmd, "write") == 0 && argc >= 4) {
        rc = cmd_write_stdin(&fs, argv[3], false);
    } else if (strcmp(cmd, "append") == 0 && argc >= 4) {
        rc = cmd_write_stdin(&fs, argv[3], true);
    } else if (strcmp(cmd, "pwrite") == 0 && argc >= 5) {
        rc = cmd_pwrite(&fs, argv[3], EXT4_STRTOU64(argv[4], NULL, 0));
    } else if (strcmp(cmd, "truncate") == 0 && argc >= 5) {
        uint64_t size = EXT4_STRTOU64(argv[4], NULL, 0);
        err = ext4_truncate_path(&fs, argv[3], size);
        if (err != EXT4_OK) rc = fail(argv[3], err);
    } else if (strcmp(cmd, "link") == 0 && argc >= 5) {
        err = ext4_link_path(&fs, argv[3], argv[4]);
        if (err != EXT4_OK) rc = fail(argv[4], err);
    } else if (strcmp(cmd, "symlink") == 0 && argc >= 5) {
        uint32_t ino = 0;
        ext4_inode_t inode;
        err = ext4_symlink_path(&fs, argv[3], argv[4], &ino, &inode);
        if (err != EXT4_OK) rc = fail(argv[4], err);
    } else if (strcmp(cmd, "setlink") == 0 && argc >= 5) {
        err = ext4_convert_symlink_path(&fs, argv[3], argv[4],
                                        (uint32_t)strlen(argv[4]));
        if (err != EXT4_OK) rc = fail(argv[3], err);
    } else if (strcmp(cmd, "setdirlink") == 0 && argc >= 5) {
        err = ext4_convert_dir_symlink_path(&fs, argv[3], argv[4],
                                            (uint32_t)strlen(argv[4]));
        if (err != EXT4_OK) rc = fail(argv[3], err);
    } else if (strcmp(cmd, "relink") == 0 && argc >= 5) {
        err = ext4_replace_symlink_path(&fs, argv[3], argv[4],
                                        (uint32_t)strlen(argv[4]));
        if (err != EXT4_OK) rc = fail(argv[3], err);
    } else if (strcmp(cmd, "dellink") == 0 && argc >= 4) {
        err = ext4_revert_symlink_path(&fs, argv[3]);
        if (err != EXT4_OK) rc = fail(argv[3], err);
    } else if (strcmp(cmd, "readlink") == 0 && argc >= 4) {
        char target[4097];
        uint32_t len = 0;
        err = ext4_readlink_path(&fs, argv[3], target, sizeof(target), &len);
        if (err != EXT4_OK) {
            rc = fail(argv[3], err);
        } else if (fwrite(target, 1, len, stdout) != len) {
            rc = fail("stdout", EXT4_ERR_IO);
        }
    } else if (strcmp(cmd, "rm") == 0 && argc >= 4) {
        err = ext4_unlink_path(&fs, argv[3], false);
        if (err != EXT4_OK) rc = fail(argv[3], err);
    } else if (strcmp(cmd, "rmdir") == 0 && argc >= 4) {
        err = ext4_unlink_path(&fs, argv[3], true);
        if (err != EXT4_OK) rc = fail(argv[3], err);
    } else if ((strcmp(cmd, "mv") == 0 || strcmp(cmd, "mvf") == 0) && argc >= 5) {
        err = ext4_rename_path(&fs, argv[3], argv[4], strcmp(cmd, "mvf") == 0);
        if (err != EXT4_OK) rc = fail(argv[3], err);
    } else {
        fprintf(stderr, "perintah/argumen tidak dikenal: %s\n", cmd);
        rc = 1;
    }

    unmount_fs(&fs, &ctx);
    return rc;
}
