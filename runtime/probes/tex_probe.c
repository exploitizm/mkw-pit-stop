// mkw --probe-vkmem: texture memory checks. The CPU part: block-linear copies against an
// independent reference, ASTC void-extent blocks, and the NVN -> VkFormat table against GPU0. The GPU part:
// guest heap imported as a VkBuffer, write watch against CPU, GPU and ReadFile writes, the virtual-pool page table,
// and textures uploaded from block-linear storage and read back.
// The reference swizzler walks the GOBs in storage order and places each byte by bit operations, so it shares no
// addressing code with nvn_bl_offset.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cfg.h"
#include "host.h"
#include "nvn_api.h"
#include "tex.h"
#include "vk.h"
#include "platform/platform.h"

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint8_t rnd8(void) {
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return (uint8_t)(g_rng >> 32);
}

// Byte offset inside a 64 x 8 GOB from the bit layout of Switch 2 (bits 5 and 6 swapped from the Tegra X1's, see
// tex_deswizzle.c): x[3:0] -> 0-3, y[0] -> 4, y[1] -> 5, x[4] -> 6, y[2] -> 7, x[5] -> 8.
static unsigned gob_bits(unsigned x, unsigned y) {
    return (x & 15) | (y & 1) << 4 | (y >> 1 & 1) << 5 | (x >> 4 & 1) << 6 | (y >> 2 & 1) << 7 | (x >> 5 & 1) << 8;
}

// lin: slices * rows * row_bytes (tight). bl: block-linear storage, pre-filled with a marker.
static void ref_swizzle(const uint8_t *lin, uint8_t *bl, uint32_t row_bytes, uint32_t rows, uint32_t slices,
                        unsigned th, unsigned td) {
    uint32_t bh = 1u << th, bd = 1u << td;
    uint32_t gx = (row_bytes + 63) / 64, by = (rows + 8 * bh - 1) / (8 * bh), bz = (slices + bd - 1) / bd;
    uint8_t *p = bl;
    for (uint32_t kz = 0; kz < bz; kz++)
        for (uint32_t ky = 0; ky < by; ky++)
            for (uint32_t kx = 0; kx < gx; kx++)
                for (uint32_t z = 0; z < bd; z++)          // GOBs of a block: y fastest, then z
                    for (uint32_t g = 0; g < bh; g++) {
                        for (unsigned y = 0; y < 8; y++)
                            for (unsigned x = 0; x < 64; x++) {
                                uint32_t ax = kx * 64 + x, ay = (ky * bh + g) * 8 + y, az = kz * bd + z;
                                if (ax < row_bytes && ay < rows && az < slices)
                                    p[gob_bits(x, y)] = lin[((size_t)az * rows + ay) * row_bytes + ax];
                            }
                        p += 512;
                    }
}

static size_t bl_size(uint32_t row_bytes, uint32_t rows, uint32_t slices, unsigned th, unsigned td) {
    uint32_t bh = 1u << th, bd = 1u << td;
    return (size_t)((row_bytes + 63) / 64) * ((rows + 8 * bh - 1) / (8 * bh)) * ((slices + bd - 1) / bd) * 512 * bh * bd;
}

static unsigned g_cases;

static int check_swizzle(uint32_t row_bytes, uint32_t rows, uint32_t slices, unsigned th, unsigned td, uint32_t bpb) {
    size_t n = (size_t)row_bytes * rows * slices, bn = bl_size(row_bytes, rows, slices, th, td);
    uint8_t *lin = malloc(n), *back = malloc(n), *ref = malloc(bn), *got = malloc(bn);
    for (size_t i = 0; i < n; i++) lin[i] = rnd8();
    memset(ref, 0xEE, bn);
    memset(got, 0xEE, bn);
    ref_swizzle(lin, ref, row_bytes, rows, slices, th, td);
    tex_bl_copy(got, lin, row_bytes, row_bytes, rows, slices, th, td, 0);
    int bad = 0;
    if (memcmp(ref, got, bn)) { printf("probe-vkmem: FAIL swizzle bpb=%u th=%u td=%u %ux%ux%u differs from the reference\n", bpb, th, td, row_bytes, rows, slices); bad = 1; }
    memset(back, 0, n);
    tex_bl_copy(ref, back, row_bytes, row_bytes, rows, slices, th, td, 1);
    if (!bad && memcmp(lin, back, n)) { printf("probe-vkmem: FAIL deswizzle bpb=%u th=%u td=%u %ux%ux%u differs from the source\n", bpb, th, td, row_bytes, rows, slices); bad = 1; }
    g_cases++;
    free(lin); free(back); free(ref); free(got);
    return bad;
}

static int test_deswizzle(void) {
    static const uint32_t bpbs[] = {1, 2, 4, 8, 16};
    for (unsigned b = 0; b < 5; b++)
        for (unsigned th = 0; th <= 5; th++) {
            uint32_t w = 37 * bpbs[b];
            if (check_swizzle(w, 61, 1, th, 0, bpbs[b])) return 1;        // spans several blocks in x and y
            if (check_swizzle(bpbs[b], 1, 1, th, 0, bpbs[b])) return 1;   // one block
            if (check_swizzle(70 * bpbs[b], 9, 1, th, 0, bpbs[b])) return 1;
        }
    for (unsigned td = 1; td <= 3; td++)                                  // 3D: depth 5 against block depths 2, 4, 8
        for (unsigned th = 0; th <= 2; th++)
            if (check_swizzle(23 * 4, 19, 5, th, td, 4)) return 1;

    // Through a descriptor: RGBA8 2D with mip levels, level 1 and 2, layer 0, against the reference on the same geometry.
    nvn_texdesc d = {.target = 1, .format = 0x25, .width = 200, .height = 150, .depth = 1, .levels = 4};
    nvn_texlayout L;
    nvn_tex_layout(&d, &L);
    uint8_t *store = malloc(L.size), *lin;
    for (uint64_t i = 0; i < L.size; i++) store[i] = rnd8();
    for (unsigned lv = 0; lv < 4; lv++) {
        uint32_t rb, rows, sl, bpb; uint64_t base; unsigned th, td;
        if (nvn_deswizzle_geom(&d, lv, 0, &rb, &rows, &sl, &base, &th, &td, &bpb)) { printf("probe-vkmem: FAIL geometry of level %u\n", lv); return 1; }
        size_t pitch = rb + 16, n = (size_t)pitch * rows;
        lin = calloc(1, n);
        if (nvn_deswizzle(&d, lv, 0, store, lin, pitch)) { printf("probe-vkmem: FAIL nvn_deswizzle level %u\n", lv); return 1; }
        size_t bn = bl_size(rb, rows, sl, th, td);
        uint8_t *tight = malloc((size_t)rb * rows), *ref0 = malloc(bn), *ref1 = malloc(bn);
        for (uint32_t y = 0; y < rows; y++) memcpy(tight + (size_t)y * rb, lin + (size_t)y * pitch, rb);
        memset(ref0, 0x00, bn);
        memset(ref1, 0xFF, bn);
        ref_swizzle(tight, ref0, rb, rows, sl, th, td);
        ref_swizzle(tight, ref1, rb, rows, sl, th, td);
        // bytes where both fills agree were written by the reference; the untouched storage must hold the same
        for (size_t i = 0; i < bn; i++)
            if (ref0[i] == ref1[i] && store[base + i] != ref0[i]) { printf("probe-vkmem: FAIL level %u differs from the reference at byte %zu\n", lv, i); return 1; }
        // swizzling the linear copy back leaves the storage unchanged
        uint8_t *keep = malloc(bn);
        memcpy(keep, store + base, bn);
        if (nvn_swizzle(&d, lv, 0, lin, pitch, store)) { printf("probe-vkmem: FAIL nvn_swizzle level %u\n", lv); return 1; }
        if (memcmp(keep, store + base, bn)) { printf("probe-vkmem: FAIL swizzle round trip level %u\n", lv); return 1; }
        free(keep); free(ref0); free(ref1);
        g_cases++;
        free(lin); free(tight);
    }
    free(store);
    return 0;
}

// nvn_deswizzle_rows in bands of `band` rows, done in any order over the texture workers (vk_tex_upload.c's split of an
// upload), against the whole level: the same bytes, and the padding past each row left alone.
typedef struct { const nvn_texdesc *d; unsigned lv, layer; const uint8_t *store; uint8_t *lin; size_t pitch; uint32_t band; } RowsJob;
static void rows_item(void *ctx, uint32_t i) {
    const RowsJob *J = ctx;
    nvn_deswizzle_rows(J->d, J->lv, J->layer, J->store, J->lin, J->pitch, i * J->band, (i + 1) * J->band, NULL);
}
static int check_rows(const nvn_texdesc *d, unsigned lv, unsigned layer) {
    uint32_t rb, rows, sl, bpb, all = 0; uint64_t base; unsigned th, td;
    if (nvn_deswizzle_geom(d, lv, layer, &rb, &rows, &sl, &base, &th, &td, &bpb)) { printf("probe-vkmem: FAIL rows geometry\n"); return 1; }
    nvn_texlayout L;
    nvn_tex_layout(d, &L);
    size_t pitch = rb + 24, n = pitch * rows * sl;
    uint8_t *store = malloc(L.size), *want = malloc(n), *got = malloc(n);
    for (uint64_t i = 0; i < L.size; i++) store[i] = rnd8();
    memset(want, 0x5A, n);
    if (nvn_deswizzle(d, lv, layer, store, want, pitch)) { printf("probe-vkmem: FAIL rows reference\n"); return 1; }
    for (uint32_t band = 1; band <= rows * sl + 1; band = band * 3 + 1) {
        memset(got, 0x5A, n);
        if (nvn_deswizzle_rows(d, lv, layer, store, got, pitch, 0, 0, &all) || all != rows * sl) {
            printf("probe-vkmem: FAIL rows count format %#x level %u: %u, want %u\n", d->format, lv, all, rows * sl);
            return 1;
        }
        RowsJob J = {d, lv, layer, store, got, pitch, band};
        tex_par_for((all + band - 1) / band, rows_item, &J);
        if (memcmp(got, want, n)) {
            printf("probe-vkmem: FAIL rows format %#x target %d level %u layer %u in bands of %u differ from nvn_deswizzle\n",
                   d->format, d->target, lv, layer, band);
            return 1;
        }
        g_cases++;
    }
    free(store), free(want), free(got);
    return 0;
}

