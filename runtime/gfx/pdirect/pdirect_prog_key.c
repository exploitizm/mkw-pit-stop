// Clean-room FIPS 180-4 SHA-256 and NVN2 shader program key calculation.
#ifdef MKW_PDIRECT   // tools/ps5/build_game.py --pdirect
#include "sha256.h"

#include <stdlib.h>
#include <string.h>

static inline uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

static const uint32_t K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static void compress(uint32_t h[8], const uint8_t b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)b[4 * i] << 24) | ((uint32_t)b[4 * i + 1] << 16) | ((uint32_t)b[4 * i + 2] << 8) | b[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = hh + S1 + ch + K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & bb) ^ (a & c) ^ (bb & c);
        uint32_t t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = bb; bb = a; a = t1 + t2;
    }
    h[0] += a; h[1] += bb; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

#if defined(__x86_64__)
#include <cpuid.h>
#include <immintrin.h>
// The same with the CPU's own instructions, for any number of blocks. Every message word group comes from the four before it.
__attribute__((target("sha,sse4.1,ssse3"))) static void compress_ni(uint32_t h[8], const uint8_t *p, size_t blocks) {
    const __m128i swap = _mm_set_epi64x(0x0c0d0e0f08090a0bll, 0x0405060700010203ll);
    const __m128i lo = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)(const void *)h), 0xb1), hi = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)(const void *)(h + 4)), 0x1b);
    __m128i abef = _mm_alignr_epi8(lo, hi, 8), cdgh = _mm_blend_epi16(hi, lo, 0xf0);
    for (; blocks; blocks--, p += 64) {
        const __m128i a0 = abef, c0 = cdgh;
        __m128i w[4];
        for (int i = 0; i < 4; i++) w[i] = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(const void *)(p + 16 * i)), swap);
        for (int i = 0; i < 16; i++) {
            if (i >= 4) {
                const __m128i a = w[i & 3], b = w[(i + 1) & 3], c = w[(i + 2) & 3], d = w[(i + 3) & 3];
                w[i & 3] = _mm_sha256msg2_epu32(_mm_add_epi32(_mm_sha256msg1_epu32(a, b), _mm_alignr_epi8(d, c, 4)), d);
            }
            const __m128i k = _mm_add_epi32(w[i & 3], _mm_loadu_si128((const __m128i *)(const void *)(K + 4 * i)));
            cdgh = _mm_sha256rnds2_epu32(cdgh, abef, k);
            abef = _mm_sha256rnds2_epu32(abef, cdgh, _mm_shuffle_epi32(k, 0x0e));
        }
        abef = _mm_add_epi32(abef, a0), cdgh = _mm_add_epi32(cdgh, c0);
    }
    const __m128i feba = _mm_shuffle_epi32(abef, 0x1b), dchg = _mm_shuffle_epi32(cdgh, 0xb1);
    _mm_storeu_si128((__m128i *)(void *)h, _mm_blend_epi16(feba, dchg, 0xf0));
    _mm_storeu_si128((__m128i *)(void *)(h + 4), _mm_alignr_epi8(dchg, feba, 8));
}
static int has_ni(void) {
    static int is = -1;
    unsigned a, b, c, d;
    if (is < 0) is = __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b >> 29 & 1);
    return is;
}
#else
static void compress_ni(uint32_t h[8], const uint8_t *p, size_t blocks) { (void)h, (void)p, (void)blocks; }
static int has_ni(void) { return 0; }
#endif
int pdirect_sha256_plain;                                                // 1: without them (tests)

typedef struct {
    uint32_t h[8];
    uint64_t total;
    uint8_t  buf[64];
    size_t   used;
} Sha256Ctx;

static void sha_init(Sha256Ctx *s) {
    s->h[0] = 0x6a09e667u; s->h[1] = 0xbb67ae85u; s->h[2] = 0x3c6ef372u; s->h[3] = 0xa54ff53au;
    s->h[4] = 0x510e527fu; s->h[5] = 0x9b05688cu; s->h[6] = 0x1f83d9abu; s->h[7] = 0x5be0cd19u;
    s->total = 0;
    s->used = 0;
}

