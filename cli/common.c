#if !defined(_WIN32)
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#endif

#include "ext4win.h"
#include "parttable.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(_WIN32)
static wchar_t *cli_utf8_to_wide(const char *text) {
    if (!text) return NULL;
    int needed = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    if (needed <= 0) return NULL;
    wchar_t *wide = (wchar_t *)malloc((size_t)needed * sizeof(wchar_t));
    if (!wide) return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, needed) <= 0) {
        free(wide);
        return NULL;
    }
    return wide;
}
#endif

FILE *cli_fopen_utf8(const char *path, const char *mode) {
#if defined(_WIN32)
    wchar_t *wpath = cli_utf8_to_wide(path);
    wchar_t *wmode = cli_utf8_to_wide(mode);
    if (!wpath || !wmode) {
        free(wpath);
        free(wmode);
        return NULL;
    }
    FILE *fp = _wfopen(wpath, wmode);
    free(wpath);
    free(wmode);
    return fp;
#else
    return fopen(path, mode);
#endif
}

int cli_mkdir_utf8(const char *path) {
#if defined(_WIN32)
    wchar_t *wpath = cli_utf8_to_wide(path);
    if (!wpath) return -1;
    int rc = _wmkdir(wpath);
    free(wpath);
    return rc;
#else
    return mkdir(path, 0777);
#endif
}

int cli_parse_u64(const char *text, uint64_t *out) {
    if (!text || !*text || !out) return -1;
    while (*text == ' ' || *text == '\t') text++;
    if (*text == '-') return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long value = strtoull(text, &end, 0);
    if (errno != 0 || end == text) return -1;
    while (*end == ' ' || *end == '\t') end++;
    if (*end != '\0') return -1;
    *out = (uint64_t)value;
    return 0;
}

const char *cli_ext4_error(int err) {
    switch (err) {
    case EXT4_OK:                return "sukses";
    case EXT4_ERR_IO:            return "kesalahan I/O";
    case EXT4_ERR_CORRUPT:       return "struktur ext4 rusak";
    case EXT4_ERR_NOT_SUPPORTED: return "fitur ext4 tidak didukung";
    case EXT4_ERR_NOT_FOUND:     return "path tidak ditemukan";
    case EXT4_ERR_NOT_DIR:       return "bukan direktori";
    case EXT4_ERR_NOMEM:         return "kehabisan memori";
    case EXT4_ERR_INVAL:         return "argumen tidak valid";
    case EXT4_ERR_EXISTS:        return "sudah ada";
    case EXT4_ERR_NO_SPACE:      return "ruang tidak cukup";
    case EXT4_ERR_NOT_EMPTY:     return "direktori tidak kosong";
    case EXT4_ERR_READ_ONLY:     return "filesystem hanya-baca";
    case EXT4_ERR_LOOP:          return "symlink berputar";
    default:                     return "kesalahan ext4";
    }
}

const char *cli_ext4_error_hint(int err) {
    switch (err) {
    case EXT4_ERR_CORRUPT:
        return "coba periksa dengan e2fsck -fn di Linux";
    case EXT4_ERR_NOT_SUPPORTED:
        return "engine belum mendukung fitur atau state filesystem ini";
    default:
        return NULL;
    }
}

int cli_fail_ext4(const char *what, int err) {
    const char *hint = cli_ext4_error_hint(err);
    if (what && *what) {
        fprintf(stderr, "error ext4: %s: %s (%d)\n", what, cli_ext4_error(err), err);
    } else {
        fprintf(stderr, "error ext4: %s (%d)\n", cli_ext4_error(err), err);
    }
    if (hint) fprintf(stderr, "  petunjuk: %s\n", hint);
    return (err == EXT4_ERR_NOT_SUPPORTED || err == EXT4_ERR_READ_ONLY) ? 3 : 2;
}

static void error_set(char *err, size_t size, const char *message) {
    if (err && size) snprintf(err, size, "%s", message);
}

static int error_io(char *err, size_t size, const char *message) {
    error_set(err, size, message);
    return 1;
}

const char *cli_path_arg(const char *path) {
    return (path && *path) ? path : "/";
}

/* ------------------------------------------------------------------ sumber */

