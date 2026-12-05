#ifndef EXT4WIN_PARTTABLE_H
#define EXT4WIN_PARTTABLE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "blockdev.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CLI_PART_MAX 128

typedef struct {
    int      disk_number;
    int      number;
    uint64_t offset;
    uint64_t size;
    char     type[48];
    char     label[80];
    bool     linux_type;
} cli_partition_t;

/* Baca MBR/EBR/GPT dari device. Mengembalikan 0 bila berhasil (count bisa 0),
 * -1 bila device tidak bisa dibaca. */
int cli_partition_read(cli_device_t *disk, int disk_number,
                       cli_partition_t *out, int max, int *count,
                       char *err, size_t err_size);

/* 1 = ext4 valid, 0 = bukan ext4, -1 = gagal membaca. */
int cli_partition_probe_ext4(cli_device_t *disk, const cli_partition_t *part,
                             char *err, size_t err_size);

#ifdef __cplusplus
}
#endif

#endif /* EXT4WIN_PARTTABLE_H */
