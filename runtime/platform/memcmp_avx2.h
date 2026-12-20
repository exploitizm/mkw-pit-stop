// memcmp for the PS5 (MKW_PS5_MEMCMP, ps5_memcmp.c): 32 bytes at a time with AVX2, the short tails with overlapping
// loads that never leave [a, a + n) and [b, b + n). Pure, checked by tests/ps5/test_ps5_memcmp.py.
#ifndef MKW_MEMCMP_AVX2_H
#define MKW_MEMCMP_AVX2_H

#include <immintrin.h>
#include <stddef.h>
#include <stdint.h>

#define MEMCMP_FN static inline __attribute__((target("avx2,movbe"), always_inline))

// 8, 4 or 2 bytes as one big-endian number: its order is memcmp's
MEMCMP_FN uint64_t memcmp_be64(const uint8_t *p) { return (uint64_t)_loadbe_i64(p); }
MEMCMP_FN uint32_t memcmp_be32(const uint8_t *p) { return (uint32_t)_loadbe_i32(p); }
MEMCMP_FN int memcmp_order(uint64_t x, uint64_t y) { return (x > y) - (x < y); }

// Bit i set: byte i of the 32 differs
MEMCMP_FN uint32_t memcmp_diff32(const uint8_t *a, const uint8_t *b) {
    __m256i x = _mm256_loadu_si256((const __m256i *)a), y = _mm256_loadu_si256((const __m256i *)b);
    return ~(uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(x, y));
}
MEMCMP_FN int memcmp_at(const uint8_t *a, const uint8_t *b, uint32_t diff) {
    unsigned i = (unsigned)__builtin_ctz(diff);
    return (int)a[i] - (int)b[i];
}

static __attribute__((target("avx2,movbe"), unused)) int memcmp_avx2(const void *va, const void *vb, size_t n) {
    const uint8_t *a = va, *b = vb;
    if (n < 32) {
        if (n >= 16) {
            for (size_t at = 0; at < 16; at += 8) {
                uint64_t x = memcmp_be64(a + at), y = memcmp_be64(b + at);
                if (x != y) return memcmp_order(x, y);
            }
            a += n - 16, b += n - 16, n = 16;   // the last 16, overlapping what was equal
        }
        if (n >= 8) {
            uint64_t x = memcmp_be64(a), y = memcmp_be64(b);
            if (x != y) return memcmp_order(x, y);
            return memcmp_order(memcmp_be64(a + n - 8), memcmp_be64(b + n - 8));
        }
        if (n >= 4) {
            uint64_t x = (uint64_t)memcmp_be32(a) << 32 | memcmp_be32(a + n - 4);
            uint64_t y = (uint64_t)memcmp_be32(b) << 32 | memcmp_be32(b + n - 4);
            return memcmp_order(x, y);
        }
        if (!n) return 0;
        // 1 to 3 bytes: first, middle, last
        uint32_t x = (uint32_t)a[0] << 16 | (uint32_t)a[n >> 1] << 8 | a[n - 1];
        uint32_t y = (uint32_t)b[0] << 16 | (uint32_t)b[n >> 1] << 8 | b[n - 1];
        return memcmp_order(x, y);
    }
    size_t at = 0;
    for (; at + 128 <= n; at += 128) {   // four at once; the branch on their sum only
        __m256i e = _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(a + at)),
                                      _mm256_loadu_si256((const __m256i *)(b + at)));
        for (int k = 32; k < 128; k += 32)
            e = _mm256_and_si256(e, _mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i *)(a + at + k)),
                                                      _mm256_loadu_si256((const __m256i *)(b + at + k))));
        if (_mm256_movemask_epi8(e) != -1) break;   // the loop below finds which
    }
    for (; at + 32 <= n; at += 32) {
        uint32_t d = memcmp_diff32(a + at, b + at);
        if (d) return memcmp_at(a + at, b + at, d);
    }
    if (at < n) {
        at = n - 32;
        uint32_t d = memcmp_diff32(a + at, b + at);
        if (d) return memcmp_at(a + at, b + at, d);
    }
    return 0;
}

#endif
