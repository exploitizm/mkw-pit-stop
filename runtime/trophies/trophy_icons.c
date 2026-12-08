// Grade badges (trophy_icons.h): drawn here with 4x4 supersampling and written as a PNG with stored (uncompressed)
// deflate blocks, so the port ships no image and needs no zlib. A 128 px badge is ~66 KB, written once.
//
// The drawing, in units of the badge's half-width (x right, y down, the centre at 0): a disc of radius 0.95 in the
// grade's colour with a darker rim from 0.86, and a white cup: a bowl (half an ellipse 0.42 wide and 0.55 deep under
// a flat rim at y = -0.5), two ring handles on its sides, a stem and a base.
// SPDX-License-Identifier: MIT
#include "trophy_icons.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const NAMES[] = {"bronze", "silver", "gold", "platinum"};
static const char *const LABELS[] = {"Bronze", "Silver", "Gold", "Platinum"};
static const uint8_t COLOURS[][3] = {{196, 120, 58}, {176, 184, 196}, {236, 184, 36}, {150, 196, 232}};

const char *trophy_grade_name(TrophyGrade g) { return (unsigned)g < TROPHY_GRADES ? NAMES[g] : "trophy"; }
const char *trophy_grade_label(TrophyGrade g) { return (unsigned)g < TROPHY_GRADES ? LABELS[g] : "Trophy"; }

static int cup(float x, float y) {
    float ax = x < 0 ? -x : x;
    if (y >= -0.5f) {   // the bowl
        float u = x / 0.42f, v = (y + 0.5f) / 0.55f;
        if (u * u + v * v <= 1.0f) return 1;
    }
    float hx = ax - 0.42f, hy = y + 0.3f, r2 = hx * hx + hy * hy;   // a handle: the outer half of a ring
    if (ax > 0.40f && r2 >= 0.09f * 0.09f && r2 <= 0.17f * 0.17f) return 1;
    if (ax <= 0.07f && y >= -0.05f && y <= 0.36f) return 1;          // the stem
    if (ax <= 0.28f && y >= 0.34f && y <= 0.47f) return 1;           // the base
    return 0;
}

// One pixel's colour, premultiplied by nothing: 4x4 samples averaged
static void shade(TrophyGrade g, int size, int px, int py, uint8_t out[4]) {
    const uint8_t *c = COLOURS[(unsigned)g < TROPHY_GRADES ? g : 0];
    float acc[4] = {0, 0, 0, 0};
    for (int sy = 0; sy < 4; sy++)
        for (int sx = 0; sx < 4; sx++) {
            float x = ((float)px + ((float)sx + 0.5f) / 4) / (float)size * 2 - 1;
            float y = ((float)py + ((float)sy + 0.5f) / 4) / (float)size * 2 - 1;
            float d2 = x * x + y * y;
            if (d2 > 0.95f * 0.95f) continue;
            float r, gg, b;
            if (cup(x, y)) r = gg = b = 250;
            else if (d2 >= 0.86f * 0.86f) r = c[0] * 0.62f, gg = c[1] * 0.62f, b = c[2] * 0.62f;
            else {   // a light from the top left
                float k = 1.08f - 0.16f * (x + y);
                r = c[0] * k, gg = c[1] * k, b = c[2] * k;
            }
            acc[0] += r > 255 ? 255 : r, acc[1] += gg > 255 ? 255 : gg, acc[2] += b > 255 ? 255 : b, acc[3] += 255;
        }
    if (acc[3] == 0) {
        memset(out, 0, 4);
        return;
    }
    for (int i = 0; i < 3; i++) out[i] = (uint8_t)(acc[i] / (acc[3] / 255) + 0.5f);
    out[3] = (uint8_t)(acc[3] / 16 + 0.5f);
}

// Bit by bit, no table: ~70 KB once per file, and nothing shared between threads
static uint32_t crc32_(const uint8_t *p, size_t n, uint32_t crc) {
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = crc & 1 ? 0xedb88320u ^ (crc >> 1) : crc >> 1;
    }
    return ~crc;
}