// nvn_texels_box against the whole-level path on random boxes: a box read equals the box cut from the deswizzled level,
// and a box write leaves the storage as deswizzle, overwrite the box, swizzle does (nothing outside the box changes).
static int check_box(const nvn_texdesc *d, unsigned lv, unsigned layer) {
    uint32_t rb, rows, sl, bpb; uint64_t base; unsigned th, td;
    if (nvn_deswizzle_geom(d, lv, layer, &rb, &rows, &sl, &base, &th, &td, &bpb)) { printf("probe-vkmem: FAIL box geometry\n"); return 1; }
    nvn_texlayout L;
    nvn_tex_layout(d, &L);
    uint8_t *store = malloc(L.size), *want = malloc(L.size), *lin = malloc((size_t)rb * rows * sl);
    for (uint64_t i = 0; i < L.size; i++) store[i] = rnd8();
    uint32_t cols = rb / bpb;
    for (int k = 0; k < 8; k++) {
        uint32_t bx = rnd8() % cols, bn = 1 + rnd8() % (cols - bx), y = rnd8() % rows, h = 1 + rnd8() % (rows - y);
        uint32_t z = sl > 1 ? rnd8() % sl : 0, x = bx * bpb, wb = bn * bpb;
        size_t pitch = wb + 8;
        uint8_t *box = malloc(pitch * h), *ref = malloc(pitch * h);
        // read
        if (nvn_deswizzle(d, lv, layer, store, lin, rb)) { printf("probe-vkmem: FAIL box deswizzle\n"); return 1; }
        memset(box, 0xAB, pitch * h), memset(ref, 0xAB, pitch * h);
        for (uint32_t r = 0; r < h; r++) memcpy(ref + r * pitch, lin + ((size_t)z * rows + y + r) * rb + x, wb);
        if (nvn_texels_box(d, lv, layer, x, y, z, wb, h, store, box, pitch, 1) || memcmp(box, ref, pitch * h)) {
            printf("probe-vkmem: FAIL box read format %#x level %u layer %u box %u,%u,%u %ux%u\n", d->format, lv, layer, x, y, z, wb, h);
            return 1;
        }
        // write
        for (size_t i = 0; i < pitch * h; i++) box[i] = rnd8();
        memcpy(want, store, L.size);
        for (uint32_t r = 0; r < h; r++) memcpy(lin + ((size_t)z * rows + y + r) * rb + x, box + r * pitch, wb);
        if (nvn_swizzle(d, lv, layer, lin, rb, want)) { printf("probe-vkmem: FAIL box swizzle\n"); return 1; }
        if (nvn_texels_box(d, lv, layer, x, y, z, wb, h, store, box, pitch, 0) || memcmp(store, want, L.size)) {
            printf("probe-vkmem: FAIL box write format %#x level %u layer %u box %u,%u,%u %ux%u\n", d->format, lv, layer, x, y, z, wb, h);
            return 1;
        }
        g_cases++;
        free(box), free(ref);
    }
    free(store), free(want), free(lin);
    return 0;
}

static int test_box(void) {
    // one format per block size: 1, 8 and 16 bytes per texel, 8 and 16 bytes per 4x4 block
    int fmt[5] = {0}, n = 0;
    static const int want_bpb[5] = {1, 8, 16, 8, 16}, want_bw[5] = {1, 1, 1, 4, 4};
    for (int f = 1; f < 0x200 && n < 5; f++) {
        int bw, bh, bpb = nvn_fmt_bpb(f, &bw, &bh);
        for (int i = 0; i < 5; i++)
            if (!fmt[i] && bpb == want_bpb[i] && bw == want_bw[i] && bh == bw) fmt[i] = f, n++;
    }
    for (int i = 0; i < 5; i++) {
        if (!fmt[i]) continue;
        nvn_texdesc d2 = {.target = 1, .format = fmt[i], .width = 300, .height = 170, .depth = 1, .levels = 3};
        nvn_texdesc da = {.target = 4, .format = fmt[i], .width = 96, .height = 80, .depth = 3, .levels = 2};
        nvn_texdesc d3 = {.target = 2, .format = fmt[i], .width = 72, .height = 40, .depth = 5, .levels = 2};
        for (unsigned lv = 0; lv < 2; lv++)
            if (check_box(&d2, lv, 0) || check_box(&da, lv, 2) || check_box(&d3, lv, 0) || check_rows(&d2, lv, 0) ||
                check_rows(&da, lv, 2) || check_rows(&d3, lv, 0))
                return 1;
    }
    return 0;
}

// nvn_texels_region (task 42: a copy out of a CPU-written BC6H staging texture reads only the copied region,
// vk_texture_region_copy): for every level and layer, regions at block-aligned offsets, ones reaching the level's
// edge with a partial last block, and the whole level equal the box cut from the whole-level deswizzle, bit for bit.
// Misaligned and outside boxes are refused. BC6H UFLOAT (0x50, the format of MKW's 8192x8192 staging texture) and an
// uncompressed format.
static unsigned g_region_cases;
static int check_region(const nvn_texdesc *d) {
    int bw, bh, bpb = nvn_fmt_bpb(d->format, &bw, &bh);
    nvn_texlayout L;
    nvn_tex_layout(d, &L);
    uint8_t *store = malloc(L.size);
    for (uint64_t i = 0; i < L.size; i++) store[i] = rnd8();
    for (unsigned lv = 0; lv < d->levels; lv++)
        for (unsigned ly = 0; ly < L.layers; ly++) {
            uint32_t lw = d->width >> lv ? d->width >> lv : 1, lh = d->height >> lv ? d->height >> lv : 1;
            uint32_t cols = (lw + bw - 1) / bw, rows = (lh + bh - 1) / bh, rb = cols * (uint32_t)bpb;
            uint8_t *lin = malloc((size_t)rb * rows);
            if (nvn_deswizzle(d, lv, ly, store, lin, rb)) { printf("probe-vkmem: FAIL region deswizzle\n"); return 1; }
            for (int k = 0; k < 6; k++) {
                uint32_t bx, by, bn, hn;   // in blocks
                if (k == 0) bx = by = 0, bn = cols, hn = rows;                                 // whole level
                else if (k == 1) bx = cols / 2, by = rows / 3, bn = cols - bx, hn = rows - by;  // to the edges
                else bx = rnd8() % cols, by = rnd8() % rows, bn = 1 + rnd8() % (cols - bx), hn = 1 + rnd8() % (rows - by);
                uint32_t x = bx * bw, y = by * bh, w = bx + bn == cols ? lw - x : bn * bw, h = by + hn == rows ? lh - y : hn * bh;
                size_t wb = (size_t)bn * bpb, pitch = wb + 16;
                uint8_t *box = malloc(pitch * hn), *ref = malloc(pitch * hn);
                memset(box, 0xAB, pitch * hn), memset(ref, 0xAB, pitch * hn);
                for (uint32_t r = 0; r < hn; r++) memcpy(ref + r * pitch, lin + (size_t)(by + r) * rb + (size_t)bx * bpb, wb);
                if (nvn_texels_region(d, lv, ly, x, y, w, h, store, box, pitch) || memcmp(box, ref, pitch * hn)) {
                    printf("probe-vkmem: FAIL region read format %#x %ux%u level %u layer %u region %u,%u %ux%u\n",
                           d->format, d->width, d->height, lv, ly, x, y, w, h);
                    return 1;
                }
                g_region_cases++;
                free(box), free(ref);
            }
            uint8_t one[64];
            if ((bw > 1 && cols > 1 && !nvn_texels_region(d, lv, ly, 1, 0, (uint32_t)bw, 1, store, one, sizeof one)) ||
                !nvn_texels_region(d, lv, ly, 0, 0, lw + 1, 1, store, one, sizeof one)) {
                printf("probe-vkmem: FAIL region: a misaligned or outside box of level %u was read\n", lv);
                return 1;
            }
            free(lin);
        }
    free(store);
    return 0;
}

static int test_region(void) {
    int bw, bh;
    if (nvn_fmt_bpb(0x50, &bw, &bh) != 16 || bw != 4 || bh != 4) { printf("probe-vkmem: FAIL 0x50 is not BC6H\n"); return 1; }
    nvn_texdesc bc2 = {.target = 1, .format = 0x50, .width = 1024, .height = 512, .depth = 1, .levels = 11};
    nvn_texdesc bca = {.target = 4, .format = 0x50, .width = 300, .height = 130, .depth = 3, .levels = 9};
    nvn_texdesc odd = {.target = 1, .format = 0x50, .width = 70, .height = 6, .depth = 1, .levels = 7};
    nvn_texdesc rgba = {.target = 4, .format = 0x29, .width = 256, .height = 32, .depth = 4, .levels = 6};
    if (check_region(&bc2) || check_region(&bca) || check_region(&odd) || check_region(&rgba)) return 1;
    printf("probe-vkmem: region reads ok (%u regions, every level and layer)\n", g_region_cases);
    return 0;
}

// ---- ASTC ----
static void void_block(uint8_t b[16], uint16_t r, uint16_t g, uint16_t bl, uint16_t a, int hdr) {
    uint64_t lo = 0xFFFFFFFFFFFFFDFCull;     // 0x1FC mode, LDR, reserved bits 11, extent all ones
    if (hdr) lo |= 0x200;
    memcpy(b, &lo, 8);
    uint16_t c[4] = {r, g, bl, a};
    memcpy(b + 8, c, 8);
}

static unsigned g_astc_blocks;

static int test_astc(void) {
    static const uint8_t dims[14][2] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6},
                                        {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}};
    for (int i = 0; i < 14; i++) {
        unsigned bw = dims[i][0], bh = dims[i][1];
        // a 3x2 grid of void-extent blocks cropped to a size that cuts the last column and row
        unsigned w = bw * 3 - 1, h = bh * 2 - 1;
        uint8_t blocks[6 * 16];
        uint8_t want[6][4];
        for (int k = 0; k < 6; k++) {
            uint8_t c[4];
            for (int j = 0; j < 4; j++) c[j] = rnd8();
            // UNORM16 = c * 257 gives back c in the top 8 bits, plus noise in the low byte that must be dropped
            uint16_t v[4];
            for (int j = 0; j < 4; j++) v[j] = (uint16_t)(c[j] << 8 | rnd8());
            void_block(blocks + 16 * k, v[0], v[1], v[2], v[3], 0);
            memcpy(want[k], c, 4);
        }
        uint8_t *out = calloc(1, (size_t)w * h * 4);
        for (int s = 0; s < 2; s++) {
            astc_decode_ldr(blocks, w, h, bw, bh, s, out);
            for (unsigned y = 0; y < h; y++)
                for (unsigned x = 0; x < w; x++)
                    if (memcmp(out + ((size_t)y * w + x) * 4, want[y / bh * 3 + x / bw], 4)) {
                        printf("probe-vkmem: FAIL astc %ux%u void extent at (%u,%u)\n", bw, bh, x, y);
                        return 1;
                    }
        }
        free(out);
        // HDR void extent is an error block in LDR: magenta, and astc_decode_block reports it
        uint8_t hb[16], tmp[12 * 12 * 4];
        void_block(hb, 0x1234, 0x5678, 0x9ABC, 0xDEF0, 1);
        if (astc_decode_block(hb, bw, bh, false, tmp) || memcmp(tmp, "\xff\x00\xff\xff", 4)) {
            printf("probe-vkmem: FAIL astc %ux%u HDR void extent is not an error block\n", bw, bh);
            return 1;
        }
        g_astc_blocks += 7;
    }
    // sRGB void extent: the colour is the stored top byte as well (no transfer curve for constant blocks)
    uint8_t b[16], px[16 * 4];
    void_block(b, 0xFF00, 0x8000, 0x0100, 0xFFFF, 0);
    astc_decode_block(b, 4, 4, true, px);
    if (memcmp(px, "\xff\x80\x01\xff", 4)) { printf("probe-vkmem: FAIL astc sRGB void extent\n"); return 1; }
    g_astc_blocks++;
    // the worker-pool decode gives the same bytes: random blocks (every mode, error blocks included), cropped edges
    for (int i = 0; i < 14; i++) {
        unsigned bw = dims[i][0], bh = dims[i][1], w = 1021, h = 517, n = (w + bw - 1) / bw * ((h + bh - 1) / bh);
        uint8_t *blk = malloc((size_t)n * 16), *a = malloc((size_t)w * h * 4), *m = malloc((size_t)w * h * 4);
        for (size_t k = 0; k < (size_t)n * 16; k++) blk[k] = rnd8();
        for (int s = 0; s < 2; s++) {
            memset(a, 0x11, (size_t)w * h * 4), memset(m, 0x22, (size_t)w * h * 4);
            astc_decode_ldr(blk, w, h, bw, bh, s, a);
            astc_decode_ldr_mt(blk, w, h, bw, bh, s, m);
            if (memcmp(a, m, (size_t)w * h * 4)) {
                printf("probe-vkmem: FAIL astc %ux%u: the worker-pool decode differs from astc_decode_ldr\n", bw, bh);
                return 1;
            }
        }
        free(blk), free(a), free(m);
        g_astc_blocks += n;
    }
    return 0;
}

