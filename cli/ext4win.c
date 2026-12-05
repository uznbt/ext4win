#if !defined(_WIN32)
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#endif

#include "ext4win.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#ifndef EXT4WIN_VERSION
#define EXT4WIN_VERSION "0.2.1"
#endif

const char *g_cli_name = "ext4win";

typedef int (*cli_command_fn)(int argc, char **argv, const cli_options_t *opt);

typedef struct {
    const char    *name;
    cli_command_fn fn;
} cli_command_t;

static const cli_command_t commands[] = {
    {"info",       cli_cmd_info},
    {"partitions", cli_cmd_partitions},
    {"doctor",     cli_cmd_doctor},
    {"ls",         cli_cmd_ls},
    {"cat",        cli_cmd_cat},
    {"stat",       cli_cmd_stat},
    {"tree",       cli_cmd_tree},
    {"extract",    cli_cmd_extract},
    {"readlink",   cli_cmd_readlink},
    {"recover",    cli_cmd_recover},
    {"mkdir",      cli_cmd_mkdir},
    {"put",        cli_cmd_put},
    {"rm",         cli_cmd_rm},
    {"mv",         cli_cmd_mv},
    {"link",       cli_cmd_link},
    {"symlink",    cli_cmd_symlink},
    {"setlabel",   cli_cmd_setlabel},
    {"truncate",   cli_cmd_truncate},
    {"write",      cli_cmd_write},
};

static void print_usage(void) {
    printf(
        "ext4win %s - alat inspeksi dan manipulasi filesystem ext4\n"
        "\n"
        "Pemakaian:\n"
        "  %s <perintah> <sumber> [argumen] [opsi]\n"
        "\n"
        "Sumber:\n"
        "  D:\\image.ext4                 file image ext4\n"
        "  part:1:3                      partisi disk 1 nomor 3 (Windows)\n"
        "  part:auto                     pilih partisi ext4 terbesar (Windows)\n"
        "  disk:1                        seluruh PhysicalDrive1 (Windows)\n"
        "  raw:PATH:OFFSET:SIZE          device/berkas dengan offset dan ukuran\n"
        "  \\\\.\\PhysicalDrive1            device fisik langsung (Windows)\n"
        "\n"
        "Perintah baca:\n"
        "  info <sumber>                 info superblock\n"
        "  partitions                    daftar partisi Linux/ext4\n"
        "  doctor <sumber>               diagnostik akses, journal, dan izin tulis\n"
        "  ls <sumber> [path] [-l]       daftar isi direktori\n"
        "  cat <sumber> <path>           cetak isi file ke stdout\n"
        "  stat <sumber> <path>          info satu inode\n"
        "  tree <sumber> [path]          tampilkan pohon direktori\n"
        "  extract <sumber> <path> <dir> ekstrak file/direktori ke folder lokal\n"
        "  readlink <sumber> <path>      cetak target symlink\n"
        "\n"
        "Perintah tulis:\n"
        "  mkdir <sumber> <path>         buat direktori\n"
        "  put <sumber> <lokal> <tujuan> salin file dari Windows ke ext4\n"
        "  write <sumber> <path>         tulis stdin ke file (buat/truncate)\n"
        "  rm <sumber> <path>            hapus file atau direktori kosong\n"
        "  mv <sumber> <asal> <tujuan>   pindahkan atau ganti nama\n"
        "  link <sumber> <target> <baru> buat hard link\n"
        "  symlink <sumber> <target> <baru> buat symlink\n"
        "  truncate <sumber> <path> <n>  ubah ukuran file\n"
        "  setlabel <sumber> <label>     ubah label volume\n"
        "  recover <sumber>              replay journal JBD2 yang tertunda\n"
        "\n"
        "Opsi:\n"
        "  -l, --long                    format panjang untuk ls\n"
        "  --depth N                     batas kedalaman tree/extract\n"
        "  --offset N                    offset image/device dalam byte\n"
        "  --size N                      batas ukuran sumber dalam byte\n"
        "  --force                       izinkan replace mv dan lewati konfirmasi\n"
        "  --allow-unverified            izinkan part:... walau probe ext4 gagal\n"
        "  --no-verify                   diterima untuk kompatibilitas\n"
        "  --check-write                 doctor: coba buka sumber untuk write\n"
        "  --version                     tampilkan versi\n"
        "  -h, --help                    tampilkan bantuan ini\n"
        "\n"
        "Contoh:\n"
        "  %s info image.ext4\n"
        "  %s ls -l image.ext4 /etc\n"
        "  %s put image.ext4 laporan.pdf /dokumen/laporan.pdf\n"
        "  %s info part:auto\n"
        "\n"
        "Menulis ke device fisik membutuhkan Administrator dan konfirmasi YES.\n",
        EXT4WIN_VERSION, g_cli_name, g_cli_name, g_cli_name,
        g_cli_name, g_cli_name);
}

static const cli_command_t *find_command(const char *name) {
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        if (strcmp(commands[i].name, name) == 0) return &commands[i];
    }
    return NULL;
}

static int option_value(int argc, char **argv, int *index, const char *name,
                        const char **out) {
    (*index)++;
    if (*index >= argc) {
        fprintf(stderr, "error: opsi %s membutuhkan nilai\n", name);
        return -1;
    }
    *out = argv[*index];
    return 0;
}

