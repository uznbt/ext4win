#ifndef EXT4WIN_BLOCKDEV_H
#define EXT4WIN_BLOCKDEV_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "ext4_blkdev.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cli_device cli_device_t;

#define CLI_DEV_OK           0
#define CLI_DEV_ERR_IO      -1
#define CLI_DEV_ERR_NOTFOUND -2
#define CLI_DEV_ERR_ACCESS  -3
#define CLI_DEV_ERR_INVAL   -4

/* Buka file image atau device mentah. offset/size bersifat opsional untuk
 * image; untuk device mentah keduanya relatif terhadap awal device. */
int cli_device_open(cli_device_t **out, const char *path, bool writable,
                    uint64_t offset, uint64_t size,
                    char *err, size_t err_size);
void cli_device_close(cli_device_t *dev);

ext4_blkdev_t *cli_device_ext4(cli_device_t *dev);
uint32_t cli_device_sector_size(const cli_device_t *dev);
uint64_t cli_device_size(const cli_device_t *dev);
bool cli_device_is_raw(const cli_device_t *dev);
bool cli_path_is_device(const char *path);

/* I/O relatif terhadap offset partisi. Dipakai parser partisi dan probe ext4. */
int cli_device_read_raw(cli_device_t *dev, uint64_t offset, void *buf, uint32_t len);
int cli_device_write_raw(cli_device_t *dev, uint64_t offset, const void *buf, uint32_t len);
int cli_device_flush_raw(cli_device_t *dev);

/* Pesan kesalahan terakhir dari callback ext4 (NULL bila tidak ada). */
const char *cli_device_last_error(const cli_device_t *dev);

#ifdef __cplusplus
}
#endif

#endif /* EXT4WIN_BLOCKDEV_H */
