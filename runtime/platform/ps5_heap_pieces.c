// MKW_HEAP_PIECES (default 0, 1 in the PS5 profile): a block the title heap cannot get as one free area of direct memory is
// built from several, mapped side by side.
//
// Why: the SDK's heap (ps5platform/heap.h: malloc for the whole title, RADV too) asks for one physically contiguous area
// per segment. A long session leaves the free memory in small areas: in a 3-player Shell Cup (1.9.0, 22/12/2026, issue
// 119) a 78 MB course file found no memory with 230 MiB free in areas of 13 MiB or less, and the title ended.
// Programs need only the addresses contiguous.
//
// How: dlmalloc takes and returns its segments through ps5p_heap_map and ps5p_heap_unmap; the final link wraps both names
// (ld --wrap; build_game.py, prepare_ps5.py). The SDK's own map goes first and this runs only where it refused. The
// blocks lie in the upper half of the range the SDK has reserved for its heap (16 GiB, filled first fit from the
// bottom; the console has 12 GiB in all), so ps5_heap_owns knows them. dlmalloc may join neighbours and return several
// blocks at once: the pieces must tile what it returns, as the SDK's own table asks.
// Checked by tests/ps5/test_ps5_heap_pieces.py over a model of fragmented direct memory.
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <ps5platform/heap.h>
#include <ps5platform/kernel.h>

#include "platform.h"

#define UNIT ((size_t)PS5_KERNEL_DIRECT_ALIGNMENT)
#define PIECE_MIN ((size_t)256 << 10)   // no smaller piece but a block's last one
#define BLOCK_PIECES 512                // at most in one block
#define MAX_PIECES 2048
#define REFUSED ((void *)-1)

void *__real_ps5p_heap_map(size_t bytes);
int __real_ps5p_heap_unmap(void *address, size_t bytes);

typedef struct {
    uint64_t at;
    size_t bytes;
    int64_t phys;
} Piece;
static Piece pieces[MAX_PIECES];   // by address; lock
static unsigned npieces;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int on;
static uint64_t mapped, blocks, refused;   // written under lock

int plat_heap_pieces_mode(int v) { return __atomic_exchange_n(&on, v ? 1 : 0, __ATOMIC_ACQ_REL); }

void plat_heap_pieces_stats(uint64_t out[4]) {
    out[0] = __atomic_load_n(&mapped, __ATOMIC_RELAXED);
    out[1] = __atomic_load_n(&npieces, __ATOMIC_RELAXED);
    out[2] = __atomic_load_n(&blocks, __ATOMIC_RELAXED);
    out[3] = __atomic_load_n(&refused, __ATOMIC_RELAXED);
}

// The upper half of the SDK's range: 0 before the heap's first allocation, or when the console gave it less than the whole
// 16 GiB: the SDK's own segments could then reach that half, and a fixed mapping over them would destroy them.
static uint64_t half(uint64_t *end) {
    struct ps5_heap_stats st;
    memset(&st, 0, sizeof st);
    ps5_heap_stats(&st);
    *end = st.range_base + st.range_bytes;
    return st.range_bytes >= PS5_HEAP_RANGE ? st.range_base + st.range_bytes / 2 : 0;
}

static void give_back(const Piece *p) {
    void *at = (void *)(uintptr_t)p->at;
    sceKernelMunmap(at, p->bytes);
    sceKernelReserveVirtualRange(&at, p->bytes, PS5_KERNEL_MAP_FIXED, PS5_KERNEL_PAGE_SIZE);
    sceKernelReleaseDirectMemory(p->phys, p->bytes);
}

// The largest free area, UNIT-aligned; 0 when unknown (the caller then tries by halves).
static size_t largest_area(void) {
    int64_t phys = 0;
    size_t size = 0;
    if (sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), UNIT, &phys, &size)) return 0;
    return size & ~(UNIT - 1);
}

// lock held
static void *map_pieces(size_t bytes) {
    uint64_t end, at = half(&end);
    if (!at) return REFUSED;
    unsigned slot = 0;
    for (; slot < npieces && pieces[slot].at - at < bytes; slot++) at = pieces[slot].at + pieces[slot].bytes;
    if (at > end || end - at < bytes) return REFUSED;

    static Piece got[BLOCK_PIECES];
    unsigned n = 0;
    size_t done = 0, most = largest_area();
    if (!most || most > bytes) most = bytes;
    while (done < bytes && n < BLOCK_PIECES && npieces + n < MAX_PIECES) {
        size_t want = bytes - done < most ? bytes - done : most;
        if (want < PIECE_MIN && want < bytes - done) break;   // only scraps are left
        Piece p = {at + done, want, -1};
        if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), want, UNIT, PS5_KERNEL_DIRECT_TYPE_CPU,
                                          &p.phys)) {
            // another thread took that area, or it was the last of its size
            size_t next = largest_area();
            most = next && next < want ? next : (want / 2 + UNIT - 1) & ~(UNIT - 1);
            if (most >= want) break;
            continue;
        }
        void *to = (void *)(uintptr_t)p.at;
        if (sceKernelMapDirectMemory(&to, want, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE,
                                     PS5_KERNEL_MAP_FIXED, p.phys, UNIT) || to != (void *)(uintptr_t)p.at) {
            sceKernelReleaseDirectMemory(p.phys, want);
            break;
        }
        got[n++] = p;
        done += want;
    }
    if (done < bytes) {
        while (n) give_back(&got[--n]);
        return REFUSED;
    }
    memmove(&pieces[slot + n], &pieces[slot], (npieces - slot) * sizeof *pieces);
    memcpy(&pieces[slot], got, n * sizeof *pieces);
    __atomic_store_n(&npieces, npieces + n, __ATOMIC_RELAXED);
    __atomic_store_n(&mapped, mapped + bytes, __ATOMIC_RELAXED);
    return (void *)(uintptr_t)at;
}

__attribute__((used)) void *__wrap_ps5p_heap_map(size_t bytes) {
    void *at = __real_ps5p_heap_map(bytes);
    if (at != REFUSED || !__atomic_load_n(&on, __ATOMIC_ACQUIRE) || !bytes || bytes > SIZE_MAX - UNIT) return at;
    pthread_mutex_lock(&lock);
    at = map_pieces((bytes + UNIT - 1) & ~(UNIT - 1));
    __atomic_add_fetch(at == REFUSED ? &refused : &blocks, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&lock);
    return at;
}

__attribute__((used)) int __wrap_ps5p_heap_unmap(void *address, size_t bytes) {
    uint64_t at = (uintptr_t)address, end, base = half(&end);
    if (!base || at < base || at >= end) return __real_ps5p_heap_unmap(address, bytes);
    int rc = -1;
    pthread_mutex_lock(&lock);
    unsigned first = 0, last;
    while (first < npieces && pieces[first].at < at) first++;
    size_t covered = 0;
    for (last = first; last < npieces && covered < bytes && pieces[last].at == at + covered; last++)
        covered += pieces[last].bytes;
    if (bytes && covered == bytes) {
        for (unsigned i = first; i < last; i++) give_back(&pieces[i]);
        memmove(&pieces[first], &pieces[last], (npieces - last) * sizeof *pieces);
        __atomic_store_n(&npieces, npieces - (last - first), __ATOMIC_RELAXED);
        __atomic_store_n(&mapped, mapped - bytes, __ATOMIC_RELAXED);
        rc = 0;
    }
    pthread_mutex_unlock(&lock);
    return rc;
}
