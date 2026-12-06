// MKW_HEAP_GRAIN's policy (runtime/platform/heap_grain.h) as the PS5 build compiles it: the title heap's segment size
// against the largest free area of direct memory. Run by test_ps5_heap_grain.py (with ASan and UBSan when available).
#include <assert.h>
#include <stdio.h>

#include "heap_grain.h"

#define MIB (1ull << 20)

int main(void) {
    // Whole memory: the SDK's 16 MiB, whatever the segments.
    assert(heap_grain_next(HEAP_GRAIN_MAX, 1130 * MIB, 40) == 16 * MIB);
    assert(heap_grain_next(HEAP_GRAIN_MAX, 64 * MIB, 40) == 16 * MIB);
    // A bad current value (never set) counts as the SDK's.
    assert(heap_grain_next(0, 1130 * MIB, 40) == 16 * MIB);
    assert(heap_grain_next(3 * MIB, 1130 * MIB, 40) == 16 * MIB);

    // wave1-ctl's last census samples (T-008): largest 30, 18, 12, 6 MiB. Each grow then fits at least four times.
    static const unsigned ctl[] = {1050, 30, 18, 12, 6};
    uint64_t g = HEAP_GRAIN_MAX;
    for (unsigned i = 0; i < sizeof ctl / sizeof ctl[0]; i++) {
        g = heap_grain_next(g, ctl[i] * MIB, 64);
        assert(g >= HEAP_GRAIN_MIN && g <= HEAP_GRAIN_MAX && !(g & (g - 1)));
        assert(ctl[i] * MIB >= 4 * g || g == HEAP_GRAIN_MIN);
    }
    assert(g == 1 * MIB);
    // m1pt0's largest_min (T-004): 2 MiB still leaves a 1 MiB grow room.
    assert(heap_grain_next(g, 2 * MIB, 64) == 1 * MIB);
    assert(heap_grain_next(g, 0, 64) == 1 * MIB);

    // Back up one step at a time, only at 16x: 1 -> 2 at 16 MiB, 2 -> 4 at 32, ..., 8 -> 16 at 128.
    assert(heap_grain_next(1 * MIB, 15 * MIB, 64) == 1 * MIB);
    assert(heap_grain_next(1 * MIB, 16 * MIB, 64) == 2 * MIB);
    assert(heap_grain_next(2 * MIB, 1130 * MIB, 64) == 4 * MIB);
    assert(heap_grain_next(8 * MIB, 127 * MIB, 64) == 8 * MIB);
    assert(heap_grain_next(8 * MIB, 128 * MIB, 64) == 16 * MIB);
    // No flip at an edge: lowered under 64 MiB, the area must reach 128 MiB before 16 MiB again.
    g = heap_grain_next(HEAP_GRAIN_MAX, 63 * MIB, 64);
    assert(g == 8 * MIB);
    for (unsigned mib = 60; mib < 128; mib += 4) assert(heap_grain_next(g, mib * MIB, 64) == 8 * MIB);

    // Near the SDK's 1024-segment cap the grain is not lowered further (smaller pieces would spend the cap).
    assert(heap_grain_next(HEAP_GRAIN_MAX, 6 * MIB, HEAP_GRAIN_SEG_CAP) == 16 * MIB);
    assert(heap_grain_next(4 * MIB, 6 * MIB, HEAP_GRAIN_SEG_CAP) == 4 * MIB);
    assert(heap_grain_next(4 * MIB, 1130 * MIB, HEAP_GRAIN_SEG_CAP) == 8 * MIB);   // raising is always allowed
    puts("heap grain: 16 MiB while memory is whole, a quarter of the largest area under 64 MiB, back up at 16x");
    return 0;
}
