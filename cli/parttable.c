#include "parttable.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <strings.h>
#endif

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

static void fmt_guid(const uint8_t raw[16], char out[40]) {
    snprintf(out, 40,
             "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
             rd32(raw), rd16(raw + 4), rd16(raw + 6),
             raw[8], raw[9], raw[10], raw[11], raw[12], raw[13],
             raw[14], raw[15]);
}

/* Daftar GUID tipe partisi Linux (GPT). */
static const char *const linux_guids[] = {
    "{0fc63daf-8483-4772-8e79-3d69d8477de4}", /* Linux filesystem */
    "{0657fd6d-a4ab-43c4-84e5-0933c84b4f4f}", /* Linux swap */
    "{933ac7e1-2eb4-4f13-b844-0e14e2aef915}", /* Linux home */
    "{e6d6d379-f507-44c2-a23c-238f2a3df928}", /* Linux LVM */
    "{a19d880f-05fc-4d3b-a006-743f0f84911e}", /* Linux RAID */
    "{44479540-f297-41b2-9af7-d131d5f0458a}", /* root x86 */
    "{4f68bce3-e8cd-4db1-96e7-fbcaf984b709}", /* root x64 */
    "{69dad710-2ce4-4e3c-b16c-21a1d49abed3}", /* root ARM32 */
    "{b921b045-1df0-41c3-af44-4c6f280d3fae}", /* root ARM64 */
    "{3b8f8425-20e0-4f3b-907f-1a25a76f98e8}", /* server data */
    "{7ffec5c9-2d00-49b7-8941-3ea10a5586b7}", /* dm-crypt */
    "{ca7d7ccb-63ed-4c53-861c-1742536059cc}", /* LUKS */
    "{bc13c2ff-59e6-4262-a352-b275fd6f7172}", /* XBOOTLDR */
    NULL
};

static bool is_linux_guid(const char *guid) {
    for (int i = 0; linux_guids[i]; i++) {
#if defined(_WIN32)
        if (_stricmp(guid, linux_guids[i]) == 0) return true;
#else
        if (strcasecmp(guid, linux_guids[i]) == 0) return true;
#endif
    }
    return false;
}

static bool mbr_extended(uint8_t type) {
    switch (type) {
    case 0x05:
    case 0x0F:
    case 0x85:
    case 0x15:
    case 0x1F:
    case 0x91:
    case 0x9B:
    case 0xC5:
    case 0xCF:
    case 0xD5:
        return true;
    default:
        return false;
    }
}

