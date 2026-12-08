// Built by test_sparse_defer.py with runtime/gfx/vk/tex/vk_sparse_defer.h and vk_sparse_stale.h: a model of vk_sparse.c's
// bind_page (MKW_SPARSE_STALE's claim, MKW_SPARSE_UNBIND_DEFER's queue and cancellation) and of vk_sparse_order's calls
// (the binds' call, then the due unbinds in one of their own), with the "GPU" mapping of every block tracked apart from
// bound[]. Prints ok, or the failed check and exits 1. With THREADS defined, four threads drive it under one lock (TSan).
// BROKEN_NOHOLD / BROKEN_NOCANCEL build negative controls that must fail.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vk_sparse_defer.h"
#include "vk_sparse_stale.h"

#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            printf("FAILED line %d: %s\n", __LINE__, #c);                \
            exit(1);                                                     \
        }                                                                \
    } while (0)

enum { LAYERS = 24, BLK = 64, NB = LAYERS * BLK, RING = 5, NSLOT = RING * BLK + 256 };
typedef struct Slot { SparseOwner own; int refs, freed, dying; } Slot;

typedef struct {
    Slot *slots;              // the image's slot pool (heap: ASan sees a use after the image's destroy)
    Slot *bound[NB];          // what vk_sparse.c's bound[] names
    Slot *gpu[NB];            // what the GPU's page tables map (set by a call)
    uint8_t dirty[NB];
    uint32_t dl[NB], ndl;
    SparseDefer dfr;
    uint64_t live, since;     // vk_sparse.c's dfr_live, dfr_since (one image here)
    uint32_t gen;
    int defer_on;
    // what the calls did
    int calls, unbind_calls, mixed_with_deferred, live_unbinds, cancels, stale;
} Img;

static uint64_t frame;

static void mark_dirty(Img *m, uint32_t i) {
    if (m->dirty[i]) return;
    m->dirty[i] = 1;
    m->dl[m->ndl++] = i;
}
static void slot_unref(Slot *s) {
    CHECK(s->refs > 0);
    if (!--s->refs) s->dying = 1;   // reaped after the next call (behind the next submission)
}

// bind_page's loop for one block (vk_sparse.c)
static void bind(Img *m, uint32_t i, Slot *want, uint32_t gen) {
    if (want == m->bound[i]) return;
    if (want) {
#ifndef BROKEN_NOCANCEL
        Slot *held = sd_cancel(&m->dfr, i);
#else
        Slot *held = NULL;   // negative control: the queued unbind is not cancelled
#endif
        if (held) slot_unref(held), m->live--, m->cancels++;
        want->refs++, want->dying = 0, want->freed = 0;   // (a freed slot named again: slot_get makes a new one)
    }
    if (m->bound[i]) slot_unref(m->bound[i]);
    m->bound[i] = want;
    mark_dirty(m, i);
    uint32_t old;
    if (want && sparse_stale_claim(&want->own, 1, i, gen, &old) && old < NB && m->bound[old] == want) {
        m->bound[old] = NULL;
        m->stale++;
        if (m->defer_on && !m->dirty[old] && sd_push(&m->dfr, NB, old, want)) {
            if (!m->live++) m->since = frame;
#ifdef BROKEN_NOHOLD
            want->refs--;   // negative control: the queue holds no reference on the slot the GPU still maps
#endif
        } else {
            slot_unref(want);
            mark_dirty(m, old);
        }
    }
}

// One vkQueueBindSparse: every dirty block's GPU mapping becomes what bound[] names. deferred: the blocks the queue
// just handed over (an unbind-only call must hold nothing else).
static void issue(Img *m, const uint8_t *deferred) {
    if (!m->ndl) return;
    int binds = 0, unbinds = 0, def = 0;
    for (uint32_t k = 0; k < m->ndl; k++) {
        uint32_t i = m->dl[k];
        if (m->bound[i]) binds++;
        else unbinds++;
        if (deferred && deferred[i]) def++;
        m->gpu[i] = m->bound[i];
        m->dirty[i] = 0;
    }
    m->ndl = 0;
    m->calls++;
    if (def) {
        m->unbind_calls++;
        if (binds) m->mixed_with_deferred++;
    }
    (void)unbinds;
    for (int s = 0; s < NSLOT; s++)   // the reap behind the call's submission
        if (m->slots[s].dying && !m->slots[s].refs) m->slots[s].freed = 1, m->slots[s].dying = 0;
}

