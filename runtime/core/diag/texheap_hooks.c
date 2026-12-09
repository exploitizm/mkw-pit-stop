// Event-driven texture-heap free/alloc tracking (MKW_TEXHEAP_HOOKS, game 1.0.0/1.8.0/1.9.0).
//
// State encoding per 64 KiB unit in unit_state[u]:
//   bit 0 (UNIT_FREE):      1 while the unit is free and eligible/discarded; 0 when live/allocated.
//   bit 1 (UNIT_DISCARDED): 1 after the governor has processed this free epoch so it is not re-scanned.
//   bits 2..31:             30-bit generation counter incremented atomically on every alloc overlapping u.
//
// Ordering:
//   - on_free:  stores unit_serial[u] (relaxed), CAS-sets UNIT_FREE (clears UNIT_DISCARDED, release),
//               then sets pending_bm bit (seq_cst).
//   - on_alloc: CAS-increments generation and clears UNIT_FREE | UNIT_DISCARDED (release).
//   - consume:  reads pending_bm top-down; checks (state & 3) == UNIT_FREE && serial <= gpu_done;
//               re-verifies under platform unit_lock via texheap_hooks_discard_ok(); marks UNIT_DISCARDED
//               via CAS matching the exact observed generation so a concurrent alloc is never overwritten.
#include <string.h>

#include "texheap_hooks.h"

#define UNIT_FREE      1u
#define UNIT_DISCARDED 2u
#define UNIT_FLAGS     3u
#define UNIT_GEN_STEP  4u

#define BM_WORDS (TEXHEAP_MAX_UNITS / 64u)

static uint64_t g_ctrl;
static uint64_t g_heap_start;
static uint64_t g_heap_size;
static uint32_t g_unit_count;

static uint32_t g_unit_state[TEXHEAP_MAX_UNITS];
static uint64_t g_unit_serial[TEXHEAP_MAX_UNITS];
static uint64_t g_pending_bm[BM_WORDS];

static uint64_t g_inits;
static uint64_t g_allocs;
static uint64_t g_frees;
static uint64_t g_free_units;
static uint64_t g_partial_skips;
static uint64_t g_discard_units;
static uint64_t g_discard_bytes;
static uint64_t g_discard_2m_chunks;
static uint64_t g_gen_skips;
static uint64_t g_serial_defers;

void texheap_hooks_reset(void) {
    __atomic_store_n(&g_ctrl, 0, __ATOMIC_RELEASE);
    g_heap_start = 0;
    g_heap_size = 0;
    g_unit_count = 0;
    memset(g_unit_state, 0, sizeof g_unit_state);
    memset(g_unit_serial, 0, sizeof g_unit_serial);
    memset(g_pending_bm, 0, sizeof g_pending_bm);
    g_inits = g_allocs = g_frees = g_free_units = g_partial_skips = 0;
    g_discard_units = g_discard_bytes = g_discard_2m_chunks = 0;
    g_gen_skips = g_serial_defers = 0;
}

int texheap_hooks_ready(void) {
    return __atomic_load_n(&g_ctrl, __ATOMIC_ACQUIRE) != 0 && g_unit_count > 0;
}

uint64_t texheap_hooks_ctrl(void) {
    return __atomic_load_n(&g_ctrl, __ATOMIC_ACQUIRE);
}