// ---- formats ----
static unsigned n_mapped, n_supported, n_unmapped, n_unsupported, n_fallback;

// imageGranularity in texels (NVIDIA) or in compressed blocks (Intel's Windows driver: BC #476, ASTC #540): both come
// out in texels.
static int test_granularity(void) {
    static const struct { VkFormat f; uint32_t gw, gh, want_w, want_h; } c[] = {
        {VK_FORMAT_BC7_SRGB_BLOCK, 256, 256, 256, 256},   // NVIDIA, RTX 3050 (#443's log)
        {VK_FORMAT_BC7_SRGB_BLOCK, 64, 64, 256, 256},     // Intel Arc B580 (#476's log)
        {VK_FORMAT_BC6H_UFLOAT_BLOCK, 64, 64, 256, 256},
        {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 512, 256, 512, 256},
        {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 128, 64, 512, 256},
        {VK_FORMAT_R8G8B8A8_UNORM, 128, 128, 128, 128},
        {VK_FORMAT_ASTC_8x8_SRGB_BLOCK, 64, 64, 512, 512},      // Intel Iris Xe, native ASTC (#540's log)
        {VK_FORMAT_ASTC_8x8_UNORM_BLOCK, 512, 512, 512, 512},   // the same in texels
        {VK_FORMAT_ASTC_4x4_UNORM_BLOCK, 64, 64, 256, 256},
        {VK_FORMAT_ASTC_4x4_SRGB_BLOCK, 256, 256, 256, 256},
    };
    for (size_t i = 0; i < sizeof c / sizeof *c; i++) {
        uint32_t w = c[i].gw, h = c[i].gh;
        vk_sparse_granularity_texels(c[i].f, &w, &h);
        if (w != c[i].want_w || h != c[i].want_h) {
            printf("probe-vkmem: FAIL sparse granularity %ux%u of VkFormat %d -> %ux%u, want %ux%u\n", c[i].gw, c[i].gh,
                   (int)c[i].f, w, h, c[i].want_w, c[i].want_h);
            return 1;
        }
    }
    return 0;
}

static int test_formats(void) {
    if (test_granularity()) return 1;
    if (!vk_init()) { printf("probe-vkmem: FAIL vk_init\n"); return 1; }
    printf("probe-vkmem: GPU %s\n", vk_ctx()->props.deviceName);
    for (int f = 0; f <= 0x9C; f++) {
        TexVkFormat t;
        int ok = tex_vk_format(f, &t);
        if (!ok) {
            n_unmapped++;
            printf("probe-vkmem: unmapped %#x: %s\n", f, t.reason ? t.reason : "(no reason)");
            if (!t.reason) return 1;
            continue;
        }
        n_mapped++;
        if (t.vk != t.ideal) n_fallback++;
        int bw, bh, bpb = nvn_fmt_bpb(f, &bw, &bh);
        if (t.astc_bw && (bpb != 16 || bw != t.astc_bw || bh != t.astc_bh)) {
            printf("probe-vkmem: FAIL ASTC format %#x: block %dx%d/%d bytes, table says %ux%u\n", f, bw, bh, bpb, t.astc_bw, t.astc_bh);
            return 1;
        }
        if (tex_vk_format_supported(&t)) n_supported++;
        else {
            n_unsupported++;
            printf("probe-vkmem: unsupported %#x: VkFormat %d lacks features %#x on this GPU\n", f, (int)t.vk, (unsigned)t.need);
        }
    }
    // The GPU-side promises of the fallbacks: RGBA8 and D32S8 must be usable, otherwise the fallback is empty.
    TexVkFormat t;
    tex_vk_format(0x79, &t);
    int ok_astc = tex_vk_format_supported(&t);
    tex_vk_format(0x35, &t);
    int ok_d = tex_vk_format_supported(&t) && t.vk == VK_FORMAT_D32_SFLOAT_S8_UINT;
    if (!ok_astc || !ok_d) { printf("probe-vkmem: FAIL fallback formats (RGBA8 %d, D32S8 %d)\n", ok_astc, ok_d); return 1; }
    return 0;
}

// ---- GPU part ----
#define GCHECK(cond, ...)                                                                                              \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("probe-vkmem: FAIL ");                                                                              \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

static unsigned g_gpu_checks;
static uint64_t g_gpu_seen, g_rf_seen[2], g_rf_us[2];

static void copy_wait(VkBuffer src, VkDeviceSize so, VkBuffer dst, VkDeviceSize doff, VkDeviceSize n) {
    VkCommandBuffer cb = vk_upload_begin();
    VkBufferCopy rg = {so, doff, n};
    vkCmdCopyBuffer(cb, src, dst, 1, &rg);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                           .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
    vk_upload_end();
    vk_upload_flush(1);
}

// A CPU-visible pool over the guest heap: GPU writes land in guest memory, CPU writes are read by the GPU, write watch
// reports the CPU writes and the explicit ones. GPU writes are noted and reported as the replay does
// (vk_mem_gpu_pending, vk_gpu_written at the fence), and a GPU read follows vk_mem_shadow_sync as a submit does: with
// shadow storage that is what moves the bytes; with an import they are already in place.
static int test_import(pool_t *pool) {
    VkCtx *c = vk_ctx();
    uint8_t *m = pool->mem;
    uint64_t a = (uintptr_t)m, pages[64], n;
    GCHECK(vk_pool_init(pool), "vk_pool_init of a CPU-visible pool at %#llx", (unsigned long long)a);
    VkMemSpan sp;
    GCHECK(vk_mem_resolve(a + 0x1000, 0x20000, &sp) && sp.buffer && sp.offset == 0x1000 && sp.avail == pool->size - 0x1000,
           "resolve inside the imported pool (offset %#llx, avail %#llx)", (unsigned long long)sp.offset,
           (unsigned long long)sp.avail);
    GCHECK(!vk_mem_resolve(a + pool->size - 0x10, 0x20, &sp), "a range past the pool end resolved");
    g_gpu_checks += 2;

    VkBuffer sb;
    VmaAllocation sa;
    uint8_t *s = vk_staging(0x20000, &sb, &sa);
    for (int i = 0; i < 0x20000; i++) s[i] = rnd8();
    vmaFlushAllocation(c->vma, sa, 0, VK_WHOLE_SIZE);
    vk_mem_resolve(a + 0x1000, 0x20000, &sp);
    mem_written_pages(a, pool->size, pages, 64);
    vk_mem_gpu_pending(a + 0x1000, 0x20000);
    copy_wait(sb, 0, sp.buffer, sp.offset, 0x20000);
    vk_gpu_written(a + 0x1000, 0x20000);
    GCHECK(!memcmp(m + 0x1000, s, 0x20000), "GPU copy into the imported heap range differs from the source");
    n = mem_written_pages(a, pool->size, pages, 64);
    g_gpu_seen = n;
    printf("probe-vkmem: GPU copy of 128 KiB into the imported heap: equal; write watch reported %llu of 32 pages\n",
           (unsigned long long)n);

    // CPU writes: reported exactly, and the GPU reads them through the same buffer
    for (int i = 0; i < 0x4000; i++) m[0x30000 + i] = rnd8();
    n = mem_written_peek(a, pool->size, pages, 64);
    GCHECK(n == 4 && pages[0] == a + 0x30000 && pages[3] == a + 0x33000, "CPU writes to 4 pages: %llu reported",
           (unsigned long long)n);
    vk_mem_resolve(a + 0x30000, 0x4000, &sp);
    vk_mem_shadow_sync(0);
    copy_wait(sp.buffer, sp.offset, sb, 0, 0x4000);
    vmaInvalidateAllocation(c->vma, sa, 0, VK_WHOLE_SIZE);
    GCHECK(!memcmp(s, m + 0x30000, 0x4000), "GPU read of CPU-written heap differs");
    vmaDestroyBuffer(c->vma, sb, sa);

    // generations: written after `since` -> 1, then 0, explicit host write -> 1
    uint32_t g0, g1, g2, g3;
    vk_mem_changed(a, pool->size, 0, &g0);
    m[0x8000] = 1;
    GCHECK(vk_mem_changed(a + 0x8000, 0x1000, g0, &g1) == 1, "a CPU write after a generation is not seen");
    GCHECK(vk_mem_changed(a, pool->size, g1, &g2) == 0, "no write since the last generation is reported as written");
    vk_guest_written(a + 0x9000, 4);
    GCHECK(vk_mem_changed(a + 0x9000, 0x1000, g2, &g3) == 1, "an explicit guest_written range is not seen");
    GCHECK(vk_mem_changed(RT_KERNEL_BASE, 0x1000, 0, &g3) == -1, "the kernel region is reported as tracked");
    printf("probe-vkmem: write watch: CPU writes reported page-exact; generations see CPU and explicit writes\n");
    g_gpu_checks += 7;
    return 0;
}

// A range a part binds writable (pending) whose other bytes the CPU writes, as the indirect arguments of MKW's culled
// draws: the CPU's byte written after recording reaches the GPU, and the write-back brings the GPU's bytes without
// reverting a CPU byte written while the part ran (vk_mem_merge.c; both failed before it, lf1 06/11/2026).
static int test_merge(pool_t *pool) {
    VkCtx *c = vk_ctx();
    uint8_t *m = pool->mem + 0x3c000;
    uint64_t a = (uintptr_t)m;
    VkMemSpan sp;
    VkBuffer sb;
    VmaAllocation sa;
    uint8_t *s = vk_staging(0x100, &sb, &sa);
    memset(m, 1, 0x100);
    vk_mem_resolve(a, 0x100, &sp);
    vk_mem_shadow_sync(0);
    vk_mem_gpu_pending(a, 0x100);   // recorded: the part may write the whole range
    m[0x40] = 7;                    // the CPU's arguments, after the recording and before the submit
    vk_mem_resolve(a, 0x100, &sp);
    vk_mem_shadow_sync(0);          // the part goes
    copy_wait(sp.buffer, sp.offset, sb, 0, 0x100);
    vmaInvalidateAllocation(c->vma, sa, 0, VK_WHOLE_SIZE);
    GCHECK(s[0x40] == 7, "the GPU read %u, not the CPU's 7 written after recording", s[0x40]);
    memset(s, 9, 4);
    vmaFlushAllocation(c->vma, sa, 0, VK_WHOLE_SIZE);
    copy_wait(sb, 0, sp.buffer, sp.offset + 0x10, 4);   // the GPU writes four bytes of it
    m[0x80] = 5;                                         // the CPU writes another while the part runs
    vk_gpu_written(a, 0x100);
    GCHECK(m[0x10] == 9 && m[0x13] == 9, "the GPU's bytes did not come back (%u)", m[0x10]);
    GCHECK(m[0x40] == 7 && m[0x80] == 5, "the write-back reverted the CPU's bytes (%u, %u)", m[0x40], m[0x80]);
    vmaDestroyBuffer(c->vma, sb, sa);
    g_gpu_checks += 3;
    printf("probe-vkmem: shadow merge: CPU bytes of a pending range reach the GPU and survive the write-back\n");
    return 0;
}

