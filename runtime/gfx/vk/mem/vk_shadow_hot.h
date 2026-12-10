// MKW_SHADOW_HOT's per-pool rule (vk_mem_shadow.c shadow_query_pools), pure, so tests/runtime/test_shadow_hot.py checks
// it as the runtime compiles it.
//
// Hot pools (MKW_SHADOW_HOT, default 1): a query protects the written pages again, so the CPU's next write faults and
// the next query finds and protects the page once more. A pool written in at least 4 of its last 8 syncs is queried
// without protecting ("peeks") for its next SHADOW_HOT_SYNCS syncs: its written pages are copied at every sync. Then
// one normal query protects them again (the probe) and the history decides anew from nothing, so a pool written at
// every sync pays 4 protecting syncs in every 36.
//
// MKW_SHADOW_HOT_KEEP (default 0, on in the PS5 profile; "ab"): a probe that finds the pool written again makes it hot
// at once, so such a pool pays 1 protecting sync in every 33. Why: T-060 (10/12/2026, 1.9.0, 2P): the game's 32 MiB
// CPU-uncached per-frame ring (0x248616c000) took all 140,000 re-arms of its range from the shadow sync, and every
// re-arm made the game fault on each ring page it wrote next: 38 write-watch faults a frame against 3 in 1P, 1.66 ms a
// frame of fault unprotects. A probe that finds nothing written cools the pool exactly as before; what a sync copies is
// unchanged either way (a peek reports every unprotected page written).
#ifndef VK_SHADOW_HOT_H
#define VK_SHADOW_HOT_H

#include <stdint.h>

#define SHADOW_HOT_SYNCS 32

// 1 when the pool's next query peeks (left: its shot, syncs left without protecting).
static inline int shadow_hot_peeks(uint8_t left, int hot_on) { return hot_on && left; }

// After a sync's query of the pool: peeked (shadow_hot_peeks was 1), found (the query found CPU writes); hist, left and
// probe are the pool's shist, shot and sprobe (1: the next normal query is the probe after a hot window).
static inline void shadow_hot_after(uint8_t *hist, uint8_t *left, uint8_t *probe, int peeked, int found, int hot_on,
                                    int keep) {
    if (peeked) {
        if (--*left == 0) *probe = 1;
        return;
    }
    int was_probe = *probe;
    *probe = 0;
    if (keep && hot_on && was_probe && found) {
        *left = SHADOW_HOT_SYNCS, *hist = 0;
        return;
    }
    *hist = (uint8_t)(*hist << 1 | (found ? 1 : 0));
    if (hot_on && __builtin_popcount(*hist) >= 4) *left = SHADOW_HOT_SYNCS, *hist = 0;
}

#endif
