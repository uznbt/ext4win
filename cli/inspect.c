#if !defined(_WIN32)
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#endif

#include "ext4win.h"
#include "parttable.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#pragma comment(lib, "advapi32.lib")
#else
#include <unistd.h>
#endif

#ifndef EXT4_FEATURE_COMPAT_ORPHAN_FILE
#define EXT4_FEATURE_COMPAT_ORPHAN_FILE 0x1000
#endif
#ifndef EXT4_FEATURE_INCOMPAT_RECOVER
#define EXT4_FEATURE_INCOMPAT_RECOVER 0x0004
#endif
#ifndef EXT4_FEATURE_RO_COMPAT_READONLY
#define EXT4_FEATURE_RO_COMPAT_READONLY 0x1000
#endif
#ifndef EXT4_FEATURE_RO_COMPAT_METADATA_CSUM
#define EXT4_FEATURE_RO_COMPAT_METADATA_CSUM 0x0400
#endif
#define CLI_EXT4_JOURNAL_INO 8
#define CLI_JBD2_MAGIC 0xC03B3998U

static void trim_field(const char *raw, size_t len, char *out, size_t size) {
    size_t n = 0;
    while (n < len && raw[n] != '\0' && n + 1 < size) {
        out[n] = raw[n];
        n++;
    }
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t')) n--;
    out[n] = '\0';
}

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static const char *journal_state(const cli_app_t *app) {
    const ext4_super_block_t *sb = &app->fs.sb;
    if (!(sb->s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL)) return "none";
    if (sb->s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) return "dirty";
    if (sb->s_journal_dev != 0) return "external";

    uint32_t ino = sb->s_journal_inum ? sb->s_journal_inum : CLI_EXT4_JOURNAL_INO;
    if (ino == 0 || ino > sb->s_inodes_count) return "invalid";
    ext4_inode_t inode;
    if (ext4_read_inode((ext4_fs_t *)&app->fs, ino, &inode) != EXT4_OK) return "invalid";
    if (cli_inode_size(&inode) < app->fs.block_size) return "invalid";

    uint8_t *block = (uint8_t *)malloc(app->fs.block_size);
    if (!block) return "invalid";
    uint32_t got = 0;
    int err = ext4_read_file((ext4_fs_t *)&app->fs, &inode, 0, block,
                             app->fs.block_size, &got);
    if (err != EXT4_OK || got < 0x20 || be32(block) != CLI_JBD2_MAGIC ||
        (be32(block + 4) != 3 && be32(block + 4) != 4)) {
        free(block);
        return "invalid";
    }
    uint32_t start = be32(block + 0x1C);
    free(block);
    return start == 0 ? "clean" : "dirty";
}

static void append_feature(char *buf, size_t size, const char *text) {
    size_t used = strlen(buf);
    if (used && used + 2 < size) {
        buf[used++] = ',';
        buf[used++] = ' ';
        buf[used] = '\0';
    }
    strncat(buf, text, size - strlen(buf) - 1);
}

static void feature_list(const ext4_super_block_t *sb, char *buf, size_t size) {
    static const struct { uint32_t bit; const char *name; } compat[] = {
        {0x0001, "dir_prealloc"}, {0x0002, "imagic_inodes"},
        {0x0004, "has_journal"}, {0x0008, "ext_attr"},
        {0x0010, "resize_inode"}, {0x0020, "dir_index"},
        {0x0040, "lazy_bg"}, {0x0200, "sparse_super2"},
        {0x0400, "fast_commit"}, {0x1000, "orphan_file"},
    };
    static const struct { uint32_t bit; const char *name; } incompat[] = {
        {0x0001, "compression"}, {0x0002, "filetype"},
        {0x0004, "recover"}, {0x0008, "journal_dev"},
        {0x0010, "meta_bg"}, {0x0040, "extents"},
        {0x0080, "64bit"}, {0x0100, "mmp"},
        {0x0200, "flex_bg"}, {0x0400, "ea_inode"},
        {0x1000, "dirdata"}, {0x2000, "csum_seed"},
        {0x4000, "largedir"}, {0x8000, "inline_data"},
        {0x10000, "encrypt"}, {0x20000, "casefold"},
    };
    static const struct { uint32_t bit; const char *name; } ro[] = {
        {0x0001, "sparse_super"}, {0x0002, "large_file"},
        {0x0004, "btree_dir"}, {0x0008, "huge_file"},
        {0x0010, "gdt_csum"}, {0x0020, "dir_nlink"},
        {0x0040, "extra_isize"}, {0x0100, "quota"},
        {0x0200, "bigalloc"}, {0x0400, "metadata_csum"},
        {0x1000, "readonly"}, {0x2000, "project"},
        {0x8000, "verity"}, {0x10000, "orphan_present"},
    };
    buf[0] = '\0';
    for (size_t i = 0; i < sizeof(compat) / sizeof(compat[0]); i++) {
        if (sb->s_feature_compat & compat[i].bit) {
            char item[64];
            snprintf(item, sizeof(item), "compat:%s", compat[i].name);
            append_feature(buf, size, item);
        }
    }
    for (size_t i = 0; i < sizeof(incompat) / sizeof(incompat[0]); i++) {
        if (sb->s_feature_incompat & incompat[i].bit) {
            char item[64];
            snprintf(item, sizeof(item), "incompat:%s", incompat[i].name);
            append_feature(buf, size, item);
        }
    }
    for (size_t i = 0; i < sizeof(ro) / sizeof(ro[0]); i++) {
        if (sb->s_feature_ro_compat & ro[i].bit) {
            char item[64];
            snprintf(item, sizeof(item), "ro_compat:%s", ro[i].name);
            append_feature(buf, size, item);
        }
    }
    if (buf[0] == '\0') snprintf(buf, size, "-");
}