// The CPU's writes as at each submit (vk_mem_capture.c): a byte written after submit k is not what the replay of
// submission k reads, and the replay of k+1 reads it. Runs last: the pool stays on the capture list.
static int test_capture(pool_t *pool) {
    VkCtx *c = vk_ctx();
    uint8_t *m = pool->mem + 0x3e000;
    uint64_t a = (uintptr_t)m;
    VkMemSpan sp;
    VkBuffer sb;
    VmaAllocation sa;
    uint8_t *s = vk_staging(0x10, &sb, &sa);
    uint8_t got[3];
    vk_mem_shadow_capture(100);   // capturing from here on
    vk_replay_submit = 100;
    vk_mem_resolve(a, 0x10, &sp);
    vk_mem_shadow_sync(0);        // the replay uses the pool: it goes on the list
    for (int k = 1; k <= 3; k++) {
        m[0] = (uint8_t)k;
        vk_mem_shadow_capture(100 + (uint64_t)k);
        m[0] = (uint8_t)(k + 10);   // after the submit: the replay of 100 + k must not see it
        vk_replay_submit = 100 + (uint64_t)k;
        vk_mem_resolve(a, 0x10, &sp);
        vk_mem_shadow_sync(0);
        copy_wait(sp.buffer, sp.offset, sb, 0, 0x10);
        vmaInvalidateAllocation(c->vma, sa, 0, VK_WHOLE_SIZE);
        got[k - 1] = s[0];
    }
    vmaDestroyBuffer(c->vma, sb, sa);
    GCHECK(got[1] == 2 && got[2] == 3, "replays read %u %u %u, not the bytes of their submits (1 2 3)", got[0], got[1],
           got[2]);
    g_gpu_checks += 1;
    printf("probe-vkmem: submit captures: each replay reads the CPU's bytes as at its submit (%u %u %u)\n", got[0], got[1],
           got[2]);
    return 0;
}

// ReadFile into a watched page, buffered and unbuffered: timed, and whether write watch saw the kernel's write.
static int test_readfile(uint8_t *dst) {
    char dir[PLAT_PATH_MAX], path[PLAT_PATH_MAX + 64];
    GCHECK(plat_temp_dir(dir, sizeof dir), "temp directory");
    snprintf(path, sizeof path, "%s/tvk-%u.tmp", dir, plat_process_id());
    static uint8_t data[0x2000];
    for (size_t i = 0; i < sizeof data; i++) data[i] = rnd8();
    GCHECK(plat_file_write(path, data, sizeof data), "temp file write");
    for (int k = 0; k < 2; k++) {
        uint8_t *p = dst + (size_t)k * 0x2000;
        uint64_t pages[8];
        PlatFile *h = k ? plat_file_open_unbuffered(path) : plat_file_open(path);
        GCHECK(h, "temp file open");
        mem_written_pages((uintptr_t)p, 0x2000, pages, 8);
        uint64_t t0 = plat_now_ns();
        int64_t got = plat_file_pread(h, p, 0x2000, 0);
        uint64_t t1 = plat_now_ns();
        plat_file_close(h);
        GCHECK(got == 0x2000 && !memcmp(p, data, sizeof data), "ReadFile (%s) result", k ? "unbuffered" : "buffered");
        g_rf_seen[k] = mem_written_pages((uintptr_t)p, 0x2000, pages, 8);
        g_rf_us[k] = (t1 - t0) / 1000;
        printf("probe-vkmem: ReadFile %s of 8 KiB into a watched page: %llu us, write watch saw %llu of 2 pages\n",
               k ? "unbuffered" : "buffered", (unsigned long long)g_rf_us[k], (unsigned long long)g_rf_seen[k]);
    }
    plat_file_delete(path);
    g_gpu_checks += 2;
    return 0;
}

// A physical pool, a virtual pool mapping 64 KiB pages of it, resolution and unmapping; the GPU writes through a
// virtual address and the bytes are read through the physical one.
static int test_virtual(pool_t *phys, pool_t *virt) {
    VkCtx *c = vk_ctx();
    GCHECK(vk_pool_init(phys) && vk_pool_init(virt), "vk_pool_init of physical / virtual pools");
    uint64_t p = (uintptr_t)phys->mem, v = (uintptr_t)virt->mem;
    nvn_mapping_t rq[2] = {{(const NVNmemoryPool *)(const void *)phys, 0x20000, 0, 0x20000, 0, 0},
                           {(const NVNmemoryPool *)(const void *)phys, 0, 0x50000, 0x10000, 0, 0}};
    GCHECK(vk_pool_map_virtual(virt, 2, rq), "MapVirtual of 2 requests");
    VkMemSpan ps, sp;
    GCHECK(vk_mem_resolve(p, 0x40000, &ps) && ps.offset == 0 && ps.alloc, "resolve of the physical pool");
    GCHECK(vk_mem_resolve(v + 8, 4, &sp) && sp.buffer == ps.buffer && sp.offset == 0x20008, "virtual page 0 -> %#llx",
           (unsigned long long)sp.offset);
    GCHECK(vk_mem_resolve(v + 0x10010, 0x10, &sp) && sp.offset == 0x30010, "virtual page 1 -> %#llx", (unsigned long long)sp.offset);
    GCHECK(vk_mem_resolve(v + 0x8000, 0x18000, &sp) && sp.avail == 0x18000, "contiguous pages 0-1 (avail %#llx)",
           (unsigned long long)sp.avail);
    GCHECK(!vk_mem_resolve(v + 0x18000, 0x10000, &sp), "a range into unmapped page 2 resolved");
    GCHECK(!vk_mem_resolve(v + 0x20000, 4, &sp), "unmapped page 2 resolved");
    GCHECK(vk_mem_resolve(v + 0x50000, 0x10000, &sp) && sp.offset == 0 && sp.alloc_offset == 0, "virtual page 5 -> %#llx",
           (unsigned long long)sp.offset);
    VkCommandBuffer cb = vk_upload_begin();
    vkCmdFillBuffer(cb, sp.buffer, sp.offset + 0x100, 0x100, 0xA5C3A5C3u);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                           .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
    vk_upload_end();
    VkBuffer rb;
    VmaAllocation ra;
    uint32_t *r = vk_staging(0x100, &rb, &ra);
    copy_wait(ps.buffer, 0x100, rb, 0, 0x100);
    vmaInvalidateAllocation(c->vma, ra, 0, VK_WHOLE_SIZE);
    int same = 1;
    for (int i = 0; i < 0x40; i++) same &= r[i] == 0xA5C3A5C3u;
    vmaDestroyBuffer(c->vma, rb, ra);
    GCHECK(same, "a GPU fill through virtual page 5 is not in physical page 0");
    nvn_mapping_t un = {NULL, 0, 0, 0x10000, 0, 0};
    GCHECK(vk_pool_map_virtual(virt, 1, &un), "MapVirtual unmap");
    GCHECK(!vk_mem_resolve(v + 8, 4, &sp), "unmapped page 0 still resolves");
    GCHECK(vk_mem_resolve(v + 0x10000, 4, &sp) && sp.offset == 0x30000, "page 1 lost by unmapping page 0");
    printf("probe-vkmem: virtual pool: 3 pages mapped, 1 unmapped, resolution and a GPU write through the alias correct\n");
    g_gpu_checks += 12;
    return 0;
}

static tex_t make_tex(pool_t *pool, uint64_t off, int format, uint32_t w, uint32_t h, uint32_t levels, uint64_t serial) {
    tex_t t;
    memset(&t, 0, sizeof t);
    t.magic = MAGIC('T', 'E', 'X', 0);
    t.d.target = 1, t.d.format = format, t.d.width = w, t.d.height = h, t.d.depth = 1, t.d.levels = levels;
    nvn_tex_layout(&t.d, &t.L);
    t.pool = pool, t.off = (int64_t)off, t.mem = pool->mem + off, t.serial = serial;
    return t;
}

// Fills every level of t's storage with random texels through the reference swizzler; lin[lv] keeps them tight.
static int fill_storage(const tex_t *t, uint8_t **lin) {
    for (unsigned lv = 0; lv < t->d.levels; lv++) {
        uint32_t rb, rows, sl, bpb; uint64_t base; unsigned th, td;
        GCHECK(!nvn_deswizzle_geom(&t->d, lv, 0, &rb, &rows, &sl, &base, &th, &td, &bpb), "geometry of level %u", lv);
        size_t n = (size_t)rb * rows;
        if (!lin[lv]) lin[lv] = malloc(n);
        for (size_t i = 0; i < n; i++) lin[lv][i] = rnd8();
        ref_swizzle(lin[lv], t->mem + base, rb, rows, 1, th, td);
    }
    return 0;
}

static int read_back(const tex_t *t, unsigned lv, uint8_t *const *lin, int gpu, const char *what) {
    uint32_t rb, rows, sl, bpb; uint64_t base; unsigned th, td;
    nvn_deswizzle_geom(&t->d, lv, 0, &rb, &rows, &sl, &base, &th, &td, &bpb);
    view_t v;
    memset(&v, 0, sizeof v);
    v.set_levels = 1, v.base_level = (uint8_t)lv, v.nlevels = 1;
    NVNcopyRegion r = {0, 0, 0, (int)(t->d.width >> lv ? t->d.width >> lv : 1), (int)(t->d.height >> lv ? t->d.height >> lv : 1), 1};
    size_t n = (size_t)rb * rows;
    uint8_t *got = calloc(1, n);
    int ok = gpu ? vk_texture_read_image(t, &v, &r, got, rb, n) : (vk_read_texels(t, &v, &r, got, rb, n), 1);
    int same = ok && !memcmp(got, lin[lv], n);
    free(got);
    GCHECK(same, "%s level %u (%ux%u, format %#x) read back %s the CPU reference", what, lv, r.width, r.height,
           t->d.format, ok ? "differs from" : "failed against");
    g_gpu_checks++;
    return 0;
}

