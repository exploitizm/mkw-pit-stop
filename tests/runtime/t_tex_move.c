// MKW_TEX_MOVE (runtime/gfx/vk/tex/vk_tex_move.c) built alone with the texture cache's maps real (nvn_hmap.h) and
// everything else it calls stubbed: which released entries become candidates, when a new key takes one, and what
// the cache holds afterwards. Driven by test_tex_move.py.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vk_tex_move.c"

// ---- stubs
static const char *mode_str = "1";
static int ab_now;
const char *cfg_get(const char *k) { return !strcmp(k, "MKW_TEX_MOVE") ? mode_str : NULL; }
int rt_knob(const char *name, const char *def) {
    (void)name, (void)def;
    return !strcmp(mode_str, "ab") ? 2 : strcmp(mode_str, "0") != 0;
}
int rt_ab(void) { return ab_now; }
void rt_log(const char *fmt, ...) { (void)fmt; }
GfxStats gfx_counters;
static int n_hashes;
uint64_t vk_texpre_hash(const void *p, uint64_t n) {   // FNV-1a
    const uint8_t *b = p;
    uint64_t h = 1469598103934665603ull;
    for (uint64_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    if (n > 64) n_hashes++;   // storage, not a key
    return h;
}
static uint32_t gen_now = 100;
uint32_t vk_mem_gen_peek(void) { return gen_now; }
nvn_hmap by_key, by_addr;
int nreleased;
uint32_t submit_epoch = 7;
static int n_bumps;
void tex_gen_bump(uint64_t addr) { (void)addr, n_bumps++; }
Tex *entries_at(uint64_t addr) { return nvn_hm_get(&by_addr, &addr); }
void rel_unlink(Tex *e) { tex_move_unindex(e); }
static const void *gpu_only_mem;
int tex_mirrored(const tex_t *t) { return t->mem && t->mem != gpu_only_mem; }

// vk_texture.c's, without its flag mask (the tests set no flags)
void make_key(const tex_t *t, TexKey *k) {
    memset(k, 0, sizeof *k);
    k->addr = (uintptr_t)t->mem;
    k->d = t->d;
    k->has_layout = t->has_layout;
    memcpy(k->layout, t->layout, 8);
}

// ---- helpers
enum { SZ = 4096 };
static uint8_t store[4][SZ];

static tex_t tex_at(int i, int fmt) {
    tex_t t;
    memset(&t, 0, sizeof t);
    t.mem = store[i];
    t.L.size = SZ;
    t.d.width = 64, t.d.height = 16, t.d.format = fmt;
    return t;
}

// a released, uploaded, never GPU-written entry at store[i], as vk_texture_release leaves it
static Tex *released_entry(int i, int fmt) {
    Tex *e = calloc(1, sizeof *e);
    e->t = tex_at(i, fmt);
    make_key(&e->t, &e->key);
    e->pub.addr = e->key.addr, e->pub.mirrored = 1, e->pub.image = (VkImage)(uintptr_t)(0x1000 + i);
    e->uploaded = 1, e->n_up = 1, e->rhash_nup = 1, e->rhash = vk_texpre_hash(store[i], SZ);
    e->next_at = nvn_hm_get(&by_addr, &e->key.addr);
    nvn_hm_put(&by_addr, &e->key.addr, e);
    nvn_hm_put(&by_key, &e->key, e);
    e->released = 1, nreleased++;
    tex_move_index(e);
    return e;
}

static void reset(const char *m) {
    nvn_hm_init(&by_key, sizeof(TexKey));
    nvn_hm_init(&by_addr, sizeof(uint64_t));
    memset(mv_tab, 0, sizeof mv_tab);
    mv_n = 0, mv_bytes = 0, mv_left_young = 0, mv_mode = -1, mode_str = m, ab_now = 0, nreleased = 0, n_hashes = 0, gpu_only_mem = NULL;
    for (int i = 0; i < 4; i++) memset(store[i], 0x11 * (i + 1), SZ);
}

// what entry_of does with what tex_move_take returns
static Tex *lookup(const tex_t *t) {
    TexKey k;
    make_key(t, &k);
    Tex *e = nvn_hm_get(&by_key, &k);
    if (e) return e;
    uint32_t g0 = 0;
    uint64_t h = 0;
    e = tex_move_take(t, &k, &g0, &h, 0);
    if (e) {
        e->next_at = nvn_hm_get(&by_addr, &k.addr);
        nvn_hm_put(&by_addr, &k.addr, e);
        nvn_hm_put(&by_key, &k, e);
        assert(g0 == gen_now && h == vk_texpre_hash(t->mem, t->L.size));
    }
    return e;
}

int main(void) {
    TexKey k;

    // 1. the same bytes, same descriptor, at other storage: the entry moves with its image
    reset("1");
    Tex *a = released_entry(0, 0x8e);
    memcpy(store[1], store[0], SZ);
    tex_t tb = tex_at(1, 0x8e);
    VkImage img = a->pub.image;
    assert(mv_n == 1 && a->mv_in);
    Tex *e = lookup(&tb);
    assert(e == a && e->pub.image == img && e->pub.addr == (uintptr_t)store[1] && e->key.addr == (uintptr_t)store[1]);
    assert(!e->released && nreleased == 0 && !e->mv_in && mv_n == 0 && e->next_at == NULL);
    tex_t ta = tex_at(0, 0x8e);
    make_key(&ta, &k);
    uint64_t old = (uintptr_t)store[0];
    assert(!nvn_hm_get(&by_key, &k) && !nvn_hm_get(&by_addr, &old));   // gone from its old key and address
    make_key(&tb, &k);
    assert(nvn_hm_get(&by_key, &k) == a && e->shash == e->rhash && e->seen == submit_epoch && mv_adopted == 1);

    // 2. other bytes: no adoption, the candidate stays; 3. another descriptor: not even hashed
    reset("1");
    a = released_entry(0, 0x8e);
    tb = tex_at(1, 0x8e);   // store[1] differs
    n_hashes = 0;
    assert(!lookup(&tb) && a->mv_in && a->released && mv_n == 1 && n_hashes == 1);
    n_hashes = 0;
    tex_t tc = tex_at(1, 0x25);
    memcpy(store[1], store[0], SZ);
    assert(!lookup(&tc) && n_hashes == 0 && a->mv_in);

    // 4. a live entry at the new address (a possible alias source): left to entry_of's own path
    reset("1");
    a = released_entry(0, 0x8e);
    Tex *live = released_entry(1, 0x25);
    live->released = 0, nreleased--, tex_move_unindex(live);
    memcpy(store[1], store[0], SZ);
    tb = tex_at(1, 0x8e);
    assert(!lookup(&tb) && a->mv_in);

    // 5. not candidates: written by the GPU, a deferred upload, unknown hash, low-detail, not mirrored
    reset("1");
    Tex *x[5];
    for (int i = 0; i < 5; i++) {
        x[i] = calloc(1, sizeof(Tex));
        x[i]->t = tex_at(0, 0x8e), make_key(&x[i]->t, &x[i]->key);
        x[i]->pub.mirrored = 1, x[i]->uploaded = 1, x[i]->n_up = 2, x[i]->rhash_nup = 2, x[i]->released = 1;
    }
    x[0]->gpu_frame = 5, x[1]->up_pending = 1, x[2]->rhash_nup = 1, x[3]->lod_pending = 1, x[4]->pub.mirrored = 0;
    for (int i = 0; i < 5; i++) tex_move_index(x[i]), assert(!x[i]->mv_in);
    assert(mv_n == 0);

    // 6. "count": compared and counted, never taken
    reset("count");
    a = released_entry(0, 0x8e);
    memcpy(store[1], store[0], SZ);
    tb = tex_at(1, 0x8e);
    uint64_t w0 = mv_would;
    assert(!lookup(&tb) && a->mv_in && a->released && mv_would == w0 + 1);

    // 7. "ab": only in the B blocks
    reset("ab");
    a = released_entry(0, 0x8e);
    memcpy(store[1], store[0], SZ);
    tb = tex_at(1, 0x8e);
    assert(!lookup(&tb) && a->mv_in);
    ab_now = 1;
    assert(lookup(&tb) == a);

    // 8. taken back at its own key or destroyed meanwhile (rel_unlink): no longer a candidate
    reset("1");
    a = released_entry(0, 0x8e);
    rel_unlink(a);
    memcpy(store[1], store[0], SZ);
    tb = tex_at(1, 0x8e);
    assert(!a->mv_in && mv_n == 0 && !lookup(&tb));

    // 9. the precheck's snapshot and a caller's own hash (have_h): the given generation and hash are kept
    reset("1");
    a = released_entry(0, 0x8e);
    Tex *b2 = released_entry(2, 0x8e);
    uint64_t hs[4];
    make_key(&tb, &k);
    int n = tex_move_hashes(&k, hs, 4);
    assert(n == 2 && ((hs[0] == a->rhash && hs[1] == b2->rhash) || (hs[1] == a->rhash && hs[0] == b2->rhash)));
    memcpy(store[1], store[2], SZ);
    uint32_t g0 = 42;
    uint64_t h = vk_texpre_hash(store[1], SZ);
    n_hashes = 0;
    assert(tex_move_take(&tb, &k, &g0, &h, 1) == b2 && g0 == 42 && n_hashes == 0 && a->mv_in);

    // 10. storage the CPU does not fill is never adopted
    reset("1");
    a = released_entry(0, 0x8e);
    memcpy(store[1], store[0], SZ);
    gpu_only_mem = store[1];
    tb = tex_at(1, 0x8e);
    assert(!lookup(&tb) && a->mv_in);

    // 12. held from the release sweep for MV_HOLD_FRAMES while young, under the byte cap; gone from the index: not held
    reset("1");
    gfx_counters.frames = 1000;
    a = released_entry(0, 0x8e);
    assert(tex_move_held(a));
    gfx_counters.frames = 1000 + MV_HOLD_FRAMES - 1;
    assert(tex_move_held(a));
    gfx_counters.frames = 1000 + MV_HOLD_FRAMES;
    assert(!tex_move_held(a) && a->mv_in);   // old: the sweep may take it, still a candidate
    gfx_counters.frames = 2000;
    Tex *y = released_entry(1, 0x8e);
    mv_bytes += MV_HOLD_BYTES;   // as if the candidates held more than the cap
    assert(!tex_move_held(y));
    mv_bytes -= MV_HOLD_BYTES;
    assert(tex_move_held(y));
    rel_unlink(y);
    assert(!tex_move_held(y) && mv_left_young == 1 && mv_bytes == SZ);   // a is still indexed

    // 11. off: nothing indexed
    reset("0");
    a = released_entry(0, 0x8e);
    assert(!a->mv_in && mv_n == 0);

    printf("ok\n");
    return 0;
}