static bool has_prefix(const char *text, const char *prefix) {
    size_t n = strlen(prefix);
    return strncmp(text, prefix, n) == 0;
}

static int parse_part_spec(const char *rest, const cli_options_t *opt,
                           cli_source_t *out, char *err, size_t err_size) {
    if (strcmp(rest, "auto") == 0) {
#if defined(_WIN32)
        cli_partition_t best;
        memset(&best, 0, sizeof(best));
        bool found = false;
        for (int disk = 0; disk < 32; disk++) {
            char path[64];
            snprintf(path, sizeof(path), "\\\\.\\PhysicalDrive%d", disk);
            char open_err[256];
            cli_device_t *dev = NULL;
            if (cli_device_open(&dev, path, false, 0, 0, open_err, sizeof(open_err)) != CLI_DEV_OK) {
                continue;
            }
            cli_partition_t parts[CLI_PART_MAX];
            int count = 0;
            char table_err[256];
            if (cli_partition_read(dev, disk, parts, CLI_PART_MAX, &count,
                                   table_err, sizeof(table_err)) == 0) {
                for (int i = 0; i < count; i++) {
                    char probe_err[256];
                    if (cli_partition_probe_ext4(dev, &parts[i], probe_err,
                                                 sizeof(probe_err)) == 1) {
                        if (!found || parts[i].size > best.size) {
                            best = parts[i];
                            found = true;
                        }
                    }
                }
            }
            cli_device_close(dev);
        }
        if (!found) {
            error_set(err, err_size,
                      "tidak ada partisi ext4 yang terdeteksi; jalankan sebagai Administrator");
            return 1;
        }
        memset(out, 0, sizeof(*out));
        out->kind = SRC_PARTITION;
        snprintf(out->path, sizeof(out->path), "\\\\.\\PhysicalDrive%d", best.disk_number);
        out->offset = best.offset;
        out->size = best.size;
        out->disk_number = best.disk_number;
        out->partition_number = best.number;
        out->physical = true;
        snprintf(out->label, sizeof(out->label), "%s", best.label);
        return 0;
#else
        error_set(err, err_size,
                  "part:auto memerlukan Windows; gunakan image atau raw:PATH:OFFSET:SIZE");
        return 1;
#endif
    }

    const char *colon = strchr(rest, ':');
    if (!colon) {
        error_set(err, err_size, "format partisi tidak valid (pakai part:DISK:PART)");
        return 1;
    }
    char disk_text[32];
    size_t disk_len = (size_t)(colon - rest);
    if (disk_len == 0 || disk_len >= sizeof(disk_text)) {
        error_set(err, err_size, "nomor disk tidak valid");
        return 1;
    }
    memcpy(disk_text, rest, disk_len);
    disk_text[disk_len] = '\0';
    uint64_t disk_number = 0;
    uint64_t part_number = 0;
    if (cli_parse_u64(disk_text, &disk_number) != 0 ||
        cli_parse_u64(colon + 1, &part_number) != 0 ||
        part_number == 0 || part_number > 128) {
        error_set(err, err_size, "nomor disk/partisi harus angka (part:DISK:PART)");
        return 1;
    }

    char path[64] = {0};
#if defined(_WIN32)
    snprintf(path, sizeof(path), "\\\\.\\PhysicalDrive%llu",
             (unsigned long long)disk_number);
#else
    error_set(err, err_size,
              "part:DISK:PART memerlukan Windows; gunakan image atau raw:PATH:OFFSET:SIZE");
    return 1;
#endif

    char open_err[256];
    cli_device_t *dev = NULL;
    if (cli_device_open(&dev, path, false, 0, 0, open_err, sizeof(open_err)) != CLI_DEV_OK) {
        error_set(err, err_size, open_err);
        return 1;
    }
    cli_partition_t parts[CLI_PART_MAX];
    int count = 0;
    char table_err[256];
    if (cli_partition_read(dev, (int)disk_number, parts, CLI_PART_MAX, &count,
                           table_err, sizeof(table_err)) != 0) {
        cli_device_close(dev);
        error_set(err, err_size, table_err);
        return 1;
    }
    cli_partition_t *match = NULL;
    for (int i = 0; i < count; i++) {
        if (parts[i].number == (int)part_number) {
            match = &parts[i];
            break;
        }
    }
    if (!match) {
        cli_device_close(dev);
        error_set(err, err_size, "partisi tidak ditemukan di tabel partisi");
        return 1;
    }
    char probe_err[256];
    int probe = cli_partition_probe_ext4(dev, match, probe_err, sizeof(probe_err));
    cli_partition_t chosen = *match;
    cli_device_close(dev);
    if (probe != 1 && !(opt && opt->allow_unverified)) {
        char message[512];
        snprintf(message, sizeof(message),
                 "partisi part:%llu:%llu bukan ext4 valid: %s "
                 "(pakai --allow-unverified jika yakin)",
                 (unsigned long long)disk_number, (unsigned long long)part_number,
                 probe_err[0] ? probe_err : "probe gagal");
        error_set(err, err_size, message);
        return 1;
    }

    memset(out, 0, sizeof(*out));
    out->kind = SRC_PARTITION;
    snprintf(out->path, sizeof(out->path), "%s", path);
    out->offset = chosen.offset;
    out->size = chosen.size;
    out->disk_number = (int)disk_number;
    out->partition_number = (int)part_number;
    out->physical = true;
    snprintf(out->label, sizeof(out->label), "%s", chosen.label);
    return 0;
}