// vk_texture_region_copy (task 42) against today's path: a BC6H source the CPU wrote, a region of each level copied from
// its storage into one image and through the uploaded source image (vkCmdCopyImage) into a twin; the two read back the
// same, equal to the CPU reference, and the region copy uploaded nothing of the source.
static int test_region_copy(pool_t *tpool) {
    TexVkFormat f;
    if (!tex_vk_format(0x50, &f) || !tex_vk_format_supported(&f)) {
        printf("probe-vkmem: region copy: BC6H not supported by this GPU, skipped\n");
        return 0;
    }
    uint8_t *sl[2] = {0}, *dl[2] = {0}, *dl2[2] = {0};
    tex_t src = make_tex(tpool, 0x80000, 0x50, 64, 48, 2, 6), da = make_tex(tpool, 0xA0000, 0x50, 64, 48, 2, 7),
          db = make_tex(tpool, 0xC0000, 0x50, 64, 48, 2, 8);
    if (fill_storage(&src, sl) || fill_storage(&da, dl)) return 1;
    for (unsigned lv = 0; lv < 2; lv++) {   // the twin starts with the same content
        uint32_t rb, rows, s2, bpb; uint64_t base; unsigned th, td;
        nvn_deswizzle_geom(&db.d, lv, 0, &rb, &rows, &s2, &base, &th, &td, &bpb);
        dl2[lv] = malloc((size_t)rb * rows);
        memcpy(dl2[lv], dl[lv], (size_t)rb * rows);
        ref_swizzle(dl2[lv], db.mem + base, rb, rows, 1, th, td);
    }
    const VkTexImage *ia = vk_texture_get(&da), *ib = vk_texture_get(&db);
    GCHECK(ia && ib && ia->format == VK_FORMAT_BC6H_UFLOAT_BLOCK, "BC6H destination images");
    VkImage ima = ia->image, imb = ib->image;
    // level 0: 32x24 at 16,8 -> 8,20, before the source has an image; level 1 (32x24): 12x12 at 20,12 (the right edge)
    // -> 0,4, after the reference path gave it one
    static const uint32_t R[2][6] = {{16, 8, 32, 24, 8, 20}, {20, 12, 12, 12, 0, 4}};
    for (unsigned lv = 0; lv < 2; lv++) {
        const uint32_t *q = R[lv];
        uint64_t up0, up1;
        vk_texture_stats(NULL, &up0, NULL);
        const char *why = NULL;
        GCHECK(vk_texture_region_copy(&src, lv, 0, 1, q[0], q[1], q[2], q[3], ia, VK_IMAGE_ASPECT_COLOR_BIT, lv, 0,
                                      (int32_t)q[4], (int32_t)q[5], &why),
               "region copy of level %u refused (%s)", lv, why ? why : "?");
        vk_texture_stats(NULL, &up1, NULL);
        GCHECK(up1 == up0, "the region copy of level %u uploaded the source (%llu uploads)", lv,
               (unsigned long long)(up1 - up0));
        const VkTexImage *is = vk_texture_get(&src);   // today's path: the whole source uploaded, then an image copy
        GCHECK(is, "BC6H source image");
        VkCommandBuffer cb = vk_upload_begin();
        VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vkCmdPipelineBarrier2(cb, &di);
        VkImageCopy cp = {{VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, 1}, {(int32_t)q[0], (int32_t)q[1], 0},
                          {VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, 1}, {(int32_t)q[4], (int32_t)q[5], 0}, {q[2], q[3], 1}};
        vkCmdCopyImage(cb, is->image, VK_IMAGE_LAYOUT_GENERAL, imb, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
        vkCmdPipelineBarrier2(cb, &di);
        vk_upload_end();
        // the CPU reference: the destination's blocks with the source's region over them
        uint32_t rb, rows, s2, bpb; uint64_t base; unsigned th, td;
        nvn_deswizzle_geom(&src.d, lv, 0, &rb, &rows, &s2, &base, &th, &td, &bpb);
        for (uint32_t r = 0; r < (q[3] + 3) / 4; r++)
            memcpy(dl[lv] + (size_t)(q[5] / 4 + r) * rb + q[4] / 4 * 16, sl[lv] + (size_t)(q[1] / 4 + r) * rb + q[0] / 4 * 16,
                   (q[2] + 3) / 4 * 16);
    }
    vk_upload_flush(1);
    GCHECK(vk_texture_get(&da)->image == ima && vk_texture_get(&db)->image == imb, "destination images replaced");
    for (unsigned lv = 0; lv < 2; lv++)
        if (read_back(&da, lv, dl, 1, "BC6H region copy") || read_back(&db, lv, dl, 1, "BC6H image copy")) return 1;
    vk_texture_release(&src), vk_texture_release(&da), vk_texture_release(&db);
    for (int i = 0; i < 2; i++) free(sl[i]), free(dl[i]), free(dl2[i]);
    printf("probe-vkmem: region copy: BC6H regions of 2 levels from storage equal to upload + image copy, no upload of "
           "the source\n");
    return 0;
}

static int test_textures(pool_t *tpool, pool_t *phys) {
    uint8_t *lin[4] = {0};
    // block-linear RGBA8 with 3 levels in a CPU-visible pool: uploaded through the GPU, read back from the image
    tex_t t = make_tex(tpool, 0, 0x25, 200, 120, 3, 1);
    if (fill_storage(&t, lin)) return 1;
    const VkTexImage *img = vk_texture_get(&t);
    GCHECK(img && img->mirrored && img->levels == 3 && img->format == VK_FORMAT_R8G8B8A8_UNORM, "RGBA8 texture image");
    for (unsigned lv = 0; lv < 3; lv++)
        if (read_back(&t, lv, lin, 1, "RGBA8")) return 1;
    // CPU writes to the storage: write watch -> re-upload on the next use
    uint64_t up0, re0, re1;
    vk_texture_stats(NULL, &up0, &re0);
    if (fill_storage(&t, lin)) return 1;
    for (unsigned lv = 0; lv < 3; lv++)
        if (read_back(&t, lv, lin, 1, "RGBA8 rewritten")) return 1;
    vk_texture_stats(NULL, NULL, &re1);
    GCHECK(re1 == re0 + 1, "storage rewritten: %llu re-uploads (want 1)", (unsigned long long)(re1 - re0));
    if (read_back(&t, 1, lin, 0, "RGBA8 ReadTexels from storage")) return 1;

    // BC1, 64x48: blocks uploaded as they are, read back from the image
    uint8_t *bl[4] = {0};
    tex_t b = make_tex(tpool, 0x40000, 0x42, 64, 48, 1, 2);
    if (fill_storage(&b, bl)) return 1;
    img = vk_texture_get(&b);
    GCHECK(img && img->format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK, "BC1 texture image");
    if (read_back(&b, 0, bl, 1, "BC1")) return 1;

    // RGBA8 in a physical pool: aliases the pool memory; WriteTexels then ReadTexels through the image
    tex_t g = make_tex(phys, 0, 0x25, 64, 64, 1, 3);
    img = vk_texture_get(&g);
    GCHECK(img && !img->mirrored && img->bound, "texture in a physical pool (mirrored %d, bound %d)", img ? img->mirrored : -1,
           img ? img->bound : -1);
    uint8_t *gl[1] = {malloc(64 * 64 * 4)};
    for (int i = 0; i < 64 * 64 * 4; i++) gl[0][i] = rnd8();
    NVNcopyRegion all = {0, 0, 0, 64, 64, 1};
    vk_write_texels(&g, NULL, &all, gl[0], 256, 256 * 64);
    if (read_back(&g, 0, gl, 0, "physical-pool RGBA8 WriteTexels")) return 1;

    // a slot of a finalized texture follows the live texture at the same storage (MNG hle_nvn.c)
    vk_texture_register(5, &b, NULL);
    vk_texture_release(&b);
    tex_t b2 = make_tex(tpool, 0x40000, 0x25, 16, 12, 1, 4);
    const VkTexImage *live = vk_texture_get(&b2);
    VkImage live_img = live ? live->image : VK_NULL_HANDLE;
    const VkTexImage *slot = vk_texture_by_id(5, NULL, NULL);
    GCHECK(live && slot && slot->image == live_img, "slot 5 does not follow the live texture at its storage");
    samp_par sp;
    memset(&sp, 0, sizeof sp);
    sp.minf = NVN_MIN_FILTER_LINEAR_MIPMAP_LINEAR, sp.magf = NVN_MAG_FILTER_LINEAR, sp.ws = sp.wt = sp.wr = NVN_WRAP_MODE_REPEAT;
    sp.lod_max = 1000, sp.aniso = 16;
    vk_sampler_register(0, &sp);
    VkSampler s0 = vk_sampler_by_id(0), s1 = vk_sampler_for(&sp);
    GCHECK(s0 && s0 == s1 && !vk_sampler_by_id(1), "sampler slots");
    g_gpu_checks += 7;
    vk_texture_release(&t), vk_texture_release(&b2), vk_texture_release(&g);
    for (int i = 0; i < 4; i++) free(lin[i]), free(bl[i]);
    free(gl[0]);
    uint64_t images, ups, reups;
    vk_texture_stats(&images, &ups, &reups);
    printf("probe-vkmem: textures: RGBA8 3 levels and BC1 equal to the CPU reference after upload, re-upload after CPU "
           "writes, physical-pool alias WriteTexels/ReadTexels, slot redirect, samplers (%llu images, %llu uploads, "
           "%llu re-uploads)\n", (unsigned long long)images, (unsigned long long)ups, (unsigned long long)reups);
    return 0;
}

// Textures under memory pressure (vk_staging_fail_test makes staging buffers fail as on a console low on memory):
// 1. an entry idle past the eviction threshold is rewritten by the CPU; its re-upload finds no staging, the relief
//    trims idle textures on the same thread (recursive lock), and the entry must survive it (it was freed and handed
//    out: one-frame garbage textures on the PS5).
// 2. a new texture whose first upload is deferred binds the zero stand-in, not its never-written image, and its slot
//    gives the image once the upload is made.
// 3. a mirrored texture the GPU wrote takes the CPU's bytes again once the CPU rewrites its storage.
static int test_pressure(pool_t *tpool) {
    uint8_t *lin[1] = {0}, *lin2[1] = {0}, *lin3[1] = {0};
    tex_t u = make_tex(tpool, 0xE0000, 0x25, 64, 64, 1, 9);
    if (fill_storage(&u, lin)) return 1;
    const VkTexImage *img = vk_texture_get(&u);
    GCHECK(img && img->mirrored, "pressure: RGBA8 texture image");
    for (int i = 0; i < 80; i++) vk_texture_new_submit();   // idle past EVICT_IDLE (64)
    if (fill_storage(&u, lin)) return 1;
    uint64_t up0, up1, re0, re1;
    vk_texture_stats(NULL, &up0, &re0);
    vk_staging_fail_test = 2;   // the staging pool and the default pool: then the texture trim
    const VkTexImage *img2 = vk_texture_get(&u);
    vk_staging_fail_test = 0;
    // evicted, the next lookup makes a new entry: a first upload, not a re-upload (the freed one may share its address)
    const VkTexImage *img3 = vk_texture_get(&u);
    vk_texture_stats(NULL, &up1, &re1);
    GCHECK(img2 == img && img3 == img && up1 == up0 && re1 == re0 + 1, "pressure: the entry being uploaded was evicted "
           "by its own staging's trim (uploads +%llu, re-uploads +%llu)", (unsigned long long)(up1 - up0),
           (unsigned long long)(re1 - re0));
    if (read_back(&u, 0, lin, 1, "pressure: re-upload after a trim")) return 1;

    tex_t w = make_tex(tpool, 0xF0000, 0x25, 64, 64, 1, 10);
    if (fill_storage(&w, lin2)) return 1;
    vk_texture_register(6, &w, NULL);
    vk_texture_new_submit();
    vk_staging_fail_test = 1 << 20;   // every attempt of this upload, relief included
    const VkTexImage *s0 = vk_texture_by_id(6, NULL, NULL);
    vk_staging_fail_test = 0;
    GCHECK(!s0, "pressure: a texture whose first upload was deferred is bound as its uninitialised image");
    __atomic_add_fetch(&gfx_counters.frames, 1, __ATOMIC_RELAXED);   // a deferred upload is tried again next frame
    vk_texture_new_submit();
    const VkTexImage *s1 = vk_texture_by_id(6, NULL, NULL);
    GCHECK(s1 && s1->mirrored, "pressure: the slot does not give the image once its upload is made");
    if (read_back(&w, 0, lin2, 1, "pressure: deferred first upload")) return 1;

    tex_t x = make_tex(tpool, 0x100000 - 0x4000, 0x25, 64, 64, 1, 11);   // 16 KiB at the pool's end
    if (fill_storage(&x, lin3)) return 1;
    GCHECK(vk_texture_get(&x), "pressure: GPU-written texture image");
    vk_texture_gpu_written(&x);
    vk_texture_new_submit();
    if (fill_storage(&x, lin3)) return 1;   // the CPU writes the storage after the render
    vk_texture_new_submit();
    vk_texture_get(&x);
    if (read_back(&x, 0, lin3, 1, "pressure: CPU rewrite after a GPU write")) return 1;
    g_gpu_checks += 5;
    vk_texture_release(&u), vk_texture_release(&w), vk_texture_release(&x);
    free(lin[0]), free(lin2[0]), free(lin3[0]);
    printf("probe-vkmem: pressure: an idle texture survives the trim of its own re-upload's staging, a deferred first "
           "upload binds the zero stand-in until made, a CPU rewrite after a GPU write is uploaded\n");
    return 0;
}

// The bytes of an image region (level 0, one layer; RGBA8 texels, or a BC image's blocks: bytes says how many),
// read back through the upload batch.
static void image_bytes(VkImage img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *out, size_t bytes) {
    VkBuffer rb;
    VmaAllocation ra;
    uint8_t *m = vk_staging(bytes, &rb, &ra);
    VkCommandBuffer cb = vk_upload_begin();
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
    VkBufferImageCopy cp = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageOffset = {(int32_t)x, (int32_t)y, 0},
                            .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, rb, 1, &cp);
    mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    vkCmdPipelineBarrier2(cb, &di);
    vk_upload_end();
    vk_upload_flush(1);
    vmaInvalidateAllocation(vk_ctx()->vma, ra, 0, VK_WHOLE_SIZE);
    memcpy(out, m, bytes);
    vmaDestroyBuffer(vk_ctx()->vma, rb, ra);
}

