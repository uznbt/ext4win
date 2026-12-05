#ifndef EXT4_BLKDEV_H
#define EXT4_BLKDEV_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ext4_blkdev {
    void *ctx;
    int (*read)(struct ext4_blkdev *dev, uint64_t offset, void *buf, uint32_t len);
    int (*write)(struct ext4_blkdev *dev, uint64_t offset, const void *buf, uint32_t len);
    int (*flush)(struct ext4_blkdev *dev);
} ext4_blkdev_t;

#ifdef __cplusplus
}
#endif

#endif /* EXT4_BLKDEV_H */
