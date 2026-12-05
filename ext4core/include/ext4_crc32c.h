#ifndef EXT4_CRC32C_H
#define EXT4_CRC32C_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t ext4_crc32c(uint32_t crc, const void *buf, size_t length);

#ifdef __cplusplus
}
#endif

#endif /* EXT4_CRC32C_H */