static void image_rgba(VkImage img, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *out) {
    image_bytes(img, x, y, w, h, out, (size_t)w * h * 4);
}

// WriteTexels of ASTC 5x5 blocks into an image re-encoded as BC7 (320x320 in a physical pool: no CPU storage, so not
// BC1), at 5,5 45x45: not on 4x4 blocks. Before, the copy went to the GPU as it was (an invalid region, which the
// validation layer reports); now only the whole blocks of both inside it, 20,20 20x20, are written, and the BC blocks
// around keep the first write's colour.
static int test_bc_unaligned(pool_t *phys) {
    TexVkFormat f;
    if (!tex_vk_format(0x7B, &f) || !f.astc_bw || !vk_astc_gpu()) {
        printf("probe-vkmem: unaligned BC write: ASTC is not decoded on the GPU here, skipped\n");
        return 0;
    }
    tex_t t = make_tex(phys, 0x10000, 0x7B, 320, 320, 1, 26);
    const VkTexImage *img = vk_texture_get(&t);
    if (!img || img->format != VK_FORMAT_BC7_UNORM_BLOCK) {
        printf("probe-vkmem: unaligned BC write: no BC7 image for ASTC (VkFormat %d), skipped\n", img ? (int)img->format : -1);
        return 0;
    }
    GCHECK(!img->mirrored, "the physical-pool ASTC texture is mirrored");
    uint8_t *blk = malloc(64 * 64 * 16), *a = malloc(80 * 80 * 16), *b = malloc(80 * 80 * 16);
    for (int k = 0; k < 64 * 64; k++) void_block(blk + 16 * k, 0x4000, 0x8000, 0xC000, 0xFFFF, 0);
    NVNcopyRegion all = {0, 0, 0, 320, 320, 1}, part = {5, 5, 0, 45, 45, 1};
    vk_write_texels(&t, NULL, &all, blk, 64 * 16, 64 * 64 * 16);
    image_bytes(img->image, 0, 0, 320, 320, a, 80 * 80 * 16);
    for (int k = 0; k < 64 * 64; k++) void_block(blk + 16 * k, 0xF000, 0x1000, 0x2000, 0xFFFF, 0);
    vk_write_texels(&t, NULL, &part, blk, 64 * 16, 64 * 64 * 16);
    image_bytes(img->image, 0, 0, 320, 320, b, 80 * 80 * 16);
    uint32_t inside = 0, changed_out = 0, same_in = 0;
    for (uint32_t by = 0; by < 80; by++)
        for (uint32_t bx = 0; bx < 80; bx++) {
            int in = bx >= 5 && bx < 10 && by >= 5 && by < 10, ch = memcmp(a + (by * 80 + bx) * 16, b + (by * 80 + bx) * 16, 16);
            if (in) inside++, same_in += !ch;
            else changed_out += ch != 0;
        }
    int solid = 1;
    for (uint32_t by = 5; by < 10; by++)
        for (uint32_t bx = 5; bx < 10; bx++) solid &= !memcmp(b + (by * 80 + bx) * 16, b + (5 * 80 + 5) * 16, 16);
    free(blk), free(a), free(b);
    GCHECK(!same_in && !changed_out && solid && inside == 25, "unaligned WriteTexels into BC7: %u of %u inner blocks "
           "unchanged, %u outer blocks changed, inner blocks alike %d", same_in, inside, changed_out, solid);
    vk_texture_release(&t);
    g_gpu_checks++;
    printf("probe-vkmem: unaligned BC write: ASTC 5x5 at 5,5 45x45 into BC7 wrote the whole blocks inside it only\n");
    return 0;
}

// Texels of an RGBA8 region that are not want (count).
static uint32_t rgba_misses(const uint8_t *px, uint32_t n, const uint8_t want[4]) {
    uint32_t bad = 0;
    for (uint32_t i = 0; i < n; i++) bad += memcmp(px + 4 * i, want, 4) != 0;
    return bad;
}

// ASTC copies decoded from the source's storage (vk_texture_astc_copy), outside a replay: into the upload batch.
// 1. A mirrored ASTC destination (kept RGBA8, 64x64) with zero storage, rewritten by the CPU after its last check, as
//    the game's thread does ahead of the replay: the copied region must hold the source's colour. The destination's own
//    re-upload, recorded after the copy in the same batch by vk_texture_gpu_written's make_fresh, put its zero blocks
//    (the error colour, magenta) over it; vk_texture_gpu_copied makes none. The old order is run on a twin and reported.
// 2. A source whose content the GPU wrote: its storage is not its content, and the copy is refused (the replay copies the
//    images instead).
static int test_astc_copy(pool_t *tp) {
    TexVkFormat f;
    if (!tex_vk_format(0x79, &f) || !f.astc_bw || !vk_astc_gpu()) {
        printf("probe-vkmem: ASTC copy: ASTC is not decoded on the GPU here, skipped\n");
        return 0;
    }
    tex_t src = make_tex(tp, 0, 0x79, 64, 64, 1, 20), dst = make_tex(tp, 0x10000, 0x79, 64, 64, 1, 21),
          old = make_tex(tp, 0x20000, 0x79, 64, 64, 1, 22);
    uint32_t rb, rows, sl, bpb;
    uint64_t base;
    unsigned th, td;
    GCHECK(!nvn_deswizzle_geom(&src.d, 0, 0, &rb, &rows, &sl, &base, &th, &td, &bpb) && bpb == 16, "ASTC 4x4 geometry");
    uint8_t *lin = malloc((size_t)rb * rows), want[4] = {0x40, 0x80, 0xC0, 0xFF};
    for (size_t k = 0; k < (size_t)rb * rows / 16; k++)
        void_block(lin + 16 * k, (uint16_t)(want[0] << 8), (uint16_t)(want[1] << 8), (uint16_t)(want[2] << 8), 0xFFFF, 0);
    ref_swizzle(lin, src.mem + base, rb, rows, 1, th, td);
    free(lin);
    memset(dst.mem, 0, dst.L.size), memset(old.mem, 0, old.L.size);
    const VkTexImage *di = vk_texture_get(&dst), *oi = vk_texture_get(&old);
    GCHECK(di && oi && di->mirrored && di->format == VK_FORMAT_R8G8B8A8_UNORM, "ASTC destination images (RGBA8, mirrored)");
    memset(dst.mem, 0, dst.L.size), memset(old.mem, 0, old.L.size);   // the CPU writes them after their check
    int how = vk_texture_astc_copy(&src, 0, 0, 1, 0, 0, 32, 32, di, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 16, 16, 0);
    GCHECK(how == VK_TEX_COPY_BATCH, "ASTC copy outside a replay: %d (want the upload batch)", how);
    vk_texture_gpu_copied(&dst);
    how = vk_texture_astc_copy(&src, 0, 0, 1, 0, 0, 32, 32, oi, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 16, 16, 0);
    vk_texture_gpu_written(&old);
    uint8_t *px = malloc(32 * 32 * 4);
    image_rgba(di->image, 16, 16, 32, 32, px);
    uint32_t bad = rgba_misses(px, 32 * 32, want);
    GCHECK(!bad, "ASTC copy into a mirrored destination: %u of 1024 texels not the source's colour (first %02x%02x%02x%02x)",
           bad, px[0], px[1], px[2], px[3]);
    image_rgba(oi->image, 16, 16, 32, 32, px);
    uint8_t magenta[4] = {0xFF, 0x00, 0xFF, 0xFF};
    uint32_t old_bad = rgba_misses(px, 32 * 32, want), old_magenta = 32 * 32 - rgba_misses(px, 32 * 32, magenta);
    free(px);
    // the census of zero blocks (task G): a source never written logs its line ("ASTC copy zero blocks"), the copy made
    tex_t zs = make_tex(tp, 0x40000, 0x79, 64, 64, 1, 25);
    memset(zs.mem, 0, zs.L.size);
    how = vk_texture_astc_copy(&zs, 0, 0, 1, 0, 0, 32, 32, di, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0, 0, 0);
    GCHECK(how == VK_TEX_COPY_BATCH, "ASTC copy of a zero source: %d", how);
    // 2. the source's content on the GPU
    GCHECK(vk_texture_get(&src), "ASTC source image");
    vk_texture_gpu_written(&src);
    how = vk_texture_astc_copy(&src, 0, 0, 1, 0, 0, 32, 32, di, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 16, 16, 0);
    GCHECK(!how, "an ASTC copy decoded the storage of a source the GPU wrote");
    vk_upload_flush(1);
    vk_texture_release(&src), vk_texture_release(&dst), vk_texture_release(&old);
    g_gpu_checks += 5;
    printf("probe-vkmem: ASTC copy: decoded into a mirrored destination rewritten since its check, the region kept (the "
           "old order, make_fresh after the copy: %u of 1024 texels lost, %u magenta); a GPU-written source refused\n",
           old_bad, old_magenta);
    return 0;
}