static uint8_t drained[NB];
static void flush_cb(void *ctx, uint32_t blk, void *slot) {
    Img *m = ctx;
    if (!m->bound[blk]) mark_dirty(m, blk);
    drained[blk] = 1;
    slot_unref(slot);
}
static void unref_cb(void *ctx, uint32_t blk, void *slot) {
    (void)ctx, (void)blk;
    slot_unref(slot);
}

// vk_sparse_order: the binds' call, then the due unbinds in a call of their own. Returns 1 when unbinds went out.
static int order(Img *m, uint64_t cap, uint64_t every, int relief) {
    issue(m, NULL);
    if (!sd_due(m->live, cap, frame, m->since, every, m->defer_on, relief)) return 0;
    memset(drained, 0, sizeof drained);
    uint32_t n = sd_drain(&m->dfr, flush_cb, m);
    CHECK(n == m->live);
    m->live = 0;
    issue(m, drained);
    return 1;
}

// After a call: a block bound is mapped there by the GPU, no GPU mapping names freed memory, and every slot's refs are
// the blocks naming it plus the queue's references.
static void check(Img *m) {
    static int refs[NSLOT];
    memset(refs, 0, sizeof refs);
    for (int i = 0; i < NB; i++) {
        if (m->bound[i] && !m->dirty[i]) CHECK(m->gpu[i] == m->bound[i]);
        if (m->gpu[i]) CHECK(!m->gpu[i]->freed);
        if (m->bound[i]) refs[m->bound[i] - m->slots]++;
        if (m->dfr.held && m->dfr.held[i]) {
            refs[(Slot *)m->dfr.held[i] - m->slots]++;
            CHECK(!m->bound[i] && m->gpu[i] == m->dfr.held[i]);   // queued: unbound for us, still mapped
        }
    }
    for (int s = 0; s < NSLOT; s++) CHECK(m->slots[s].refs == refs[s]);
    CHECK(m->live == m->dfr.live);
}

static Img *img_new(int defer_on) {
    Img *m = calloc(1, sizeof *m);
    m->slots = calloc(NSLOT, sizeof *m->slots);
    m->defer_on = defer_on;
    return m;
}
static void img_destroy(Img *m) {
    for (int i = 0; i < NB; i++)
        if (m->bound[i]) slot_unref(m->bound[i]);
    m->live -= m->dfr.live;
    sd_free(&m->dfr, unref_cb, NULL);
    CHECK(m->live == 0 && !m->dfr.held && !m->dfr.list);
    for (int s = 0; s < NSLOT; s++) CHECK(m->slots[s].refs == 0);
    free(m->slots);
    free(m);
}

// Virtual layer v mapped whole onto ring entry r (one bulk request, as the terrain arrays' MapVirtual).
static void map_layer(Img *m, uint32_t v, uint32_t r) {
    if (!++m->gen) ++m->gen;
    for (uint32_t b = 0; b < BLK; b++) bind(m, v * BLK + b, &m->slots[r * BLK + b], m->gen);
}

static int bound_layers(Img *m, int gpu) {
    int n = 0;
    for (int v = 0; v < LAYERS; v++) n += (gpu ? m->gpu[v * BLK] : m->bound[v * BLK]) != NULL;
    return n;
}