static int parse_raw_spec(const char *rest, cli_source_t *out,
                          char *err, size_t err_size) {
    const char *last = strrchr(rest, ':');
    if (!last || last == rest) {
        error_set(err, err_size, "format raw tidak valid (pakai raw:PATH:OFFSET:SIZE)");
        return 1;
    }
    const char *prev = last;
    while (prev > rest && prev[-1] != ':') prev--;
    if (prev == rest || prev[-1] != ':') {
        error_set(err, err_size, "format raw tidak valid (pakai raw:PATH:OFFSET:SIZE)");
        return 1;
    }
    size_t path_len = (size_t)(prev - rest - 1);
    if (path_len == 0 || path_len >= CLI_PATH_MAX) {
        error_set(err, err_size, "path raw kosong atau terlalu panjang");
        return 1;
    }
    char offset_text[64];
    char size_text[64];
    size_t offset_len = (size_t)(last - prev);
    size_t size_len = strlen(last + 1);
    if (offset_len >= sizeof(offset_text) || size_len == 0 ||
        size_len >= sizeof(size_text)) {
        error_set(err, err_size, "offset/ukuran raw tidak valid");
        return 1;
    }
    memcpy(offset_text, prev, offset_len);
    offset_text[offset_len] = '\0';
    memcpy(size_text, last + 1, size_len + 1);

    uint64_t offset = 0;
    uint64_t size = 0;
    if (cli_parse_u64(offset_text, &offset) != 0 ||
        cli_parse_u64(size_text, &size) != 0 || size == 0) {
        error_set(err, err_size, "offset harus >= 0 dan size harus > 0");
        return 1;
    }

    memset(out, 0, sizeof(*out));
    out->kind = SRC_RAW;
    memcpy(out->path, rest, path_len);
    out->path[path_len] = '\0';
    out->offset = offset;
    out->size = size;
    out->physical = cli_path_is_device(out->path);
    return 0;
}