// A copy into a sparse tile mapped since the last part, in an upload batch sent in the middle of a recording
// (vk_upload_flush_over): the tile's bind must reach the queue before the batch (vk_mem_upload.c binds_before_flush),
// or the write goes nowhere and the tile reads as it was bound later (zero). The region is read from the CPU-written
// source's storage (vk_texture_region_copy), into the upload batch, as the replay's copies into the terrain arrays.
static int test_sparse_flush(pool_t *tp, uint8_t *heap) {
    pool_t phys = {.magic = NVN_POOL_MAGIC, .flags = 0x189, .mem = (uint8_t *)(uintptr_t)(RT_GPU_VA_BASE + 0x300000000ull),
                   .size = 0x40000, .game_mem = heap + 0x900000, .span = 0x40000};
    pool_t virt = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1, .mem = (uint8_t *)(uintptr_t)(RT_GPU_VA_BASE + 0x400000000ull),
                   .size = 0x100000, .span = 0x100000};
    GCHECK(vk_pool_init(&phys) && vk_pool_init(&virt), "vk_pool_init of the sparse test's pools");
    tex_t sp = make_tex(&virt, 0, 0x25, 512, 512, 1, 23);
    sp.d.flags |= NVN_TEXTURE_FLAGS_SPARSE;
    nvn_tex_layout(&sp.d, &sp.L);
    const VkTexImage *si = vk_texture_get(&sp);
    if (!si || !vk_sparse_is(si->image)) {
        printf("probe-vkmem: sparse flush: no sparse RGBA8 image on this GPU, skipped\n");
        vk_texture_release(&sp);
        vk_pool_fini(&virt), vk_pool_fini(&phys);
        return 0;
    }
    vk_upload_flush(1);
    vk_queue_lock();
    vk_sparse_order(vk_sync_issued() + 2, 2);   // nothing queued from before this test
    vk_queue_unlock();
    nvn_mapping_t rq = {(const NVNmemoryPool *)(const void *)&phys, 0, 0, 0x10000, 0, 0};   // page 0: tile 0,0
    GCHECK(vk_pool_map_virtual(&virt, 1, &rq), "MapVirtual of the sparse texture's first page");
    GCHECK(vk_sparse_binds_queued(), "the mapped tile's bind is not queued");
    uint8_t *lin[1] = {0};
    tex_t src = make_tex(tp, 0x30000, 0x25, 128, 128, 1, 24);
    if (fill_storage(&src, lin)) return 1;
    const char *why = NULL;
    GCHECK(vk_texture_region_copy(&src, 0, 0, 1, 0, 0, 128, 128, si, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0, 0, &why),
           "region copy into the sparse tile refused (%s)", why ? why : "?");
    vk_upload_flush_over(0);   // the batch sent before the part, as at 64 MiB of staging
    GCHECK(!vk_sparse_binds_queued(), "the batch went to the queue before the tile's bind");
    vk_queue_lock();
    vk_sparse_order(vk_sync_issued() + 2, 2);   // as the part's split would: the read below sees the tile bound
    vk_queue_unlock();
    uint8_t *px = malloc(128 * 128 * 4);
    image_rgba(si->image, 0, 0, 128, 128, px);
    int same = !memcmp(px, lin[0], 128 * 128 * 4);
    size_t first = 0;
    while (same == 0 && first < 128 * 128 * 4 && px[first] == lin[0][first]) first++;
    free(px), free(lin[0]);
    GCHECK(same, "the copy into the sparse tile was lost (first difference at byte %zu)", first);
    vk_texture_release(&sp), vk_texture_release(&src);
    nvn_mapping_t un = {NULL, 0, 0, 0x10000, 0, 0};
    vk_pool_map_virtual(&virt, 1, &un);
    vk_upload_flush(1);
    // the binds above free the tiles they unbind once the value they were given (two past the newest issued) is done:
    // empty submissions reach it, and the slots go back before the device does
    for (int i = 0; i < 3; i++) vk_sync_submit(NULL, 0);
    vk_sync_finish_submissions();
    vk_pool_fini(&virt), vk_pool_fini(&phys);
    g_gpu_checks += 4;
    printf("probe-vkmem: sparse flush: a copy into a tile mapped since the last part, sent mid-recording, lands in it\n");
    return 0;
}

// ASTC copies decoded in the replay's own command buffer (vk_texture_astc_copy, VK_TEX_COPY_INLINE), the path the
// game's copies into its terrain arrays take: submissions of texture copies from an ASTC 4x4 source kept RGBA8 (64x64)
// into an ASTC 4x4 destination re-encoded as BC7 (256x256), once serially (the first submission, MKW_REPLAY_PAR_WARM=1)
// and once in MKW_REPLAY_PAR chunks (cut before an op, MKW_REPLAY_PAR_CUT_OP). With the inline staging cap at one byte
// every second copy sends a part and waits for it to free the staging (serial) or keeps it, a chunk having no part of
// its own. Every block of each region must be the block the upload batch's decode makes of the same source (a reference
// copy outside the replay): a constant colour encodes to one BC7 block. Runs last: the replay settings stay.
static uint8_t *put_op(uint8_t *p, uint32_t op, const void *payload, uint32_t n) {
    op_hdr h = {op, (uint32_t)((sizeof h + n + 7) & ~7u)};
    memset(p, 0, h.size);
    memcpy(p, &h, sizeof h);
    if (n) memcpy(p + sizeof h, payload, n);
    return p + h.size;
}

static int astc_inline_submit(const tex_t *src, const tex_t *dst, uint32_t y) {
    static _Alignas(8) uint8_t stream[1024];
    uint8_t *p = put_op(stream, OP_BEGIN, NULL, 0);
    for (int i = 0; i < 4; i++) {
        p_copy_t2t c;
        memset(&c, 0, sizeof c);
        c.src = src, c.dst = dst;
        c.sr = (NVNcopyRegion){0, 0, 0, 32, 32, 1};
        c.dr = (NVNcopyRegion){32 * i, (int)y, 0, 32, 32, 1};
        p = put_op(p, OP_COPY_T2T, &c, sizeof c);
    }
    p = put_op(p, OP_END, NULL, 0);
    uint64_t handle = (uint64_t)(uintptr_t)stream;
    vk_sync_submit(&handle, 1);
    vk_sync_finish_submissions();
    return 0;
}

static int test_astc_inline(pool_t *tp, pool_t *phys) {
    TexVkFormat f;
    if (!tex_vk_format(0x79, &f) || !f.astc_bw || !vk_astc_gpu()) {
        printf("probe-vkmem: inline ASTC copy: ASTC is not decoded on the GPU here, skipped\n");
        return 0;
    }
    tex_t src = make_tex(tp, 0x60000, 0x79, 64, 64, 1, 27), dst = make_tex(phys, 0x30000, 0x79, 256, 256, 1, 28);
    const VkTexImage *di = vk_texture_get(&dst);
    if (!di || di->format != VK_FORMAT_BC7_UNORM_BLOCK) {
        printf("probe-vkmem: inline ASTC copy: no BC7 image for ASTC 256x256 (VkFormat %d), skipped\n",
               di ? (int)di->format : -1);
        vk_texture_release(&dst);
        return 0;
    }
    uint32_t rb, rows, sl, bpb;
    uint64_t base;
    unsigned th, td;
    GCHECK(!nvn_deswizzle_geom(&src.d, 0, 0, &rb, &rows, &sl, &base, &th, &td, &bpb) && bpb == 16, "ASTC 4x4 geometry");
    uint8_t *lin = malloc((size_t)rb * rows);
    for (size_t k = 0; k < (size_t)rb * rows / 16; k++) void_block(lin + 16 * k, 0x2000, 0x9000, 0xD000, 0xFFFF, 0);
    ref_swizzle(lin, src.mem + base, rb, rows, 1, th, td);
    free(lin);
    GCHECK(vk_texture_astc_copy(&src, 0, 0, 1, 0, 0, 32, 32, di, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0, 64, 1) ==
           VK_TEX_COPY_BATCH, "the reference ASTC copy outside a replay");
    // A whole 30x30 source (its last block column and row partial) into the BC7 image at 128,64, away from its edge:
    // copied as whole source blocks, 32x32 (the terrain arrays' 509x1020 copies were refused and skipped before).
    tex_t odd = make_tex(tp, 0x70000, 0x79, 30, 30, 1, 29);
    GCHECK(!nvn_deswizzle_geom(&odd.d, 0, 0, &rb, &rows, &sl, &base, &th, &td, &bpb), "ASTC 4x4 30x30 geometry");
    lin = malloc((size_t)rb * rows);
    for (size_t k = 0; k < (size_t)rb * rows / 16; k++) void_block(lin + 16 * k, 0x2000, 0x9000, 0xD000, 0xFFFF, 0);
    ref_swizzle(lin, odd.mem + base, rb, rows, 1, th, td);
    free(lin);
    GCHECK(vk_texture_astc_copy(&odd, 0, 0, 1, 0, 0, 30, 30, di, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 128, 64, 1) ==
           VK_TEX_COPY_BATCH, "a whole 30x30 ASTC source into BC7 at 128,64 refused (its last partial block)");
    vk_upload_flush(1);
    uint64_t c0[VK_ASTC_COPY_N], c1[VK_ASTC_COPY_N], c2[VK_ASTC_COPY_N];
    vk_texture_astc_copy_counts(c0);
    vk_astc_inline_cap_test = 1;
    plat_setenv("MKW_REPLAY_PAR", "1");
    plat_setenv("MKW_REPLAY_PAR_WARM", "1");
    plat_setenv("MKW_REPLAY_PAR_CUT_OP", "3");
    // no serial head: its 256 draws would take this whole submission serially and leave no chunks to check
    plat_setenv("MKW_REPLAY_PAR_HEAD", "0");
    astc_inline_submit(&src, &dst, 0);   // serial: the replay's first submission
    vk_texture_astc_copy_counts(c1);
    astc_inline_submit(&src, &dst, 32);  // in chunks
    vk_texture_astc_copy_counts(c2);
    vk_astc_inline_cap_test = 0;
    uint8_t *blk = malloc(64 * 24 * 16);
    image_bytes(di->image, 0, 0, 256, 96, blk, 64 * 24 * 16);
    const uint8_t *ref = blk + (16 * 64 + 0) * 16;
    uint32_t bad[2] = {0, 0};
    for (uint32_t by = 0; by < 16; by++)
        for (uint32_t bx = 0; bx < 32; bx++) bad[by >= 8] += memcmp(blk + (by * 64 + bx) * 16, ref, 16) != 0;
    uint32_t odd_bad = 0;
    for (uint32_t by = 16; by < 24; by++)
        for (uint32_t bx = 32; bx < 40; bx++) odd_bad += memcmp(blk + (by * 64 + bx) * 16, ref, 16) != 0;
    int ref_differs = memcmp(blk + (16 * 64 + 40) * 16, ref, 16) != 0;   // a block no copy wrote
    free(blk);
    vk_texture_release(&src), vk_texture_release(&dst), vk_texture_release(&odd);
    GCHECK(ref_differs, "the reference block equals a block no copy wrote");
    GCHECK(!odd_bad, "the whole 30x30 source copied into BC7: %u of 64 blocks are not the reference's", odd_bad);
    GCHECK(c1[VK_ASTC_COPY_INLINE] - c0[VK_ASTC_COPY_INLINE] == 4 && c1[VK_ASTC_COPY_PART_WAITS] > c0[VK_ASTC_COPY_PART_WAITS],
           "serial replay: %llu inline copies (want 4), %llu part waits (want some)",
           (unsigned long long)(c1[VK_ASTC_COPY_INLINE] - c0[VK_ASTC_COPY_INLINE]),
           (unsigned long long)(c1[VK_ASTC_COPY_PART_WAITS] - c0[VK_ASTC_COPY_PART_WAITS]));
    GCHECK(!bad[0], "serial replay: %u of 256 blocks of the inline copies are not the reference's", bad[0]);
    // (the picture before the counts: MKW_CB_FAIL=1 records each chunk twice, which counts its copies twice)
    GCHECK(!bad[1], "chunked replay: %u of 256 blocks of the inline copies are not the reference's", bad[1]);
    GCHECK(c2[VK_ASTC_COPY_INLINE] - c1[VK_ASTC_COPY_INLINE] == 4 && c2[VK_ASTC_COPY_CHUNK_HELD] > c1[VK_ASTC_COPY_CHUNK_HELD],
           "chunked replay: %llu inline copies (want 4), %llu held in a chunk (want some: was it recorded in chunks?)",
           (unsigned long long)(c2[VK_ASTC_COPY_INLINE] - c1[VK_ASTC_COPY_INLINE]),
           (unsigned long long)(c2[VK_ASTC_COPY_CHUNK_HELD] - c1[VK_ASTC_COPY_CHUNK_HELD]));
    g_gpu_checks += 7;
    printf("probe-vkmem: inline ASTC copy: 4 copies decoded in the replay's command buffer serially (%llu part waits for "
           "the staging cap) and 4 in chunks (%llu held for the submission), every block the upload batch's; a whole "
           "30x30 source into BC7 copied as whole blocks\n",
           (unsigned long long)(c1[VK_ASTC_COPY_PART_WAITS] - c0[VK_ASTC_COPY_PART_WAITS]),
           (unsigned long long)(c2[VK_ASTC_COPY_CHUNK_HELD] - c1[VK_ASTC_COPY_CHUNK_HELD]));
    return 0;
}

