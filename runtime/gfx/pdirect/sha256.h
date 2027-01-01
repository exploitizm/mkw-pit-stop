// Clean-room SHA-256 and NVN2 shader program key / constant-buffer helpers.
#pragma once

#include <stddef.h>
#include <stdint.h>

void pdirect_sha256(const void *data, size_t len, uint8_t out[32]);
void pdirect_sha256_hex(const uint8_t digest[32], char hex[65]);

// NVN2 shader control block is 0xd8 bytes; code blob size is u32 at +0x44,
// program constant buffer 1 size/offset are u32 at +0x3c / +0x40, stage is u16 at +0x56.
enum { NVN2_CONTROL_BYTES = 0xd8 };

uint32_t nvn2_prog_code_length(const uint8_t control[NVN2_CONTROL_BYTES], const uint8_t *code, uint32_t avail);
int      nvn2_prog_stage_of(const uint8_t control[NVN2_CONTROL_BYTES]);
void     nvn2_prog_const_range(const uint8_t control[NVN2_CONTROL_BYTES], uint32_t *off, uint32_t *size);
void     nvn2_prog_key(const uint8_t control[NVN2_CONTROL_BYTES], const uint8_t *code, uint32_t code_len, uint8_t out[32]);
