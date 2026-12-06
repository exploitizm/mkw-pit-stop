// The button sheet's cache (runtime/ui/glyphs/glyphs.c, MKW_GLYPH_CACHE), built with its drawing and stubbed input:
// test_glyph_cache.py builds and runs it. A synthetic sheet (an opaque box in each of the 40 cells) goes through
// apply_sheet, the part of glyphs_apply after the game's sheet is recognised by its hash.
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ui/glyphs/glyphs.c"

static int knob;            // MKW_GLYPH_CACHE
static int n_redrawn, n_cached;
static int east_pad = PAD_EAST;   // what B_A is bound to: changing it changes glyphs_generation
static unsigned char *font;

const char *cfg_value(const char *k) { return !strcmp(k, "MKW_BUTTON_ICONS") ? "playstation" : "xbox"; }
const char *cfg_get(const char *k) { (void)k; return NULL; }
uint32_t input_key_char(int key) { return (uint32_t)('A' + (key % 26)); }
int input_last_device(void) { return 1; }
int input_pad_label(int pad) { return pad == PAD_SOUTH ? PAD_LABEL_CROSS : PAD_LABEL_CIRCLE; }
int input_pad_layout(void) { return PAD_LAYOUT_XBOX; }
void input_map_snapshot(InputMap *m) {
    memset(m, 0, sizeof *m);
    static const int pads[] = {PAD_EAST, PAD_SOUTH, PAD_NORTH, PAD_WEST, PAD_LSTICK, PAD_RSTICK, PAD_L, PAD_R};
    for (int a = 0; a < 8; a++) {
        m->pads[PAD_LAYOUT_XBOX][a].action = a;
        m->pads[PAD_LAYOUT_XBOX][a].pad = a == B_A ? east_pad : pads[a];
    }
    m->npads[PAD_LAYOUT_XBOX] = 8;
}
const unsigned char *menu_look_font_data(void) { return font; }
void plat_mutex_lock(PlatMutex *m) { assert(!m->p); m->p = (void *)1; }
void plat_mutex_unlock(PlatMutex *m) { assert(m->p); m->p = NULL; }
uint64_t plat_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
int rt_knob(const char *name, const char *def) { assert(!strcmp(name, "GLYPH_CACHE") && !strcmp(def, "0")); return knob; }
int rt_ab(void) { return 1; }
void rt_log(const char *fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (strstr(b, "redrawn")) n_redrawn++;
    if (strstr(b, "from the cache")) n_cached++;
    printf("  log: %s\n", b);
}

enum { ROW = SHEET * 4 + 64 };   // rows with padding, as an upload's staging may have
static uint8_t *sheet(void) {
    uint8_t *s = calloc((size_t)SHEET, ROW);
    for (int i = 0; i < 40; i++) {
        int x0 = (i % 9) * PITCH, y0 = (i / 9) * PITCH;
        for (int y = 20; y < 84; y++)
            for (int x = 16; x < 88; x++) {
                uint8_t *p = s + (size_t)(SHEET - 1 - (y0 + y)) * ROW + (size_t)(x0 + x) * 4;
                p[0] = p[1] = p[2] = 200, p[3] = 255;
            }
    }
    for (int y = 0; y < SHEET; y++) memset(s + (size_t)y * ROW + SHEET * 4, 0xab, ROW - SHEET * 4);   // padding marker
    return s;
}
static void reset_statics(void) {
    free(g_orig), free(g_drawn);
    g_orig = g_drawn = NULL, g_drawn_ok = 0, g_drawn_gen = 0, g_cache_mode = -1;
}
static int pad_ok(const uint8_t *s) {
    for (int y = 0; y < SHEET; y++)
        for (int x = SHEET * 4; x < ROW; x++)
            if (s[(size_t)y * ROW + x] != 0xab) return 0;
    return 1;
}
static double apply_ms(uint8_t *s) {
    uint64_t t0 = plat_now_ns();
    assert(apply_sheet(0x1053603000ull, s, ROW) == 1);
    return (plat_now_ns() - t0) / 1e6;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    font = malloc((size_t)n);
    assert(fread(font, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    size_t bytes = (size_t)SHEET * ROW;

    // off: every upload draws the cells again, the same result each time
    knob = 0;
    uint8_t *a = sheet(), *b = sheet();
    double off1 = apply_ms(a), off2 = apply_ms(b);
    assert(n_redrawn == 2 && n_cached == 0 && !g_drawn);
    assert(!memcmp(a, b, bytes) && pad_ok(a));
    uint8_t *orig = sheet();
    assert(memcmp(a, orig, bytes));   // the icons changed the sheet

    // on: the second upload with the same generation copies the first drawing
    reset_statics(), n_redrawn = n_cached = 0, knob = 1;
    uint8_t *c = sheet(), *d = sheet();
    double on1 = apply_ms(c), on2 = apply_ms(d);
    assert(n_redrawn == 1 && n_cached == 1);
    assert(!memcmp(c, a, bytes) && !memcmp(d, a, bytes) && pad_ok(d));

    // a binding changes: the generation changes, the cells are drawn again, and the new drawing is cached
    east_pad = PAD_WEST;
    uint8_t *e = sheet(), *g = sheet();
    apply_ms(e);
    assert(n_redrawn == 2 && n_cached == 1 && memcmp(e, a, bytes));
    apply_ms(g);
    assert(n_redrawn == 2 && n_cached == 2 && !memcmp(g, e, bytes));
    // and back: drawn again (one drawing is kept), the same as the first
    east_pad = PAD_EAST;
    uint8_t *h = sheet();
    apply_ms(h);
    assert(n_redrawn == 3 && !memcmp(h, a, bytes));

    // "ab" (2): on in the B blocks (rt_ab() is 1 here)
    reset_statics(), n_redrawn = n_cached = 0, knob = 2;
    uint8_t *i = sheet(), *j = sheet();
    apply_ms(i), apply_ms(j);
    assert(n_redrawn == 1 && n_cached == 1 && !memcmp(j, a, bytes));

    free(a), free(b), free(c), free(d), free(e), free(g), free(h), free(i), free(j), free(orig), free(font);
    reset_statics();
    printf("redraw %.2f / %.2f ms with the cache off; first %.2f ms, cached %.3f ms with it on\n", off1, off2, on1, on2);
    printf("ok\n");
    return 0;
}
