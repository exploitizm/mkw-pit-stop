// Host test of runtime/platform/memcmp_avx2.h against the C library's memcmp: every length to 300 and some long ones,
// every alignment pair that matters, a difference at every position, and buffers that end at an unreadable page (a
// read past n faults). Run by test_ps5_memcmp.py.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "memcmp_avx2.h"

static int sign(int v) { return (v > 0) - (v < 0); }

static uint8_t *guarded(size_t bytes) {   // the returned buffer's end is the start of an unreadable page
    size_t page = (size_t)sysconf(_SC_PAGESIZE), room = (bytes + page - 1) / page * page;
    uint8_t *p = mmap(NULL, room + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED || mprotect(p + room, page, PROT_NONE)) abort();
    return p + room;
}

static unsigned long checks;

static void check(const uint8_t *a, const uint8_t *b, size_t n) {
    int want = sign(memcmp(a, b, n)), got = sign(memcmp_avx2(a, b, n)), back = sign(memcmp_avx2(b, a, n));
    checks++;
    if (got != want || back != -want) {
        fprintf(stderr, "n %zu: got %d and %d, want %d\n", n, got, back, want);
        exit(1);
    }
}

int main(void) {
    enum { MAX = 70000 };
    uint8_t *ea = guarded(MAX + 64), *eb = guarded(MAX + 64);
    srand(1);
    size_t longs[] = {511, 512, 513, 1000, 4095, 4096, 4097, 65537};
    for (size_t k = 0; k < 301 + sizeof longs / sizeof *longs; k++) {
        size_t n = k < 301 ? k : longs[k - 301];
        for (int off = 0; off < 34; off += off < 2 ? 1 : 16) {   // b ends `off` bytes before its page's end
            uint8_t *a = ea - n, *b = eb - n - off;
            for (size_t i = 0; i < n; i++) a[i] = b[i] = (uint8_t)rand();
            check(a, b, n);
            for (size_t at = 0; at < n; at += n > 300 ? 1 + (size_t)rand() % 97 : 1) {
                uint8_t was = b[at];
                b[at] = (uint8_t)(was + 1 + rand() % 255);   // one difference
                check(a, b, n);
                size_t later = at + (size_t)rand() % (n - at);
                uint8_t was2 = a[later];
                a[later] = (uint8_t)~was2;   // and a later one, which must not decide
                check(a, b, n);
                a[later] = was2, b[at] = was;
            }
        }
    }
    printf("memcmp: %lu comparisons agree\n", checks);
    return 0;
}
