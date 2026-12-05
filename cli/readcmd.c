#if !defined(_WIN32)
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#endif

#include "ext4win.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#if defined(_WIN32)
#include <io.h>
#include <fcntl.h>
#else
#include <unistd.h>
#endif

#ifndef EXT4_FEATURE_INCOMPAT_RECOVER
#define EXT4_FEATURE_INCOMPAT_RECOVER 0x0004
#endif
#ifndef EXT4_EXTENTS_FL
#define EXT4_EXTENTS_FL 0x00080000
#endif

#define CLI_READ_CHUNK (256U * 1024U)
#define CLI_MAX_SYMLINK (1024U * 1024U)

typedef struct {
    char    *name;
    uint32_t ino;
} cli_dirent_t;

typedef struct {
    cli_dirent_t *items;
    size_t        count;
    size_t        cap;
    int           error;
} cli_dirlist_t;

static const char *base_name(const char *path) {
    if (!path || !*path) return "/";
    const char *end = path + strlen(path);
    while (end > path && (end[-1] == '/' || end[-1] == '\\')) end--;
    if (end == path) return "/";
    const char *start = end;
    while (start > path && start[-1] != '/' && start[-1] != '\\') start--;
    static char name[CLI_PATH_MAX];
    size_t len = (size_t)(end - start);
    if (len >= sizeof(name)) len = sizeof(name) - 1;
    memcpy(name, start, len);
    name[len] = '\0';
    return name;
}

static int dirlist_cb(void *ctx, uint32_t ino, uint8_t file_type,
                      const char *name, uint8_t name_len) {
    (void)file_type;
    cli_dirlist_t *list = (cli_dirlist_t *)ctx;
    if ((name_len == 1 && name[0] == '.') ||
        (name_len == 2 && name[0] == '.' && name[1] == '.')) {
        return 0;
    }
    if (list->count == list->cap) {
        size_t next = list->cap ? list->cap * 2 : 32;
        cli_dirent_t *items = (cli_dirent_t *)realloc(list->items,
                                                      next * sizeof(*items));
        if (!items) {
            list->error = EXT4_ERR_NOMEM;
            return 1;
        }
        list->items = items;
        list->cap = next;
    }
    char *copy = (char *)malloc((size_t)name_len + 1);
    if (!copy) {
        list->error = EXT4_ERR_NOMEM;
        return 1;
    }
    memcpy(copy, name, name_len);
    copy[name_len] = '\0';
    list->items[list->count].name = copy;
    list->items[list->count].ino = ino;
    list->count++;
    return 0;
}

static int dirent_cmp(const void *a, const void *b) {
    const cli_dirent_t *left = (const cli_dirent_t *)a;
    const cli_dirent_t *right = (const cli_dirent_t *)b;
    return strcmp(left->name, right->name);
}