int cli_source_parse(const char *spec, const cli_options_t *opt,
                     cli_source_t *out, char *err, size_t err_size) {
    if (!spec || !*spec || !out) {
        error_set(err, err_size, "sumber ext4 tidak diberikan");
        return 1;
    }
    while (*spec == ' ' || *spec == '\t') spec++;
    memset(out, 0, sizeof(*out));

    if (has_prefix(spec, "part:")) {
        return parse_part_spec(spec + 5, opt, out, err, err_size);
    }
    if (has_prefix(spec, "raw:")) {
        return parse_raw_spec(spec + 4, out, err, err_size);
    }
    if (has_prefix(spec, "disk:")) {
        uint64_t number = 0;
        if (cli_parse_u64(spec + 5, &number) != 0) {
            error_set(err, err_size, "format disk tidak valid (pakai disk:N)");
            return 1;
        }
#if defined(_WIN32)
        memset(out, 0, sizeof(*out));
        out->kind = SRC_DISK;
        snprintf(out->path, sizeof(out->path), "\\\\.\\PhysicalDrive%llu",
                 (unsigned long long)number);
        out->disk_number = (int)number;
        out->physical = true;
        out->offset = opt ? opt->offset : 0;
        out->size = opt ? opt->size : 0;
        return 0;
#else
        (void)number;
        error_set(err, err_size, "disk:N memerlukan Windows");
        return 1;
#endif
    }

    out->kind = SRC_IMAGE;
    snprintf(out->path, sizeof(out->path), "%s", spec);
    out->offset = opt ? opt->offset : 0;
    out->size = opt ? opt->size : 0;
    out->physical = cli_path_is_device(spec);
    if (out->physical) out->kind = SRC_RAW;
    return 0;
}

const char *cli_source_describe(const cli_source_t *src, char *buf, size_t size) {
    if (!src) return "(sumber kosong)";
    switch (src->kind) {
    case SRC_PARTITION:
        snprintf(buf, size, "partisi disk %d nomor %d (%s, offset %llu, size %llu)",
                 src->disk_number, src->partition_number, src->path,
                 (unsigned long long)src->offset,
                 (unsigned long long)src->size);
        break;
    case SRC_RAW:
        snprintf(buf, size, "%s offset %llu size %llu", src->path,
                 (unsigned long long)src->offset,
                 (unsigned long long)src->size);
        break;
    case SRC_DISK:
        snprintf(buf, size, "%s (seluruh disk)", src->path);
        break;
    default:
        snprintf(buf, size, "%s", src->path);
        break;
    }
    return buf;
}

