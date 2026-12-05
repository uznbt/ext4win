#if !defined(_WIN32)
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#endif

#include "ext4win.h"

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <io.h>
#include <fcntl.h>
#endif

#define CLI_WRITE_CHUNK (256U * 1024U)

static void binary_stdin(void) {
#if defined(_WIN32)
    _setmode(_fileno(stdin), _O_BINARY);
#endif
}

static int open_read_app(cli_app_t *app, const char *spec,
                         const cli_options_t *opt, char *err, size_t err_size) {
    int rc = cli_open_app(app, spec, opt, true, err, err_size);
    if (rc != 0) fprintf(stderr, "Error: %s\n", err);
    return rc;
}

/* Tutup app dan laporkan kegagalan commit/flush, bukan hanya sukses operasi. */
static int finish_write(cli_app_t *app, int ext4_err, const char *what) {
    int close_err = cli_close_app(app);
    if (ext4_err != EXT4_OK) return cli_fail_ext4(what, ext4_err);
    if (close_err != EXT4_OK) return cli_fail_ext4("commit", close_err);
    return 0;
}

static int write_all(cli_app_t *app, uint32_t ino, uint64_t offset,
                     const uint8_t *buf, uint32_t len, const char *what) {
    uint32_t done = 0;
    while (done < len) {
        uint32_t written = 0;
        int err = ext4_write_file(&app->fs, ino, offset + done,
                                  buf + done, len - done, &written);
        if (err != EXT4_OK) return cli_fail_ext4(what, err);
        if (written == 0) {
            fprintf(stderr, "error ext4: %s: tulis tidak membuat kemajuan\n", what);
            return 2;
        }
        done += written;
    }
    return 0;
}

/* Tulis isi stream ke path, buat file bila belum ada dan truncate bila ada. */
static int stream_to_path(cli_app_t *app, const char *path, FILE *stream,
                          uint64_t *total_out) {
    uint32_t ino = 0;
    ext4_inode_t inode;
    int err = ext4_resolve_path(&app->fs, path, &ino, &inode);
    if (err == EXT4_ERR_NOT_FOUND) {
        err = ext4_create_path(&app->fs, path, 0644, false, &ino, &inode);
        if (err != EXT4_OK) return cli_fail_ext4(path, err);
    } else if (err != EXT4_OK) {
        return cli_fail_ext4(path, err);
    } else {
        if ((inode.i_mode & EXT4_S_IFMT) != EXT4_S_IFREG) {
            fprintf(stderr, "error: %s sudah ada dan bukan file reguler\n", path);
            return 2;
        }
        err = ext4_truncate(&app->fs, ino, 0);
        if (err != EXT4_OK) return cli_fail_ext4(path, err);
    }

    if (ext4_read_inode(&app->fs, ino, &inode) != EXT4_OK) {
        memset(&inode, 0, sizeof(inode));
    }

    uint8_t *buf = (uint8_t *)malloc(CLI_WRITE_CHUNK);
    if (!buf) {
        fprintf(stderr, "error: kehabisan memori\n");
        return 1;
    }
    uint64_t offset = 0;
    int rc = 0;
    for (;;) {
        size_t got = fread(buf, 1, CLI_WRITE_CHUNK, stream);
        if (got > 0) {
            rc = write_all(app, ino, offset, buf, (uint32_t)got, path);
            if (rc != 0) break;
            offset += got;
        }
        if (got < CLI_WRITE_CHUNK) {
            if (ferror(stream)) {
                fprintf(stderr, "error I/O: gagal membaca input: %s\n", strerror(errno));
                rc = 1;
            }
            break;
        }
    }
    free(buf);
    if (total_out) *total_out = offset;
    return rc;
}

int cli_cmd_mkdir(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 2) {
        fprintf(stderr, "pemakaian: %s mkdir <sumber> <path>\n", g_cli_name);
        return 1;
    }
    cli_app_t app;
    char err[512];
    int rc = open_read_app(&app, argv[0], opt, err, sizeof(err));
    if (rc != 0) return rc;
    uint32_t ino = 0;
    ext4_inode_t inode;
    int ext4_err = ext4_create_path(&app.fs, argv[1], 0755, true, &ino, &inode);
    int finish = finish_write(&app, ext4_err, argv[1]);
    if (finish != 0) return finish;
    printf("direktori dibuat: %s\n", argv[1]);
    return 0;
}

int cli_cmd_put(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 3) {
        fprintf(stderr, "pemakaian: %s put <sumber> <file-lokal> <tujuan>\n", g_cli_name);
        return 1;
    }
    FILE *src = cli_fopen_utf8(argv[1], "rb");
    if (!src) {
        fprintf(stderr, "error I/O: gagal membuka %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    cli_app_t app;
    char err[512];
    int rc = open_read_app(&app, argv[0], opt, err, sizeof(err));
    if (rc != 0) {
        fclose(src);
        return rc;
    }
    uint64_t total = 0;
    rc = stream_to_path(&app, argv[2], src, &total);
    int close_err = cli_close_app(&app);
    if (rc == 0 && close_err != EXT4_OK) {
        rc = cli_fail_ext4("commit", close_err);
    }
    if (fclose(src) != 0 && rc == 0) {
        fprintf(stderr, "error I/O: gagal menutup %s\n", argv[1]);
        rc = 1;
    }
    if (rc != 0) return rc;
    printf("file disalin ke %s (%llu byte)\n", argv[2],
           (unsigned long long)total);
    return 0;
}

int cli_cmd_write(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 2) {
        fprintf(stderr, "pemakaian: %s write <sumber> <path>  (data dari stdin)\n",
                g_cli_name);
        return 1;
    }
    binary_stdin();
    cli_app_t app;
    char err[512];
    int rc = open_read_app(&app, argv[0], opt, err, sizeof(err));
    if (rc != 0) return rc;
    uint64_t total = 0;
    rc = stream_to_path(&app, argv[1], stdin, &total);
    int close_err = cli_close_app(&app);
    if (rc == 0 && close_err != EXT4_OK) {
        rc = cli_fail_ext4("commit", close_err);
    }
    if (rc != 0) return rc;
    printf("%llu byte ditulis ke %s\n", (unsigned long long)total, argv[1]);
    return 0;
}