static void dirlist_free(cli_dirlist_t *list) {
    if (!list) return;
    for (size_t i = 0; i < list->count; i++) free(list->items[i].name);
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int list_dir(cli_app_t *app, const ext4_inode_t *dir, cli_dirlist_t *list) {
    memset(list, 0, sizeof(*list));
    int err = ext4_dir_iterate(&app->fs, dir, dirlist_cb, list);
    if (err != EXT4_OK) {
        dirlist_free(list);
        return err;
    }
    if (list->error != 0) {
        int saved = list->error;
        dirlist_free(list);
        return saved;
    }
    qsort(list->items, list->count, sizeof(list->items[0]), dirent_cmp);
    return EXT4_OK;
}

static int readlink_alloc(cli_app_t *app, uint32_t ino,
                          const ext4_inode_t *inode, char **out) {
    uint64_t size64 = cli_inode_size(inode);
    uint32_t size = (size64 >= CLI_MAX_SYMLINK) ? CLI_MAX_SYMLINK
                                                : (uint32_t)size64 + 1;
    if (size < 2) size = 2;
    char *buf = (char *)malloc(size);
    if (!buf) return EXT4_ERR_NOMEM;
    uint32_t len = 0;
    int err = ext4_readlink(&app->fs, ino, buf, size, &len);
    if (err != EXT4_OK) {
        free(buf);
        return err;
    }
    if (len >= size) len = size - 1;
    buf[len] = '\0';
    *out = buf;
    return EXT4_OK;
}

static void print_entry(cli_app_t *app, const char *name, uint32_t ino,
                        const ext4_inode_t *inode, bool long_list) {
    if (!long_list) {
        printf("%s\n", name);
        return;
    }
    char mode[11];
    char human[32];
    char when[32];
    cli_mode_string(inode->i_mode, mode);
    cli_human_size(cli_inode_size(inode), human, sizeof(human));
    cli_format_time(inode->i_mtime, when, sizeof(when));
    printf("%s %5llu:%-5llu %8s %s %s",
           mode, (unsigned long long)cli_inode_uid(inode),
           (unsigned long long)cli_inode_gid(inode), human, when, name);
    if ((inode->i_mode & EXT4_S_IFMT) == EXT4_S_IFLNK) {
        char *target = NULL;
        if (readlink_alloc(app, ino, inode, &target) == EXT4_OK) {
            printf(" -> %s", target);
            free(target);
        } else {
            printf(" -> ?");
        }
    }
    putchar('\n');
}

int cli_cmd_ls(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 1) {
        fprintf(stderr, "pemakaian: %s ls <sumber> [path] [-l]\n", g_cli_name);
        return 1;
    }
    const char *path = cli_path_arg(argc >= 2 ? argv[1] : "/");
    cli_app_t app;
    char err[512];
    int rc = cli_open_app(&app, argv[0], opt, false, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "Error: %s\n", err);
        return rc;
    }

    uint32_t ino = 0;
    ext4_inode_t inode;
    int ext4_err = ext4_resolve_path(&app.fs, path, &ino, &inode);
    if (ext4_err != EXT4_OK) {
        cli_close_app(&app);
        return cli_fail_ext4(path, ext4_err);
    }

    if ((inode.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) {
        print_entry(&app, base_name(path), ino, &inode, opt->long_list);
        cli_close_app(&app);
        return 0;
    }

    cli_dirlist_t list;
    ext4_err = list_dir(&app, &inode, &list);
    if (ext4_err != EXT4_OK) {
        cli_close_app(&app);
        return cli_fail_ext4(path, ext4_err);
    }
    for (size_t i = 0; i < list.count; i++) {
        ext4_inode_t child;
        if (ext4_read_inode(&app.fs, list.items[i].ino, &child) != EXT4_OK) {
            fprintf(stderr, "??? %s: gagal membaca inode\n", list.items[i].name);
            continue;
        }
        print_entry(&app, list.items[i].name, list.items[i].ino, &child,
                    opt->long_list);
    }
    dirlist_free(&list);
    cli_close_app(&app);
    return 0;
}

int cli_cmd_cat(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 2) {
        fprintf(stderr, "pemakaian: %s cat <sumber> <path>\n", g_cli_name);
        return 1;
    }
    cli_app_t app;
    char err[512];
    int rc = cli_open_app(&app, argv[0], opt, false, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "Error: %s\n", err);
        return rc;
    }
    uint32_t ino = 0;
    ext4_inode_t inode;
    int ext4_err = ext4_resolve_path(&app.fs, argv[1], &ino, &inode);
    if (ext4_err != EXT4_OK) {
        cli_close_app(&app);
        return cli_fail_ext4(argv[1], ext4_err);
    }
    if ((inode.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR) {
        cli_close_app(&app);
        fprintf(stderr, "error ext4: %s: adalah direktori\n", argv[1]);
        return 2;
    }

#if defined(_WIN32)
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    uint64_t size = cli_inode_size(&inode);
    uint8_t *buf = (uint8_t *)malloc(CLI_READ_CHUNK);
    if (!buf) {
        cli_close_app(&app);
        fprintf(stderr, "error: kehabisan memori\n");
        return 1;
    }
    uint64_t offset = 0;
    while (offset < size) {
        uint32_t want = CLI_READ_CHUNK;
        if ((uint64_t)want > size - offset) want = (uint32_t)(size - offset);
        uint32_t got = 0;
        ext4_err = ext4_read_file(&app.fs, &inode, offset, buf, want, &got);
        if (ext4_err != EXT4_OK) {
            free(buf);
            cli_close_app(&app);
            return cli_fail_ext4(argv[1], ext4_err);
        }
        if (got == 0) break;
        if (fwrite(buf, 1, got, stdout) != got) {
            free(buf);
            cli_close_app(&app);
            fprintf(stderr, "error I/O: gagal menulis stdout\n");
            return 1;
        }
        offset += got;
    }
    free(buf);
    fflush(stdout);
    cli_close_app(&app);
    return 0;
}