static bool confirm_physical_write(const cli_source_t *src, const cli_options_t *opt,
                                   char *err, size_t err_size) {
    if (!src->physical) return true;
    const char *assume = getenv("EXT4WIN_ASSUME_YES");
    bool force = (opt && opt->force) || (assume && strcmp(assume, "1") == 0);

    char desc[512];
    cli_source_describe(src, desc, sizeof(desc));
    fprintf(stderr,
            "PERINGATAN: menulis langsung ke %s.\n"
            "  - Pastikan partisi TIDAK sedang di-mount Linux.\n"
            "  - Backup data; operasi ini tidak memakai jbd2 secara atomic.\n"
            "  - Setelah selesai, jalankan e2fsck -fn di Linux.\n", desc);

    if (force) return true;
#if defined(_WIN32)
    if (!_isatty(_fileno(stdin))) {
#else
    if (!isatty(fileno(stdin))) {
#endif
        error_set(err, err_size,
                  "menulis ke device fisik membutuhkan konfirmasi. "
                  "Jalankan ulang dengan --force (atau set EXT4WIN_ASSUME_YES=1).");
        return false;
    }
    fputs("Ketik YES untuk melanjutkan: ", stderr);
    fflush(stderr);
    char answer[16];
    if (!fgets(answer, sizeof(answer), stdin)) answer[0] = '\0';
    answer[strcspn(answer, "\r\n")] = '\0';
    if (strcmp(answer, "YES") != 0) {
        error_set(err, err_size, "dibatalkan oleh pengguna");
        return false;
    }
    return true;
}

int cli_open_app(cli_app_t *app, const char *spec, const cli_options_t *opt,
                 bool writable, char *err, size_t err_size) {
    if (!app) return 1;
    memset(app, 0, sizeof(*app));
    if (cli_source_parse(spec, opt, &app->src, err, err_size) != 0) return 1;

    if (writable && !confirm_physical_write(&app->src, opt, err, err_size)) {
        return 1;
    }

    char dev_err[320];
    int rc = cli_device_open(&app->dev, app->src.path, writable,
                             app->src.offset, app->src.size,
                             dev_err, sizeof(dev_err));
    if (rc != CLI_DEV_OK) {
        const char *fmt = (rc == CLI_DEV_ERR_ACCESS)
            ? "gagal membuka sumber: %s"
            : "gagal membuka sumber: %s";
        char message[512];
        snprintf(message, sizeof(message), fmt, dev_err);
        return error_io(err, err_size, message);
    }
    app->writable = writable;

    int mount_err = writable ? ext4_mount_rw(&app->fs, cli_device_ext4(app->dev))
                             : ext4_mount(&app->fs, cli_device_ext4(app->dev));
    if (mount_err != EXT4_OK) {
        char detail[256];
        const char *hint = cli_ext4_error_hint(mount_err);
        snprintf(detail, sizeof(detail), "bukan ext4 valid atau tidak bisa dibuka: %s (%d)%s%s",
                 cli_ext4_error(mount_err), mount_err,
                 hint ? "; " : "", hint ? hint : "");
        cli_device_close(app->dev);
        app->dev = NULL;
        error_set(err, err_size, detail);
        return (mount_err == EXT4_ERR_NOT_SUPPORTED) ? 3 : 2;
    }
    app->mounted = true;
    return 0;
}

int cli_close_app(cli_app_t *app) {
    if (!app) return EXT4_ERR_INVAL;
    int err = EXT4_OK;
    if (app->mounted) {
        ext4_unmount(&app->fs);
        app->mounted = false;
        err = app->fs.write_error;
    }
    if (app->dev) {
        cli_device_close(app->dev);
        app->dev = NULL;
    }
    return err;
}

/* --------------------------------------------------------------- inode util */

uint64_t cli_inode_size(const ext4_inode_t *inode) {
    return ((uint64_t)inode->i_size_high << 32) | inode->i_size_lo;
}

uint64_t cli_inode_blocks(const ext4_inode_t *inode) {
    return ((uint64_t)inode->i_blocks_high << 32) | inode->i_blocks_lo;
}

uint64_t cli_inode_uid(const ext4_inode_t *inode) {
    return (uint64_t)inode->i_uid | ((uint64_t)inode->i_uid_high << 16);
}

uint64_t cli_inode_gid(const ext4_inode_t *inode) {
    return (uint64_t)inode->i_gid | ((uint64_t)inode->i_gid_high << 16);
}

void cli_mode_string(uint16_t mode, char out[11]) {
    char type = '-';
    switch (mode & EXT4_S_IFMT) {
    case EXT4_S_IFDIR: type = 'd'; break;
    case EXT4_S_IFLNK: type = 'l'; break;
    case EXT4_S_IFREG: type = '-'; break;
    default:           type = '?'; break;
    }
    out[0] = type;
    static const char chars[9] = {'r', 'w', 'x'};
    for (int i = 0; i < 9; i++) {
        out[i + 1] = (mode & (1U << (8 - i))) ? chars[i % 3] : '-';
    }
    if (mode & 04000) out[3] = (out[3] == 'x') ? 's' : 'S';
    if (mode & 02000) out[6] = (out[6] == 'x') ? 's' : 'S';
    if (mode & 01000) out[9] = (out[9] == 'x') ? 't' : 'T';
    out[10] = '\0';
}

const char *cli_file_type_name(uint8_t type) {
    switch (type) {
    case 1: return "file";
    case 2: return "dir";
    case 3: return "chr";
    case 4: return "blk";
    case 5: return "fifo";
    case 6: return "sock";
    case 7: return "link";
    default: return "?";
    }
}

void cli_format_time(uint32_t ts, char *out, size_t size) {
    time_t value = (time_t)ts;
    struct tm tmv;
    bool ok = false;
#if defined(_WIN32)
    ok = (localtime_s(&tmv, &value) == 0);
#else
    ok = (localtime_r(&value, &tmv) != NULL);
#endif
    if (!ok) {
        snprintf(out, size, "%u", ts);
        return;
    }
    strftime(out, size, "%Y-%m-%d %H:%M", &tmv);
}

void cli_human_size(uint64_t size, char *out, size_t size_out) {
    static const char units[] = "BKMGTPE";
    double value = (double)size;
    int unit = 0;
    while (value >= 1024.0 && unit < 6) {
        value /= 1024.0;
        unit++;
    }
    if (unit == 0) {
        snprintf(out, size_out, "%lluB", (unsigned long long)size);
    } else {
        snprintf(out, size_out, "%.1f%c", value, units[unit]);
    }
}