static void scenarios(void) {
    // 1. Stale unbinds queued across several bulk requests, none in a binds' call; due by frames: one unbind-only call.
    Img *m = img_new(1);
    for (uint32_t v = 0; v < 12; v++) {
        map_layer(m, v, v % RING);
        frame += 30;
        CHECK(!order(m, 1u << 20, 1000, 0));
        check(m);
    }
    CHECK(m->stale == 7 * BLK && m->live == 7 * BLK && m->unbind_calls == 0);
    CHECK(bound_layers(m, 0) == RING && bound_layers(m, 1) == 12);   // old copies still mapped, not named
    frame += 1000;
    CHECK(order(m, 1u << 20, 1000, 0));
    check(m);
    CHECK(m->unbind_calls == 1 && m->mixed_with_deferred == 0 && m->live == 0 && bound_layers(m, 1) == RING);

    // 2. A queued block bound again before its unbind: cancelled, never unbound while live.
    map_layer(m, 12, 12 % RING);   // layer 7 goes stale (ring entry 2)
    CHECK(m->live == BLK);
    map_layer(m, 7, 3);            // layer 7 comes back on another entry; layer 8 (entry 3) goes stale
    CHECK(m->cancels == BLK && m->live == BLK);
    frame += 1000;
    CHECK(order(m, 1u << 20, 1000, 0));
    check(m);
    for (uint32_t b = 0; b < BLK; b++) CHECK(m->gpu[7 * BLK + b] == &m->slots[3 * BLK + b]);
    CHECK(m->mixed_with_deferred == 0);

    // 3. Destroyed with unbinds queued: every reference dropped, nothing leaks (LeakSanitizer).
    map_layer(m, 13, 13 % RING), map_layer(m, 14, 14 % RING);
    CHECK(m->live == 2 * BLK);
    img_destroy(m);

    // 4. Due by the cap and by page tables short: an unbind-only call each, the queue empty after.
    m = img_new(1);
    for (uint32_t v = 0; v < RING; v++) map_layer(m, v, v);
    order(m, 1u << 20, 1u << 30, 0);
    map_layer(m, 5, 0);
    CHECK(!order(m, 2 * BLK, 1u << 30, 0));   // 1 layer queued, cap 2
    map_layer(m, 6, 1);
    CHECK(order(m, 2 * BLK, 1u << 30, 0) && m->live == 0);
    check(m);
    map_layer(m, 7, 2);
    CHECK(order(m, 1u << 20, 1u << 30, 1) && m->live == 0);
    check(m);
    CHECK(m->unbind_calls == 2 && m->mixed_with_deferred == 0);

    // 5. "ab": the switch going off with unbinds queued hands them over at the next call.
    map_layer(m, 8, 3);
    CHECK(m->live == BLK);
    m->defer_on = 0;
    CHECK(order(m, 1u << 20, 1u << 30, 0) && m->live == 0);
    check(m);
    map_layer(m, 9, 4);   // off: unbound in the binds' own call, as without the switch
    CHECK(m->live == 0 && m->dfr.live == 0);
    order(m, 1u << 20, 1u << 30, 0);
    check(m);
    CHECK(bound_layers(m, 1) == RING);
    img_destroy(m);

    // 6. A stale block whose own bind is still pending goes in that call (not queued).
    m = img_new(1);
    if (!++m->gen) ++m->gen;
    uint32_t g1 = m->gen;
    bind(m, 0, &m->slots[0], g1);
    if (!++m->gen) ++m->gen;
    bind(m, BLK, &m->slots[0], m->gen);   // same slot, later bulk request: block 0 stale, its bind not issued yet
    CHECK(m->live == 0 && m->dirty[0]);
    order(m, 1u << 20, 1u << 30, 0);
    check(m);
    CHECK(m->gpu[0] == NULL && m->gpu[BLK] == &m->slots[0]);
    img_destroy(m);
}

// Random requests: bulk layers onto random ring entries, single pages, the switch flipping, frames passing; the
// invariants after every call.
static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) {
    rng ^= rng >> 12, rng ^= rng << 25, rng ^= rng >> 27;
    return (uint32_t)((rng * 2685821657736338717ull) >> 32);
}
static void step(Img *m) {
    uint32_t r = rnd() % 100;
    if (r < 40) map_layer(m, rnd() % LAYERS, rnd() % RING);
    else if (r < 60) bind(m, rnd() % NB, (rnd() & 3) ? &m->slots[rnd() % NSLOT] : NULL, 0);
    else if (r < 63) m->defer_on = !m->defer_on;
    frame += rnd() % 40;
    order(m, 1 + rnd() % (4 * BLK), 1 + rnd() % 400, rnd() % 50 == 0);
    check(m);
    CHECK(m->mixed_with_deferred == 0);
}

#ifdef THREADS
static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
static Img *shared;
static void *worker(void *arg) {
    (void)arg;
    for (int k = 0; k < 3000; k++) {
        pthread_mutex_lock(&mx);
        step(shared);
        pthread_mutex_unlock(&mx);
    }
    return NULL;
}
#endif

int main(void) {
    scenarios();
    Img *m = img_new(1);
    for (int k = 0; k < 20000; k++) step(m);
    int calls = m->unbind_calls, cancels = m->cancels;
    img_destroy(m);
    CHECK(calls > 0 && cancels > 0);
#ifdef THREADS
    shared = img_new(1);
    pthread_t t[4];
    for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, worker, NULL);
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    img_destroy(shared);
#endif
    printf("ok (%d unbind-only calls, %d cancels in the random run)\n", calls, cancels);
    return 0;
}