int cli_cmd_stat(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 2) {
        fprintf(stderr, "pemakaian: %s stat <sumber> <path>\n", g_cli_name);
        return 1;
    }
    cli_app_t app;
    char err[512];
    int rc = cli_open_app(&app, argv[0], opt, false, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "Error: %s\n", err);
        return rc;
    }
    uint32_t ino = 0;
    ext4_inode_t inode;
    int ext4_err = ext4_resolve_path(&app.fs, argv[1], &ino, &inode);
    if (ext4_err != EXT4_OK) {
        cli_close_app(&app);
        return cli_fail_ext4(argv[1], ext4_err);
    }
    char mode[11];
    char when[32];
    cli_mode_string(inode.i_mode, mode);
    cli_format_time(inode.i_mtime, when, sizeof(when));
    printf("inode       : %u\n", ino);
    printf("mode        : %s (0o%o)\n", mode, inode.i_mode);
    printf("uid:gid     : %llu:%llu\n",
           (unsigned long long)cli_inode_uid(&inode),
           (unsigned long long)cli_inode_gid(&inode));
    printf("size        : %llu\n", (unsigned long long)cli_inode_size(&inode));
    printf("links       : %u\n", inode.i_links_count);
    printf("blocks      : %llu (512B)\n",
           (unsigned long long)cli_inode_blocks(&inode));
    printf("flags       : 0x%08X\n", inode.i_flags);
    printf("extents     : %s\n", (inode.i_flags & EXT4_EXTENTS_FL) ? "True" : "False");
    printf("mtime       : %s\n", when);
    if ((inode.i_mode & EXT4_S_IFMT) == EXT4_S_IFLNK) {
        char *target = NULL;
        if (readlink_alloc(&app, ino, &inode, &target) == EXT4_OK) {
            printf("target      : %s\n", target);
            free(target);
        }
    }
    cli_close_app(&app);
    return 0;
}

int cli_cmd_readlink(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 2) {
        fprintf(stderr, "pemakaian: %s readlink <sumber> <path>\n", g_cli_name);
        return 1;
    }
    cli_app_t app;
    char err[512];
    int rc = cli_open_app(&app, argv[0], opt, false, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "Error: %s\n", err);
        return rc;
    }
    uint32_t ino = 0;
    ext4_inode_t inode;
    int ext4_err = ext4_resolve_path(&app.fs, argv[1], &ino, &inode);
    if (ext4_err != EXT4_OK) {
        cli_close_app(&app);
        return cli_fail_ext4(argv[1], ext4_err);
    }
    if ((inode.i_mode & EXT4_S_IFMT) != EXT4_S_IFLNK) {
        cli_close_app(&app);
        fprintf(stderr, "error: %s bukan symlink\n", argv[1]);
        return 2;
    }
    char *target = NULL;
    ext4_err = readlink_alloc(&app, ino, &inode, &target);
    if (ext4_err != EXT4_OK) {
        cli_close_app(&app);
        return cli_fail_ext4(argv[1], ext4_err);
    }
    fputs(target, stdout);
    fflush(stdout);
    free(target);
    cli_close_app(&app);
    return 0;
}

static void tree_walk(cli_app_t *app, const ext4_inode_t *dir, int depth,
                      int max_depth) {
    if (depth > max_depth) return;
    cli_dirlist_t list;
    int err = list_dir(app, dir, &list);
    if (err != EXT4_OK) {
        fprintf(stderr, "error ext4: gagal membaca direktori: %s\n",
                cli_ext4_error(err));
        return;
    }
    for (size_t i = 0; i < list.count; i++) {
        ext4_inode_t child;
        if (ext4_read_inode(&app->fs, list.items[i].ino, &child) != EXT4_OK) {
            fprintf(stderr, "??? %s: gagal membaca inode\n", list.items[i].name);
            continue;
        }
        bool is_dir = (child.i_mode & EXT4_S_IFMT) == EXT4_S_IFDIR;
        for (int d = 0; d < depth; d++) fputs("  ", stdout);
        printf("%s%s\n", list.items[i].name, is_dir ? "/" : "");
        if (is_dir && depth < max_depth) {
            tree_walk(app, &child, depth + 1, max_depth);
        }
    }
    dirlist_free(&list);
}

