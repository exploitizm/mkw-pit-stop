// PS5: memcmp for the whole title, RADV included (MKW_PS5_MEMCMP). Why: the eboot imported the console's, which takes
// 16 ns for 16 equal bytes and 467 ns for 4 KiB (21/12/2026; the idea is PS5_Mariachii's, docs/project/research.md),
// and every draw's state and descriptor checks go through it. The final link wraps the name (ld --wrap=memcmp:
// tools/ps5/build_game.py and prepare_ps5.py), so every call lands here and the console's stays reachable for the A/B.
#include "platform.h"

#include <string.h>

#include "memcmp_avx2.h"

int __real_memcmp(const void *a, const void *b, size_t n);

static int fast_on;   // the mode of the moment: written by the perf tick, read by every call

__attribute__((used)) int __wrap_memcmp(const void *a, const void *b, size_t n) {
    return __atomic_load_n(&fast_on, __ATOMIC_RELAXED) ? memcmp_avx2(a, b, n) : __real_memcmp(a, b, n);
}

int plat_memcmp_mode(int on) {
    __atomic_store_n(&fast_on, on ? 1 : 0, __ATOMIC_RELAXED);
    return on ? 1 : 0;
}

// The compiler may not assume the buffers unchanged: it ran the AVX2 one once for all the rounds (21/12/2026)
static inline void hide(const void *x, const void *y) { __asm__ volatile("" : : "r"(x), "r"(y) : "memory"); }

// The two side by side on equal bytes (the usual case), about 1 ms in all
void plat_memcmp_probe(void (*emit)(const char *line)) {
    static const unsigned sizes[] = {16, 32, 64, 256, 4096, 65536};
    static uint8_t x[65536], y[65536];
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        unsigned n = sizes[i], rounds = n > 4096 ? 8 : n > 256 ? 64 : 1024;
        volatile int sink = 0;
        uint64_t t0 = plat_now_ns();
        for (unsigned r = 0; r < rounds; r++) hide(x, y), sink += __real_memcmp(x, y, n);
        uint64_t t1 = plat_now_ns();
        for (unsigned r = 0; r < rounds; r++) hide(x, y), sink += memcmp_avx2(x, y, n);
        uint64_t t2 = plat_now_ns();
        char line[128];
        snprintf(line, sizeof line, "memcmp: %u equal bytes: console %.1f ns, AVX2 %.1f ns", n,
                 (double)(t1 - t0) / rounds, (double)(t2 - t1) / rounds);
        emit(line);
    }
}
