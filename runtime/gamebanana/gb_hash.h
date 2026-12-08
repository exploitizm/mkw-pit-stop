// The checksums the GameBanana browser needs: MD5 (GameBanana's _sMd5Checksum of a download) and CRC-32 (each zip
// entry's). Both written here from RFC 1321 and the zip specification's polynomial; neither is used for security,
// only to catch a damaged download or archive.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t a, b, c, d;
    uint64_t bytes;
    uint8_t buf[64];
} GbMd5;

void gb_md5_init(GbMd5 *m);
void gb_md5_update(GbMd5 *m, const void *data, size_t n);
void gb_md5_hex(GbMd5 *m, char out[33]);   // finishes m

uint32_t gb_crc32(uint32_t crc, const void *data, size_t n);   // start with 0

#ifdef __cplusplus
}
#endif