int cli_cmd_tree(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 1) {
        fprintf(stderr, "pemakaian: %s tree <sumber> [path] [--depth N]\n", g_cli_name);
        return 1;
    }
    const char *path = cli_path_arg(argc >= 2 ? argv[1] : "/");
    cli_app_t app;
    char err[512];
    int rc = cli_open_app(&app, argv[0], opt, false, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "Error: %s\n", err);
        return rc;
    }
    uint32_t ino = 0;
    ext4_inode_t inode;
    int ext4_err = ext4_resolve_path(&app.fs, path, &ino, &inode);
    if (ext4_err != EXT4_OK) {
        cli_close_app(&app);
        return cli_fail_ext4(path, ext4_err);
    }
    int max_depth = opt->depth_set ? opt->depth : 16;
    if (max_depth < 0) max_depth = 0;
    if ((inode.i_mode & EXT4_S_IFMT) != EXT4_S_IFDIR) {
        printf("%s\n", base_name(path));
    } else {
        printf("%s\n", strcmp(path, "/") == 0 ? "/" : base_name(path));
        tree_walk(&app, &inode, 1, max_depth);
    }
    cli_close_app(&app);
    return 0;
}

static bool safe_component(const char *name) {
    if (!name || !*name || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (*p == '/' || *p == '\\' || *p < 0x20) return false;
#if defined(_WIN32)
        if (*p == ':' || *p == '<' || *p == '>' || *p == '"' ||
            *p == '|' || *p == '?' || *p == '*') return false;
#endif
    }
    return true;
}

static int join_path(char *out, size_t size, const char *left, const char *right) {
    int written;
    if (!left || !*left) {
        written = snprintf(out, size, "%s", right);
    } else {
        size_t len = strlen(left);
        const char *sep = (left[len - 1] == '/' || left[len - 1] == '\\') ? "" : "/";
        written = snprintf(out, size, "%s%s%s", left, sep, right);
    }
    return (written >= 0 && (size_t)written < size) ? 0 : -1;
}

static int extract_file(cli_app_t *app, const ext4_inode_t *inode,
                        const char *target) {
    FILE *fp = cli_fopen_utf8(target, "wb");
    if (!fp) {
        fprintf(stderr, "gagal membuat %s: %s\n", target, strerror(errno));
        return -1;
    }
    uint64_t size = cli_inode_size(inode);
    uint8_t *buf = (uint8_t *)malloc(CLI_READ_CHUNK);
    if (!buf) {
        fclose(fp);
        fprintf(stderr, "error: kehabisan memori\n");
        return -1;
    }
    int rc = 0;
    uint64_t offset = 0;
    while (offset < size) {
        uint32_t want = CLI_READ_CHUNK;
        if ((uint64_t)want > size - offset) want = (uint32_t)(size - offset);
        uint32_t got = 0;
        int err = ext4_read_file(&app->fs, inode, offset, buf, want, &got);
        if (err != EXT4_OK) {
            fprintf(stderr, "gagal membaca file: %s\n", cli_ext4_error(err));
            rc = -1;
            break;
        }
        if (got == 0) break;
        if (fwrite(buf, 1, got, fp) != got) {
            fprintf(stderr, "gagal menulis %s\n", target);
            rc = -1;
            break;
        }
        offset += got;
    }
    free(buf);
    if (fclose(fp) != 0 && rc == 0) rc = -1;
    return rc;
}