static int run_cli(int argc, char **argv) {
#if defined(_WIN32)
    SetConsoleOutputCP(CP_UTF8);
#endif
    if (argc < 2) {
        print_usage();
        return 0;
    }

    cli_options_t opt;
    memset(&opt, 0, sizeof(opt));
    char *positional[CLI_MAX_POS];
    int pos_count = 0;
    bool options_done = false;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!options_done && strcmp(arg, "--") == 0) {
            options_done = true;
            continue;
        }
        if (!options_done && (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0)) {
            print_usage();
            return 0;
        }
        if (!options_done && (strcmp(arg, "--version") == 0 || strcmp(arg, "-V") == 0)) {
            printf("ext4win %s\n", EXT4WIN_VERSION);
            return 0;
        }
        if (!options_done && (strcmp(arg, "-l") == 0 || strcmp(arg, "--long") == 0)) {
            opt.long_list = true;
            continue;
        }
        if (!options_done && strcmp(arg, "--force") == 0) {
            opt.force = true;
            continue;
        }
        if (!options_done && strcmp(arg, "--allow-unverified") == 0) {
            opt.allow_unverified = true;
            continue;
        }
        if (!options_done && strcmp(arg, "--no-verify") == 0) {
            opt.no_verify = true;
            continue;
        }
        if (!options_done && strcmp(arg, "--check-write") == 0) {
            opt.check_write = true;
            continue;
        }
        if (!options_done && strncmp(arg, "--depth=", 8) == 0) {
            uint64_t parsed = 0;
            if (cli_parse_u64(arg + 8, &parsed) != 0 || parsed > 1000000) {
                fprintf(stderr, "error: nilai --depth tidak valid\n");
                return 1;
            }
            opt.depth = (int)parsed;
            opt.depth_set = true;
            continue;
        }
        if (!options_done && strcmp(arg, "--depth") == 0) {
            const char *value = NULL;
            if (option_value(argc, argv, &i, "--depth", &value) != 0) return 1;
            uint64_t parsed = 0;
            if (cli_parse_u64(value, &parsed) != 0 || parsed > 1000000) {
                fprintf(stderr, "error: nilai --depth tidak valid\n");
                return 1;
            }
            opt.depth = (int)parsed;
            opt.depth_set = true;
            continue;
        }
        if (!options_done && strncmp(arg, "--offset=", 9) == 0) {
            if (cli_parse_u64(arg + 9, &opt.offset) != 0) {
                fprintf(stderr, "error: nilai --offset tidak valid\n");
                return 1;
            }
            opt.offset_set = true;
            continue;
        }
        if (!options_done && strcmp(arg, "--offset") == 0) {
            const char *value = NULL;
            if (option_value(argc, argv, &i, "--offset", &value) != 0) return 1;
            if (cli_parse_u64(value, &opt.offset) != 0) {
                fprintf(stderr, "error: nilai --offset tidak valid\n");
                return 1;
            }
            opt.offset_set = true;
            continue;
        }
        if (!options_done && strncmp(arg, "--size=", 7) == 0) {
            if (cli_parse_u64(arg + 7, &opt.size) != 0) {
                fprintf(stderr, "error: nilai --size tidak valid\n");
                return 1;
            }
            opt.size_set = true;
            continue;
        }
        if (!options_done && strcmp(arg, "--size") == 0) {
            const char *value = NULL;
            if (option_value(argc, argv, &i, "--size", &value) != 0) return 1;
            if (cli_parse_u64(value, &opt.size) != 0) {
                fprintf(stderr, "error: nilai --size tidak valid\n");
                return 1;
            }
            opt.size_set = true;
            continue;
        }
        if (!options_done && arg[0] == '-' && arg[1] != '\0') {
            fprintf(stderr, "error: opsi tidak dikenal: %s\n", arg);
            fprintf(stderr, "Jalankan '%s --help' untuk daftar opsi.\n", g_cli_name);
            return 1;
        }
        if (pos_count >= CLI_MAX_POS) {
            fprintf(stderr, "error: terlalu banyak argumen\n");
            return 1;
        }
        positional[pos_count++] = argv[i];
    }

    if (pos_count == 0) {
        fprintf(stderr, "error: perintah tidak diberikan\n");
        print_usage();
        return 1;
    }
    const cli_command_t *command = find_command(positional[0]);
    if (!command) {
        fprintf(stderr, "error: perintah tidak dikenal: %s\n", positional[0]);
        fprintf(stderr, "Jalankan '%s --help' untuk daftar perintah.\n", g_cli_name);
        return 1;
    }
    return command->fn(pos_count - 1, &positional[1], &opt);
}

#if defined(_WIN32)
static char *wide_to_utf8(const wchar_t *text) {
    int needed = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);
    if (needed <= 0) return NULL;
    char *utf8 = (char *)malloc((size_t)needed);
    if (!utf8) return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, needed, NULL, NULL) <= 0) {
        free(utf8);
        return NULL;
    }
    return utf8;
}

int wmain(int argc, wchar_t **wargv) {
    char **argv = (char **)calloc((size_t)argc + 1, sizeof(char *));
    if (!argv) return 1;
    int rc = 1;
    int converted = 0;
    for (int i = 0; i < argc; i++) {
        argv[i] = wide_to_utf8(wargv[i]);
        if (!argv[i]) goto done;
        converted++;
    }
    rc = run_cli(argc, argv);
done:
    for (int i = 0; i < converted; i++) free(argv[i]);
    free(argv);
    return rc;
}
#else
int main(int argc, char **argv) {
    return run_cli(argc, argv);
}
#endif
