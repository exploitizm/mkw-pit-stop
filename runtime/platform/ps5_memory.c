// CPU backing for the PS5 platform. PS5's direct-memory unit is larger than
// its protection page, and both are larger than a guest page.
#include "ps5_memory.h"
#include "prot_watch.h"
#include "platform.h"

#include <errno.h>
#include <ps5platform/kernel.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

_Static_assert(PS5_MEM_PAGE == PS5_KERNEL_PAGE_SIZE, "unexpected PS5 protection page");
_Static_assert(PS5_MEM_UNIT == PS5_KERNEL_DIRECT_ALIGNMENT, "unexpected PS5 direct-memory unit");

static const int cpu_rw = PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE;

static int discard_relocation(Ps5MemBlock *block, void *placed) {
    block->relocated = placed;
    int result = sceKernelMunmap(placed, PS5_MEM_UNIT);
    if (!result) block->relocated = NULL;
    return result ? result : PS5_MEM_RELOCATED;
}

static int reserve_exact(Ps5MemBlock *block, uintptr_t address) {
    void *placed = (void *)address;
    int result = sceKernelReserveVirtualRange(&placed, PS5_MEM_UNIT, 0, PS5_MEM_UNIT);
    if (result || placed == (void *)address) return result;
    return discard_relocation(block, placed);
}

static bool zp_give(int64_t physical);

// ---- High-zone direct-memory allocation: guest 64 KiB units and 1 MiB pack slabs allocate from the top of physical
// direct memory downward, away from RADV/VMA and the SDK title heap which allocate upward from 0.
// sceKernelAllocateDirectMemory(lo, hi, ...) searches first-fit upward from lo: stepping lo down in 256 MiB bands
// dropped a 64 KiB unit at the bottom of each new band and immediately chopped free memory into <= 256 MiB slices
// (ko-sw, 01/12/2026: largest fell to 190 MiB at t=0 with 1,134 MiB free). Instead, hi_floor steps down in small
// DMEM_HIGH_STEP (2 MiB) increments only when [hi_floor, total) is full, and hi_hint tries the highest recently freed
// region once before falling back to hi_floor so upper holes are refilled in O(1) without leaving 256 MiB gaps.
#ifndef DMEM_HIGH_STEP
#define DMEM_HIGH_STEP (2ull << 20)
#endif
static int64_t dmem_hi_floor = -1;
static int64_t dmem_hi_hint;
// MKW_DMEM_ZONE (default 0, "ab"; ps5_mem_dmem_zone): off, every allocation takes the lowest free direct memory as
// before.
static volatile int dz_on, slab_on;
int ps5_mem_dmem_zone(int on) {
    __atomic_store_n(&dz_on, on ? 1 : 0, __ATOMIC_RELEASE);
    if (!on) {
        __atomic_store_n(&dmem_hi_floor, -1, __ATOMIC_RELAXED);
        __atomic_store_n(&dmem_hi_hint, 0, __ATOMIC_RELAXED);
    }
    return 0;
}