static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }

// A chunk at out: length, type, data, CRC of type and data
static uint8_t *chunk(uint8_t *out, const char *type, const uint8_t *data, uint32_t n) {
    be32(out, n);
    memcpy(out + 4, type, 4);
    if (n) memcpy(out + 8, data, n);
    be32(out + 8 + n, crc32_(out + 4, n + 4, 0));
    return out + 12 + n;
}

uint8_t *trophy_icon_png(TrophyGrade grade, int size, size_t *len) {
    if (size < 8 || size > 512) return NULL;
    size_t row = (size_t)size * 4 + 1, raw_n = row * (size_t)size;
    uint8_t *raw = malloc(raw_n);
    if (!raw) return NULL;
    for (int y = 0; y < size; y++) {
        raw[row * (size_t)y] = 0;   // filter: none
        for (int x = 0; x < size; x++) shade(grade, size, x, y, raw + row * (size_t)y + 1 + 4 * (size_t)x);
    }
    size_t blocks = (raw_n + 65534) / 65535, z_n = 2 + raw_n + 5 * blocks + 4;
    uint8_t *z = malloc(z_n);
    uint8_t *png = malloc(8 + 25 + 12 + z_n + 12);
    if (!z || !png) {
        free(raw), free(z), free(png);
        return NULL;
    }
    uint8_t *q = z;
    *q++ = 0x78, *q++ = 0x01;   // deflate, 32 KiB window, no dictionary (31 divides 0x7801)
    uint32_t a = 1, b = 0;
    for (size_t off = 0; off < raw_n;) {
        size_t n = raw_n - off > 65535 ? 65535 : raw_n - off;
        *q++ = off + n == raw_n;   // BFINAL, BTYPE 00 (stored)
        *q++ = (uint8_t)n, *q++ = (uint8_t)(n >> 8), *q++ = (uint8_t)~n, *q++ = (uint8_t)(~n >> 8);
        memcpy(q, raw + off, n);
        for (size_t i = 0; i < n; i++) a = (a + raw[off + i]) % 65521, b = (b + a) % 65521;
        q += n, off += n;
    }
    be32(q, b << 16 | a);
    q += 4;
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    uint8_t ihdr[13];
    be32(ihdr, (uint32_t)size), be32(ihdr + 4, (uint32_t)size);
    ihdr[8] = 8, ihdr[9] = 6, ihdr[10] = ihdr[11] = ihdr[12] = 0;   // 8-bit RGBA, no interlace
    uint8_t *p = png;
    memcpy(p, sig, 8);
    p = chunk(p + 8, "IHDR", ihdr, 13);
    p = chunk(p, "IDAT", z, (uint32_t)(q - z));
    p = chunk(p, "IEND", NULL, 0);
    free(raw), free(z);
    *len = (size_t)(p - png);
    return png;
}

int trophy_icon_write(const char *path, TrophyGrade grade, int size) {
    size_t len = 0;
    uint8_t *png = trophy_icon_png(grade, size, &len);
    if (!png) return 0;
    FILE *old = fopen(path, "rb");   // the same bytes already there (stored deflate: every badge has one size)
    if (old) {
        uint8_t *have = malloc(len + 1);
        size_t n = have ? fread(have, 1, len + 1, old) : 0;
        fclose(old);
        int same = have && n == len && !memcmp(have, png, len);
        free(have);
        if (same) {
            free(png);
            return 1;
        }
    }
    char part[1100];
    snprintf(part, sizeof part, "%s.part", path);
    FILE *f = fopen(part, "wb");
    int ok = f && fwrite(png, 1, len, f) == len;
    if (f) ok = fclose(f) == 0 && ok;
    free(png);
    if (ok) {
        remove(path);   // Windows' rename does not replace
        ok = rename(part, path) == 0;
    }
    if (!ok) remove(part);
    return ok;
}