void texheap_hooks_on_init(uint64_t ctrl, uint64_t heap_start, uint64_t heap_size) {
    if (!ctrl || !heap_start || heap_size < TEXHEAP_UNIT_SIZE) return;
    // Align managed window inward to 64 KiB boundaries.
    uint64_t lo = (heap_start + TEXHEAP_UNIT_SIZE - 1u) & ~(TEXHEAP_UNIT_SIZE - 1u);
    uint64_t hi = (heap_start + heap_size) & ~(TEXHEAP_UNIT_SIZE - 1u);
    if (lo >= hi) return;
    uint64_t units = (hi - lo) >> TEXHEAP_UNIT_SHIFT;
    if (units > TEXHEAP_MAX_UNITS) units = TEXHEAP_MAX_UNITS;

    // Publish bounds before releasing g_ctrl so readers observing g_ctrl != 0 see valid bounds.
    __atomic_store_n(&g_ctrl, 0, __ATOMIC_RELEASE);
    g_heap_start = lo;
    g_heap_size = units << TEXHEAP_UNIT_SHIFT;
    g_unit_count = (uint32_t)units;
    memset(g_unit_state, 0, (size_t)units * sizeof(g_unit_state[0]));
    memset(g_unit_serial, 0, (size_t)units * sizeof(g_unit_serial[0]));
    memset(g_pending_bm, 0, (size_t)((units + 63u) / 64u) * sizeof(g_pending_bm[0]));
    __atomic_fetch_add(&g_inits, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ctrl, ctrl, __ATOMIC_RELEASE);
}

