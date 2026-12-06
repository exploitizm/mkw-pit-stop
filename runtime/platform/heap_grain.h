// MKW_HEAP_GRAIN's policy (ps5_sys.c plat_heap_guard): how much direct memory the PS5 title heap maps at a time, from
// the largest free area of direct memory. Pure, so the host test (tests/ps5/test_ps5_heap_grain.py) checks it as built.
//
// The SDK's title heap is dlmalloc mspaces whose every new segment is one contiguous sceKernelAllocateDirectMemory of
// DEFAULT_GRANULARITY, 16 MiB (PS5_PayloadSDK 611893fc, platform/src/dlmalloc/mspace.c), and a refusal is not retried
// smaller: __wrap_malloc falls back to libc's private heap, which was full too. wave1-ctl (T-008, 06/12/2026) ended in
// radv_CmdBindVertexBuffers2 writing through a NULL STACK_ARRAY malloc with 852 MiB of direct memory free and the
// largest area 6 MiB. The granularity is dlmalloc's global mparams, settable at run time (mspace_mallopt M_GRANULARITY,
// a power of two of at least its 64 KiB page), so the heap can grow in pieces that still fit.
#ifndef MKW_HEAP_GRAIN_H
#define MKW_HEAP_GRAIN_H

#include <stdint.h>

#define HEAP_GRAIN_MAX (16ull << 20)   // the SDK's DEFAULT_GRANULARITY: what the heap does while memory is whole
#define HEAP_GRAIN_MIN (1ull << 20)    // T-004 m1pt0's largest_min was 2 MiB; a grow still needs one such piece
// The SDK refuses a map past HEAP_MAX_SEGMENTS (1024) segments, each of them one map: the heap mapped 640-1,025 MiB
// in the T-003..T-008 runs (40-64 segments of 16 MiB). Near the cap, smaller pieces would spend what is left of it.
#define HEAP_GRAIN_SEG_CAP 896u

static inline uint64_t heap_grain_pow2_floor(uint64_t v) { return v ? 1ull << (63 - __builtin_clzll(v)) : 0; }

// The granularity for the next grows, given the current one, the largest free area of direct memory and the heap's
// segment count. A quarter of the largest area at most, so a grow never takes the area a GPU block or the next grow
// needs; down at once (largest under 4x the grain), back up one step at a time only when the largest area is 16x the
// grain again (the same 64 / 128 MiB edges for 16 MiB), so a largest area hovering at an edge does not flip it.
static inline uint64_t heap_grain_next(uint64_t cur, uint64_t largest, unsigned segments) {
    if (cur < HEAP_GRAIN_MIN || cur > HEAP_GRAIN_MAX || (cur & (cur - 1))) cur = HEAP_GRAIN_MAX;
    uint64_t want = heap_grain_pow2_floor(largest / 4);
    if (want < HEAP_GRAIN_MIN) want = HEAP_GRAIN_MIN;
    if (want > HEAP_GRAIN_MAX) want = HEAP_GRAIN_MAX;
    if (want < cur) return segments >= HEAP_GRAIN_SEG_CAP ? cur : want;
    if (want > cur && largest >= cur * 16) return cur * 2;
    return cur;
}

#endif