static void dmem_high_note_free(int64_t phys) {
    int64_t total = sceKernelGetDirectMemorySize();
    int64_t step = (int64_t)DMEM_HIGH_STEP;
    if (total < step * 2 || (!__atomic_load_n(&dz_on, __ATOMIC_ACQUIRE) && !__atomic_load_n(&slab_on, __ATOMIC_ACQUIRE))) return;
    int64_t target = (phys / step) * step;
    if (target > total - step) target = total - step;
    int64_t floor = __atomic_load_n(&dmem_hi_floor, __ATOMIC_RELAXED);
    if (floor < 0 || target <= floor) return;
    int64_t cur = __atomic_load_n(&dmem_hi_hint, __ATOMIC_RELAXED);
    if (target > cur) __atomic_compare_exchange_n(&dmem_hi_hint, &cur, target, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

// ---- MKW_DMEM_BESTFIT (default 0, on in the PS5 profile, cfg.c; ps5_mem_dmem_bestfit): the guest's slabs and the high
// zone's allocations go first into the smallest free area of direct memory they fit in, from the free areas the
// governor's scan last found (ps5_guest_memory.c dmem_free_scan, every governor tick while under 1.5 GiB is free).
// Why: once the top of direct memory is full, both of them placed each new piece "flush against the top of the largest
// free area" below their floor, and then stepped down inside it: worst fit, which takes the area apart 2 MiB at a time
// while the hundreds of smaller areas stay empty. wave1-ctl (T-008, 06/12/2026): slabs 2,610 -> 2,671 (+122 MiB) over
// its last minute while the largest area fell 18 -> 12 -> 6 MiB, with 852-1,003 MiB free in 302-313 areas (3 MiB each
// on average). The title heap's grow (16 MiB) and RADV's unchunked allocations need that area; a 64 KiB unit or a
// 2 MiB slab fits in the small ones. The table is only a hint: an area taken since the scan is a failed call (dropped
// from the table, DMEM_BF_MISSES at most per allocation), and the old placement follows.
// Lock-free (atomics only, no allocation): slab_alloc_from_os runs in the fault handler.
#define DMEM_HOLES 512
#define DMEM_BF_MISSES 4
static uint64_t dmem_holes[DMEM_HOLES];   // (first 64 KiB unit << 32) | units, by size at publish; 0 when used up
static volatile int bf_on;
static uint64_t bf_st_takes, bf_st_misses, bf_st_published;

int ps5_mem_dmem_bestfit(int on) {
    __atomic_store_n(&bf_on, on ? 1 : 0, __ATOMIC_RELEASE);
    if (!on)
        for (int i = 0; i < DMEM_HOLES; i++) __atomic_store_n(&dmem_holes[i], 0, __ATOMIC_RELAXED);
    return 0;
}

int ps5_mem_dmem_bestfit_on(void) { return __atomic_load_n(&bf_on, __ATOMIC_ACQUIRE); }

static int hole_by_size(const void *a, const void *b) {
    uint32_t x = (uint32_t)*(const uint64_t *)a, y = (uint32_t)*(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

// The scan's free areas, [lo, lo + size) in bytes: the DMEM_HOLES smallest, smallest first. scratch holds n entries.
void ps5_mem_dmem_holes_publish(const int64_t (*areas)[2], int n, uint64_t *scratch) {
    if (!__atomic_load_n(&bf_on, __ATOMIC_ACQUIRE)) return;
    int m = 0;
    for (int i = 0; i < n; i++) {
        uint64_t lo = (uint64_t)areas[i][0] / PS5_MEM_UNIT, units = (uint64_t)areas[i][1] / PS5_MEM_UNIT;
        if (units && lo <= UINT32_MAX && units <= UINT32_MAX) scratch[m++] = lo << 32 | units;
    }
    qsort(scratch, (size_t)m, sizeof *scratch, hole_by_size);
    for (int i = 0; i < DMEM_HOLES; i++) __atomic_store_n(&dmem_holes[i], i < m ? scratch[i] : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&bf_st_published, (uint64_t)m, __ATOMIC_RELAXED);
}

// bytes at align in the smallest listed area that holds them, at its top (what is left stays one area below it).
static int dmem_bestfit_take(size_t bytes, size_t align, int64_t *phys) {
    if (!__atomic_load_n(&bf_on, __ATOMIC_ACQUIRE) || !bytes || !align) return -1;
    int misses = 0;
    for (int i = 0; i < DMEM_HOLES && misses < DMEM_BF_MISSES; i++) {
        uint64_t e = __atomic_load_n(&dmem_holes[i], __ATOMIC_RELAXED);
        if (!e) continue;
        int64_t lo = (int64_t)(e >> 32) * (int64_t)PS5_MEM_UNIT, hi = lo + (int64_t)(uint32_t)e * (int64_t)PS5_MEM_UNIT;
        int64_t hi_al = hi / (int64_t)align * (int64_t)align, lo_al = hi_al - (int64_t)bytes;
        if (lo_al < lo) continue;   // too small (or no aligned piece): a larger area further on
        if (!sceKernelAllocateDirectMemory(lo_al, hi_al, bytes, align, PS5_KERNEL_DIRECT_TYPE_CPU, phys)) {
            uint64_t rest = (uint64_t)(lo_al - lo) / PS5_MEM_UNIT;
            __atomic_compare_exchange_n(&dmem_holes[i], &e, rest ? ((e >> 32) << 32 | rest) : 0, 0, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED);
            __atomic_add_fetch(&bf_st_takes, 1, __ATOMIC_RELAXED);
            return 0;
        }
        __atomic_compare_exchange_n(&dmem_holes[i], &e, 0, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);   // taken since
        __atomic_add_fetch(&bf_st_misses, 1, __ATOMIC_RELAXED);
        misses++;
    }
    return -1;
}

void ps5_mem_dmem_bestfit_stats(uint64_t out[3]) {
    out[0] = __atomic_load_n(&bf_st_takes, __ATOMIC_RELAXED);
    out[1] = __atomic_load_n(&bf_st_misses, __ATOMIC_RELAXED);
    out[2] = __atomic_load_n(&bf_st_published, __ATOMIC_RELAXED);
}

static int alloc_dmem_high(size_t bytes, size_t align, int64_t *phys) {
    if (!dmem_bestfit_take(bytes, align, phys)) return 0;
    int64_t total = sceKernelGetDirectMemorySize();
    int64_t step = (int64_t)DMEM_HIGH_STEP;
    if ((!__atomic_load_n(&dz_on, __ATOMIC_ACQUIRE) && !__atomic_load_n(&slab_on, __ATOMIC_ACQUIRE)) || total < step * 2)
        return sceKernelAllocateDirectMemory(0, total, bytes, align, PS5_KERNEL_DIRECT_TYPE_CPU, phys);
    int64_t need_step = (int64_t)bytes > step ? (int64_t)bytes : step;
    int64_t floor = __atomic_load_n(&dmem_hi_floor, __ATOMIC_RELAXED);
    if (floor < 0 || floor > total - need_step) floor = total - need_step;
    floor = (floor / (int64_t)PS5_MEM_UNIT) * (int64_t)PS5_MEM_UNIT;
    // Fast path 1: try reusing a high hole freed above floor (1 syscall; only clear hint on a single-unit miss so
    // larger pack-slab or commit-run allocations do not discard upper holes that 64 KiB units can still refill).
    int64_t hint = __atomic_load_n(&dmem_hi_hint, __ATOMIC_RELAXED);
    if (hint > floor && hint <= total - (int64_t)bytes) {
        if (!sceKernelAllocateDirectMemory(hint, total, bytes, align, PS5_KERNEL_DIRECT_TYPE_CPU, phys)) return 0;
        if (bytes <= PS5_MEM_UNIT)
            __atomic_compare_exchange_n(&dmem_hi_hint, &hint, 0, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
    // Fast path 2: allocate inside [floor, total).
    if (!sceKernelAllocateDirectMemory(floor, total, bytes, align, PS5_KERNEL_DIRECT_TYPE_CPU, phys)) {
        int64_t placed = (*phys / step) * step;
        int64_t next_floor = placed < floor ? placed : floor;
        __atomic_store_n(&dmem_hi_floor, next_floor, __ATOMIC_RELAXED);
        return 0;
    }
    // Step down by need_step once (common case when the current 2 MiB band fills cleanly).
    if (floor > 0) {
        int64_t next = floor > need_step ? floor - need_step : 0;
        if (!sceKernelAllocateDirectMemory(next, total, bytes, align, PS5_KERNEL_DIRECT_TYPE_CPU, phys)) {
            int64_t placed = (*phys / step) * step;
            int64_t next_floor = placed < next ? placed : next;
            __atomic_store_n(&dmem_hi_floor, next_floor, __ATOMIC_RELAXED);
            return 0;
        }
        // Occupied obstacle below floor: query the largest free area in [0, next) and place flush against its top
        // instead of doubling stride to 64 MiB and splitting a free region in half (ko-sw2b, 02/12/2026).
        int64_t ap = 0;
        size_t asz = 0;
        if (next > 0 && sceKernelAvailableDirectMemorySize(0, next, align, &ap, &asz) == 0 && asz >= bytes) {
            int64_t top = ap + (int64_t)asz;
            int64_t try_lo = top > ap + need_step ? top - need_step : ap;
            try_lo = (try_lo / (int64_t)PS5_MEM_UNIT) * (int64_t)PS5_MEM_UNIT;
            if (try_lo < ap) try_lo = ap;
            if (!sceKernelAllocateDirectMemory(try_lo, top, bytes, align, PS5_KERNEL_DIRECT_TYPE_CPU, phys)) {
                int64_t placed = (*phys / step) * step;
                if (placed < floor) __atomic_store_n(&dmem_hi_floor, placed, __ATOMIC_RELAXED);
                return 0;
            }
        }
    }
    // Fallback: any free region in [0, total) so allocation never fails while free memory exists.
    int rc = sceKernelAllocateDirectMemory(0, total, bytes, align, PS5_KERNEL_DIRECT_TYPE_CPU, phys);
    if (!rc) {
        int64_t placed = (*phys / step) * step;
        if (placed < floor) __atomic_store_n(&dmem_hi_floor, placed, __ATOMIC_RELAXED);
    }
    return rc;
}


// ---- MKW_GUEST_SLAB (default 0, 1 in the PS5 profile; ps5_mem_guest_slab): 2 MiB aligned physical slabs for 64 KiB
// guest units, allocated top-down from the upper end of 12 GiB direct memory so 64 KiB guest commits never land inside
// freed 16 MiB VMA blocks or 64 MiB title-heap arenas at the bottom (ko-sw8, 02/12/2026: largest fell to 3-16 MiB while
// 400-526 MiB remained free). Best-fit bucket lists (by_free[1..PS5_SLAB_UNITS]) fill the fullest partial slab first
// so emptier slabs drain completely and return whole 2 MiB aligned blocks to direct memory. Zero malloc, spin-locked
// (ps5_spin_lock, signal-safe for the SIGSEGV fault handler), with all OS alloc/release syscalls outside the lock.
#ifndef PS5_SLAB_SHIFT
// 2 MiB slabs (32 x 64 KiB units; host test overrides to 18 = 256 KiB): 512 KiB slabs churned 20x more OS allocs/frees
// (ko-sw13: os +16297/-5690) and shattered largest free direct memory to 2-10 MiB; 2 MiB slabs keep largest >= 48-178
// MiB (ko-sw12), while declining multi-unit COMMIT_RUN when partial slabs hold >= 16 MiB free prevents the 517 MiB
// partial-slab waste seen before partial draining was added.
#define PS5_SLAB_SHIFT 21
#endif
#ifndef PS5_SLAB_EMPTY_CACHE
#define PS5_SLAB_EMPTY_CACHE 4   // keep 4 empty slabs (8 MiB) cached across transient pool bursts
#endif
enum {
    PS5_SLAB_BYTES = 1u << PS5_SLAB_SHIFT,
    PS5_SLAB_UNITS = PS5_SLAB_BYTES / PS5_MEM_UNIT,
    PS5_SLAB_MAX = (int32_t)((16ull << 30) >> PS5_SLAB_SHIFT),   // covers 16 GiB (> PS5's 12 GiB direct memory)
};
_Static_assert(PS5_SLAB_UNITS >= 2 && PS5_SLAB_UNITS <= 32, "PS5_SLAB_UNITS must fit in uint32_t");
#define PS5_SLAB_FULL_MASK (PS5_SLAB_UNITS == 32 ? 0xFFFFFFFFu : ((1u << PS5_SLAB_UNITS) - 1u))

typedef struct {
    uint32_t free_mask;   // bit b = 1: unit b free
    int32_t prev, next;   // doubly-linked list inside slab_head[free_count], -1 none
    uint8_t owned;        // 1: [idx << PS5_SLAB_SHIFT, +PS5_SLAB_BYTES) is owned by the slab allocator
    uint8_t free_count;   // 0..PS5_SLAB_UNITS
} Ps5GuestSlab;

static Ps5GuestSlab slab_tab[PS5_SLAB_MAX];
static int32_t slab_head[PS5_SLAB_UNITS + 1];
static uint64_t slab_nonempty;   // bit fc (1..PS5_SLAB_UNITS) set iff slab_head[fc] >= 0
static int slab_lists_ready;
static uint32_t slab_empty_n;
static char slab_spin;
static int64_t slab_hi_floor = -1, slab_hi_hint = -1;
static uint64_t slab_st_active, slab_st_free_units, slab_st_os_allocs, slab_st_os_frees, slab_st_fallbacks;

static void slab_lock(void) { ps5_spin_lock_id(&slab_spin, PS5_SPIN_SLAB); }
static void slab_unlock(void) { ps5_spin_unlock(&slab_spin); }

static void slab_init_lists_locked(void) {
    if (slab_lists_ready) return;
    for (unsigned i = 0; i <= PS5_SLAB_UNITS; i++) slab_head[i] = -1;
    slab_nonempty = 0;
    slab_lists_ready = 1;
}

static void slab_link_locked(int32_t idx, uint8_t fc) {
    int32_t h = slab_head[fc];
    slab_tab[idx].prev = -1;
    slab_tab[idx].next = h;
    if (h >= 0) slab_tab[h].prev = idx;
    slab_head[fc] = idx;
    slab_nonempty |= 1ull << fc;
}

static void slab_unlink_locked(int32_t idx, uint8_t fc) {
    int32_t p = slab_tab[idx].prev, n = slab_tab[idx].next;
    if (p >= 0) slab_tab[p].next = n;
    else slab_head[fc] = n;
    if (n >= 0) slab_tab[n].prev = p;
    slab_tab[idx].prev = slab_tab[idx].next = -1;
    if (slab_head[fc] < 0) slab_nonempty &= ~(1ull << fc);
}

static int slab_find_run(uint32_t mask, int n) {
    if (n == 1) return mask ? __builtin_ctz(mask) : -1;
    uint32_t want = n == 32 ? 0xFFFFFFFFu : ((1u << n) - 1u);
    for (int b = 0; b <= (int)PS5_SLAB_UNITS - n; b++)
        if (((mask >> b) & want) == want) return b;
    return -1;
}

static void slab_note_os_free(int64_t base) {
    int64_t cur = __atomic_load_n(&slab_hi_hint, __ATOMIC_RELAXED);
    while (base > cur) {
        if (__atomic_compare_exchange_n(&slab_hi_hint, &cur, base, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
    }
}

static int slab_alloc_from_os(int64_t *base) {
    int64_t total = sceKernelGetDirectMemorySize();
    int64_t sb = (int64_t)PS5_SLAB_BYTES;
    int64_t top = (total / sb) * sb;
    if (top < sb) return PS5_MEM_BAD_REQUEST;
    int64_t floor = __atomic_load_n(&slab_hi_floor, __ATOMIC_RELAXED);
    if (floor < 0 || floor > top) floor = top;
    // Fast path 1: refill the exact highest recently freed slab hole (never search bottom-up into VMA's lower space).
    int64_t hint = __atomic_load_n(&slab_hi_hint, __ATOMIC_RELAXED);
    if (hint >= 0 && hint <= top - sb) {
        if (!sceKernelAllocateDirectMemory(hint, hint + sb, PS5_SLAB_BYTES, PS5_SLAB_BYTES, PS5_KERNEL_DIRECT_TYPE_CPU, base)) {
            if ((*base >> PS5_SLAB_SHIFT) < PS5_SLAB_MAX) {
                if (*base < floor) __atomic_store_n(&slab_hi_floor, *base, __ATOMIC_RELAXED);
                __atomic_add_fetch(&slab_st_os_allocs, 1, __ATOMIC_RELAXED);
                return 0;
            }
            sceKernelReleaseDirectMemory(*base, PS5_SLAB_BYTES);
            return PS5_MEM_BAD_REQUEST;
        }
        __atomic_compare_exchange_n(&slab_hi_hint, &hint, -1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
    // MKW_DMEM_BESTFIT: the smallest free area a slab fits in, before fast path 2's largest area of [floor, top) and
    // the obstacle path's largest area below floor. floor stays: the next step down starts where the slabs are packed.
    if (!dmem_bestfit_take(PS5_SLAB_BYTES, PS5_SLAB_BYTES, base)) {
        if ((*base >> PS5_SLAB_SHIFT) < PS5_SLAB_MAX) {
            __atomic_add_fetch(&slab_st_os_allocs, 1, __ATOMIC_RELAXED);
            return 0;
        }
        sceKernelReleaseDirectMemory(*base, PS5_SLAB_BYTES);
        return PS5_MEM_BAD_REQUEST;
    }
    // Fast path 2: refill any freed slab hole in [floor, top) top-down before marching floor downward into VMA.
    if (floor < top) {
        int64_t ap = 0;
        size_t asz = 0;
        if (sceKernelAvailableDirectMemorySize(floor, top, PS5_SLAB_BYTES, &ap, &asz) == 0 && asz >= PS5_SLAB_BYTES) {
            int64_t hi_al = ((ap + (int64_t)asz) / sb) * sb;
            int64_t lo_al = hi_al - sb;
            if (lo_al >= ap &&
                !sceKernelAllocateDirectMemory(lo_al, hi_al, PS5_SLAB_BYTES, PS5_SLAB_BYTES, PS5_KERNEL_DIRECT_TYPE_CPU, base)) {
                if ((*base >> PS5_SLAB_SHIFT) < PS5_SLAB_MAX) {
                    __atomic_add_fetch(&slab_st_os_allocs, 1, __ATOMIC_RELAXED);
                    return 0;
                }
                sceKernelReleaseDirectMemory(*base, PS5_SLAB_BYTES);
                return PS5_MEM_BAD_REQUEST;
            }
        }
    }
    // Fast path 3: step down by one exact slab [floor - sb, floor) so slabs stay packed flush at the top.
    if (floor >= sb) {
        int64_t next = floor - sb;
        if (!sceKernelAllocateDirectMemory(next, floor, PS5_SLAB_BYTES, PS5_SLAB_BYTES, PS5_KERNEL_DIRECT_TYPE_CPU, base)) {
            if ((*base >> PS5_SLAB_SHIFT) < PS5_SLAB_MAX) {
                if (*base < floor) __atomic_store_n(&slab_hi_floor, *base, __ATOMIC_RELAXED);
                __atomic_add_fetch(&slab_st_os_allocs, 1, __ATOMIC_RELAXED);
                return 0;
            }
            sceKernelReleaseDirectMemory(*base, PS5_SLAB_BYTES);
            return PS5_MEM_BAD_REQUEST;
        }
        // Obstacle below floor: place flush against the top of the largest free area in [0, floor).
        int64_t ap = 0;
        size_t asz = 0;
        if (sceKernelAvailableDirectMemorySize(0, floor, PS5_SLAB_BYTES, &ap, &asz) == 0 && asz >= PS5_SLAB_BYTES) {
            int64_t hi_al = ((ap + (int64_t)asz) / sb) * sb;
            int64_t lo_al = hi_al - sb;
            if (lo_al >= ap &&
                !sceKernelAllocateDirectMemory(lo_al, hi_al, PS5_SLAB_BYTES, PS5_SLAB_BYTES, PS5_KERNEL_DIRECT_TYPE_CPU, base)) {
                if ((*base >> PS5_SLAB_SHIFT) < PS5_SLAB_MAX) {
                    if (*base < floor) __atomic_store_n(&slab_hi_floor, *base, __ATOMIC_RELAXED);
                    __atomic_add_fetch(&slab_st_os_allocs, 1, __ATOMIC_RELAXED);
                    return 0;
                }
                sceKernelReleaseDirectMemory(*base, PS5_SLAB_BYTES);
                return PS5_MEM_BAD_REQUEST;
            }
        }
    }
    // Fallback: any aligned 2 MiB slab in [0, top).
    int rc = sceKernelAllocateDirectMemory(0, top, PS5_SLAB_BYTES, PS5_SLAB_BYTES, PS5_KERNEL_DIRECT_TYPE_CPU, base);
    if (!rc) {
        if ((*base >> PS5_SLAB_SHIFT) < PS5_SLAB_MAX) {
            if (*base < floor) __atomic_store_n(&slab_hi_floor, *base, __ATOMIC_RELAXED);
            __atomic_add_fetch(&slab_st_os_allocs, 1, __ATOMIC_RELAXED);
            return 0;
        }
        sceKernelReleaseDirectMemory(*base, PS5_SLAB_BYTES);
        return PS5_MEM_BAD_REQUEST;
    }
    return rc;
}

// Longest contiguous run of 1-bits in mask, capped at cap (2..32); *bit_out receives its lowest bit.
static int slab_longest_run(uint32_t mask, int cap, int *bit_out) {
    int best_len = 0, best_bit = -1;
    while (mask) {
        int b = __builtin_ctz(mask);
        uint32_t shifted = mask >> b;
        int len = shifted == 0xFFFFFFFFu ? 32 : __builtin_ctz(~shifted);
        if (len > cap) len = cap;
        if (len > best_len) {
            best_len = len;
            best_bit = b;
            if (best_len >= cap) break;
        }
        if (b + len >= 32) break;
        mask &= ~(((1u << len) - 1u) << b);
    }
    *bit_out = best_bit;
    return best_len;
}

// MKW_COMMIT_SPLIT: under partial_only, when no single partial slab has max_n contiguous free units, take the longest
// contiguous run >= 2 from any partial slab (scanning from the fullest free bucket down). If partial slabs are
// completely checkerboarded (no run >= 2) and free_units < PS5_SLAB_RUN_FREE_HARD with max_n >= 4, allocate a fresh
// OS slab (via DMEM_BESTFIT) instead of falling back to 1-unit syscalls.
#ifndef PS5_SLAB_RUN_FREE_HARD
#define PS5_SLAB_RUN_FREE_HARD 1024   // 64 MiB cap on partial-slab free units for fresh-slab fallback (tests: fewer)
#endif
static int slab_alloc_run_best(int max_n, int *got_n, int64_t *phys, int *from_fresh) {
    *got_n = 0;
    *from_fresh = 0;
    if (!__atomic_load_n(&slab_on, __ATOMIC_ACQUIRE) || max_n < 2) return PS5_MEM_BAD_REQUEST;
    int cap = max_n > (int)PS5_SLAB_UNITS ? (int)PS5_SLAB_UNITS : max_n;
    slab_lock();
    slab_init_lists_locked();
    int best_len = 0, best_bit = -1;
    int32_t best_idx = -1;
    uint8_t best_fc = 0;
    // Scan buckets from highest free_count down to 2: stop as soon as we find a run >= cap or >= remaining max bucket.
    uint64_t buckets = slab_nonempty & (~0ull << 2);
    while (buckets) {
        unsigned fc = 63u - (unsigned)__builtin_clzll(buckets);
        if ((int)fc <= best_len) break;
        buckets &= ~(1ull << fc);
        int32_t idx = slab_head[fc];
        for (int tries = 0; idx >= 0 && tries < 8; idx = slab_tab[idx].next, tries++) {
            int b = -1;
            int len = slab_longest_run(slab_tab[idx].free_mask, cap, &b);
            if (len > best_len) {
                best_len = len;
                best_bit = b;
                best_idx = idx;
                best_fc = (uint8_t)fc;
                if (best_len >= cap) break;
            }
        }
        if (best_len >= cap) break;
    }
    if (best_len >= 2) {
        slab_unlink_locked(best_idx, best_fc);
        if (best_fc == PS5_SLAB_UNITS) slab_empty_n--;
        uint32_t take = best_len == 32 ? 0xFFFFFFFFu : ((1u << best_len) - 1u);
        slab_tab[best_idx].free_mask &= ~(take << best_bit);
        uint8_t nfc = (uint8_t)(best_fc - (unsigned)best_len);
        slab_tab[best_idx].free_count = nfc;
        if (nfc > 0) slab_link_locked(best_idx, nfc);
        slab_st_free_units -= (uint64_t)best_len;
        slab_unlock();
        *got_n = best_len;
        *phys = ((int64_t)best_idx << PS5_SLAB_SHIFT) + (int64_t)best_bit * PS5_MEM_UNIT;
        return 0;
    }
    uint64_t cur_free = slab_st_free_units;
    slab_unlock();
    if (cap >= 4 && cur_free < PS5_SLAB_RUN_FREE_HARD) {
        int64_t base = 0;
        if (!slab_alloc_from_os(&base)) {
            int32_t idx = (int32_t)(base >> PS5_SLAB_SHIFT);
            uint32_t take = cap == 32 ? 0xFFFFFFFFu : ((1u << cap) - 1u);
            uint32_t rem = PS5_SLAB_FULL_MASK & ~take;
            uint8_t nfc = (uint8_t)(PS5_SLAB_UNITS - (unsigned)cap);
            slab_lock();
            slab_init_lists_locked();
            slab_tab[idx] = (Ps5GuestSlab){.free_mask = rem, .prev = -1, .next = -1, .owned = 1, .free_count = nfc};
            if (nfc > 0) slab_link_locked(idx, nfc);
            slab_st_active++;
            slab_st_free_units += nfc;
            slab_unlock();
            *got_n = cap;
            *phys = base;
            *from_fresh = 1;
            return 0;
        }
    }
    return PS5_MEM_BAD_REQUEST;
}

// partial_only (MKW_FAULT_RUN): from a slab already held, or PS5_MEM_BAD_REQUEST (nothing allocated)
static int slab_alloc_run(int n, int64_t *phys, int partial_only) {
    if (!__atomic_load_n(&slab_on, __ATOMIC_ACQUIRE) || n <= 0 || n > (int)PS5_SLAB_UNITS)
        return partial_only ? PS5_MEM_BAD_REQUEST : alloc_dmem_high((size_t)n * PS5_MEM_UNIT, PS5_MEM_UNIT, phys);
    slab_lock();
    slab_init_lists_locked();
    uint64_t buckets = slab_nonempty & (~0ull << (unsigned)n);
    while (buckets) {
        unsigned fc = (unsigned)__builtin_ctzll(buckets);
        buckets &= buckets - 1;
        int32_t idx = slab_head[fc];
        for (int tries = 0; idx >= 0 && tries < 8; idx = slab_tab[idx].next, tries++) {
            int b = slab_find_run(slab_tab[idx].free_mask, n);
            if (b < 0) continue;
            slab_unlink_locked(idx, (uint8_t)fc);
            if (fc == PS5_SLAB_UNITS) slab_empty_n--;
            uint32_t take = n == 32 ? 0xFFFFFFFFu : ((1u << n) - 1u);
            slab_tab[idx].free_mask &= ~(take << b);
            uint8_t nfc = (uint8_t)(fc - (unsigned)n);
            slab_tab[idx].free_count = nfc;
            if (nfc > 0) slab_link_locked(idx, nfc);
            slab_st_free_units -= (uint64_t)n;
            slab_unlock();
            *phys = ((int64_t)idx << PS5_SLAB_SHIFT) + (int64_t)b * PS5_MEM_UNIT;
            return 0;
        }
    }
    slab_unlock();
    if (partial_only) return PS5_MEM_BAD_REQUEST;

    int64_t base = 0;
    if (!slab_alloc_from_os(&base)) {
        int32_t idx = (int32_t)(base >> PS5_SLAB_SHIFT);
        uint32_t take = n == 32 ? 0xFFFFFFFFu : ((1u << n) - 1u);
        uint32_t rem = PS5_SLAB_FULL_MASK & ~take;
        uint8_t nfc = (uint8_t)(PS5_SLAB_UNITS - (unsigned)n);
        slab_lock();
        slab_init_lists_locked();
        slab_tab[idx] = (Ps5GuestSlab){.free_mask = rem, .prev = -1, .next = -1, .owned = 1, .free_count = nfc};
        if (nfc > 0) slab_link_locked(idx, nfc);
        slab_st_active++;
        slab_st_free_units += nfc;
        slab_unlock();
        *phys = base;
        return 0;
    }
    __atomic_add_fetch(&slab_st_fallbacks, 1, __ATOMIC_RELAXED);
    return alloc_dmem_high((size_t)n * PS5_MEM_UNIT, PS5_MEM_UNIT, phys);
}

static int slab_free_unit(int64_t physical) {
    int64_t idx64 = physical >> PS5_SLAB_SHIFT;
    if (idx64 >= 0 && idx64 < PS5_SLAB_MAX) {
        slab_lock();
        Ps5GuestSlab *s = &slab_tab[idx64];
        if (s->owned) {
            unsigned bit = (unsigned)(((uint64_t)physical / PS5_MEM_UNIT) & (PS5_SLAB_UNITS - 1));
            uint32_t m = 1u << bit;
            if (s->free_mask & m) {
                slab_unlock();
                return 0;
            }
            uint8_t old_fc = s->free_count;
            if (old_fc > 0) slab_unlink_locked((int32_t)idx64, old_fc);
            s->free_mask |= m;
            uint8_t new_fc = (uint8_t)(old_fc + 1);
            s->free_count = new_fc;
            slab_st_free_units++;
            if (new_fc == PS5_SLAB_UNITS) {
                if (__atomic_load_n(&slab_on, __ATOMIC_ACQUIRE) && slab_empty_n < PS5_SLAB_EMPTY_CACHE) {
                    slab_link_locked((int32_t)idx64, new_fc);
                    slab_empty_n++;
                    slab_unlock();
                    return 0;
                }
                s->owned = 0, s->free_mask = 0, s->free_count = 0;
                slab_st_active--;
                slab_st_free_units -= PS5_SLAB_UNITS;
                slab_unlock();
                int64_t base = idx64 << PS5_SLAB_SHIFT;
                int rc = sceKernelReleaseDirectMemory(base, PS5_SLAB_BYTES);
                if (!rc) {
                    __atomic_add_fetch(&slab_st_os_frees, 1, __ATOMIC_RELAXED);
                    slab_note_os_free(base);
                } else {
                    slab_lock();
                    slab_init_lists_locked();
                    *s = (Ps5GuestSlab){.free_mask = PS5_SLAB_FULL_MASK, .prev = -1, .next = -1, .owned = 1,
                                        .free_count = PS5_SLAB_UNITS};
                    slab_link_locked((int32_t)idx64, PS5_SLAB_UNITS);
                    slab_empty_n++;
                    slab_st_active++;
                    slab_st_free_units += PS5_SLAB_UNITS;
                    slab_unlock();
                }
                return rc;
            }
            slab_link_locked((int32_t)idx64, new_fc);
            slab_unlock();
            return 0;
        }
        slab_unlock();
    }
    int rc = sceKernelReleaseDirectMemory(physical, PS5_MEM_UNIT);
    if (!rc) dmem_high_note_free(physical);
    return rc;
}

static void slab_free_run(int64_t physical, int n) {
    int64_t idx64 = physical >> PS5_SLAB_SHIFT;
    int owned = 0;
    if (idx64 >= 0 && idx64 < PS5_SLAB_MAX) {
        slab_lock();
        owned = slab_tab[idx64].owned;
        slab_unlock();
    }
    if (!owned) {
        if (!sceKernelReleaseDirectMemory(physical, (size_t)n * PS5_MEM_UNIT)) dmem_high_note_free(physical);
        return;
    }
    for (int i = 0; i < n; i++) (void)slab_free_unit(physical + (int64_t)i * PS5_MEM_UNIT);
}

void ps5_mem_guest_slab_trim(void) {
    for (;;) {
        int32_t idx = -1;
        slab_lock();
        if (slab_lists_ready && slab_head[PS5_SLAB_UNITS] >= 0) {
            idx = slab_head[PS5_SLAB_UNITS];
            slab_unlink_locked(idx, PS5_SLAB_UNITS);
            slab_empty_n--;
            slab_tab[idx].owned = 0, slab_tab[idx].free_mask = 0, slab_tab[idx].free_count = 0;
            slab_st_active--;
            slab_st_free_units -= PS5_SLAB_UNITS;
        }
        slab_unlock();
        if (idx < 0) break;
        int64_t base = (int64_t)idx << PS5_SLAB_SHIFT;
        if (!sceKernelReleaseDirectMemory(base, PS5_SLAB_BYTES)) {
            __atomic_add_fetch(&slab_st_os_frees, 1, __ATOMIC_RELAXED);
            slab_note_os_free(base);
        } else {
            slab_lock();
            slab_tab[idx] = (Ps5GuestSlab){.free_mask = PS5_SLAB_FULL_MASK, .prev = -1, .next = -1, .owned = 1,
                                           .free_count = PS5_SLAB_UNITS};
            slab_link_locked(idx, PS5_SLAB_UNITS);
            slab_empty_n++;
            slab_st_active++;
            slab_st_free_units += PS5_SLAB_UNITS;
            slab_unlock();
            break;
        }
    }
}

int ps5_mem_guest_slab(int on) {
    __atomic_store_n(&slab_on, on ? 1 : 0, __ATOMIC_RELEASE);
    if (!on) {
        ps5_mem_guest_slab_trim();
        __atomic_store_n(&slab_hi_floor, -1, __ATOMIC_RELAXED);
        __atomic_store_n(&slab_hi_hint, -1, __ATOMIC_RELAXED);
    }
    return 0;
}

int64_t ps5_mem_guest_slab_floor(void) { return __atomic_load_n(&slab_hi_floor, __ATOMIC_RELAXED); }

void ps5_mem_guest_slab_stats(uint64_t out[5]) {
    slab_lock();
    out[0] = slab_st_active;
    out[1] = slab_st_free_units;
    slab_unlock();
    out[2] = __atomic_load_n(&slab_st_os_allocs, __ATOMIC_RELAXED);
    out[3] = __atomic_load_n(&slab_st_os_frees, __ATOMIC_RELAXED);
    out[4] = __atomic_load_n(&slab_st_fallbacks, __ATOMIC_RELAXED);
}

// ---- MKW_FILL_WINDOW (default 0, 1 in the PS5 profile; ps5_mem_fill_window): a unit's first contents (an unpack's bytes, a
// fresh unit's zeros) are written through a slot of one shared 2 MiB window instead of a private map of its own, and
// the window is unmapped once per 32 units. Each private map's unmap cost ~42 us alone (MKW_MAP_PROBE, 28/11/2026)
// and more under load: the race's 50-73 ms unpack frames carried 17 ms of private maps beside 35 ms of decompression
// (dr_1 frame 8474), read faults of the vk replay thread on units MKW_PACK had packed a lap before. A slot keeps its
// unit mapped (unused) until the flush, so a unit's physical memory is never given back or recycled while a slot still
// holds it: release_physical flushes first. Spin-locked (ps5_spin_lock, which sleeps when a wait runs long): fills run
// in the fault handler. Lock order: unit, then fw.
enum { FW_UNITS = 32 };
static volatile int fw_on;
static char fw_spin;
static void *fw_va;                 // fw_spin: the window, NULL none yet (or lost)
static int64_t fw_phys[FW_UNITS];   // fw_spin: the units in its slots (-1 if map failed)
static int fw_n;                    // fw_spin
static uint32_t fw_active;          // fw_spin: threads currently mapping/filling a claimed slot outside fw_spin
static uint64_t fw_flushes;
static void fw_lock(void) { ps5_spin_lock_id(&fw_spin, PS5_SPIN_FW); }
static void fw_unlock(void) { ps5_spin_unlock(&fw_spin); }
static void fw_flush_locked(void) {
    if (!fw_n) return;
    size_t win = (size_t)FW_UNITS * PS5_MEM_UNIT;
    if (sceKernelMunmap(fw_va, win)) {   // the slots stay mapped: no more fills through it, and none released while aliased
        static int said;
        if (!said++) fprintf(stderr, "PS5 memory: fill window: unmapping it failed; fills go back to private maps\n");
        __atomic_store_n(&fw_on, 0, __ATOMIC_RELEASE);
        return;   // fw_n kept: release_physical still finds those units (and fails to flush them: leaked, never reused)
    }
    __atomic_add_fetch(&fw_flushes, 1, __ATOMIC_RELAXED);
    fw_n = 0;
    void *again = fw_va;
    if (sceKernelReserveVirtualRange(&again, win, 0, PS5_MEM_UNIT) || again != fw_va) {
        if (again && again != fw_va) sceKernelMunmap(again, win);
        fw_va = NULL;   // reserved afresh at the next fill
    }
}
// Wait until no in-flight fill holds a slot before unmapping the window (only called on release_physical / disable).
static void fw_wait_idle_locked(void) {
    Ps5SpinWait w = {.id = PS5_SPIN_FW};
    while (fw_active) {
        fw_unlock();
        ps5_spin_wait(&w);
        fw_lock();
    }
    ps5_spin_done(&w);
}
// false: a slot still maps the unit and the window could not be unmapped (the unit must stay allocated)
static bool fw_forget(int64_t physical) {
    if (!__atomic_load_n(&fw_n, __ATOMIC_ACQUIRE)) return true;
    bool ok = true;
    fw_lock();
    for (;;) {
        int found = 0;
        for (int i = 0; i < fw_n; i++)
            if (fw_phys[i] == physical) { found = 1; break; }
        if (!found) break;
        if (fw_active) { fw_wait_idle_locked(); continue; }
        fw_flush_locked();
        ok = !fw_n;
        break;
    }
    fw_unlock();
    return ok;
}

static int release_physical(Ps5MemBlock *block) {
    if (!block->allocated) return 0;
    if (!fw_forget(block->physical)) return PS5_MEM_RELOCATED;   // still mapped in the fill window: kept
    if (zp_give(block->physical)) {   // MKW_ZERO_POOL: kept, zeroed off the game's path, handed to the next commit
        block->allocated = false;
        return 0;
    }
    int result = slab_free_unit(block->physical);
    if (!result) block->allocated = false;
    return result;
}

int ps5_mem_reserve(Ps5MemBlock *block, uintptr_t address) {
    if (block->address || block->relocated || !address || address % PS5_MEM_UNIT || address > UINTPTR_MAX - PS5_MEM_UNIT)
        return PS5_MEM_BAD_REQUEST;
    int result = reserve_exact(block, address);
    if (!result) {
        block->address = address;
        block->reserved = true;
    }
    return result;
}

static int probe_any_mapping(Ps5MemBlock *block, Ps5MemCommitReport *report) {
    void *address = NULL;
    report->any_attempted = true;
    report->any_status = sceKernelMapDirectMemory(&address, PS5_MEM_UNIT, cpu_rw, 0,
                                                 block->physical, PS5_MEM_UNIT);
    report->any_address = address;
    if (report->any_status) return 0;
    if (!address) return PS5_MEM_RELOCATED;

    // Keep the physical allocation live until its temporary map is gone.
    report->any_unmap_status = sceKernelMunmap(address, PS5_MEM_UNIT);
    if (report->any_unmap_status && address != (void *)block->address) block->relocated = address;
    if (address != (void *)block->address) return report->any_unmap_status;
    // An OS-chosen map should never overlap the reservation. A successful
    // unmap in that case would leave no owned range for the fixed test.
    if (!report->any_unmap_status) block->reserved = false;
    return report->any_unmap_status ? report->any_unmap_status : PS5_MEM_RELOCATED;
}

// The unit's first contents (zeros, or a packed unit's bytes) are written through a private map of it, and only then is
// it mapped at its guest address. Zeroing after the fixed map let another thread write the unit in between (it no
// longer faults, so it never waits for the unit's lock) and lost that write: the title's MetaDataBase::setData crash
// (19/11/2026), a SharedBuffer header the game had just written read back as 0. Two more calls per unit backed.
// Step times (ps5_mem_commit_times): bench of 28/11/2026, an 83.6 ms frame carried 83.8 ms of unpacks, and the fault
// storms of streamed zstd output were all fresh units committed, with no duration accounted for them at all.
static uint64_t commit_ns[PS5_COMMIT_N];
#define COMMIT_ADD(k, v) __atomic_add_fetch(&commit_ns[k], (v), __ATOMIC_RELAXED)
void ps5_mem_commit_times(uint64_t out[PS5_COMMIT_N]) {
    for (int i = 0; i < PS5_COMMIT_N; i++) out[i] = __atomic_load_n(&commit_ns[i], __ATOMIC_RELAXED);
}

// ps5_spin_lock's wait. A fill window hold is one 64 KiB map and the unit's fill: back_map + back_fill came to 9-29 us
// a unit in the hung run's frames (parm1-1, 30/11/2026: 3.00 + 4.43 ms over 836 fresh units, 14.49 + 3.87 over 629),
// and a flush unmaps the 2 MiB window (14.5 us, MKW_MAP_PROBE); eight threads queued behind each other wait ~200 us.
// Past that the holder is taken to be off its CPU, and each step sleeps instead: the sleeping waiters' CPUs go idle,
// and the PS5 scheduler moves the holder onto one. Not sched_yield: it only lets another thread queued on the same CPU
// run, and keeps the CPU busy; the holder may sit in another CPU's queue, which is not moved while none is idle, or rank
// below its waiters (MKW_THREAD_PRIO).
enum { SPIN_ONLY_NS = 200000, SPIN_SLEEP_NS = 50000 };
void ps5_spin_wait(Ps5SpinWait *w) {
    uint64_t now = plat_now_ns();
    if (!w->t0) w->t0 = now ? now : 1;
    if (now - w->t0 < SPIN_ONLY_NS) {
        for (int i = 0; i < 16; i++) plat_pause();
        return;
    }
    int saved = errno;   // the fault handler's caller keeps its errno
    struct timespec ts = {0, SPIN_SLEEP_NS};
    nanosleep(&ts, NULL);   // EINTR: the caller tries the lock again, as after a full sleep
    errno = saved;
    w->sleeps++;
}
static uint64_t spin_by_id[2 * PS5_SPIN_N];   // ns, then sleeps, by PS5_SPIN_* (ps5_spin_times)
void ps5_spin_done(const Ps5SpinWait *w) {
    if (!w->t0) return;
    uint64_t ns = plat_now_ns() - w->t0;
    unsigned id = w->id < PS5_SPIN_N ? w->id : PS5_SPIN_OTHER;
    COMMIT_ADD(PS5_COMMIT_SPIN_NS, ns);
    __atomic_add_fetch(&spin_by_id[id], ns, __ATOMIC_RELAXED);
    if (w->sleeps) {
        COMMIT_ADD(PS5_COMMIT_SPIN_SLEEPS, w->sleeps);
        __atomic_add_fetch(&spin_by_id[PS5_SPIN_N + id], w->sleeps, __ATOMIC_RELAXED);
    }
}
void ps5_spin_times(uint64_t out[2 * PS5_SPIN_N]) {
    for (int i = 0; i < 2 * PS5_SPIN_N; i++) out[i] = __atomic_load_n(&spin_by_id[i], __ATOMIC_RELAXED);
}
void ps5_spin_lock_slow_id(volatile void *lock, int id) {
    Ps5SpinWait w = {.id = (uint32_t)id};
    do {   // read until free, then try: the waiters do not keep pulling the holder's line away with their writes
        do ps5_spin_wait(&w);
        while (__atomic_load_n((volatile char *)lock, __ATOMIC_RELAXED));
    } while (__atomic_test_and_set(lock, __ATOMIC_ACQUIRE));
    ps5_spin_done(&w);
}
void ps5_spin_lock_slow(volatile void *lock) { ps5_spin_lock_slow_id(lock, PS5_SPIN_OTHER); }

// MKW_FILL_WINDOW: the same through a slot of the shared window; 1 when the window could not take it (no change made).
// Claim the slot and increment fw_active under fw_spin (~50 ns), then release fw_spin so concurrent unpacks (8 astc_mt
// workers reading packed alias textures) run MAP_FIXED and ZSTD_decompress in parallel instead of spinning (ko-sw13
// frame 41810: 73.3 ms in back_spin / 206 sleeps across 321 unpacks).
static int fill_window(Ps5MemBlock *block, Ps5MemCommitReport *report, int (*fill)(void *ctx, void *unit), void *ctx,
                       int *result) {
    if (!__atomic_load_n(&fw_on, __ATOMIC_ACQUIRE)) return 1;
    uint64_t t0 = plat_now_ns();
    fw_lock();
    size_t win = (size_t)FW_UNITS * PS5_MEM_UNIT;
    if (!fw_va) {
        void *v = NULL;
        if (!sceKernelReserveVirtualRange(&v, win, 0, PS5_MEM_UNIT) && v) fw_va = v;
    }
    if (fw_va && fw_n == FW_UNITS && !fw_active) fw_flush_locked();
    if (!fw_va || fw_n == FW_UNITS || !__atomic_load_n(&fw_on, __ATOMIC_ACQUIRE)) {
        fw_unlock();
        return 1;
    }
    int slot_idx = fw_n;
    void *slot = (char *)fw_va + (size_t)slot_idx * PS5_MEM_UNIT;
    fw_phys[slot_idx] = block->physical;
    __atomic_store_n(&fw_n, slot_idx + 1, __ATOMIC_RELEASE);
    fw_active++;
    fw_unlock();

    void *at = slot;
    int rc = sceKernelMapDirectMemory(&at, PS5_MEM_UNIT, cpu_rw, PS5_KERNEL_MAP_FIXED, block->physical, PS5_MEM_UNIT);
    if (rc || at != slot) {
        if (!rc && at && sceKernelMunmap(at, PS5_MEM_UNIT)) block->relocated = at;   // as fill_private does
        fw_lock();
        fw_phys[slot_idx] = -1;
        fw_active--;
        fw_unlock();
        if (block->relocated) {
            *result = PS5_MEM_RELOCATED;
            return 0;
        }
        return 1;
    }
    uint64_t t1 = plat_now_ns();
    int r = fill ? fill(ctx, slot) : (memset(slot, 0, PS5_MEM_UNIT), 0);
    uint64_t t2 = plat_now_ns();
    fw_lock();
    fw_active--;
    fw_unlock();
    COMMIT_ADD(PS5_COMMIT_PRIVMAP, t1 - t0);
    COMMIT_ADD(PS5_COMMIT_FILL, t2 - t1);
    if (report) report->private_status = 0;
    *result = r;
    return 0;
}

int ps5_mem_fill_window(int on) {
    __atomic_store_n(&fw_on, on ? 1 : 0, __ATOMIC_RELEASE);
    if (!on) {   // the slots go now: nothing lingers mapped while off
        fw_lock();
        fw_wait_idle_locked();
        fw_flush_locked();
        fw_unlock();
    }
    return 0;
}
uint64_t ps5_mem_fill_window_flushes(void) { return __atomic_exchange_n(&fw_flushes, 0, __ATOMIC_RELAXED); }

static int fill_private(Ps5MemBlock *block, Ps5MemCommitReport *report, int (*fill)(void *ctx, void *unit), void *ctx) {
    int wres;
    if (!fill_window(block, report, fill, ctx, &wres)) return wres;
    void *at = NULL;
    uint64_t t0 = plat_now_ns();
    int result = sceKernelMapDirectMemory(&at, PS5_MEM_UNIT, cpu_rw, 0, block->physical, PS5_MEM_UNIT);
    uint64_t t1 = plat_now_ns();
    if (report) report->private_status = result;
    if (result) return result;
    if (!at) return PS5_MEM_RELOCATED;
    if (fill) result = fill(ctx, at);
    else memset(at, 0, PS5_MEM_UNIT);   // the direct-memory allocator can return a previously used unit
    uint64_t t2 = plat_now_ns();
    int unmapped = sceKernelMunmap(at, PS5_MEM_UNIT);
    COMMIT_ADD(PS5_COMMIT_PRIVMAP, (t1 - t0) + (plat_now_ns() - t2));
    COMMIT_ADD(PS5_COMMIT_FILL, t2 - t1);
    if (report) report->private_unmap_status = unmapped;
    if (unmapped) block->relocated = at;   // still mapped: ps5_mem_release unmaps it, the physical unit is kept
    return result ? result : unmapped;
}

static int zp_take(int64_t *physical, bool fill);
static volatile int zp_on;

static int commit(Ps5MemBlock *block, Ps5MemCommitReport *report, bool probe_any, int (*fill)(void *ctx, void *unit),
                  void *ctx) {
    if (report) *report = (Ps5MemCommitReport){0};
    if (!block->reserved || block->committed || block->allocated || block->relocated) return PS5_MEM_BAD_REQUEST;
    uint64_t c0 = plat_now_ns();
    // MKW_ZERO_POOL: a fresh unit the pool's thread zeroed already needs neither the allocation nor the private map; a
    // fill (an unpack) writes its own contents, so it takes a recycled unit not zeroed yet and skips the allocation only.
    int pooled = probe_any ? 0 : zp_take(&block->physical, fill != NULL);
    int result = pooled ? 0 : probe_any ? alloc_dmem_high(PS5_MEM_UNIT, PS5_MEM_UNIT, &block->physical)
                                        : slab_alloc_run(1, &block->physical, 0);
    COMMIT_ADD(PS5_COMMIT_ALLOC, plat_now_ns() - c0);
    if (report) *report = (Ps5MemCommitReport){.attempted = true, .allocation_status = result};
    if (result) return result;
    block->allocated = true;
    if (report) report->physical = block->physical;
    if (probe_any) {
        result = probe_any_mapping(block, report);
        if (result) return result;
    }

    result = pooled == 1 && !fill ? 0 : fill_private(block, report, fill, ctx);
    if (result) {
        int cleanup = block->relocated ? 0 : release_physical(block);
        return cleanup ? cleanup : result;
    }

    // MAP_FIXED replaces the single reservation this block already owns. Use
    // the direct-unit alignment seen in Hookshot a3551c6's guest mappings.
    void *mapped = (void *)block->address;
    uint64_t f0 = plat_now_ns();
    result = sceKernelMapDirectMemory(&mapped, PS5_MEM_UNIT, cpu_rw, PS5_KERNEL_MAP_FIXED,
                                      block->physical, PS5_MEM_UNIT);
    uint64_t f1 = plat_now_ns();
    COMMIT_ADD(PS5_COMMIT_FIXED, f1 - f0);
    if (report) {
        report->fixed_attempted = true;
        report->fixed_address = mapped;
        report->mapping_status = result;
    }
    if (!result && mapped != (void *)block->address) result = discard_relocation(block, mapped);
    if (result) {
        int cleanup = block->relocated ? 0 : release_physical(block);
        return cleanup ? cleanup : result;
    }
    block->committed = true;
    if (!fill) COMMIT_ADD(PS5_COMMIT_FRESH_NS, f1 - c0), COMMIT_ADD(PS5_COMMIT_FRESH_N, 1);
    return 0;
}

// MKW_COMMIT_RUN (default 0, "ab"; ps5_mem_commit_run_mode): the batched fresh commits below run only while it is on.
// Untested on the console (01/12/2026), hence the switch.
static volatile int cr_on;
int ps5_mem_commit_run_mode(int on) {
    __atomic_store_n(&cr_on, on ? 1 : 0, __ATOMIC_RELEASE);
    return 0;
}
bool ps5_mem_commit_run_on(void) { return __atomic_load_n(&cr_on, __ATOMIC_ACQUIRE) != 0; }

// MKW_FAULT_RUN (ps5_guest_memory.c plat_mem_fault_run_mode): the free-units rule below no longer declines a run
// outright; it takes the run from a partial slab with that many units free in a row (refilling partial slabs, as the
// rule wants) and declines only when none has them. T-006 (06/12/2026): the fresh-commit storms cost ~121 us a unit,
// the cost of single-unit commits, though a sequential walk would have been committed in runs: with 168,223 units
// released as zero and 61,356 unpacked again over the tour, partial slabs held 16 MiB free most of the time, and the
// rule sent every run to single commits.
#ifndef PS5_SLAB_RUN_FREE
#define PS5_SLAB_RUN_FREE 256   // units free in partial slabs (16 MiB) from which runs are declined (host tests: fewer)
#endif
static volatile int cr_partial;
static volatile int cr_split;
static uint64_t cr_st[5];         // since ps5_mem_commit_run_stats: runs, units, declined, from a partial slab, failed
static uint64_t cr_split_st[3];   // since ps5_mem_commit_run_split_stats: splits, partial sub-runs, fresh-slab fallbacks
int ps5_mem_commit_run_partial(int on) {
    __atomic_store_n(&cr_partial, on ? 1 : 0, __ATOMIC_RELEASE);
    return 0;
}
int ps5_mem_commit_run_split_mode(int on) {
    __atomic_store_n(&cr_split, on ? 1 : 0, __ATOMIC_RELEASE);
    return 0;
}
bool ps5_mem_commit_run_split_on(void) { return __atomic_load_n(&cr_split, __ATOMIC_ACQUIRE) != 0; }
void ps5_mem_commit_run_stats(uint64_t out[5]) {
    for (int i = 0; i < 5; i++) out[i] = __atomic_exchange_n(&cr_st[i], 0, __ATOMIC_RELAXED);
}
void ps5_mem_commit_run_split_stats(uint64_t out[3]) {
    for (int i = 0; i < 3; i++) out[i] = __atomic_exchange_n(&cr_split_st[i], 0, __ATOMIC_RELAXED);
}

int ps5_mem_commit_run_part(Ps5MemBlock *const *blocks, int n, int *committed) {
    if (committed) *committed = 0;
    // When MKW_ZERO_POOL is on, let single-unit commits consume pre-zeroed pooled units instead of bypassing them.
    // When MKW_GUEST_SLAB is on, cap runs to a single slab and decline multi-unit runs once >=16 MiB (256 units) sits free inside
    // partial slabs so single-unit commits refill those slots before allocating fresh OS slabs (ko-sw12: 517 MiB).
    int son = __atomic_load_n(&slab_on, __ATOMIC_ACQUIRE);
    int split_on = committed && __atomic_load_n(&cr_split, __ATOMIC_ACQUIRE);
    if (n <= 0 || n > 32 || !ps5_mem_commit_run_on() || __atomic_load_n(&zp_on, __ATOMIC_ACQUIRE))
        return PS5_MEM_BAD_REQUEST;
    int partial_only = 0;
    if (son && n > 1 && (n > (int)PS5_SLAB_UNITS || __atomic_load_n(&slab_st_free_units, __ATOMIC_RELAXED) >= PS5_SLAB_RUN_FREE)) {
        if (n > (int)PS5_SLAB_UNITS) {
            if (!split_on) {
                __atomic_add_fetch(&cr_st[2], 1, __ATOMIC_RELAXED);
                return PS5_MEM_BAD_REQUEST;
            }
            n = (int)PS5_SLAB_UNITS;
        }
        if (!__atomic_load_n(&cr_partial, __ATOMIC_ACQUIRE) && !split_on) {
            __atomic_add_fetch(&cr_st[2], 1, __ATOMIC_RELAXED);
            return PS5_MEM_BAD_REQUEST;
        }
        partial_only = 1;
    }
    uintptr_t base = blocks[0]->address;
    for (int i = 0; i < n; i++)
        if (!blocks[i]->reserved || blocks[i]->committed || blocks[i]->allocated || blocks[i]->relocated ||
            blocks[i]->address != base + (uintptr_t)i * PS5_MEM_UNIT)
            return PS5_MEM_BAD_REQUEST;
    int64_t phys = 0;
    int from_partial = partial_only, from_fresh = 0, did_split = 0;
    uint64_t c0 = plat_now_ns();
    int rc = slab_alloc_run(n, &phys, partial_only);
    if (rc == PS5_MEM_BAD_REQUEST && partial_only && split_on && n >= 2) {
        int got_n = 0;
        rc = slab_alloc_run_best(n, &got_n, &phys, &from_fresh);
        if (!rc) {
            did_split = got_n < n;
            n = got_n;
            from_partial = !from_fresh;
        }
    }
    uint64_t a1 = plat_now_ns();
    COMMIT_ADD(PS5_COMMIT_ALLOC, a1 - c0);
    if (rc) {
        __atomic_add_fetch(&cr_st[rc == PS5_MEM_BAD_REQUEST ? 2 : 4], 1, __ATOMIC_RELAXED);
        return rc;
    }
    if (from_partial) __atomic_add_fetch(&cr_st[3], 1, __ATOMIC_RELAXED);
    if (did_split) __atomic_add_fetch(&cr_split_st[0], 1, __ATOMIC_RELAXED);
    if (split_on && partial_only && !from_fresh && did_split) __atomic_add_fetch(&cr_split_st[1], 1, __ATOMIC_RELAXED);
    if (from_fresh) __atomic_add_fetch(&cr_split_st[2], 1, __ATOMIC_RELAXED);
    size_t bytes = (size_t)n * PS5_MEM_UNIT;
    // Zero through one temporary map outside fw_spin so concurrent faults do not serialize behind the fill window.
    void *priv = NULL;
    rc = sceKernelMapDirectMemory(&priv, bytes, cpu_rw, 0, phys, PS5_MEM_UNIT);
    uint64_t m1 = plat_now_ns();
    if (rc || !priv) {
        if (!rc && priv) sceKernelMunmap(priv, bytes);
        slab_free_run(phys, n);
        __atomic_add_fetch(&cr_st[4], 1, __ATOMIC_RELAXED);
        return rc ? rc : PS5_MEM_RELOCATED;
    }
    memset(priv, 0, bytes);
    uint64_t z1 = plat_now_ns();
    int unmap_rc = sceKernelMunmap(priv, bytes);
    uint64_t u1 = plat_now_ns();
    COMMIT_ADD(PS5_COMMIT_PRIVMAP, (m1 - a1) + (u1 - z1));
    COMMIT_ADD(PS5_COMMIT_FILL, z1 - m1);
    if (unmap_rc) {
        // Keep physical memory owned while still privately mapped (cannot safely reuse).
        __atomic_add_fetch(&cr_st[4], 1, __ATOMIC_RELAXED);
        return unmap_rc;
    }
    void *mapped = (void *)base;
    rc = sceKernelMapDirectMemory(&mapped, bytes, cpu_rw, PS5_KERNEL_MAP_FIXED, phys, PS5_MEM_UNIT);
    uint64_t f1 = plat_now_ns();
    COMMIT_ADD(PS5_COMMIT_FIXED, f1 - u1);
    if (!rc && mapped != (void *)base) {
        if (!sceKernelMunmap(mapped, bytes)) slab_free_run(phys, n);
        __atomic_add_fetch(&cr_st[4], 1, __ATOMIC_RELAXED);
        return PS5_MEM_RELOCATED;
    }
    if (rc) {
        slab_free_run(phys, n);
        __atomic_add_fetch(&cr_st[4], 1, __ATOMIC_RELAXED);
        return rc;
    }
    for (int i = 0; i < n; i++) {
        blocks[i]->physical = phys + (int64_t)i * PS5_MEM_UNIT;
        blocks[i]->allocated = true;
        blocks[i]->committed = true;
    }
    COMMIT_ADD(PS5_COMMIT_FRESH_NS, f1 - c0);
    COMMIT_ADD(PS5_COMMIT_FRESH_N, (uint64_t)n);
    __atomic_add_fetch(&cr_st[0], 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&cr_st[1], (uint64_t)n, __ATOMIC_RELAXED);
    if (committed) *committed = n;
    return 0;
}

int ps5_mem_commit_run(Ps5MemBlock *const *blocks, int n) {
    return ps5_mem_commit_run_part(blocks, n, NULL);
}

// ---- MKW_ZERO_POOL (default 0; ps5_mem_zero_pool): direct-memory units kept zeroed ahead of the commits
// that need them. Pool-churn logs of 28/11/2026 (slice0_*, slice1_*, 1.8.0 GP): the game maps and touches 5-21 MiB
// pools and frees them ~0.1 s later; the worst race frames (113-122 ms) were 600-700 fresh units backed in one frame,
// ~166 us each on the faulting thread: allocation ~13, private map and unmap ~97 (only to zero it before the guest
// sees it), memset ~7, fixed map ~49. A released unit (decommit, release, MKW_PACK's) goes to the pool instead of back
// to the system; the "zeropool" thread zeroes it (32 at a time through one window, zp_zero_batch), and tops the pool
// up with fresh allocations while direct memory is plentiful. A commit then pays the fixed map alone. Scored 28/11/2026
// with MKW_DECOMMIT_RUN (drz_* against dr_*): no clear gain over DECOMMIT_RUN alone, so it stays off. Zeroed before the
// fixed map, as fill_private's comment requires. Nothing maps a pooled unit: its guest map and private map are gone
// when it comes in (a still-mapped unit stays `relocated` and never reaches release_physical), and change() refuses
// to decommit a range a GPU import still holds. Spin-locked like the units: commits run in the fault handler.
// Zeroed only up to ZP_READY: at first every recycled unit was zeroed, ~17.5k a race, though only ~6.5k fresh commits
// needed zeros; the other ~11k went to unpacks, which write their own bytes through a private map anyway, and the 22k
// extra map calls doubled the race's slow protection changes (zp1_2, zs_1 against zp0_*, 28/11/2026: frames over 20 ms
// 236-253 -> 322-351; the kernel serialises the process's map calls).
enum { ZP_CAP = 768,            // 48 MiB: two of the game's 21 MiB pools in flight
       ZP_READY = 448,          // zeroed units kept for fresh commits (28 MiB: one pool and a half)
       ZP_TOP = 192 };          // fresh units allocated ahead (12 MiB) when the pool runs low
// Both against sceKernelAvailableDirectMemorySize, the largest free area: 320-450 MiB through a 1.8.0 GP while all
// areas held 925-1184 MiB (zp1_1, 28/11/2026; at 512 the pool gave every unit back and never served a commit). The
// governor's floor on the same number is 128 MiB (vk_mem_upload.c DMEM_FLOOR_BYTES).
#ifndef ZP_TOP_AVAIL
#define ZP_TOP_AVAIL (256ull << 20)    // fresh units allocated ahead only while this much is free
#endif
#ifndef ZP_TRIM_AVAIL
#define ZP_TRIM_AVAIL (160ull << 20)   // below it the pool gives its units back to the system (host tests: 0)
#endif
static int zp_started;
static char zp_spin;
static int64_t zp_ready[ZP_CAP], zp_dirty[ZP_CAP];   // zp_spin
static int zp_nready, zp_ndirty;                     // zp_spin
static uint64_t zp_st[5];   // taken zeroed, taken dirty, missed, recycled, zeroed by the thread
static void zp_lock(void) { ps5_spin_lock_id(&zp_spin, PS5_SPIN_ZP); }
static void zp_unlock(void) { ps5_spin_unlock(&zp_spin); }

// 1 a zeroed unit, 2 a recycled one not zeroed yet (its first contents still to write), 0 none. A fill takes a zeroed
// one only when no other is left.
static int zp_take(int64_t *physical, bool fill) {
    if (!__atomic_load_n(&zp_on, __ATOMIC_ACQUIRE)) return 0;
    int got = 0;
    zp_lock();
    if (fill && zp_ndirty) *physical = zp_dirty[--zp_ndirty], got = 2;
    else if (zp_nready) *physical = zp_ready[--zp_nready], got = 1;
    else if (zp_ndirty) *physical = zp_dirty[--zp_ndirty], got = 2;
    zp_unlock();
    __atomic_add_fetch(&zp_st[got ? got - 1 : 2], 1, __ATOMIC_RELAXED);
    return got;
}

static bool zp_give(int64_t physical) {
    if (!__atomic_load_n(&zp_on, __ATOMIC_ACQUIRE)) return false;
    bool kept = false;
    zp_lock();
    if (zp_nready + zp_ndirty < ZP_CAP) zp_dirty[zp_ndirty++] = physical, kept = true;
    zp_unlock();
    if (kept) __atomic_add_fetch(&zp_st[3], 1, __ATOMIC_RELAXED);
    return kept;
}

static uint64_t zp_avail(void) {
    int64_t dmem_total = sceKernelGetDirectMemorySize();
    int64_t dmem_end = dmem_total > 0 ? dmem_total : INT64_MAX;
    int64_t phys = 0;
    size_t avail = 0;
    return sceKernelAvailableDirectMemorySize(0, dmem_end, PS5_MEM_UNIT, &phys, &avail) == 0 ? avail : UINT64_MAX;
}

static bool zp_zero(int64_t physical) {   // false: the private map failed (the unit is released) or stayed (leaked)
    void *at = NULL;
    if (sceKernelMapDirectMemory(&at, PS5_MEM_UNIT, cpu_rw, 0, physical, PS5_MEM_UNIT) || !at) {
        (void)slab_free_unit(physical);
        return false;
    }
    memset(at, 0, PS5_MEM_UNIT);
    if (sceKernelMunmap(at, PS5_MEM_UNIT)) {
        static int said;
        if (!said++) fprintf(stderr, "PS5 memory: zero pool: unmapping a zeroed unit failed; the unit is left mapped\n");
        return false;
    }
    return true;
}

// Up to 32 units zeroed through one 2 MiB window: each mapped into its slot (~2 us), zeroed, then one unmap for all
// (14.5 us against ~42 for each unit's own, MKW_MAP_PROBE 28/11/2026). Zeroing every recycled unit through its own
// private map, ~17.5k a race, lowered the race's 1 % low by 2-4 fps: each unmap interrupts every core. p[] keeps the
// zeroed ones (the count returned); the others are given back to the system.
enum { ZP_WIN_UNITS = 32 };
static void *zp_win;   // the thread's window, reserved while idle; NULL: none yet (or lost)
static int zp_zero_batch(int64_t *p, int n) {
    if (!zp_win) {
        void *v = NULL;
        if (!sceKernelReserveVirtualRange(&v, (size_t)ZP_WIN_UNITS * PS5_MEM_UNIT, 0, PS5_MEM_UNIT) && v) zp_win = v;
    }
    if (!zp_win) {   // unit by unit
        int k = 0;
        for (int i = 0; i < n; i++)
            if (zp_zero(p[i])) p[k++] = p[i];
        return k;
    }
    bool in[ZP_WIN_UNITS] = {0};
    for (int i = 0; i < n; i++) {
        void *slot = (char *)zp_win + (size_t)i * PS5_MEM_UNIT, *at = slot;
        int rc = sceKernelMapDirectMemory(&at, PS5_MEM_UNIT, cpu_rw, PS5_KERNEL_MAP_FIXED, p[i], PS5_MEM_UNIT);
        if (!rc && at == slot) {
            memset(slot, 0, PS5_MEM_UNIT);
            in[i] = true;
        } else {
            if (!rc && at && sceKernelMunmap(at, PS5_MEM_UNIT)) continue;   // still mapped elsewhere: kept, unused
            (void)slab_free_unit(p[i]);
        }
    }
    size_t win = (size_t)ZP_WIN_UNITS * PS5_MEM_UNIT;
    if (sceKernelMunmap(zp_win, win)) {   // still mapped: the units stay there, unused
        static int said;
        if (!said++) fprintf(stderr, "PS5 memory: zero pool: unmapping its window failed; its units are left mapped\n");
        zp_win = NULL;
        return 0;
    }
    void *again = zp_win;
    if (sceKernelReserveVirtualRange(&again, win, 0, PS5_MEM_UNIT) || again != zp_win) {
        if (again && again != zp_win) sceKernelMunmap(again, win);
        zp_win = NULL;   // reserved afresh at the next batch
    }
    int k = 0;
    for (int i = 0; i < n; i++)
        if (in[i]) p[k++] = p[i];
    return k;
}

static void *zp_main(void *arg) {
    (void)arg;
    uint64_t avail = UINT64_MAX, avail_t = 0;
    for (;;) {
        uint64_t now = plat_now_ns();
        if (now - avail_t >= 20000000ull) avail = zp_avail(), avail_t = now;   // ~20 us a call: 50 a second
        int on = __atomic_load_n(&zp_on, __ATOMIC_ACQUIRE);
        int64_t batch[ZP_WIN_UNITS], give = 0;
        int n = 0, what = 0;   // 1 zero recycled units, 2 give one back, 3 allocate some ahead
        zp_lock();
        if (!on || avail < ZP_TRIM_AVAIL) {
            if (zp_ndirty) give = zp_dirty[--zp_ndirty], what = 2;
            else if (zp_nready) give = zp_ready[--zp_nready], what = 2;
        } else if (zp_ndirty && zp_nready < ZP_READY) {
            while (n < ZP_WIN_UNITS && zp_ndirty && zp_nready + n < ZP_READY) batch[n++] = zp_dirty[--zp_ndirty];
            what = 1;
        } else if (zp_nready < ZP_TOP && avail >= ZP_TOP_AVAIL) {
            n = ZP_TOP - zp_nready < ZP_WIN_UNITS ? ZP_TOP - zp_nready : ZP_WIN_UNITS;
            what = 3;
        }
        zp_unlock();
        if (!what) {
            plat_sleep_ns(1000000);
            continue;
        }
        if (what == 2) {
            (void)slab_free_unit(give);
            continue;
        }
        if (what == 3) {
            int got = 0;
            while (got < n && !slab_alloc_run(1, &batch[got], 0)) got++;
            if (got < n) avail = 0, avail_t = plat_now_ns();   // out of memory: no more ahead until the next look
            else avail = avail > (uint64_t)got * PS5_MEM_UNIT ? avail - (uint64_t)got * PS5_MEM_UNIT : 0;
            n = got;
        }
        n = zp_zero_batch(batch, n);
        __atomic_add_fetch(&zp_st[4], (uint64_t)n, __ATOMIC_RELAXED);
        int kept = 0;
        zp_lock();
        while (kept < n && zp_nready + zp_ndirty < ZP_CAP) zp_ready[zp_nready++] = batch[kept++];
        zp_unlock();
        for (; kept < n; kept++) (void)slab_free_unit(batch[kept]);
    }
    return NULL;
}

// The runtime's own spawn where it is linked (ps5_threads.c: the default CPU mask, a signal stack, the name); the host
// model of the tests has none.
extern int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) __attribute__((weak));
static void zp_entry(void *arg) { zp_main(arg); }

int ps5_mem_zero_pool(int on) {
    if (on && !zp_started) {
        if (plat_thread_spawn) {
            if (!plat_thread_spawn(zp_entry, NULL, "zeropool", 0)) return -1;
        } else {
            pthread_t t;
            if (pthread_create(&t, NULL, zp_main, NULL)) return -1;
            pthread_detach(t);
        }
        zp_started = 1;
    }
    __atomic_store_n(&zp_on, on ? 1 : 0, __ATOMIC_RELEASE);   // off: the thread gives the units back
    return 0;
}

uint64_t ps5_mem_zero_pool_bytes(void) {
    zp_lock();
    uint64_t n = (uint64_t)(zp_nready + zp_ndirty);
    zp_unlock();
    return n * PS5_MEM_UNIT;
}

void ps5_mem_zero_pool_stats(uint64_t out[7]) {
    for (int i = 0; i < 5; i++) out[i] = __atomic_exchange_n(&zp_st[i], 0, __ATOMIC_RELAXED);
    zp_lock();
    out[5] = (uint64_t)zp_nready, out[6] = (uint64_t)zp_ndirty;
    zp_unlock();
}

// MKW_MAP_PROBE=1 (once, at the first frame): what one fixed map of 2 MiB of contiguous direct memory costs against
// 32 maps of 64 KiB, and whether 64 KiB of a 2 MiB allocation can be unmapped and released on its own. Decides whether
// a fresh pool's units can be backed several to a call: with the zero pool, 748 fresh units in one frame still took
// 55 ms in their fixed maps alone (zu_1, 28/11/2026, ~74 us each).
void ps5_mem_map_probe(char *out, size_t cap) {
    enum { N = 32, BIG = N * PS5_MEM_UNIT };
    void *va = NULL;
    if (sceKernelReserveVirtualRange(&va, BIG, 0, BIG) || !va) {
        snprintf(out, cap, "no reservation");
        return;
    }
    uint64_t best[6] = {~0ull, ~0ull, ~0ull, ~0ull, ~0ull, ~0ull};   // alloc, map 1, unmap 1, map 32, unmap 32, touch
    int rc_part_unmap = 0, rc_part_rel = 0, rc_rest = 0;
    for (int round = 0; round < 4; round++) {
        int64_t phys = 0;
        uint64_t t0 = plat_now_ns();
        if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), BIG, PS5_MEM_UNIT, PS5_KERNEL_DIRECT_TYPE_CPU,
                                          &phys)) {
            snprintf(out, cap, "no 2 MiB of direct memory");
            sceKernelMunmap(va, BIG);
            return;
        }
        uint64_t t1 = plat_now_ns(), t[6] = {t1 - t0};
        void *at = va;
        int rc = sceKernelMapDirectMemory(&at, BIG, cpu_rw, PS5_KERNEL_MAP_FIXED, phys, PS5_MEM_UNIT);
        uint64_t t2 = plat_now_ns();
        t[1] = t2 - t1;
        if (!rc) {
            for (int i = 0; i < N; i++) ((volatile char *)va)[(size_t)i * PS5_MEM_UNIT] = 1;
            t[5] = plat_now_ns() - t2;
            t2 = plat_now_ns();
            rc = sceKernelMunmap(va, BIG);
            t[2] = plat_now_ns() - t2;
        }
        void *again = va;
        if (!rc) rc = sceKernelReserveVirtualRange(&again, BIG, 0, BIG) || again != va;   // as reserve_exact
        uint64_t t3 = plat_now_ns();
        for (int i = 0; !rc && i < N; i++) {
            void *u = (char *)va + (size_t)i * PS5_MEM_UNIT;
            rc = sceKernelMapDirectMemory(&u, PS5_MEM_UNIT, cpu_rw, PS5_KERNEL_MAP_FIXED, phys + (int64_t)i * PS5_MEM_UNIT,
                                          PS5_MEM_UNIT);
        }
        uint64_t t4 = plat_now_ns();
        t[3] = t4 - t3;
        for (int i = 0; !rc && i < N; i++) rc = sceKernelMunmap((char *)va + (size_t)i * PS5_MEM_UNIT, PS5_MEM_UNIT);
        t[4] = plat_now_ns() - t4;
        if (rc) {
            snprintf(out, cap, "round %d failed (%#x)", round, rc);
            sceKernelReleaseDirectMemory(phys, BIG);
            sceKernelMunmap(va, BIG);
            return;
        }
        for (int k = 0; k < 6; k++) if (t[k] < best[k]) best[k] = t[k];
        if (round == 3) {   // a part on its own: map whole, unmap and release the first unit, then the rest
            again = va;
            sceKernelReserveVirtualRange(&again, BIG, 0, BIG);
            at = va;
            if (!sceKernelMapDirectMemory(&at, BIG, cpu_rw, PS5_KERNEL_MAP_FIXED, phys, PS5_MEM_UNIT)) {
                rc_part_unmap = sceKernelMunmap(va, PS5_MEM_UNIT);
                rc_part_rel = sceKernelReleaseDirectMemory(phys, PS5_MEM_UNIT);
                ((volatile char *)va)[PS5_MEM_UNIT] = 2;   // the rest still mapped and writable
                sceKernelMunmap((char *)va + PS5_MEM_UNIT, BIG - PS5_MEM_UNIT);
                rc_rest = sceKernelReleaseDirectMemory(phys + PS5_MEM_UNIT, BIG - PS5_MEM_UNIT);
                if (rc_part_rel) sceKernelReleaseDirectMemory(phys, PS5_MEM_UNIT);
            } else sceKernelReleaseDirectMemory(phys, BIG);
        } else {
            sceKernelReleaseDirectMemory(phys, BIG);
            again = va;
            sceKernelReserveVirtualRange(&again, BIG, 0, BIG);
        }
    }
    sceKernelMunmap(va, BIG);
    snprintf(out, cap, "best of 4, us: alloc 2 MiB %.1f; one fixed map of 2 MiB %.1f, its unmap %.1f, "
            "first touch of its 32 units %.1f; 32 fixed maps of 64 KiB %.1f, their unmaps %.1f; part unmap %#x, part "
            "release %#x, rest release %#x", best[0] / 1e3, best[1] / 1e3, best[2] / 1e3, best[5] / 1e3,
            best[3] / 1e3, best[4] / 1e3, rc_part_unmap, rc_part_rel, rc_rest);
}

int ps5_mem_commit(Ps5MemBlock *block, Ps5MemCommitReport *report) {
    return commit(block, report, false, NULL, NULL);
}

int ps5_mem_commit_fill(Ps5MemBlock *block, Ps5MemCommitReport *report, int (*fill)(void *ctx, void *unit), void *ctx) {
    return commit(block, report, false, fill, ctx);
}

int ps5_mem_commit_probe(Ps5MemBlock *block, Ps5MemCommitReport *report) {
    if (!report) return PS5_MEM_BAD_REQUEST;
    return commit(block, report, true, NULL, NULL);
}

static _Thread_local Ps5ProtBatch *tl_batch;   // ps5_mem_batch_begin
static void batch_flush(Ps5ProtBatch *b);

int ps5_mem_protect_native(Ps5MemBlock *block, size_t offset, size_t bytes, Ps5MemProt protection) {
    const int flags[] = {0, PS5_KERNEL_PROT_CPU_READ, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE};
    if (!block->committed || !bytes || offset >= PS5_MEM_UNIT || bytes > PS5_MEM_UNIT - offset ||
        offset % PS5_MEM_PAGE || bytes % PS5_MEM_PAGE || (unsigned)protection >= sizeof flags / sizeof *flags)
        return PS5_MEM_BAD_REQUEST;
    int prot = flags[protection];
    if (protection > 0 && prot_watch_has_gpu(block->address + offset, bytes))
        prot |= PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE;
    Ps5ProtBatch *b = tl_batch;
    if (!b) return sceKernelMprotect((void *)(block->address + offset), bytes, prot);
    for (uintptr_t p = block->address + offset, end = p + bytes; p < end; p += PS5_MEM_PAGE) {
        if (b->n && (p < b->base || (p - b->base) / PS5_MEM_PAGE >= PS5_PROT_BATCH_PAGES)) batch_flush(b);
        if (!b->n) b->base = p;
        int i = (int)((p - b->base) / PS5_MEM_PAGE);
        while (b->n <= i) b->prot[b->n++] = -1;   // pages between that change nothing
        b->prot[i] = (int16_t)prot;
    }
    return 0;
}

static void batch_flush(Ps5ProtBatch *b) {
    for (int i = 0; i < b->n;) {
        int j = i + 1;
        while (j < b->n && b->prot[j] == b->prot[i]) j++;
        if (b->prot[i] >= 0) {
            int r = sceKernelMprotect((void *)(b->base + (uintptr_t)i * PS5_MEM_PAGE), (size_t)(j - i) * PS5_MEM_PAGE,
                                      b->prot[i]);
            if (r && !b->err) b->err = r;
        }
        i = j;
    }
    b->n = 0;
}

void ps5_mem_batch_begin(Ps5ProtBatch *batch) {
    batch->n = 0, batch->err = 0, batch->base = 0;
    tl_batch = batch;
}

int ps5_mem_batch_flush(void) {
    Ps5ProtBatch *b = tl_batch;
    if (!b) return 0;
    batch_flush(b);
    int e = b->err;
    b->err = 0;
    return e;
}

Ps5ProtBatch *ps5_mem_batch_swap(Ps5ProtBatch *batch) {
    Ps5ProtBatch *prev = tl_batch;
    tl_batch = batch;
    return prev;
}

int ps5_mem_batch_end(void) {
    int e = ps5_mem_batch_flush();
    tl_batch = NULL;
    return e;
}

int ps5_mem_protect(Ps5MemBlock *block, size_t offset, size_t bytes, bool writable) {
    return ps5_mem_protect_native(block, offset, bytes, writable ? PS5_MEM_RW : PS5_MEM_READ);
}

int ps5_mem_decommit(Ps5MemBlock *block) {
    if (!block->committed) return PS5_MEM_BAD_REQUEST;
    int result = sceKernelMunmap((void *)block->address, PS5_MEM_UNIT);
    if (result) return result;
    block->reserved = false;
    block->committed = false;

    // Reacquire without replacement. If someone took the hole, release only
    // our physical unit and leave the handle in a releasable state.
    result = reserve_exact(block, block->address);
    if (!result) block->reserved = true;
    int cleanup = release_physical(block);
    return cleanup ? cleanup : result;
}

int ps5_mem_decommit_run(Ps5MemBlock *const *blocks, int n) {
    if (n <= 0) return PS5_MEM_BAD_REQUEST;
    uintptr_t base = blocks[0]->address;
    for (int i = 0; i < n; i++)
        if (!blocks[i]->committed || blocks[i]->relocated || blocks[i]->address != base + (uintptr_t)i * PS5_MEM_UNIT)
            return PS5_MEM_BAD_REQUEST;
    size_t bytes = (size_t)n * PS5_MEM_UNIT;
    int result = sceKernelMunmap((void *)base, bytes);
    if (result) return result;   // nothing changed
    for (int i = 0; i < n; i++) blocks[i]->reserved = false, blocks[i]->committed = false;
    // The run's reservation back in one call where it lands in place; unit by unit (reserve_exact) where it does not.
    void *placed = (void *)base;
    result = sceKernelReserveVirtualRange(&placed, bytes, 0, PS5_MEM_UNIT);
    if (!result && placed != (void *)base) result = sceKernelMunmap(placed, bytes) ? PS5_MEM_RELOCATED : 1;
    if (!result)
        for (int i = 0; i < n; i++) blocks[i]->reserved = true;
    int first = 0;
    for (int i = 0; i < n; i++) {
        int r = 0;
        if (result) {
            r = reserve_exact(blocks[i], blocks[i]->address);
            if (!r) blocks[i]->reserved = true;
        }
        int cleanup = release_physical(blocks[i]);
        if (!first) first = r ? r : cleanup;
    }
    return result == PS5_MEM_RELOCATED ? result : first;
}

int ps5_mem_release(Ps5MemBlock *block) {
    if (block->relocated) {
        int result = sceKernelMunmap(block->relocated, PS5_MEM_UNIT);
        if (result) return result;
        block->relocated = NULL;
    }
    if (block->reserved) {
        int result = sceKernelMunmap((void *)block->address, PS5_MEM_UNIT);
        if (result) return result;
        block->reserved = false;
        block->committed = false;
    }
    int result = release_physical(block);
    if (!result) *block = (Ps5MemBlock){0};
    return result;
}

#ifdef __PROSPERO__
// Tag bit in the int64_t physical token returned by ps5_mem_map_host: raw physical direct-memory offsets are < 12 GiB
// (< 1<<34), whereas scatter tokens carry a heap pointer to Ps5HostScatter with bit 62 set.
#define PS5_HOST_SCATTER_BIT (1LL << 62)
typedef struct { int64_t phys; size_t len; } Ps5HostChunk;
typedef struct { size_t n; Ps5HostChunk c[]; } Ps5HostScatter;
#endif

void *ps5_mem_map_host(size_t bytes, size_t align, int64_t *physical) {
    if (!bytes || bytes % PS5_MEM_UNIT || !align || align % PS5_MEM_UNIT) return NULL;
#ifdef __PROSPERO__
    int64_t phys = 0;
    if (!alloc_dmem_high(bytes, PS5_MEM_UNIT, &phys)) {
        void *at = NULL;
        if (!sceKernelMapDirectMemory(&at, bytes, cpu_rw, 0, phys, align) && at) {
            *physical = phys;
            return at;
        }
        if (!sceKernelReleaseDirectMemory(phys, bytes)) dmem_high_note_free(phys);
    }
    if (bytes <= PS5_MEM_UNIT) return NULL;
    // Contiguous direct memory did not fit (e.g. a 27.3 MiB VP9 frame buffer when largest=8 MiB and all free=84 MiB,
    // ko-sw14 EdEmblem_SV01_00.webm): reserve one contiguous VA range and back it piecewise with MAP_FIXED chunks.
    size_t max_chunks = bytes / PS5_MEM_UNIT;
    Ps5HostScatter *sc = malloc(sizeof *sc + max_chunks * sizeof(Ps5HostChunk));
    if (!sc) return NULL;
    sc->n = 0;
    void *va = NULL;
    if (sceKernelReserveVirtualRange(&va, bytes, 0, align) || !va) {
        free(sc);
        return NULL;
    }
    size_t off = 0, step = 4ull << 20;
    while (off < bytes) {
        size_t chunk = bytes - off;
        if (chunk > step) chunk = step;
        chunk = (chunk / PS5_MEM_UNIT) * PS5_MEM_UNIT;
        int64_t cphys = 0;
        if (alloc_dmem_high(chunk, PS5_MEM_UNIT, &cphys)) {
            if (step > PS5_MEM_UNIT) { step >>= 1; continue; }
            goto scatter_fail;
        }
        void *want = (char *)va + off, *at = want;
        int rc = sceKernelMapDirectMemory(&at, chunk, cpu_rw, PS5_KERNEL_MAP_FIXED, cphys, PS5_MEM_UNIT);
        if (rc || at != want) {
            if (!rc && at) sceKernelMunmap(at, chunk);
            if (!sceKernelReleaseDirectMemory(cphys, chunk)) dmem_high_note_free(cphys);
            goto scatter_fail;
        }
        sc->c[sc->n++] = (Ps5HostChunk){cphys, chunk};
        off += chunk;
    }
    *physical = (int64_t)(uintptr_t)sc | PS5_HOST_SCATTER_BIT;
    return va;
scatter_fail:
    sceKernelMunmap(va, bytes);
    for (size_t i = 0; i < sc->n; i++)
        if (!sceKernelReleaseDirectMemory(sc->c[i].phys, sc->c[i].len)) dmem_high_note_free(sc->c[i].phys);
    free(sc);
    return NULL;
#else
    *physical = -1;
    return aligned_alloc(align, bytes);
#endif
}

int ps5_mem_unmap_host(void *at, size_t bytes, int64_t physical) {
#ifdef __PROSPERO__
    int result = sceKernelMunmap(at, bytes);
    if (result) return result;   // still mapped: the memory stays ours
    if (physical & PS5_HOST_SCATTER_BIT) {
        Ps5HostScatter *sc = (Ps5HostScatter *)(uintptr_t)(physical & ~PS5_HOST_SCATTER_BIT);
        for (size_t i = 0; i < sc->n; i++)
            if (!sceKernelReleaseDirectMemory(sc->c[i].phys, sc->c[i].len)) dmem_high_note_free(sc->c[i].phys);
        free(sc);
        return 0;
    }
    result = sceKernelReleaseDirectMemory(physical, bytes);
    if (!result) dmem_high_note_free(physical);
    return result;
#else
    (void)bytes, (void)physical;
    free(at);
    return 0;
#endif
}