static int is_admin(void) {
#if defined(_WIN32)
    BOOL member = FALSE;
    SID_IDENTIFIER_AUTHORITY authority = SECURITY_NT_AUTHORITY;
    PSID admin_group = NULL;
    if (AllocateAndInitializeSid(&authority, 2,
                                 SECURITY_BUILTIN_DOMAIN_RID,
                                 DOMAIN_ALIAS_RID_ADMINS,
                                 0, 0, 0, 0, 0, 0, &admin_group)) {
        (void)CheckTokenMembership(NULL, admin_group, &member);
        FreeSid(admin_group);
    }
    return member ? 1 : 0;
#else
    return geteuid() == 0 ? 1 : 0;
#endif
}

static void print_writable_status(const cli_app_t *app) {
    const ext4_super_block_t *sb = &app->fs.sb;
    const char *reason = NULL;
    if (sb->s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_READONLY) {
        reason = "filesystem ditandai read-only (RO_COMPAT_READONLY)";
    } else if (!(sb->s_state & EXT4_VALID_FS)) {
        reason = "filesystem tidak ditandai clean; jalankan e2fsck di Linux";
    } else if (sb->s_state & EXT4_ERROR_FS) {
        reason = "superblock menandai error; jalankan e2fsck di Linux";
    } else if (sb->s_last_orphan != 0) {
        reason = "masih ada orphan inode; jalankan e2fsck di Linux";
    } else if (sb->s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) {
        reason = "journal perlu replay; buka dengan mode tulis atau jalankan e2fsck";
    } else {
        const char *journal = journal_state(app);
        if (strcmp(journal, "dirty") == 0) {
            reason = "journal JBD2 kotor; buka dengan mode tulis untuk replay";
        } else if (strcmp(journal, "invalid") == 0) {
            reason = "journal tidak valid";
        } else if (strcmp(journal, "external") == 0) {
            reason = "journal eksternal belum didukung";
        }
    }
    printf("bisa ditulis  : %s\n", reason ? "TIDAK" : "ya");
    if (reason) printf("  alasan      : %s\n", reason);
}

int cli_cmd_info(int argc, char **argv, const cli_options_t *opt) {
    (void)opt;
    if (argc < 1) {
        fprintf(stderr, "pemakaian: %s info <sumber>\n", g_cli_name);
        return 1;
    }
    cli_app_t app;
    char err[512];
    int rc = cli_open_app(&app, argv[0], opt, false, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "Error: %s\n", err);
        return rc;
    }

    const ext4_super_block_t *sb = &app.fs.sb;
    uint64_t blocks = ((uint64_t)sb->s_blocks_count_hi << 32) | sb->s_blocks_count_lo;
    uint64_t free_blocks = ((uint64_t)sb->s_free_blocks_count_hi << 32) |
                           sb->s_free_blocks_count_lo;
    char volume[17];
    char uuid[33];
    char human[32];
    char features[1024];
    trim_field(sb->s_volume_name, sizeof(sb->s_volume_name), volume, sizeof(volume));
    for (int i = 0; i < 16; i++) snprintf(uuid + i * 2, 3, "%02x", sb->s_uuid[i]);
    feature_list(sb, features, sizeof(features));

    cli_human_size(blocks * app.fs.block_size, human, sizeof(human));
    printf("volume      : '%s'\n", volume);
    printf("uuid        : %s\n", uuid);
    printf("block size  : %u\n", app.fs.block_size);
    printf("blocks      : %llu (%s)\n", (unsigned long long)blocks, human);
    printf("inodes      : %u (size %u)\n", sb->s_inodes_count, app.fs.inode_size);
    printf("free        : %llu blok, %u inode\n",
           (unsigned long long)free_blocks, sb->s_free_inodes_count);
    printf("groups      : %u\n", app.fs.groups_count);
    printf("fitur       : %s\n", features);
    printf("needs_recovery: %s\n",
           (sb->s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) ? "True" : "False");
    printf("metadata_csum : %s\n", app.fs.has_metadata_csum ? "True" : "False");
    printf("journal       : %s\n", journal_state(&app));

    cli_close_app(&app);
    return 0;
}

