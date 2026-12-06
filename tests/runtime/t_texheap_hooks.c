// Host unit test for runtime/core/diag/texheap_hooks.c (compiled with -fsanitize=address,undefined -pthread).
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "texheap_hooks.h"

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            exit(1);                                                                        \
        }                                                                                   \
    } while (0)

typedef struct {
    uint64_t addrs[64];
    uint64_t sizes[64];
    int is_2m[64];
    int n;
    int simulate_race_alloc_at_unit;   // if >= 0, fire on_alloc right before discard_ok for this unit index
    uint64_t race_ctrl;
    uint64_t heap_start;
} MockDiscard;

static uint64_t mock_discard_fn(uint64_t addr, uint64_t size, int is_2m, TexHeapDiscardCtx *dctx,
                                int *range_done, void *user) {
    MockDiscard *m = (MockDiscard *)user;
    if (m->simulate_race_alloc_at_unit >= 0) {
        uint64_t race_addr = m->heap_start + ((uint64_t)m->simulate_race_alloc_at_unit << TEXHEAP_UNIT_SHIFT);
        if (race_addr >= addr && race_addr < addr + size) {
            texheap_hooks_on_alloc(m->race_ctrl, race_addr, TEXHEAP_UNIT_SIZE);
        }
    }
    uint64_t discarded = 0;
    for (uint64_t a = addr; a < addr + size; a += TEXHEAP_UNIT_SIZE) {
        if (texheap_hooks_discard_ok(a, dctx)) {
            discarded += TEXHEAP_UNIT_SIZE;
        }
    }
    if (m->n < 64) {
        m->addrs[m->n] = addr;
        m->sizes[m->n] = discarded;
        m->is_2m[m->n] = is_2m;
        m->n++;
    }
    *range_done = 1;
    return discarded;
}

static void test_basic_and_serial_gating(void) {
    texheap_hooks_reset();
    const uint64_t ctrl = 0x10000000ull;
    const uint64_t other_ctrl = 0x20000000ull;
    const uint64_t base = 0x80000000ull;   // 2 MiB aligned
    const uint64_t size = 16ull << 20;     // 16 MiB
    texheap_hooks_on_init(ctrl, base, size);
    CHECK(texheap_hooks_ready() == 1);
    CHECK(texheap_hooks_ctrl() == ctrl);

    // Unrelated heap events must be ignored.
    texheap_hooks_on_free(other_ctrl, base, 2ull << 20, 1);
    MockDiscard m = {.simulate_race_alloc_at_unit = -1};
    CHECK(texheap_hooks_consume(10, 0, mock_discard_fn, &m) == 0);
    CHECK(m.n == 0);

    // Free a 256 KiB block at serial 50; GPU only done up to 40 -> deferred.
    texheap_hooks_on_free(ctrl, base + (1ull << 20), 256ull << 10, 50);
    CHECK(texheap_hooks_consume(40, 0, mock_discard_fn, &m) == 0);
    TexHeapHookStats st;
    texheap_hooks_stats(&st);
    CHECK(st.serial_defers >= 4);
    CHECK(st.discard_bytes == 0);

    // Advance GPU serial to 50 -> discarded now.
    uint64_t d = texheap_hooks_consume(50, 0, mock_discard_fn, &m);
    CHECK(d == (256ull << 10));
    CHECK(m.n == 1 && m.addrs[0] == base + (1ull << 20) && m.sizes[0] == (256ull << 10) && m.is_2m[0] == 0);

    // Second consume at same serial should be a no-op (already marked discarded).
    m.n = 0;
    CHECK(texheap_hooks_consume(50, 0, mock_discard_fn, &m) == 0);
    CHECK(m.n == 0);
}

static void test_partial_boundary_alignment(void) {
    texheap_hooks_reset();
    const uint64_t ctrl = 0x10000000ull;
    const uint64_t base = 0x80000000ull;
    texheap_hooks_on_init(ctrl, base, 8ull << 20);

    // Sub-64 KiB free -> partial_skip, zero units queued.
    texheap_hooks_on_free(ctrl, base + 0x1000, 0x8000, 1);
    TexHeapHookStats st;
    texheap_hooks_stats(&st);
    CHECK(st.partial_skips == 1 && st.free_units == 0);

    // Unaligned free spanning [base+0x4000, base+0x2c000): only inner [base+0x10000, base+0x20000) is whole.
    texheap_hooks_on_free(ctrl, base + 0x4000, 0x28000, 2);
    MockDiscard m = {.simulate_race_alloc_at_unit = -1};
    uint64_t d = texheap_hooks_consume(2, 0, mock_discard_fn, &m);
    CHECK(d == TEXHEAP_UNIT_SIZE);
    CHECK(m.n == 1 && m.addrs[0] == base + 0x10000 && m.sizes[0] == TEXHEAP_UNIT_SIZE);
}