static int extract_dir(cli_app_t *app, const ext4_inode_t *dir,
                       const char *dest, int depth, int max_depth,
                       size_t *count) {
    if (depth > max_depth) return 0;
    cli_dirlist_t list;
    int err = list_dir(app, dir, &list);
    if (err != EXT4_OK) {
        fprintf(stderr, "gagal membaca direktori: %s\n", cli_ext4_error(err));
        return -1;
    }
    int rc = 0;
    for (size_t i = 0; i < list.count; i++) {
        if (!safe_component(list.items[i].name)) {
            fprintf(stderr, "lewati nama tidak aman: %s\n", list.items[i].name);
            continue;
        }
        ext4_inode_t child;
        if (ext4_read_inode(&app->fs, list.items[i].ino, &child) != EXT4_OK) {
            fprintf(stderr, "gagal membaca inode %s\n", list.items[i].name);
            rc = -1;
            continue;
        }
        char target[CLI_PATH_MAX * 2];
        if (join_path(target, sizeof(target), dest, list.items[i].name) != 0) {
            fprintf(stderr, "path terlalu panjang: %s\n", list.items[i].name);
            rc = -1;
            continue;
        }
        uint16_t type = child.i_mode & EXT4_S_IFMT;
        if (type == EXT4_S_IFDIR) {
            if (cli_mkdir_utf8(target) != 0 && errno != EEXIST) {
                fprintf(stderr, "gagal membuat direktori %s: %s\n", target,
                        strerror(errno));
                rc = -1;
                continue;
            }
            if (extract_dir(app, &child, target, depth + 1, max_depth, count) != 0) {
                rc = -1;
            }
        } else if (type == EXT4_S_IFLNK) {
            char *link = NULL;
            if (readlink_alloc(app, list.items[i].ino, &child, &link) == EXT4_OK) {
                fprintf(stderr, "symlink %s -> %s (dilewati)\n",
                        list.items[i].name, link);
                free(link);
            } else {
                fprintf(stderr, "symlink %s (gagal dibaca, dilewati)\n",
                        list.items[i].name);
            }
        } else if (type == EXT4_S_IFREG) {
            if (extract_file(app, &child, target) != 0) {
                rc = -1;
            } else {
                (*count)++;
            }
        }
    }
    dirlist_free(&list);
    return rc;
}

int cli_cmd_extract(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 3) {
        fprintf(stderr, "pemakaian: %s extract <sumber> <path> <tujuan> [--depth N]\n",
                g_cli_name);
        return 1;
    }
    cli_app_t app;
    char err[512];
    int rc = cli_open_app(&app, argv[0], opt, false, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "Error: %s\n", err);
        return rc;
    }
    uint32_t ino = 0;
    ext4_inode_t inode;
    int ext4_err = ext4_resolve_path(&app.fs, argv[1], &ino, &inode);
    if (ext4_err != EXT4_OK) {
        cli_close_app(&app);
        return cli_fail_ext4(argv[1], ext4_err);
    }
    if (cli_mkdir_utf8(argv[2]) != 0 && errno != EEXIST) {
        fprintf(stderr, "gagal membuat tujuan %s: %s\n", argv[2], strerror(errno));
        cli_close_app(&app);
        return 1;
    }
    int max_depth = opt->depth_set ? opt->depth : 64;
    if (max_depth < 0) max_depth = 0;
    size_t count = 0;
    uint16_t type = inode.i_mode & EXT4_S_IFMT;
    if (type == EXT4_S_IFDIR) {
        rc = extract_dir(&app, &inode, argv[2], 1, max_depth, &count);
    } else if (type == EXT4_S_IFREG) {
        char target[CLI_PATH_MAX * 2];
        if (join_path(target, sizeof(target), argv[2], base_name(argv[1])) != 0) {
            fprintf(stderr, "path tujuan terlalu panjang\n");
            rc = -1;
        } else if (extract_file(&app, &inode, target) == 0) {
            count = 1;
        } else {
            rc = -1;
        }
    } else {
        fprintf(stderr, "hanya file reguler atau direktori yang bisa diekstrak\n");
        rc = -1;
    }
    cli_close_app(&app);
    if (rc != 0) return 1;
    printf("%llu file diekstrak ke %s\n", (unsigned long long)count, argv[2]);
    return 0;
}

int cli_cmd_recover(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 1) {
        fprintf(stderr, "pemakaian: %s recover <sumber>\n", g_cli_name);
        return 1;
    }
    cli_app_t app;
    char err[512];
    int rc = cli_open_app(&app, argv[0], opt, true, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "Error: %s\n", err);
        return rc;
    }
    int close_err = cli_close_app(&app);
    if (close_err != EXT4_OK) return cli_fail_ext4("recover", close_err);
    printf("recovered\n");
    return 0;
}