int cli_cmd_rm(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 2) {
        fprintf(stderr, "pemakaian: %s rm <sumber> <path>\n", g_cli_name);
        return 1;
    }
    if (strcmp(argv[1], "/") == 0) {
        fprintf(stderr, "error: tidak boleh menghapus root filesystem\n");
        return 1;
    }
    cli_app_t app;
    char err[512];
    int rc = open_read_app(&app, argv[0], opt, err, sizeof(err));
    if (rc != 0) return rc;
    uint32_t ino = 0;
    ext4_inode_t inode;
    int ext4_err = ext4_resolve_path(&app.fs, argv[1], &ino, &inode);
    if (ext4_err != EXT4_OK) {
        cli_close_app(&app);
        return cli_fail_ext4(argv[1], ext4_err);
    }
    bool is_dir = (inode.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR;
    ext4_err = ext4_unlink_path(&app.fs, argv[1], is_dir);
    int finish = finish_write(&app, ext4_err, argv[1]);
    if (finish != 0) return finish;
    printf("%s dihapus: %s\n", is_dir ? "direktori" : "file", argv[1]);
    return 0;
}

int cli_cmd_mv(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 3) {
        fprintf(stderr, "pemakaian: %s mv <sumber> <asal> <tujuan> [--force]\n",
                g_cli_name);
        return 1;
    }
    cli_app_t app;
    char err[512];
    int rc = open_read_app(&app, argv[0], opt, err, sizeof(err));
    if (rc != 0) return rc;
    int ext4_err = ext4_rename_path(&app.fs, argv[1], argv[2], opt->force);
    int finish = finish_write(&app, ext4_err, argv[1]);
    if (finish != 0) return finish;
    printf("dipindahkan: %s -> %s\n", argv[1], argv[2]);
    return 0;
}

int cli_cmd_link(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 3) {
        fprintf(stderr, "pemakaian: %s link <sumber> <target> <path-baru>\n",
                g_cli_name);
        return 1;
    }
    cli_app_t app;
    char err[512];
    int rc = open_read_app(&app, argv[0], opt, err, sizeof(err));
    if (rc != 0) return rc;
    int ext4_err = ext4_link_path(&app.fs, argv[1], argv[2]);
    int finish = finish_write(&app, ext4_err, argv[2]);
    if (finish != 0) return finish;
    printf("hard link dibuat: %s -> %s\n", argv[2], argv[1]);
    return 0;
}

int cli_cmd_symlink(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 3) {
        fprintf(stderr, "pemakaian: %s symlink <sumber> <target> <path-baru>\n",
                g_cli_name);
        return 1;
    }
    cli_app_t app;
    char err[512];
    int rc = open_read_app(&app, argv[0], opt, err, sizeof(err));
    if (rc != 0) return rc;
    uint32_t ino = 0;
    ext4_inode_t inode;
    int ext4_err = ext4_symlink_path(&app.fs, argv[1], argv[2], &ino, &inode);
    int finish = finish_write(&app, ext4_err, argv[2]);
    if (finish != 0) return finish;
    printf("symlink dibuat: %s -> %s\n", argv[2], argv[1]);
    return 0;
}

int cli_cmd_setlabel(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 2) {
        fprintf(stderr, "pemakaian: %s setlabel <sumber> <label>\n", g_cli_name);
        return 1;
    }
    cli_app_t app;
    char err[512];
    int rc = open_read_app(&app, argv[0], opt, err, sizeof(err));
    if (rc != 0) return rc;

    size_t len = strlen(argv[1]);
    if (len > sizeof(app.fs.sb.s_volume_name)) {
        len = sizeof(app.fs.sb.s_volume_name);
    }
    memset(app.fs.sb.s_volume_name, 0, sizeof(app.fs.sb.s_volume_name));
    memcpy(app.fs.sb.s_volume_name, argv[1], len);
    if (app.fs.sb_raw) {
        uint8_t *raw = app.fs.sb_raw + offsetof(ext4_super_block_t, s_volume_name);
        memset(raw, 0, sizeof(app.fs.sb.s_volume_name));
        memcpy(raw, argv[1], len);
    }
    app.fs.sb_dirty = true;
    int ext4_err = ext4_commit(&app.fs);
    int finish = finish_write(&app, ext4_err, "setlabel");
    if (finish != 0) return finish;
    printf("label volume diubah: %.*s\n", (int)len, argv[1]);
    return 0;
}

int cli_cmd_truncate(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 3) {
        fprintf(stderr, "pemakaian: %s truncate <sumber> <path> <ukuran>\n",
                g_cli_name);
        return 1;
    }
    uint64_t size = 0;
    if (cli_parse_u64(argv[2], &size) != 0) {
        fprintf(stderr, "error: ukuran tidak valid: %s\n", argv[2]);
        return 1;
    }
    cli_app_t app;
    char err[512];
    int rc = open_read_app(&app, argv[0], opt, err, sizeof(err));
    if (rc != 0) return rc;
    int ext4_err = ext4_truncate_path(&app.fs, argv[1], size);
    int finish = finish_write(&app, ext4_err, argv[1]);
    if (finish != 0) return finish;
    printf("ukuran %s menjadi %llu byte\n", argv[1], (unsigned long long)size);
    return 0;
}