static void sha_update(Sha256Ctx *s, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    s->total += len;
    if (!s->used && len >= 64 && !pdirect_sha256_plain && has_ni()) {
        const size_t blocks = len / 64;
        compress_ni(s->h, p, blocks), p += blocks * 64, len -= blocks * 64;
    }
    while (len) {
        size_t take = 64u - s->used;
        if (take > len) take = len;
        memcpy(s->buf + s->used, p, take);
        s->used += take;
        p += take;
        len -= take;
        if (s->used == 64u) {
            if (!pdirect_sha256_plain && has_ni()) compress_ni(s->h, s->buf, 1);
            else compress(s->h, s->buf);
            s->used = 0;
        }
    }
}

static void sha_final(Sha256Ctx *s, uint8_t out[32]) {
    uint64_t bits = s->total * 8u;
    uint8_t pad = 0x80;
    sha_update(s, &pad, 1);
    uint8_t zero[64] = {0};
    if (s->used > 56u) sha_update(s, zero, 64u - s->used);
    sha_update(s, zero, 56u - s->used);
    uint8_t lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_update(s, lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i]     = (uint8_t)(s->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(s->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)(s->h[i]);
    }
}

void pdirect_sha256(const void *data, size_t len, uint8_t out[32]) {
    Sha256Ctx s;
    sha_init(&s);
    sha_update(&s, data, len);
    sha_final(&s, out);
}

void pdirect_sha256_hex(const uint8_t digest[32], char hex[65]) {
    static const char H[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        hex[2 * i]     = H[digest[i] >> 4];
        hex[2 * i + 1] = H[digest[i] & 15];
    }
    hex[64] = '\0';
}

static int sph_stage(const uint8_t *code) {
    uint32_t w;
    memcpy(&w, code, 4);
    uint32_t t = w & 0x1fu, v = (w >> 5) & 0x1fu, st = (w >> 10) & 0xfu;
    if ((t != 1u && t != 2u) || v != 4u || st < 1u || st > 5u) return -1;
    return (int)st;
}

uint32_t nvn2_prog_code_length(const uint8_t control[NVN2_CONTROL_BYTES], const uint8_t *code, uint32_t avail) {
    uint32_t size = 0;
    memcpy(&size, control + 0x44, 4);
    if (size > avail) size = avail;
    if (size < 16u) return size;
    const int graphics = sph_stage(code) >= 0;
    static const uint8_t zero[16] = {0};
    for (uint32_t at = graphics ? 0x80u : 0u; at + 16u <= size; at += 16u) {
        if (!memcmp(code + at, zero, 16u)) return at;
        if (at >= 16u) {
            uint16_t prev_lo = 0;
            memcpy(&prev_lo, code + at - 16u, 2);
            if (prev_lo == 0x7918u && sph_stage(code + at) >= 0) return at;
        }
    }
    return size;
}

int nvn2_prog_stage_of(const uint8_t control[NVN2_CONTROL_BYTES]) {
    uint16_t st = 0;
    memcpy(&st, control + 0x56, 2);
    return (int)st;
}

void nvn2_prog_const_range(const uint8_t control[NVN2_CONTROL_BYTES], uint32_t *off, uint32_t *size) {
    uint32_t sz = 0, of = 0;
    memcpy(&sz, control + 0x3c, 4);
    memcpy(&of, control + 0x40, 4);
    if (off) *off = of;
    if (size) *size = sz;
}

void nvn2_prog_key(const uint8_t control[NVN2_CONTROL_BYTES], const uint8_t *code, uint32_t code_len, uint8_t out[32]) {
    Sha256Ctx s;
    sha_init(&s);
    sha_update(&s, control, NVN2_CONTROL_BYTES);
    sha_update(&s, code, code_len);
    sha_final(&s, out);
}
#endif
