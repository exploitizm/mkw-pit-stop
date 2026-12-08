// MKW_SPARSE_UNBIND_DEFER: the stale blocks MKW_SPARSE_STALE unbinds (vk_sparse_stale.h), queued per image and unbound
// later in a vkQueueBindSparse call of their own (vk_sparse.c).
//
// Why: T-029 (08/12/2026, 2-rally knockout): 59 of the 61 parts' vkQueueSubmit2 of 15 ms or more (sync_subq, 21 % of the
// 1 % low frames) came ~45 ms after a sparse bind call of one shape: a terrain layer's 1,344 blocks bound and the 1,344
// blocks of the layer copy it replaced unbound, in the same call (55 of 66 such calls were followed by one). The console
// holds the GPU's work in a long sceAgcSuspendPoint after RADV replaces live GPU mappings (MAP_FIXED). Unbinding the old
// copy later, in its own call, tells which half the console waits for, and batching the unbinds of several layers into
// one call makes one wait out of several. The old copy is not sampled any more (the game samples a layer only while it
// holds its ring entry), so the delay shows nothing; it keeps its page-table units a while longer.
// T-030 (console A/B, same knockout, AB=60): the new layer's binds alone still bring the long wait (25 of 25 in the
// B blocks followed a bind-only call), so any in-place remap does; batching the unbinds (~7 layers a call at the
// default cap) cut parts' submits of 15 ms or more by 34 % (35 -> 25 per block time) and frames with sync_subq of
// 10 ms or more by 18 %, lows within noise (1 % 47.2 / 46.9, 0.1 % 31.9 / 32.8), 0 blocks bound again before their
// unbind, 0 out-of-memory reliefs. Off by default until a second A/B.
//
// The queue holds a reference on the slot each queued block is still mapped to (held[]), so the slot's memory is not
// freed while the GPU's page tables still point at it; the reference goes when the block is unbound (drained) or bound
// again (cancelled). Pure functions over caller-locked state (sp_lock in vk_sparse.c); slots are opaque pointers to
// objects at least 2-byte aligned (compaction tags their low bit). Built alone by tests/runtime/test_sparse_defer.py.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct {
    void **held;      // per block of the image (allocated at the first push): the slot reference the queue holds
    uint32_t *list;   // queued block indices in queue order; entries whose held[] went NULL are dead (cancelled)
    uint32_t n, cap;  // entries in list (live and dead), its size
    uint32_t live;    // blocks queued now (held[] set)
} SparseDefer;

// Drops dead entries and duplicates (a block cancelled and queued again appears twice); keeps queue order.
static inline void sd_compact(SparseDefer *d) {
    uint32_t k = 0;
    for (uint32_t j = 0; j < d->n; j++) {
        uint32_t i = d->list[j];
        uintptr_t h = (uintptr_t)d->held[i];
        if (!h || (h & 1)) continue;   // dead, or this block already kept
        d->held[i] = (void *)(h | 1);
        d->list[k++] = i;
    }
    for (uint32_t j = 0; j < k; j++) d->held[d->list[j]] = (void *)((uintptr_t)d->held[d->list[j]] & ~(uintptr_t)1);
    d->n = k;
}

// Queues block i (of nblocks) still mapped to slot, taking over the caller's reference. Returns 0 when it cannot (no
// memory, already queued, slot NULL or odd): the caller then unbinds now, as without the switch.
static inline int sd_push(SparseDefer *d, size_t nblocks, uint32_t i, void *slot) {
    if (!slot || ((uintptr_t)slot & 1) || i >= nblocks) return 0;
    if (!d->held && !(d->held = (void **)calloc(nblocks, sizeof *d->held))) return 0;
    if (d->held[i]) return 0;
    if (d->n == d->cap) {
        if (d->live < d->n / 2) sd_compact(d);
        if (d->n == d->cap) {
            uint32_t nc = d->cap ? d->cap * 2 : 256;
            uint32_t *nl = (uint32_t *)realloc(d->list, sizeof *nl * nc);
            if (!nl) return 0;
            d->list = nl, d->cap = nc;
        }
    }
    d->list[d->n++] = i;
    d->held[i] = slot;
    d->live++;
    return 1;
}

// Block i is being bound again: its queued unbind is cancelled. Returns the slot reference the queue held (the caller
// drops it), NULL when the block was not queued.
static inline void *sd_cancel(SparseDefer *d, uint32_t i) {
    if (!d->held || !d->held[i]) return NULL;
    void *s = d->held[i];
    d->held[i] = NULL;
    d->live--;
    return s;
}

// Hands each queued block to fn(ctx, block, slot) once, in queue order (fn unbinds it and drops the reference), and
// empties the queue. Returns the blocks handed over.
static inline uint32_t sd_drain(SparseDefer *d, void (*fn)(void *ctx, uint32_t blk, void *slot), void *ctx) {
    uint32_t out = 0;
    for (uint32_t j = 0; j < d->n; j++) {
        uint32_t i = d->list[j];
        void *s = d->held ? d->held[i] : NULL;
        if (!s) continue;
        d->held[i] = NULL;
        fn(ctx, i, s);
        out++;
    }
    d->n = d->live = 0;
    return out;
}

// The image goes away: every reference the queue holds is handed to unref, and the queue's memory freed.
static inline void sd_free(SparseDefer *d, void (*unref)(void *ctx, uint32_t blk, void *slot), void *ctx) {
    sd_drain(d, unref, ctx);
    free(d->held), free(d->list);
    *d = (SparseDefer){0};
}

// Whether the queued unbinds go out now: live blocks queued in all images, since_frame the frame the oldest went in.
// on: the switch for the current block of an "ab" run (off with blocks queued: hand them all over); relief: page-table
// units short (vk_sparse.c); cap: blocks; every: frames.
static inline int sd_due(uint64_t live, uint64_t cap, uint64_t now_frame, uint64_t since_frame, uint64_t every, int on,
                         int relief) {
    if (!live) return 0;
    if (!on || relief || live >= cap) return 1;
    return now_frame >= since_frame && now_frame - since_frame >= every;
}