static void test_concurrent_alloc_gen_bump_skips_discard(void) {
    texheap_hooks_reset();
    const uint64_t ctrl = 0x10000000ull;
    const uint64_t base = 0x80000000ull;
    texheap_hooks_on_init(ctrl, base, 8ull << 20);

    // Free 4 units [u=0..3], then alloc u=1 before consume.
    texheap_hooks_on_free(ctrl, base, 4 * TEXHEAP_UNIT_SIZE, 10);
    texheap_hooks_on_alloc(ctrl, base + TEXHEAP_UNIT_SIZE, TEXHEAP_UNIT_SIZE);

    // Also simulate a mid-consume race on u=2 right before discard_ok (inside unit_lock).
    MockDiscard m = {.simulate_race_alloc_at_unit = 2, .race_ctrl = ctrl, .heap_start = base};
    uint64_t d = texheap_hooks_consume(10, 0, mock_discard_fn, &m);
    // u=0 and u=3 should discard (128 KiB total); u=1 skipped before callback, u=2 skipped inside discard_ok.
    CHECK(d == 2 * TEXHEAP_UNIT_SIZE);
    TexHeapHookStats st;
    texheap_hooks_stats(&st);
    CHECK(st.gen_skips == 1);
    CHECK(st.discard_units == 2);
}

static void test_top_down_2m_preference(void) {
    texheap_hooks_reset();
    const uint64_t ctrl = 0x10000000ull;
    const uint64_t base = 0x80000000ull;
    texheap_hooks_on_init(ctrl, base, 16ull << 20);

    // Free a 128 KiB run at +0 MiB, a 2 MiB chunk at +4 MiB, and a 2 MiB chunk at +10 MiB.
    texheap_hooks_on_free(ctrl, base, 128ull << 10, 5);
    texheap_hooks_on_free(ctrl, base + (4ull << 20), 2ull << 20, 5);
    texheap_hooks_on_free(ctrl, base + (10ull << 20), 2ull << 20, 5);

    MockDiscard m = {.simulate_race_alloc_at_unit = -1};
    uint64_t d = texheap_hooks_consume(5, 0, mock_discard_fn, &m);
    CHECK(d == (4ull << 20) + (128ull << 10));
    CHECK(m.n == 3);
    // Order must be: +10 MiB (2M), +4 MiB (2M), +0 MiB (128K).
    CHECK(m.addrs[0] == base + (10ull << 20) && m.is_2m[0] == 1 && m.sizes[0] == (2ull << 20));
    CHECK(m.addrs[1] == base + (4ull << 20) && m.is_2m[1] == 1 && m.sizes[1] == (2ull << 20));
    CHECK(m.addrs[2] == base && m.is_2m[2] == 0 && m.sizes[2] == (128ull << 10));

    TexHeapHookStats st;
    texheap_hooks_stats(&st);
    CHECK(st.discard_2m_chunks == 2);
}

static volatile int g_stop;
static uint64_t g_stress_serial;

static void *stress_mutator(void *arg) {
    (void)arg;
    const uint64_t ctrl = 0x10000000ull;
    const uint64_t base = 0x80000000ull;
    uint32_t rng = 0x12345678u;
    for (int i = 0; i < 20000; i++) {
        rng = rng * 1664525u + 1013904223u;
        uint32_t u = rng % 256u;
        uint32_t len = 1u + ((rng >> 8) % 32u);
        if (u + len > 256u) len = 256u - u;
        uint64_t a = base + ((uint64_t)u << TEXHEAP_UNIT_SHIFT);
        uint64_t sz = (uint64_t)len << TEXHEAP_UNIT_SHIFT;
        if (rng & (1u << 16)) {
            uint64_t s = __atomic_add_fetch(&g_stress_serial, 1, __ATOMIC_RELAXED);
            texheap_hooks_on_free(ctrl, a, sz, s);
        } else {
            texheap_hooks_on_alloc(ctrl, a, sz);
        }
    }
    __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
    return NULL;
}

static uint64_t stress_discard_fn(uint64_t addr, uint64_t size, int is_2m, TexHeapDiscardCtx *dctx,
                                  int *range_done, void *user) {
    (void)is_2m;
    (void)user;
    uint64_t d = 0;
    for (uint64_t a = addr; a < addr + size; a += TEXHEAP_UNIT_SIZE) {
        if (texheap_hooks_discard_ok(a, dctx)) d += TEXHEAP_UNIT_SIZE;
    }
    *range_done = 1;
    return d;
}

static void test_concurrent_stress(void) {
    texheap_hooks_reset();
    g_stop = 0;
    g_stress_serial = 0;
    texheap_hooks_on_init(0x10000000ull, 0x80000000ull, 16ull << 20);
    pthread_t th;
    CHECK(pthread_create(&th, NULL, stress_mutator, NULL) == 0);
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        uint64_t done = __atomic_load_n(&g_stress_serial, __ATOMIC_RELAXED);
        (void)texheap_hooks_consume(done > 4 ? done - 4 : 0, 4ull << 20, stress_discard_fn, NULL);
    }
    pthread_join(th, NULL);
    TexHeapHookStats st;
    texheap_hooks_stats(&st);
    CHECK(st.allocs > 0 && st.frees > 0);
}

int main(void) {
    test_basic_and_serial_gating();
    test_partial_boundary_alignment();
    test_concurrent_alloc_gen_bump_skips_discard();
    test_top_down_2m_preference();
    test_concurrent_stress();
    puts("ok");
    return 0;
}