void texheap_hooks_on_alloc(uint64_t ctrl, uint64_t start, uint64_t size) {
    uint64_t expected = __atomic_load_n(&g_ctrl, __ATOMIC_ACQUIRE);
    if (!expected || ctrl != expected || !size) return;

    uint64_t hlo = g_heap_start;
    uint64_t hhi = hlo + g_heap_size;
    uint64_t end = start + size;
    if (end <= hlo || start >= hhi || end < start) return;

    uint64_t clo = start > hlo ? start : hlo;
    uint64_t chi = end < hhi ? end : hhi;
    uint32_t u_lo = (uint32_t)((clo - hlo) >> TEXHEAP_UNIT_SHIFT);
    uint32_t u_hi = (uint32_t)((chi - 1u - hlo) >> TEXHEAP_UNIT_SHIFT);
    if (u_hi >= g_unit_count) u_hi = g_unit_count - 1u;

    for (uint32_t u = u_lo; u <= u_hi; u++) {
        uint32_t s = __atomic_load_n(&g_unit_state[u], __ATOMIC_RELAXED);
        for (;;) {
            uint32_t next = (s & ~UNIT_FLAGS) + UNIT_GEN_STEP;
            if (__atomic_compare_exchange_n(&g_unit_state[u], &s, next, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
                break;
        }
    }
    __atomic_fetch_add(&g_allocs, 1, __ATOMIC_RELAXED);
}

void texheap_hooks_on_free(uint64_t ctrl, uint64_t start, uint64_t size, uint64_t gpu_submit_serial) {
    uint64_t expected = __atomic_load_n(&g_ctrl, __ATOMIC_ACQUIRE);
    if (!expected || ctrl != expected || !size) return;

    uint64_t hlo = g_heap_start;
    uint64_t hhi = hlo + g_heap_size;
    uint64_t end = start + size;
    if (end <= hlo || start >= hhi || end < start) return;

    // Only whole inner 64 KiB units strictly within the compactible region are eligible.
    uint64_t clo = start > hlo ? start : hlo;
    uint64_t chi = end < hhi ? end : hhi;
    uint64_t alo = (clo + TEXHEAP_UNIT_SIZE - 1u) & ~(TEXHEAP_UNIT_SIZE - 1u);
    uint64_t ahi = chi & ~(TEXHEAP_UNIT_SIZE - 1u);

    __atomic_fetch_add(&g_frees, 1, __ATOMIC_RELAXED);
    if (alo >= ahi) {
        __atomic_fetch_add(&g_partial_skips, 1, __ATOMIC_RELAXED);
        return;
    }

    uint32_t u_lo = (uint32_t)((alo - hlo) >> TEXHEAP_UNIT_SHIFT);
    uint32_t u_hi = (uint32_t)((ahi - hlo) >> TEXHEAP_UNIT_SHIFT);
    if (u_hi > g_unit_count) u_hi = g_unit_count;

    uint32_t u = u_lo;
    while (u < u_hi) {
        uint32_t w = u >> 6;
        uint64_t mask = 0;
        uint32_t w_end = (w + 1u) << 6;
        if (w_end > u_hi) w_end = u_hi;
        for (; u < w_end; u++) {
            __atomic_store_n(&g_unit_serial[u], gpu_submit_serial, __ATOMIC_RELAXED);
            uint32_t s = __atomic_load_n(&g_unit_state[u], __ATOMIC_RELAXED);
            for (;;) {
                uint32_t next = (s & ~UNIT_FLAGS) | UNIT_FREE;
                if (__atomic_compare_exchange_n(&g_unit_state[u], &s, next, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
                    break;
            }
            mask |= 1ull << (u & 63u);
        }
        __atomic_fetch_or(&g_pending_bm[w], mask, __ATOMIC_SEQ_CST);
    }
    __atomic_fetch_add(&g_free_units, (uint64_t)(u_hi - u_lo), __ATOMIC_RELAXED);
}

static inline int unit_ready(uint32_t u, uint64_t gpu_done_serial, uint32_t *out_state, int *was_serial_defer) {
    uint32_t s = __atomic_load_n(&g_unit_state[u], __ATOMIC_ACQUIRE);
    if ((s & UNIT_FLAGS) != UNIT_FREE) return 0;
    uint64_t ser = __atomic_load_n(&g_unit_serial[u], __ATOMIC_RELAXED);
    if (ser > gpu_done_serial) {
        if (was_serial_defer) *was_serial_defer = 1;
        return 0;
    }
    if (out_state) *out_state = s;
    return 1;
}

int texheap_hooks_discard_ok(uint64_t addr, void *ctx) {
    TexHeapDiscardCtx *dctx = (TexHeapDiscardCtx *)ctx;
    if (!dctx || !texheap_hooks_ready()) return 0;
    if (addr < g_heap_start || addr >= g_heap_start + g_heap_size) return 0;
    uint32_t u = (uint32_t)((addr - g_heap_start) >> TEXHEAP_UNIT_SHIFT);
    if (u >= g_unit_count) return 0;
    uint32_t s = __atomic_load_n(&g_unit_state[u], __ATOMIC_ACQUIRE);
    if ((s & UNIT_FLAGS) != UNIT_FREE) {
        dctx->gen_skips++;
        return 0;
    }
    uint64_t ser = __atomic_load_n(&g_unit_serial[u], __ATOMIC_RELAXED);
    if (ser > dctx->gpu_done_serial) {
        dctx->serial_defers++;
        return 0;
    }
    return 1;
}

// Clear a pending bitmap bit safely using store-load ordering so a concurrent on_free is never lost.
static void clear_pending_bit(uint32_t u) {
    uint32_t w = u >> 6;
    uint64_t bit = 1ull << (u & 63u);
    __atomic_fetch_and(&g_pending_bm[w], ~bit, __ATOMIC_SEQ_CST);
    uint32_t s = __atomic_load_n(&g_unit_state[u], __ATOMIC_SEQ_CST);
    if ((s & UNIT_FLAGS) == UNIT_FREE)
        __atomic_fetch_or(&g_pending_bm[w], bit, __ATOMIC_RELEASE);
}

static void mark_range_discarded(uint32_t u_lo, uint32_t count, const uint32_t *obs_states) {
    for (uint32_t i = 0; i < count; i++) {
        uint32_t u = u_lo + i;
        uint32_t exp = obs_states[i];
        uint32_t want = exp | UNIT_DISCARDED;
        // Only mark discarded if generation did not change; if alloc raced, leave alloc's state intact.
        if (__atomic_compare_exchange_n(&g_unit_state[u], &exp, want, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            clear_pending_bit(u);
    }
}

uint64_t texheap_hooks_consume(uint64_t gpu_done_serial, uint64_t budget_bytes, TexHeapDiscardFn fn, void *user) {
    if (!fn || !texheap_hooks_ready()) return 0;
    uint32_t nunits = g_unit_count;
    uint32_t nwords = (nunits + 63u) >> 6;
    uint64_t total_discarded = 0;
    TexHeapDiscardCtx dctx = {.gpu_done_serial = gpu_done_serial};
    uint64_t serial_defers = 0;
    uint32_t obs[TEXHEAP_CHUNK_UNITS];

    // Pass 1: prefer whole 2 MiB aligned chunks top-down (reduces direct-memory fragmentation).
    uint64_t first_2m = (g_heap_start + (2ull << 20) - 1u) & ~((2ull << 20) - 1u);
    uint64_t last_2m = (g_heap_start + g_heap_size) & ~((2ull << 20) - 1u);
    if (first_2m < last_2m) {
        for (uint64_t addr = last_2m; addr > first_2m; ) {
            if (budget_bytes && total_discarded >= budget_bytes) break;
            addr -= (2ull << 20);
            uint32_t u0 = (uint32_t)((addr - g_heap_start) >> TEXHEAP_UNIT_SHIFT);
            // Quick bitmap check: all 32 bits must be set.
            uint32_t w0 = u0 >> 6;
            uint32_t shift = u0 & 63u;
            uint64_t bm0 = __atomic_load_n(&g_pending_bm[w0], __ATOMIC_ACQUIRE);
            int all_set;
            if (shift <= 32u) {
                all_set = ((bm0 >> shift) & 0xffffffffull) == 0xffffffffull;
            } else {
                uint32_t lo_bits = 64u - shift;
                uint32_t hi_bits = 32u - lo_bits;
                uint64_t bm1 = (w0 + 1u < nwords) ? __atomic_load_n(&g_pending_bm[w0 + 1u], __ATOMIC_ACQUIRE) : 0;
                all_set = ((bm0 >> shift) == ((1ull << lo_bits) - 1u)) &&
                          ((bm1 & ((1ull << hi_bits) - 1u)) == ((1ull << hi_bits) - 1u));
            }
            if (!all_set) continue;

            int ok = 1;
            for (uint32_t i = 0; i < TEXHEAP_CHUNK_UNITS; i++) {
                int sdef = 0;
                if (!unit_ready(u0 + i, gpu_done_serial, &obs[i], &sdef)) {
                    ok = 0;
                    break;
                }
            }
            if (!ok) continue;

            int range_done = 1;
            uint64_t d = fn(addr, TEXHEAP_CHUNK_UNITS * TEXHEAP_UNIT_SIZE, 1, &dctx, &range_done, user);
            if (range_done) mark_range_discarded(u0, TEXHEAP_CHUNK_UNITS, obs);
            if (d > 0) {
                total_discarded += d;
                __atomic_fetch_add(&g_discard_bytes, d, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_discard_units, d >> TEXHEAP_UNIT_SHIFT, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_discard_2m_chunks, 1, __ATOMIC_RELAXED);
            }
        }
    }

    // Pass 2: remaining ready 64 KiB runs top-down (coalesced up to 2 MiB per call).
    for (int32_t w = (int32_t)nwords - 1; w >= 0; w--) {
        if (budget_bytes && total_discarded >= budget_bytes) break;
        uint64_t bm = __atomic_load_n(&g_pending_bm[w], __ATOMIC_ACQUIRE);
        if (!bm) continue;

        uint32_t base_u = (uint32_t)w << 6;
        uint32_t lim = base_u + 64u;
        if (lim > nunits) lim = nunits;

        // Scan bits top-down within this 64-unit word, grouping contiguous ready runs (up to 32 units).
        int32_t u = (int32_t)lim - 1;
        while (u >= (int32_t)base_u) {
            if (budget_bytes && total_discarded >= budget_bytes) break;
            if (!(bm & (1ull << ((uint32_t)u & 63u)))) {
                u--;
                continue;
            }
            int sdef = 0;
            uint32_t st = 0;
            if (!unit_ready((uint32_t)u, gpu_done_serial, &st, &sdef)) {
                if (sdef) serial_defers++;
                else clear_pending_bit((uint32_t)u);
                u--;
                continue;
            }
            // Collect contiguous ready run going downward from u (up to TEXHEAP_CHUNK_UNITS).
            uint32_t run_hi = (uint32_t)u;
            uint32_t run_lo = run_hi;
            uint32_t rev_obs[TEXHEAP_CHUNK_UNITS];
            rev_obs[0] = st;
            uint32_t rlen = 1;
            while (rlen < TEXHEAP_CHUNK_UNITS && run_lo > base_u) {
                uint32_t prev = run_lo - 1u;
                if (!(bm & (1ull << (prev & 63u)))) break;
                int psdef = 0;
                uint32_t pst = 0;
                if (!unit_ready(prev, gpu_done_serial, &pst, &psdef)) {
                    if (psdef) serial_defers++;
                    else clear_pending_bit(prev);
                    break;
                }
                rev_obs[rlen++] = pst;
                run_lo = prev;
            }
            for (uint32_t i = 0; i < rlen; i++) obs[i] = rev_obs[rlen - 1u - i];

            uint64_t addr = g_heap_start + ((uint64_t)run_lo << TEXHEAP_UNIT_SHIFT);
            uint64_t bytes = (uint64_t)rlen << TEXHEAP_UNIT_SHIFT;
            int range_done = 1;
            uint64_t d = fn(addr, bytes, 0, &dctx, &range_done, user);
            if (range_done) mark_range_discarded(run_lo, rlen, obs);
            if (d > 0) {
                total_discarded += d;
                __atomic_fetch_add(&g_discard_bytes, d, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_discard_units, d >> TEXHEAP_UNIT_SHIFT, __ATOMIC_RELAXED);
            }
            u = (int32_t)run_lo - 1;
        }
    }

    if (dctx.gen_skips) __atomic_fetch_add(&g_gen_skips, dctx.gen_skips, __ATOMIC_RELAXED);
    if (dctx.serial_defers + serial_defers)
        __atomic_fetch_add(&g_serial_defers, dctx.serial_defers + serial_defers, __ATOMIC_RELAXED);
    return total_discarded;
}

void texheap_hooks_stats(TexHeapHookStats *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->ctrl_addr = __atomic_load_n(&g_ctrl, __ATOMIC_ACQUIRE);
    out->heap_start = g_heap_start;
    out->heap_size = g_heap_size;
    out->unit_count = g_unit_count;
    out->inits = __atomic_load_n(&g_inits, __ATOMIC_RELAXED);
    out->allocs = __atomic_load_n(&g_allocs, __ATOMIC_RELAXED);
    out->frees = __atomic_load_n(&g_frees, __ATOMIC_RELAXED);
    out->free_units = __atomic_load_n(&g_free_units, __ATOMIC_RELAXED);
    out->partial_skips = __atomic_load_n(&g_partial_skips, __ATOMIC_RELAXED);
    out->discard_units = __atomic_load_n(&g_discard_units, __ATOMIC_RELAXED);
    out->discard_bytes = __atomic_load_n(&g_discard_bytes, __ATOMIC_RELAXED);
    out->discard_2m_chunks = __atomic_load_n(&g_discard_2m_chunks, __ATOMIC_RELAXED);
    out->gen_skips = __atomic_load_n(&g_gen_skips, __ATOMIC_RELAXED);
    out->serial_defers = __atomic_load_n(&g_serial_defers, __ATOMIC_RELAXED);

    uint64_t cur_free = 0;
    if (out->ctrl_addr && out->unit_count) {
        for (uint32_t u = 0; u < out->unit_count; u++) {
            if (__atomic_load_n(&g_unit_state[u], __ATOMIC_RELAXED) & UNIT_FREE) cur_free++;
        }
    }
    out->currently_free_units = cur_free;
}