// Device-local memory full (#443: RTX 3050 4 GB, chunks left empty drew a dark band): with the device-local heap capped
// by MKW_GPU_MEM_LIMIT_HEAP<n> (heap 0 on a discrete GPU, heap 1 on the Radeon 660M: the log's "mem: types" line),
// fill what device-local memory is left, then back a physical pool; its chunk has to land outside device-local memory
// and the GPU write through a virtual page has to read back. Skipped without a cap: it would fill a real GPU's VRAM.
static int test_phys_full(uint8_t *h) {
    int capped = 0;
    for (int i = 0; i < 16 && !capped; i++) {
        char name[32];
        snprintf(name, sizeof name, "MKW_GPU_MEM_LIMIT_HEAP%d", i);
        capped = cfg_get(name) != NULL;
    }
    if (!capped) {
        printf("probe-vkmem: physical pool with device-local memory full: skipped (needs MKW_GPU_MEM_LIMIT_HEAP<n>=1 on "
               "the device-local heap)\n");
        return 0;
    }
    VkCtx *c = vk_ctx();
    enum { MAX_FILL = 16384 };
    VmaAllocation *fill = calloc(MAX_FILL, sizeof *fill);
    int n = 0;
    VkMemoryRequirements req = {.size = 64 << 10, .alignment = 64 << 10, .memoryTypeBits = ~0u};
    VmaAllocationCreateInfo aci = {.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
    while (n < MAX_FILL && vmaAllocateMemory(c->vma, &req, &aci, &fill[n], NULL) == VK_SUCCESS) n++;
    VkMemStats before, after;
    vk_mem_stats(&before);
    pool_t phys = {.magic = NVN_POOL_MAGIC, .flags = 0x189, .mem = (uint8_t *)(uintptr_t)(RT_GPU_VA_BASE + 0x300000000ull),
                   .size = 0x40000, .game_mem = h + 0xc00000, .span = 0x40000};
    pool_t virt = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1, .mem = (uint8_t *)(uintptr_t)(RT_GPU_VA_BASE + 0x400000000ull),
                   .size = 0x80000, .span = 0x80000};
    int bad = n == MAX_FILL || test_virtual(&phys, &virt);
    vk_mem_stats(&after);
    vk_pool_fini(&virt), vk_pool_fini(&phys);
    for (int i = 0; i < n; i++) vmaFreeMemory(c->vma, fill[i]);
    free(fill);
    GCHECK(!bad, "device-local memory still had room after %d blocks of 64 KiB, or the pool drew wrong", n);
    GCHECK(after.phys_host_chunks > before.phys_host_chunks && after.phys_failed_chunks == before.phys_failed_chunks,
           "chunks outside device-local memory %llu -> %llu, failed %llu -> %llu", (unsigned long long)before.phys_host_chunks,
           (unsigned long long)after.phys_host_chunks, (unsigned long long)before.phys_failed_chunks,
           (unsigned long long)after.phys_failed_chunks);
    printf("probe-vkmem: physical pool with device-local memory full (%d KiB filled): backed outside it and drawn right\n",
           n * 64);
    g_gpu_checks += 2;
    return 0;
}

// Render targets in own memory (a GPU-only pool's whose storage has no memory to alias): with MKW_RT_SMALL=1 those of
// 2 to 16 MiB have memory of their size, which goes back with them, and smaller ones share 8 MiB blocks, of which VMA
// keeps an empty one. The probe runs both ways; the default (0) puts them all in the reserve's blocks.
static int test_rt_small(void) {
    int small_on = rt_knob("RT_SMALL", "0") > 0;
    pool_t virt = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1, .mem = (uint8_t *)(uintptr_t)(RT_GPU_VA_BASE + 0x500000000ull),
                   .size = 0x4000000, .span = 0x4000000}, virt2 = virt;
    virt2.mem += 0x100000000ull;
    GCHECK(vk_pool_init(&virt) && vk_pool_init(&virt2), "rt small: vk_pool_init of the virtual pools");
    enum { N = 14 };   // 10 of 4 MiB, then 4 of 1 MiB: 40 MiB and one block
    tex_t s[N], big = make_tex(&virt2, 0, 0x25, 2560, 2048, 1, 200);   // 20 MiB
    VkTexBlocks b0, b1, b2, b3;
    vk_tex_block_census(&b0);
    for (int i = 0; i < N; i++) {
        s[i] = make_tex(&virt, (uint64_t)i * 0x400000, 0x25, i < 10 ? 1024 : 512, i < 10 ? 1024 : 512, 1,
                        100 + (uint64_t)i);
        GCHECK(vk_texture_get(&s[i]), "rt small: target %d", i);
    }
    vk_tex_block_census(&b1);
    const uint64_t M = 1 << 20;
    GCHECK(b1.pool_alloc[1] - b0.pool_alloc[1] >= 44 * M, "rt small: targets hold %llu MiB, not in own memory",
           (unsigned long long)((b1.pool_alloc[1] - b0.pool_alloc[1]) / M));
    if (small_on)
        GCHECK(b1.pool_block[1] - b0.pool_block[1] == 48 * M, "rt small: 44 MiB of small targets took %llu MiB of blocks",
               (unsigned long long)((b1.pool_block[1] - b0.pool_block[1]) / M));
    GCHECK(vk_texture_get(&big), "rt small: the large target");
    vk_tex_block_census(&b2);
    GCHECK(b2.pool_alloc[1] - b1.pool_alloc[1] >= 20 * M, "rt small: the large target is not in own memory");
    if (small_on)
        GCHECK(b2.pool_blocks[1] > b1.pool_blocks[1], "rt small: the large target went into a small one's block");
    vk_pool_fini(&virt);   // their targets go with the pool (a trim of released ones spares what the GPU owns)
    vk_upload_flush(1);
    vk_mem_collect();
    vk_tex_block_census(&b3);
    if (small_on)
        GCHECK(b2.pool_block[1] - b3.pool_block[1] == 40 * M, "rt small: dropped targets gave %lld MiB back",
               ((long long)b2.pool_block[1] - (long long)b3.pool_block[1]) / (long long)M);
    printf("probe-vkmem: render targets, MKW_RT_SMALL=%d: blocks %llu -> %llu MiB with 44 MiB of small ones, %llu with a "
           "large one, %llu with the small ones dropped\n", small_on, (unsigned long long)(b0.pool_block[1] / M),
           (unsigned long long)(b1.pool_block[1] / M), (unsigned long long)(b2.pool_block[1] / M),
           (unsigned long long)(b3.pool_block[1] / M));
    vk_pool_fini(&virt2);
    g_gpu_checks += small_on ? 7 : 4;
    return 0;
}

static int test_gpu(void) {
    uint64_t heap = 0;
    GCHECK(mem_set_heap_size(16ull << 20, &heap) == 0 && heap, "SetHeapSize 16 MiB");
    uint8_t *h = (uint8_t *)(uintptr_t)heap;
    pool_t pool = {.magic = NVN_POOL_MAGIC, .flags = 0x24, .mem = h + 0x100000, .size = 0x40000, .game_mem = h + 0x100000};
    pool_t tpool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = h + 0x400000, .size = 0x100000, .game_mem = h + 0x400000};
    pool_t phys = {.magic = NVN_POOL_MAGIC, .flags = 0x189, .mem = (uint8_t *)(uintptr_t)(RT_GPU_VA_BASE + 0x100000000ull),
                   .size = 0x40000, .game_mem = h + 0x800000, .span = 0x40000};
    pool_t virt = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1, .mem = (uint8_t *)(uintptr_t)(RT_GPU_VA_BASE + 0x200000000ull),
                   .size = 0x80000, .span = 0x80000};
    if (test_import(&pool) || test_readfile(pool.mem + 0x38000) || test_virtual(&phys, &virt)) return 1;
    if (vk_mem_shadow_on() && test_merge(&pool)) return 1;
    GCHECK(vk_pool_init(&tpool), "vk_pool_init of the texture pool");
    if (test_textures(&tpool, &phys) || test_region_copy(&tpool) || test_pressure(&tpool)) return 1;
    pool_t tpool2 = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = h + 0xA00000, .size = 0x100000, .game_mem = h + 0xA00000};
    GCHECK(vk_pool_init(&tpool2), "vk_pool_init of the second texture pool");
    if (test_astc_copy(&tpool2) || test_sparse_flush(&tpool2, h) || test_bc_unaligned(&phys)) return 1;
    if (test_astc_inline(&tpool2, &phys)) return 1;
    vk_pool_fini(&tpool2);
    if (test_rt_small() || test_phys_full(h)) return 1;
    const char *cap = cfg_get("MKW_SHADOW_SUBMIT");   // a measurement, off by default
    if (vk_mem_shadow_on() && cap && !strcmp(cap, "1") && test_capture(&pool)) return 1;
    VkMemStats st;
    vk_mem_stats(&st);
    GCHECK(st.imported_pools == 2 && st.physical_pools == 1 && st.virtual_pools == 1 && !st.import_failures,
           "pool counts %llu/%llu/%llu, %llu import failures", (unsigned long long)st.imported_pools,
           (unsigned long long)st.physical_pools, (unsigned long long)st.virtual_pools, (unsigned long long)st.import_failures);
    vk_pool_fini(&virt), vk_pool_fini(&phys), vk_pool_fini(&tpool), vk_pool_fini(&pool);
    vk_mem_stats(&st);
    GCHECK(!st.imported_pools && !st.physical_pools && !st.virtual_pools, "pools left after fini");
    g_gpu_checks += 2;
    return 0;
}

int probe_vkmem(void) {
    if (test_deswizzle() || test_box() || test_region() || test_astc() || test_formats()) return 1;
    printf("probe-vkmem: cpu part passed (%u deswizzle cases, %u astc blocks, formats: %u mapped, %u supported by the GPU, "
           "%u unsupported by the GPU, %u unmapped, %u with a fallback)\n",
           g_cases, g_astc_blocks, n_mapped, n_supported, n_unsupported, n_unmapped, n_fallback);
    int bad = test_gpu();
    vk_mem_shutdown();
    vk_shutdown();
    long errors = vk_validation_errors_total();
    if (bad || errors) {
        printf("probe-vkmem: FAILED (%s, %ld validation errors)\n", bad ? "a GPU check failed" : "GPU checks passed", errors);
        return 1;
    }
    printf("probe-vkmem: passed (%u deswizzle cases, %u astc blocks, %u formats mapped, %u GPU checks, GPU writes seen by "
           "write watch %llu/32 pages, ReadFile seen %llu/2 buffered and %llu/2 unbuffered, 0 validation errors)\n",
           g_cases, g_astc_blocks, n_mapped, g_gpu_checks, (unsigned long long)g_gpu_seen,
           (unsigned long long)g_rf_seen[0], (unsigned long long)g_rf_seen[1]);
    return 0;
}