int cli_cmd_partitions(int argc, char **argv, const cli_options_t *opt) {
    (void)argc;
    (void)argv;
    (void)opt;
#if defined(_WIN32)
    int shown = 0;
    printf("%-14s %10s  %-20s %s\n", "SPEC", "UKURAN", "STATUS", "DEVICE");
    printf("------------------------------------------------------------------------------\n");
    for (int disk = 0; disk < 32; disk++) {
        char path[64];
        snprintf(path, sizeof(path), "\\\\.\\PhysicalDrive%d", disk);
        char err[256];
        cli_device_t *dev = NULL;
        if (cli_device_open(&dev, path, false, 0, 0, err, sizeof(err)) != CLI_DEV_OK) {
            continue;
        }
        cli_partition_t parts[CLI_PART_MAX];
        int count = 0;
        char table_err[256];
        if (cli_partition_read(dev, disk, parts, CLI_PART_MAX, &count,
                               table_err, sizeof(table_err)) == 0) {
            for (int i = 0; i < count; i++) {
                char probe_err[256];
                int probe = cli_partition_probe_ext4(dev, &parts[i], probe_err,
                                                     sizeof(probe_err));
                const char *status = probe == 1 ? "ext4" :
                                     probe == 0 ? "bukan ext4" : "gagal probe";
                char human[32];
                cli_human_size(parts[i].size, human, sizeof(human));
                printf("part:%-9d %10s  %-20s %s @ %llu\n", parts[i].number,
                       human, status, path, (unsigned long long)parts[i].offset);
                shown++;
            }
        }
        cli_device_close(dev);
    }
    printf("------------------------------------------------------------------------------\n");
    if (shown == 0) {
        fprintf(stderr,
                "Tidak ada partisi yang terdeteksi. Jalankan terminal sebagai "
                "Administrator.\n");
        return 1;
    }
    printf("Contoh: %s info part:0:2\n", g_cli_name);
    return 0;
#else
    fprintf(stderr,
            "Deteksi partisi fisik hanya tersedia di Windows. "
            "Gunakan path image atau raw:PATH:OFFSET:SIZE.\n");
    return 3;
#endif
}

int cli_cmd_doctor(int argc, char **argv, const cli_options_t *opt) {
    if (argc < 1) {
        fprintf(stderr, "pemakaian: %s doctor <sumber> [--check-write]\n", g_cli_name);
        return 1;
    }
    cli_source_t src;
    char err[512];
    if (cli_source_parse(argv[0], opt, &src, err, sizeof(err)) != 0) {
        fprintf(stderr, "Error: %s\n", err);
        return 1;
    }
    char desc[512];
    cli_source_describe(&src, desc, sizeof(desc));
    printf("sumber        : %s\n", desc);
    printf("administrator : %s\n",
           is_admin() ? "ya" : "TIDAK (raw write butuh Administrator)");

    cli_app_t app;
    int rc = cli_open_app(&app, argv[0], opt, false, err, sizeof(err));
    if (rc != 0) {
        fprintf(stderr, "gagal membuka ext4: %s\n", err);
        return 2;
    }
    printf("ext4          : ya (block size %u)\n", app.fs.block_size);
    printf("journal       : %s\n", journal_state(&app));
    printf("needs_recovery: %s\n",
           (app.fs.sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) ? "True" : "False");
    printf("state_valid   : %s\n",
           (app.fs.sb.s_state & EXT4_VALID_FS) ? "True" : "False");
    printf("metadata_csum : %s\n", app.fs.has_metadata_csum ? "True" : "False");
    print_writable_status(&app);
    cli_close_app(&app);

    if (opt->check_write && src.physical) {
        cli_device_t *dev = NULL;
        int open_rc = cli_device_open(&dev, src.path, true, src.offset, src.size,
                                      err, sizeof(err));
        if (open_rc != CLI_DEV_OK) {
            fprintf(stderr, "akses tulis   : GAGAL: %s\n", err);
            return 1;
        }
        cli_device_close(dev);
        printf("akses tulis   : device bisa dibuka untuk write\n");
    }
    return 0;
}