static void utf16le_name(const uint8_t *raw, size_t max_bytes, char *out, size_t out_size) {
    size_t o = 0;
    for (size_t i = 0; i + 1 < max_bytes && o + 1 < out_size; i += 2) {
        uint32_t ch = rd16(raw + i);
        if (ch == 0) break;
        if (ch < 0x80) {
            out[o++] = (char)ch;
        } else if (ch < 0x800) {
            if (o + 2 >= out_size) break;
            out[o++] = (char)(0xC0 | (ch >> 6));
            out[o++] = (char)(0x80 | (ch & 0x3F));
        } else {
            if (o + 3 >= out_size) break;
            out[o++] = (char)(0xE0 | (ch >> 12));
            out[o++] = (char)(0x80 | ((ch >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (ch & 0x3F));
        }
    }
    out[o] = '\0';
}

static bool entry_within_disk(const cli_partition_t *entry, uint64_t disk_size) {
    if (entry->size == 0) return false;
    if (entry->offset >= disk_size) return false;
    if (entry->size > disk_size - entry->offset) return false;
    return true;
}

static void add_entry(cli_partition_t *out, int max, int *count,
                      int disk_number, int number, uint64_t offset, uint64_t size,
                      const char *type, const char *label, bool linux_type,
                      uint64_t disk_size) {
    if (*count >= max) return;
    cli_partition_t *e = &out[*count];
    memset(e, 0, sizeof(*e));
    e->disk_number = disk_number;
    e->number = number;
    e->offset = offset;
    e->size = size;
    snprintf(e->type, sizeof(e->type), "%s", type ? type : "");
    snprintf(e->label, sizeof(e->label), "%s", label ? label : "");
    e->linux_type = linux_type;
    if (!entry_within_disk(e, disk_size)) return;
    (*count)++;
}

static int read_gpt(cli_device_t *disk, int disk_number, uint32_t sector,
                    cli_partition_t *out, int max, int *count,
                    char *err, size_t err_size) {
    uint8_t header[92];
    if (cli_device_read_raw(disk, sector, header, sizeof(header)) != 0) {
        snprintf(err, err_size, "gagal membaca header GPT");
        return -1;
    }
    if (memcmp(header, "EFI PART", 8) != 0) {
        snprintf(err, err_size, "header GPT tidak ditemukan");
        return 0;
    }
    uint64_t entry_lba = rd64(header + 72);
    uint32_t entry_count = rd32(header + 80);
    uint32_t entry_size = rd32(header + 84);
    if (entry_size < 128 || entry_size > 4096 ||
        entry_count == 0 || entry_count > 4096) {
        snprintf(err, err_size, "tabel GPT tidak valid");
        return 0;
    }
    uint64_t table_size64 = (uint64_t)entry_count * entry_size;
    if (table_size64 > 16U * 1024U * 1024U) {
        snprintf(err, err_size, "tabel GPT terlalu besar");
        return 0;
    }
    uint32_t table_size = (uint32_t)table_size64;
    uint8_t *table = (uint8_t *)malloc(table_size);
    if (!table) {
        snprintf(err, err_size, "kehabisan memori untuk tabel GPT");
        return -1;
    }
    if (cli_device_read_raw(disk, entry_lba * sector, table, table_size) != 0) {
        free(table);
        snprintf(err, err_size, "gagal membaca tabel GPT");
        return -1;
    }

    uint64_t disk_size = cli_device_size(disk);
    for (uint32_t i = 0; i < entry_count; i++) {
        const uint8_t *raw = table + (size_t)i * entry_size;
        char guid[40];
        fmt_guid(raw, guid);
        if (rd32(raw) == 0 && rd32(raw + 4) == 0 && rd32(raw + 8) == 0 &&
            rd32(raw + 12) == 0) {
            continue;
        }
        uint64_t first_lba = rd64(raw + 32);
        uint64_t last_lba = rd64(raw + 40);
        if (last_lba < first_lba) continue;
        char label[80];
        label[0] = '\0';
        if (entry_size >= 128) utf16le_name(raw + 56, 72, label, sizeof(label));
        uint64_t offset = first_lba * sector;
        uint64_t size = (last_lba - first_lba + 1) * sector;
        add_entry(out, max, count, disk_number, (int)i + 1, offset, size,
                  guid, label, is_linux_guid(guid), disk_size);
    }
    free(table);
    return 0;
}

static int read_ebr_chain(cli_device_t *disk, int disk_number,
                          uint64_t extended_start_lba, uint32_t sector,
                          cli_partition_t *out, int max, int *count,
                          uint64_t disk_size) {
    uint64_t current = extended_start_lba;
    int number = 5;
    (void)sector;
    for (int visited = 0; visited < 128; visited++) {
        uint8_t ebr[512];
        uint64_t absolute = current * 512;
        if (absolute > cli_device_size(disk) || 512 > cli_device_size(disk) - absolute) break;
        if (cli_device_read_raw(disk, absolute, ebr, sizeof(ebr)) != 0) break;
        if (ebr[510] != 0x55 || ebr[511] != 0xAA) break;

        uint8_t type = ebr[446 + 4];
        uint32_t start = rd32(ebr + 446 + 8);
        uint32_t sectors = rd32(ebr + 446 + 12);
        if (type != 0 && sectors != 0) {
            char tbuf[24];
            snprintf(tbuf, sizeof(tbuf), "mbr:0x%02x", type);
            add_entry(out, max, count, disk_number, number,
                      (current + start) * 512, (uint64_t)sectors * 512,
                      tbuf, "", type == 0x83, disk_size);
            number++;
        }

        uint8_t next_type = ebr[446 + 16 + 4];
        uint32_t next_start = rd32(ebr + 446 + 16 + 8);
        uint32_t next_count = rd32(ebr + 446 + 16 + 12);
        if (!mbr_extended(next_type) || next_count == 0) break;
        current = extended_start_lba + next_start;
    }
    return 0;
}

int cli_partition_read(cli_device_t *disk, int disk_number,
                       cli_partition_t *out, int max, int *count,
                       char *err, size_t err_size) {
    if (!disk || !out || !count || max <= 0) {
        if (err && err_size) snprintf(err, err_size, "argumen parser partisi tidak valid");
        return -1;
    }
    *count = 0;
    if (err && err_size) err[0] = '\0';

    uint8_t mbr[512];
    if (cli_device_read_raw(disk, 0, mbr, sizeof(mbr)) != 0) {
        if (err && err_size) snprintf(err, err_size, "gagal membaca MBR");
        return -1;
    }
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) {
        if (err && err_size) snprintf(err, err_size, "tabel partisi MBR/GPT tidak ditemukan");
        return 0;
    }

    bool protective = false;
    for (int i = 0; i < 4; i++) {
        if (mbr[446 + i * 16 + 4] == 0xEE) protective = true;
    }
    uint32_t sector = cli_device_sector_size(disk);
    if (sector == 0) sector = 512;

    if (protective) {
        return read_gpt(disk, disk_number, sector, out, max, count, err, err_size);
    }

    uint64_t disk_size = cli_device_size(disk);
    uint64_t extended[4];
    int extended_count = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t type = mbr[446 + i * 16 + 4];
        uint32_t start = rd32(mbr + 446 + i * 16 + 8);
        uint32_t sectors = rd32(mbr + 446 + i * 16 + 12);
        if (type == 0 || sectors == 0) continue;
        if (mbr_extended(type)) {
            if (extended_count < 4 && start != 0) {
                extended[extended_count++] = start;
            }
            continue;
        }
        char tbuf[24];
        snprintf(tbuf, sizeof(tbuf), "mbr:0x%02x", type);
        add_entry(out, max, count, disk_number, i + 1,
                  (uint64_t)start * 512, (uint64_t)sectors * 512,
                  tbuf, "", type == 0x83, disk_size);
    }
    for (int i = 0; i < extended_count; i++) {
        read_ebr_chain(disk, disk_number, extended[i], sector, out, max, count, disk_size);
    }
    return 0;
}

int cli_partition_probe_ext4(cli_device_t *disk, const cli_partition_t *part,
                             char *err, size_t err_size) {
    if (!disk || !part) return -1;
    uint8_t sb[1024];
    uint64_t offset = part->offset + 1024;
    if (offset < part->offset || offset > cli_device_size(disk) ||
        sizeof(sb) > cli_device_size(disk) - offset) {
        if (err && err_size) snprintf(err, err_size, "superblock di luar device");
        return -1;
    }
    if (cli_device_read_raw(disk, offset, sb, sizeof(sb)) != 0) {
        const char *detail = cli_device_last_error(disk);
        if (err && err_size) {
            snprintf(err, err_size, "%s", detail ? detail : "gagal membaca superblock");
        }
        return -1;
    }
    uint16_t magic = rd16(sb + 0x38);
    if (magic != 0xEF53) {
        if (err && err_size) snprintf(err, err_size, "magic 0x%04X (bukan ext4)", magic);
        return 0;
    }
    uint32_t log_block = rd32(sb + 0x18);
    if (log_block > 6) {
        if (err && err_size) snprintf(err, err_size, "block size tidak valid (log=%u)", log_block);
        return 0;
    }
    if (err && err_size) err[0] = '\0';
    return 1;
}
