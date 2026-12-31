// Model of the PS5's direct memory for runtime/platform/ps5_heap_pieces.c (test_ps5_heap_pieces.py): 128 MiB in a
// memfd, a free map by 64 KiB unit, and a 16 GiB range of addresses reserved with no access, as the SDK's heap has it.
#define _GNU_SOURCE   // memfd_create
#include <ps5platform/heap.h>
#include <ps5platform/kernel.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define UNIT ((size_t)0x10000)
#define MIB ((size_t)1 << 20)
#define UNITS 2048u
#define REFUSED ((void *)-1)

void *__wrap_ps5p_heap_map(size_t bytes);
int __wrap_ps5p_heap_unmap(void *address, size_t bytes);
int plat_heap_pieces_mode(int v);
void plat_heap_pieces_stats(uint64_t out[4]);

static pthread_mutex_t mem_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t used[UNITS];
static int mem_fd, map_fails, allocs_left = -1;
static uint8_t *range;
static size_t range_size = PS5_HEAP_RANGE;
static int real_unmaps;

static unsigned free_units(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < UNITS; i++) n += !used[i];
    return n;
}

int64_t sceKernelGetDirectMemorySize(void) { return (int64_t)(UNITS * UNIT); }
int32_t sceKernelAllocateDirectMemory(int64_t lo, int64_t hi, size_t n, size_t align, int type, int64_t *phys) {
    CHECK(lo == 0 && hi == (int64_t)(UNITS * UNIT) && n && n % UNIT == 0 && align == UNIT && type == 12);
    pthread_mutex_lock(&mem_lock);
    int rc = -1;
    unsigned run = 0, want = (unsigned)(n / UNIT);
    if (allocs_left) {
        if (allocs_left > 0) allocs_left--;
        for (unsigned i = 0; i < UNITS && rc; i++) {
            run = used[i] ? 0 : run + 1;
            if (run != want) continue;
            memset(&used[i + 1 - want], 1, want);
            *phys = (int64_t)((i + 1 - want) * UNIT);
            rc = 0;
        }
    }
    pthread_mutex_unlock(&mem_lock);
    return rc;
}
int32_t sceKernelReleaseDirectMemory(int64_t start, size_t n) {
    pthread_mutex_lock(&mem_lock);
    for (size_t i = (size_t)start / UNIT; i < ((size_t)start + n) / UNIT; i++) {
        CHECK(used[i] == 1);
        used[i] = 0;
    }
    pthread_mutex_unlock(&mem_lock);
    return 0;
}
int32_t sceKernelAvailableDirectMemorySize(int64_t lo, int64_t hi, size_t align, int64_t *phys, size_t *n) {
    (void)lo, (void)hi, (void)align;
    pthread_mutex_lock(&mem_lock);
    unsigned run = 0, best = 0;
    for (unsigned i = 0; i < UNITS; i++) {
        run = used[i] ? 0 : run + 1;
        if (run > best) best = run, *phys = (int64_t)((i + 1 - run) * UNIT);
    }
    pthread_mutex_unlock(&mem_lock);
    *n = best * UNIT;
    return best ? 0 : -1;
}
int32_t sceKernelMapDirectMemory(void **at, size_t n, int prot, int flags, int64_t phys, size_t align) {
    CHECK(prot == 3 && flags == PS5_KERNEL_MAP_FIXED && align == UNIT);
    if (map_fails && !--map_fails) return -1;
    CHECK((uint8_t *)*at >= range + range_size / 2 && (uint8_t *)*at + n <= range + range_size);
    return mmap(*at, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, mem_fd, phys) == *at ? 0 : -1;
}
int32_t sceKernelReserveVirtualRange(void **at, size_t n, int flags, size_t align) {
    CHECK(flags == PS5_KERNEL_MAP_FIXED && align == PS5_KERNEL_PAGE_SIZE);
    return mmap(*at, n, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == *at ? 0 : -1;
}
int32_t sceKernelMunmap(void *at, size_t n) { return munmap(at, n); }

void ps5_heap_stats(struct ps5_heap_stats *st) { *st = (struct ps5_heap_stats){(uintptr_t)range, range_size}; }

// The SDK's own map always refuses here: only what happens after that is under test.
void *__real_ps5p_heap_map(size_t bytes) { return (void)bytes, REFUSED; }
int __real_ps5p_heap_unmap(void *address, size_t bytes) { return (void)address, (void)bytes, real_unmaps++, 0; }

static void fill(uint8_t *p, size_t n, uint32_t seed) {
    for (size_t i = 0; i < n; i += 4096) *(uint32_t *)(void *)(p + i) = seed + (uint32_t)(i >> 12);
}
static int same(uint8_t *p, size_t n, uint32_t seed) {
    for (size_t i = 0; i < n; i += 4096)
        if (*(uint32_t *)(void *)(p + i) != seed + (uint32_t)(i >> 12)) return 0;
    return 1;
}

// Free areas of `area` units with one used unit between them.
static void fragment(unsigned area) {
    for (unsigned i = 0; i < UNITS; i++) used[i] = i % (area + 1) == area ? 2 : 0;
}

static void *worker(void *arg) {
    unsigned seed = (unsigned)(uintptr_t)arg;
    struct { uint8_t *p; size_t n; uint32_t tag; } held[4] = {0};
    for (int i = 0; i < 1500; i++) {
        unsigned k = (unsigned)rand_r(&seed) % 4;
        if (held[k].p) {
            CHECK(same(held[k].p, held[k].n, held[k].tag));
            CHECK(!__wrap_ps5p_heap_unmap(held[k].p, held[k].n));
            held[k].p = NULL;
        } else {
            held[k].n = (1 + (size_t)rand_r(&seed) % 160) * UNIT;
            void *p = __wrap_ps5p_heap_map(held[k].n);
            if (p == REFUSED) continue;
            held[k].p = p, held[k].tag = (uint32_t)rand_r(&seed);
            fill(held[k].p, held[k].n, held[k].tag);
        }
    }
    for (int k = 0; k < 4; k++)
        if (held[k].p) CHECK(!__wrap_ps5p_heap_unmap(held[k].p, held[k].n));
    return NULL;
}

int main(void) {
    uint64_t st[4];
    mem_fd = memfd_create("direct", 0);
    CHECK(mem_fd >= 0 && !ftruncate(mem_fd, (off_t)(UNITS * UNIT)));
    range = mmap(NULL, range_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    CHECK(range != MAP_FAILED);
    fragment(100);
    unsigned free0 = free_units();

    // off: the SDK's answer stands
    CHECK(__wrap_ps5p_heap_map(78 * MIB) == REFUSED);
    CHECK(plat_heap_pieces_mode(1) == 0);

    // the crash's request: 78 MiB with no area over 6.25 MiB
    uint8_t *a = __wrap_ps5p_heap_map(78 * MIB);
    CHECK(a == range + range_size / 2);
    fill(a, 78 * MIB, 7);
    CHECK(same(a, 78 * MIB, 7) && free_units() == free0 - 78 * 16);
    plat_heap_pieces_stats(st);
    CHECK(st[0] == 78 * MIB && st[1] >= 13 && st[1] <= 14 && st[2] == 1 && st[3] == 0);

    // a neighbour: dlmalloc may join the two and return them at once; a wrong span is refused and changes nothing
    uint8_t *b = __wrap_ps5p_heap_map(10 * MIB);
    CHECK(b == a + 78 * MIB);
    CHECK(__wrap_ps5p_heap_unmap(a, 77 * MIB) == -1 && __wrap_ps5p_heap_unmap(a + UNIT, UNIT) == -1);
    CHECK(same(a, 78 * MIB, 7));
    CHECK(__wrap_ps5p_heap_unmap(a, 88 * MIB) == 0 && free_units() == free0);
    CHECK(__wrap_ps5p_heap_unmap(a, 88 * MIB) == -1);

    // the hole a returned block leaves is filled again
    a = __wrap_ps5p_heap_map(8 * MIB), b = __wrap_ps5p_heap_map(8 * MIB);
    CHECK(!__wrap_ps5p_heap_unmap(a, 8 * MIB) && __wrap_ps5p_heap_map(8 * MIB) == a);
    CHECK(!__wrap_ps5p_heap_unmap(a, 8 * MIB) && !__wrap_ps5p_heap_unmap(b, 8 * MIB));

    // more than there is, a mapping that fails half way, the kernel running out half way: refused, nothing held
    CHECK(__wrap_ps5p_heap_map(200 * MIB) == REFUSED && free_units() == free0);
    map_fails = 5;
    CHECK(__wrap_ps5p_heap_map(78 * MIB) == REFUSED && free_units() == free0);
    map_fails = 0, allocs_left = 6;
    CHECK(__wrap_ps5p_heap_map(78 * MIB) == REFUSED && free_units() == free0);
    allocs_left = -1;
    fragment(2);   // areas under the smallest piece
    CHECK(__wrap_ps5p_heap_map(8 * MIB) == REFUSED);
    CHECK(__wrap_ps5p_heap_map(SIZE_MAX) == REFUSED && __wrap_ps5p_heap_map(0) == REFUSED);
    fragment(100);
    plat_heap_pieces_stats(st);
    CHECK(st[0] == 0 && st[1] == 0);

    // the SDK's own blocks go back to the SDK, and a range smaller than the whole is left alone
    CHECK(!__wrap_ps5p_heap_unmap(range, 16 * MIB) && real_unmaps == 1);
    range_size /= 2;
    CHECK(__wrap_ps5p_heap_map(8 * MIB) == REFUSED && free_units() == free0);
    range_size *= 2;

    pthread_t t[4];
    for (uintptr_t i = 0; i < 4; i++) pthread_create(&t[i], NULL, worker, (void *)(i + 1));
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    CHECK(free_units() == free0);
    plat_heap_pieces_stats(st);
    CHECK(st[0] == 0 && st[1] == 0 && st[2] > 1000);
    printf("heap pieces: ok, %llu blocks, %llu refused\n", (unsigned long long)st[2], (unsigned long long)st[3]);
    return 0;
}
