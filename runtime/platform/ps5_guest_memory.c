// PS5 platform memory with demand-backed 64 KiB direct-memory units.
// Guest commits record RW page state in the 2-level chunk directory without
// allocating physical DMEM; first access (SIGSEGV/SIGBUS) or explicit host
// kernel-write / GPU-import backing (plat_mem_back) allocates, maps, zeroes,
// and applies the unit's mixed native protections.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "platform.h"
#include "prot_watch.h"
#include "ps5_guest_memory.h"
#include "ps5_mixed.h"

#include <ps5platform/kernel.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#define ZSTD_STATIC_LINKING_ONLY   // ZSTD_initStaticDCtx: the fault handler decompresses without malloc
#include <zstd.h>

enum {
    PAGE = PS5_GUEST_PAGE,
    CHUNK_SHIFT = 24, // 16 MiB per chunk = 256 x 64 KiB Ps5MixedBlock units
    CHUNK_SIZE = 1u << CHUNK_SHIFT,
    CHUNK_UNITS = CHUNK_SIZE / PS5_MEM_UNIT,
    ALT_STACK_BYTES = 65536,
    LOG_EVERY_UNITS = 4096, // Log backed totals every 256 MiB of physical growth.
};

_Static_assert(PS5_GUEST_NONE + PLAT_MEM_RESERVED == PS5_GUEST_RESERVED &&
               PS5_GUEST_NONE + PLAT_PROT_READ == PS5_GUEST_READ &&
               PS5_GUEST_NONE + PLAT_PROT_RW == PS5_GUEST_RW, "guest/platform page states differ");
static const uint64_t address_limit = 1ull << 39;

typedef enum { RANGE_OTHER = 0, RANGE_HEAP = 1, RANGE_ALIAS = 2 } RangeKind;

typedef struct VmRange {
    uint64_t base, end;
    // Fixed-size directory of 16 MiB chunks, allocated once on reserve and
    // populated lazily on commit. Never reallocated or freed before shutdown,
    // so fault_handler and plat_mem_back can walk it without taking vm_lock.
    Ps5MixedBlock *volatile *chunks;
    size_t chunk_count;
    bool host; // Native anonymous allocation, with no guest subpages.
    RangeKind kind;
    struct VmRange *next;
} VmRange;

static VmRange *ranges;
static VmRange *cleanup_pending;
static bool stopped;
static pthread_mutex_t vm_lock = PTHREAD_MUTEX_INITIALIZER;

static size_t backed_units[3];
static size_t backed_by_cause[PLAT_BACK_N];
static size_t next_log_units = LOG_EVERY_UNITS;
static bool oom_logged;
static void (*g_vk_census)(char *out, size_t cap, int in_signal);

int sceKernelGetPageTableStats(int *cpu_total, int *cpu_free, int *gpu_total, int *gpu_free);

void ps5_mem_set_vk_census(void (*fn)(char *out, size_t cap, int in_signal)) {
    __atomic_store_n(&g_vk_census, fn, __ATOMIC_RELEASE);
}

static int (*g_fault_hook)(uint64_t addr);
static int (*g_watch_hook)(uint64_t addr, uint64_t rip);
static void (*g_crash_hook)(const PlatCrash *c);
static void (*g_early_hold_hook)(uint64_t addr, size_t n);
static int (*g_frozen_hook)(uint64_t addr);

_Thread_local int plat_fault_write;
_Thread_local uint64_t plat_fault_pc, plat_fault_ret;

static struct sigaction prev_sigsegv, prev_sigbus, prev_sigill, prev_sigfpe;
static pthread_once_t fault_once = PTHREAD_ONCE_INIT;

// Held across the unit's backing (direct-memory calls, an unpack): a waiter sleeps once a wait runs long, so a holder
// off its CPU gets one back (ps5_spin_lock, ps5_memory.h).
static inline void unit_lock(Ps5MixedBlock *u) { ps5_spin_lock_id(&u->lock, PS5_SPIN_UNIT); }

static inline bool unit_trylock(Ps5MixedBlock *u) { return !__atomic_test_and_set(&u->lock, __ATOMIC_ACQUIRE); }

static inline void unit_unlock(Ps5MixedBlock *u) { ps5_spin_unlock(&u->lock); }

static bool sdk_ok(const char *operation, uint64_t address, uint64_t bytes, int result) {
    if (result)
        fprintf(stderr, "PS5 memory %s %#llx+%#llx failed (%#x)\n", operation, (unsigned long long)address,
                (unsigned long long)bytes, (unsigned)result);
    return !result;
}

static void log_backed_totals(const char *call, uint64_t address, int err, int in_signal) {
    if (err && __atomic_exchange_n(&oom_logged, true, __ATOMIC_ACQ_REL)) return;
    int64_t phys = 0;
    size_t avail = 0, flex_avail = 0, flex_cfg = 0;
    int64_t dmem_total = sceKernelGetDirectMemorySize();
    int64_t dmem_end = dmem_total > 0 ? dmem_total : INT64_MAX;
    int avail_rc = sceKernelAvailableDirectMemorySize(0, dmem_end, PS5_MEM_UNIT, &phys, &avail);
    int flex_a_rc = sceKernelAvailableFlexibleMemorySize(&flex_avail);
    int flex_c_rc = sceKernelConfiguredFlexibleMemorySize(&flex_cfg);
    size_t heap_mib = (__atomic_load_n(&backed_units[RANGE_HEAP], __ATOMIC_RELAXED) * PS5_MEM_UNIT) >> 20;
    size_t alias_mib = (__atomic_load_n(&backed_units[RANGE_ALIAS], __ATOMIC_RELAXED) * PS5_MEM_UNIT) >> 20;
    size_t other_mib = (__atomic_load_n(&backed_units[RANGE_OTHER], __ATOMIC_RELAXED) * PS5_MEM_UNIT) >> 20;
    size_t total_mib = heap_mib + alias_mib + other_mib;
    size_t cw_mib = (__atomic_load_n(&backed_by_cause[PLAT_BACK_WRITE_FAULT], __ATOMIC_RELAXED) * PS5_MEM_UNIT) >> 20;
    size_t cr_mib = (__atomic_load_n(&backed_by_cause[PLAT_BACK_READ_FAULT], __ATOMIC_RELAXED) * PS5_MEM_UNIT) >> 20;
    size_t crr_mib = (__atomic_load_n(&backed_by_cause[PLAT_BACK_RT_READ], __ATOMIC_RELAXED) * PS5_MEM_UNIT) >> 20;
    size_t ci_mib = (__atomic_load_n(&backed_by_cause[PLAT_BACK_IMPORT], __ATOMIC_RELAXED) * PS5_MEM_UNIT) >> 20;
    char vk_buf[256] = "vk=none";
    void (*vk_fn)(char *, size_t, int) = __atomic_load_n(&g_vk_census, __ATOMIC_ACQUIRE);
    if (vk_fn) vk_fn(vk_buf, sizeof vk_buf, in_signal);
    int pt_cpu_tot = 0, pt_cpu_free = 0, pt_gpu_tot = 0, pt_gpu_free = 0;
    int pt_rc = sceKernelGetPageTableStats(&pt_cpu_tot, &pt_cpu_free, &pt_gpu_tot, &pt_gpu_free);
    char pt_buf[64];
    if (pt_rc == 0) snprintf(pt_buf, sizeof pt_buf, "pt=cpu:%d/%d gpu:%d/%d", pt_cpu_free, pt_cpu_tot, pt_gpu_free, pt_gpu_tot);
    else snprintf(pt_buf, sizeof pt_buf, "pt_rc=%#x", (unsigned)pt_rc);
    if (err) {
        fprintf(stderr,
                "PS5 memory back %#llx failed in %s (%#x): backed=%zu MiB (heap=%zu, alias=%zu, other=%zu), "
                "causes(w=%zu,rf=%zu,rr=%zu,imp=%zu MiB), "
                "dmem_avail=%zu/%lld MiB (rc=%#x), flex=%zu/%zu MiB (rc=%#x/%#x), %s, %s\n",
                (unsigned long long)address, call, (unsigned)err, total_mib, heap_mib, alias_mib, other_mib,
                cw_mib, cr_mib, crr_mib, ci_mib,
                avail_rc == 0 ? (avail >> 20) : 0, dmem_total > 0 ? (long long)(dmem_total >> 20) : 0ll,
                (unsigned)avail_rc, flex_a_rc == 0 ? (flex_avail >> 20) : 0,
                flex_c_rc == 0 ? (flex_cfg >> 20) : 0, (unsigned)flex_a_rc, (unsigned)flex_c_rc, pt_buf, vk_buf);
    } else {
        fprintf(stderr,
                "PS5 memory %s: backed=%zu MiB (heap=%zu, alias=%zu, other=%zu), causes(w=%zu,rf=%zu,rr=%zu,imp=%zu MiB), "
                "dmem_avail=%zu/%lld MiB, flex=%zu/%zu MiB, %s, %s\n",
                call, total_mib, heap_mib, alias_mib, other_mib, cw_mib, cr_mib, crr_mib, ci_mib,
                avail_rc == 0 ? (avail >> 20) : 0,
                dmem_total > 0 ? (long long)(dmem_total >> 20) : 0ll,
                flex_a_rc == 0 ? (flex_avail >> 20) : 0, flex_c_rc == 0 ? (flex_cfg >> 20) : 0, pt_buf, vk_buf);
    }
}

// The guest's backed memory by range kind and cause, and free direct memory, as one line for mkw.log (the census in
// log_backed_totals goes to stderr, the console's klog, so a run's log could not say where direct memory went: run
// nocache, 16/11/2026, free memory 1104 -> 105 MiB over three races with the VMA heap flat).
static void pk_backed_note(char *out, size_t cap);   // MKW_PACK, below

// sceKernelAvailableDirectMemorySize answers with one free area of the range, apparently the largest (840 MiB unchanged
// for 2,877 governor passes that were freeing memory, with ~2 GiB unaccounted for, fp-base7-20261119). This adds up the
// areas by asking again on each side of every one found, the widest range first; at most DMEM_SCAN_CALLS calls, so the
// total is a lower bound when *cut is set. For the log only (a few lines a run): nothing decides on it yet.
#define DMEM_SCAN_CALLS 1024
// Each scan also keeps the areas it found: scan_main's go to MKW_DMEM_BESTFIT's table (ps5_memory.c), and the log line
// sorts them by size and by side of the guest slabs' floor (below it: the GPU's and the title heap's zone).
enum { DMEM_HIST_N = 5 };   // areas under 2 MiB, 2-16, 16-64, 64-256, 256 MiB and more
typedef struct {
    struct { int64_t lo, hi; } todo[DMEM_SCAN_CALLS + 2];
    int64_t found[DMEM_SCAN_CALLS][2];
    uint64_t scratch[DMEM_SCAN_CALLS];
    int busy, nfound;
} DmemScan;
// scan_bench: plat_mem_pressure's own (MKW_BENCH's 1 Hz sampler), so a sample never finds the governor's scan busy
// and the governor never finds the sampler's busy (it would read that as no answer and act on the largest area alone).
static DmemScan scan_main, scan_bench;
static uint64_t dmem_free_scan_with(DmemScan *sc, int64_t dmem_total, int *areas, int *cut) {
    int n = 1, calls = 0;
    uint64_t total = 0;
    *areas = 0, *cut = 1;
    if (__atomic_exchange_n(&sc->busy, 1, __ATOMIC_ACQUIRE)) return 0;
    __typeof__(sc->todo[0]) *todo = sc->todo;
    todo[0].lo = 0, todo[0].hi = dmem_total;
    *cut = 0;
    sc->nfound = 0;
    while (n) {
        if (calls++ == DMEM_SCAN_CALLS) { *cut = 1; break; }
        int w = 0;
        for (int i = 1; i < n; i++)
            if (todo[i].hi - todo[i].lo > todo[w].hi - todo[w].lo) w = i;
        int64_t lo = todo[w].lo, hi = todo[w].hi, phys = 0;
        todo[w] = todo[--n];
        size_t size = 0;
        if (sceKernelAvailableDirectMemorySize(lo, hi, PS5_MEM_UNIT, &phys, &size) != 0 || !size) continue;
        if (phys < lo || (uint64_t)phys + size > (uint64_t)hi) continue;   // (not an answer about this range)
        total += size, ++*areas;
        sc->found[sc->nfound][0] = phys, sc->found[sc->nfound++][1] = (int64_t)size;
        if (phys - lo >= (int64_t)PS5_MEM_UNIT) todo[n].lo = lo, todo[n++].hi = phys;
        if (hi - phys - (int64_t)size >= (int64_t)PS5_MEM_UNIT) todo[n].lo = phys + (int64_t)size, todo[n++].hi = hi;
    }
    if (sc == &scan_main) ps5_mem_dmem_holes_publish(sc->found, sc->nfound, sc->scratch);
    __atomic_store_n(&sc->busy, 0, __ATOMIC_RELEASE);
    return total;
}

static uint64_t dmem_free_scan(int64_t dmem_total, int *areas, int *cut) {
    return dmem_free_scan_with(&scan_main, dmem_total, areas, cut);
}

void plat_mem_backed_summary(char *out, size_t cap) {
    int64_t phys = 0;
    size_t avail = 0;
    int64_t dmem_total = sceKernelGetDirectMemorySize();
    int64_t dmem_end = dmem_total > 0 ? dmem_total : INT64_MAX;
    int rc = sceKernelAvailableDirectMemorySize(0, dmem_end, PS5_MEM_UNIT, &phys, &avail);
    size_t u[3], c[4];
    for (int i = 0; i < 3; i++) u[i] = (__atomic_load_n(&backed_units[i], __ATOMIC_RELAXED) * PS5_MEM_UNIT) >> 20;
    static const int causes[4] = {PLAT_BACK_WRITE_FAULT, PLAT_BACK_READ_FAULT, PLAT_BACK_RT_READ, PLAT_BACK_IMPORT};
    for (int i = 0; i < 4; i++) c[i] = (__atomic_load_n(&backed_by_cause[causes[i]], __ATOMIC_RELAXED) * PS5_MEM_UNIT) >> 20;
    snprintf(out, cap, "backed %zu MiB (heap %zu, alias %zu, other %zu; by write fault %zu, read fault %zu, runtime read "
             "%zu, import %zu), dmem free %zu of %lld MiB",
             u[RANGE_HEAP] + u[RANGE_ALIAS] + u[RANGE_OTHER], u[RANGE_HEAP], u[RANGE_ALIAS], u[RANGE_OTHER], c[0], c[1],
             c[2], c[3], rc == 0 ? avail >> 20 : 0, dmem_total > 0 ? (long long)(dmem_total >> 20) : 0ll);
    size_t at = strlen(out);
    if (dmem_total > 0 && at < cap) {
        int areas, cut;
        uint64_t t0 = plat_now_ns(), total = dmem_free_scan(dmem_total, &areas, &cut);
        snprintf(out + at, cap - at, " (all free areas: %s%llu MiB in %d, scan %llu us)", cut ? "at least " : "",
                 (unsigned long long)(total >> 20), areas, (unsigned long long)((plat_now_ns() - t0) / 1000));
        at = strlen(out);
        // By size (MiB in areas of <2 / 2-16 / 16-64 / 64-256 / 256+ MiB) and below / above the guest slabs' floor:
        // where the free memory is scattered, for the next run's census (read without the scan's flag: a log line).
        static const int64_t edge[DMEM_HIST_N - 1] = {2ll << 20, 16ll << 20, 64ll << 20, 256ll << 20};
        uint64_t mib[DMEM_HIST_N] = {0}, low = 0, high = 0;
        int cnt[DMEM_HIST_N] = {0}, nf = scan_main.nfound;
        int64_t floor = ps5_mem_guest_slab_floor();
        for (int i = 0; i < nf && i < DMEM_SCAN_CALLS; i++) {
            int64_t lo = scan_main.found[i][0], sz = scan_main.found[i][1];
            int k = 0;
            while (k < DMEM_HIST_N - 1 && sz >= edge[k]) k++;
            mib[k] += (uint64_t)sz, cnt[k]++;
            *(floor >= 0 && lo >= floor ? &high : &low) += (uint64_t)sz;
        }
        if (at < cap)
            snprintf(out + at, cap - at, " (by size: %llu MiB in %d <2, %llu in %d 2-16, %llu in %d 16-64, %llu in %d 64-256, "
                     "%llu in %d 256+; %llu MiB below the slab floor at %lld MiB, %llu above)",
                     (unsigned long long)(mib[0] >> 20), cnt[0], (unsigned long long)(mib[1] >> 20), cnt[1],
                     (unsigned long long)(mib[2] >> 20), cnt[2], (unsigned long long)(mib[3] >> 20), cnt[3],
                     (unsigned long long)(mib[4] >> 20), cnt[4], (unsigned long long)(low >> 20),
                     (long long)(floor >= 0 ? floor >> 20 : -1), (unsigned long long)(high >> 20));
        at = strlen(out);
    }
    if (at < cap && ps5_mem_dmem_bestfit_on()) {
        uint64_t bf[3];
        ps5_mem_dmem_bestfit_stats(bf);
        snprintf(out + at, cap - at, ", best fit %llu placed (%llu listed areas found taken, %llu listed)",
                 (unsigned long long)bf[0], (unsigned long long)bf[1], (unsigned long long)bf[2]);
        at = strlen(out);
    }
    if (at < cap) {
        uint64_t ss[5];
        ps5_mem_guest_slab_stats(ss);
        if (ss[0] || ss[2]) {
            snprintf(out + at, cap - at, ", slabs %llu (%llu MiB, %.1f MiB free in partial, os +%llu/-%llu, fb %llu)",
                     (unsigned long long)ss[0], (unsigned long long)(ss[0] * 2),
                     (ss[1] * (double)PS5_MEM_UNIT) / 1048576.0, (unsigned long long)ss[2],
                     (unsigned long long)ss[3], (unsigned long long)ss[4]);
            at = strlen(out);
        }
    }
    if (at < cap) pk_backed_note(out + at, cap - at);
}

void ps5_mem_log_census(const char *tag) { log_backed_totals(tag ? tag : "census", 0, 0, 0); }

void plat_mem_census_log(const char *tag) { ps5_mem_log_census(tag); }

// The last answers of plat_mem_dmem_free_total and plat_mem_dmem_avail, for plat_mem_dmem_last (the compact overlay):
// relaxed atomics, written by whichever thread asked, read by the present thread without a call or a lock.
static struct { uint64_t free_total, largest, at_ns; int watch; } dmem_last;

uint64_t plat_mem_dmem_free_total(void) {
    int64_t dmem_total = sceKernelGetDirectMemorySize();
    if (dmem_total <= 0) return UINT64_MAX;
    int areas, cut;
    uint64_t total = dmem_free_scan(dmem_total, &areas, &cut);
    if (cut && !areas) return UINT64_MAX;   // (no area and cut: another thread's scan was running)
    total += ps5_mem_zero_pool_bytes();     // (the pool: dmem_avail)
    __atomic_store_n(&dmem_last.free_total, total, __ATOMIC_RELAXED);
    __atomic_store_n(&dmem_last.at_ns, plat_now_ns(), __ATOMIC_RELEASE);
    return total;
}

void plat_mem_dmem_watch(int on) { __atomic_store_n(&dmem_last.watch, on, __ATOMIC_RELAXED); }

// The headroom thread, each tick: a scan of the free areas (up to DMEM_SCAN_CALLS calls) once a second while the
// compact overlay is up; nothing otherwise.
void plat_mem_dmem_watch_tick(void) {
    if (!__atomic_load_n(&dmem_last.watch, __ATOMIC_RELAXED)) return;
    uint64_t at = __atomic_load_n(&dmem_last.at_ns, __ATOMIC_ACQUIRE);
    if (at && plat_now_ns() - at < 900000000ull) return;
    plat_mem_dmem_avail();
    plat_mem_dmem_free_total();
}

int plat_mem_dmem_last(uint64_t *free_total, uint64_t *largest, uint64_t *at_ns) {
    uint64_t at = __atomic_load_n(&dmem_last.at_ns, __ATOMIC_ACQUIRE);
    uint64_t l = __atomic_load_n(&dmem_last.largest, __ATOMIC_RELAXED);
    if (!at || !l) return 0;
    *free_total = __atomic_load_n(&dmem_last.free_total, __ATOMIC_RELAXED);
    *largest = l, *at_ns = at;
    return 1;
}

// MKW_BENCH's memory report (core/diag/bench_mem.c), once a second on its own thread: free direct memory (all areas,
// on scan_bench, and the largest), the guest's backed memory, free flexible memory (the C heap's) and the page-table
// pools (the CPU pool of 16,384 units ran out on sparse address space before: docs/ps5).
void plat_mem_pressure(PlatMemPressure *p) {
    *p = (PlatMemPressure){-1, -1, -1, -1, -1, -1, -1, -1};
    int64_t dmem_total = sceKernelGetDirectMemorySize(), phys = 0;
    size_t largest = 0, flex = 0;
    if (dmem_total > 0) {
        int areas, cut;
        uint64_t t = dmem_free_scan_with(&scan_bench, dmem_total, &areas, &cut);
        if (areas) p->dmem_free = (int64_t)t;
    }
    int64_t dmem_end = dmem_total > 0 ? dmem_total : INT64_MAX;
    if (sceKernelAvailableDirectMemorySize(0, dmem_end, PS5_MEM_UNIT, &phys, &largest) == 0) p->dmem_largest = (int64_t)largest;
    size_t units = 0;
    for (int i = 0; i < 3; i++) units += __atomic_load_n(&backed_units[i], __ATOMIC_RELAXED);
    p->guest_backed = (int64_t)(units * PS5_MEM_UNIT);
    if (sceKernelAvailableFlexibleMemorySize(&flex) == 0) p->flex_free = (int64_t)flex;
    int ct = 0, cf = 0, gt = 0, gf = 0;
    if (sceKernelGetPageTableStats(&ct, &cf, &gt, &gf) == 0) p->pt_cpu_free = cf, p->pt_cpu_total = ct, p->pt_gpu_free = gf, p->pt_gpu_total = gt;
}

uint64_t plat_mem_dmem_avail(void) {
    int64_t dmem_total = sceKernelGetDirectMemorySize();
    int64_t dmem_end = dmem_total > 0 ? dmem_total : INT64_MAX;
    int64_t phys = 0;
    size_t avail = 0;
    // MKW_ZERO_POOL's units count as free: the guest's next commits take them first, and the pool gives them back
    // when direct memory runs low, so the governor packs and trims no more than without it.
    // Bounded by dmem_total (matching RADV's alloc range): INT64_MAX reported a phantom unallocatable 68 MiB tail.
    if (sceKernelAvailableDirectMemorySize(0, dmem_end, PS5_MEM_UNIT, &phys, &avail) == 0) {
        uint64_t v = (uint64_t)avail + ps5_mem_zero_pool_bytes();
        __atomic_store_n(&dmem_last.largest, v ? v : 1, __ATOMIC_RELAXED);   // (0 reads as "none yet")
        return v;
    }
    return UINT64_MAX;
}

// ---- MKW_PACK: cold units compressed, their direct memory given back (plat_mem_pack, task 37)
// Run memgrow2 (16/11/2026): ~1.2 GiB of one pool is earlier courses' data the game freed inside its own heap and never
// gave back; it is not zero, so the zero reclaim keeps it, and releasing it is not safe (the game sampled the character
// cards again after their pool's finalize, task 32). EglantinePS5 (GPL-3.0, the idea only) packed units unwritten for a
// while with LZ4 and unpacked them on the next fault: 1.0-2.4 GB into 0.2-0.5 GB a session, 1,627 unpacks checked
// against a kept copy, 0 differed. Here: zstd level 1 (64 KiB units of the romfs's models 0.46 of their size,
// textures 0.74, ~130 us to compress and ~50 us to decompress one on this machine's Zen 2, task 37), a unit packed only
// when frozen (read-only, nothing wrote it since the freeze) for MKW_PACK_COLD_S and compressed to 75 % or less.
// A packed unit's guest pages keep their states and its backing is released; back_unit_locked (a fault, or
// plat_mem_back* before a system call or an import) decompresses it before the protections apply and the access retries.
typedef struct PackBlob {
    struct PackBlob *next;   // pk_free once unpacked: the fault handler does not call free()
    uint8_t *raw;            // MKW_PACK_VERIFY: the unit's bytes when packed; NULL otherwise
    uint32_t csize;
    uint32_t bytes;          // what the store holds for it (header, blob and raw)
    uint32_t zmask;          // guest pages decommitted since the pack: committed again, they read zero
    uint8_t data[];
} PackBlob;

enum { PK_DCTX = 4, PK_THREADS = 16, PK_MAX_PCT = 75 };
// A unit the game reads again after its pack waits twice as long, cold, before the next one, up to 2^PK_BOUNCE_MAX
// times MKW_PACK_COLD_S. A race read ~2,300-3,300 packed units back every 30 s at ~260 us each (max 1.5 ms), on the
// game's threads and ~40 % on the replay's, while ~5,000 were packed: memory a lap reads once, colder than 30 s and
// not cold for good (ab-capreuse, 25/11/2026). MKW_PACK_BACKOFF=0: the same cold time every pack, as before.
enum { PK_BOUNCE_MAX = 3 };

// The store: blobs and verify copies in direct memory, not the C heap. The C heap is the payload's flexible memory,
// 640 MiB that the rest of the runtime fills (24 MiB free all through a 1.8.0 Grand Prix, cold-census-20261124), and
// the census found ~1.3 GiB to give back by packing (~3.4 GiB unwritten for 30 s, ~45 % of it as stored bytes), so the
// store takes its own memory from the pool it frees. 1 MiB slabs mapped at 1 MiB, one size class per 4 KiB; the slab's
// first slot holds its header, so a slot finds its slab by rounding its address down. The governor's thread only: blobs
// are made by plat_mem_pack and freed by plat_mem_pack_collect (the fault handler and decommits hand them over by
// pk_drop).
enum { PKS_SLAB = 1 << 20, PKS_STEP = 4096, PKS_CLASSES = 2 * PS5_MEM_UNIT / PKS_STEP + 1 };
typedef struct PksSlab {
    struct PksSlab *next, *prev;   // slabs of the class with a free slot
    int64_t physical;
    uint32_t cls, used, cap, bump;   // slot size cls * PKS_STEP; slots 1..cap; bump: the next never used
    void *free;                      // freed slots, linked through their first word
} PksSlab;
_Static_assert(sizeof(PksSlab) <= PKS_STEP, "a slab's header fits its first slot");
static PksSlab *pks_open[PKS_CLASSES];
static uint64_t pks_slabs, pks_slot_bytes;   // slabs mapped; bytes of the slots in use (the store's size)

static void pks_unlink(PksSlab *sl) {
    if (sl->prev) sl->prev->next = sl->next;
    else pks_open[sl->cls] = sl->next;
    if (sl->next) sl->next->prev = sl->prev;
    sl->next = sl->prev = NULL;
}

static void pks_link(PksSlab *sl) {
    sl->prev = NULL, sl->next = pks_open[sl->cls];
    if (sl->next) sl->next->prev = sl;
    pks_open[sl->cls] = sl;
}

static void *pks_alloc(size_t bytes, uint32_t *slot_bytes) {
    uint32_t cls = (uint32_t)((bytes + PKS_STEP - 1) / PKS_STEP);
    if (!cls || cls >= PKS_CLASSES) return NULL;
    PksSlab *sl = pks_open[cls];
    if (!sl) {
        int64_t phys = 0;
        sl = ps5_mem_map_host(PKS_SLAB, PKS_SLAB, &phys);
        if (!sl) return NULL;
        *sl = (PksSlab){.physical = phys, .cls = cls, .cap = PKS_SLAB / (cls * PKS_STEP) - 1, .bump = 1};
        pks_link(sl);
        pks_slabs++;
    }
    void *p = sl->free;
    if (p) sl->free = *(void **)p;
    else p = (uint8_t *)sl + (size_t)sl->bump++ * cls * PKS_STEP;
    if (++sl->used == sl->cap) pks_unlink(sl);
    *slot_bytes = cls * PKS_STEP;
    pks_slot_bytes += *slot_bytes;
    return p;
}

static void pks_free(void *p) {
    if (!p) return;
    PksSlab *sl = (PksSlab *)((uintptr_t)p & ~(uintptr_t)(PKS_SLAB - 1));
    pks_slot_bytes -= sl->cls * PKS_STEP;
    if (sl->used-- == sl->cap) pks_link(sl);   // it was full: open again
    *(void **)p = sl->free, sl->free = p;
    if (sl->used) return;
    pks_unlink(sl);
    if (ps5_mem_unmap_host(sl, PKS_SLAB, sl->physical) == 0) pks_slabs--;
}
static struct { volatile int lock; ZSTD_DCtx *d; uint8_t *buf; } pk_dctx[PK_DCTX];   // shared by the fault handlers,
                                                                                    // made up front; buf: one unit
static PackBlob *volatile pk_free;                                     // unpacked blobs, freed by plat_mem_pack_collect
static size_t packed_units[3];
static uint64_t pk_packed_bytes, pk_store_bytes, pk_ever;
// Since the last plat_mem_pack_summary (exchanged there).
static uint64_t pk_unpacks, pk_unpack_ns, pk_unpack_max_ns, pk_unpack_cause[PLAT_BACK_N];
static uint64_t pk_unpack_total_ns;   // never reset: plat_mem_cost_ns
static uint64_t pk_verify_checked, pk_verify_bad, pk_verify_addr, pk_fill_bad;
static struct { uint32_t tid; uint64_t n; char name[24]; } pk_thr[PK_THREADS];   // unpacks by thread
static uint32_t (*g_frozen_ms_hook)(uint64_t addr);


// The unpack in two steps: the decompression into a context's own buffer first, then the unit's commit copies it in
// (unpack_copy). The commit's fill runs inside MKW_FILL_WINDOW's spin lock (ps5_memory.c fill_window), so with
// the decompression inside that fill a unit's whole decompression (~80 us of the ~90 us an unpacked unit cost: 411 units, 36.9 ms of
// unpack, 33.9 of fill, pmake1-1 frame 8316, 01/12/2026) held every other thread's unpack and fresh commit behind it;
// now only a 64 KiB copy does. The context stays taken until the copy is done. Signal-safe: no malloc, no lock but
// the context's spin flag.
typedef struct { const uint8_t *buf; int bad; } UnpackCopy;
static int pk_dctx_take(void) {
    Ps5SpinWait w = {.id = PS5_SPIN_DCTX};
    for (;;) {
        for (int i = 0; i < PK_DCTX; i++)
            if (!__atomic_test_and_set(&pk_dctx[i].lock, __ATOMIC_ACQUIRE)) {
                ps5_spin_done(&w);
                return i;
            }
        ps5_spin_wait(&w);   // all busy: as ps5_spin_lock, sleeps once the wait runs long
    }
}
static void pk_dctx_give(int i) { __atomic_clear(&pk_dctx[i].lock, __ATOMIC_RELEASE); }
// One try over contexts from..PK_DCTX-1, no wait: the context taken, -1 none free (MKW_UNPACK_YIELD's helpers)
static int pk_dctx_try(int from) {
    for (int i = from; i < PK_DCTX; i++)
        if (!__atomic_test_and_set(&pk_dctx[i].lock, __ATOMIC_ACQUIRE)) return i;
    return -1;
}
// 0 good, PS5_MEM_BAD_REQUEST bytes that do not decompress
static int pk_decompress(PackBlob *b, uint8_t *dst, ZSTD_DCtx *d, uint64_t addr) {
    size_t got = ZSTD_decompressDCtx(d, dst, PS5_MEM_UNIT, b->data, b->csize);
    int bad = ZSTD_isError(got) || got != PS5_MEM_UNIT;
    if (bad) __atomic_add_fetch(&pk_fill_bad, 1, __ATOMIC_RELAXED);
    if (b->raw) {   // MKW_PACK_VERIFY: the kept bytes win, and a difference is counted
        __atomic_add_fetch(&pk_verify_checked, 1, __ATOMIC_RELAXED);
        if (bad || memcmp(dst, b->raw, PS5_MEM_UNIT)) {
            uint64_t z = 0;
            __atomic_add_fetch(&pk_verify_bad, 1, __ATOMIC_RELAXED);
            __atomic_compare_exchange_n(&pk_verify_addr, &z, addr, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
            memcpy(dst, b->raw, PS5_MEM_UNIT);
            bad = 0;
        }
    }
    if (bad) return PS5_MEM_BAD_REQUEST;
    for (unsigned g = 0; g < PS5_MEM_UNIT / PAGE; g++)
        if (b->zmask >> g & 1) memset(dst + (size_t)g * PAGE, 0, PAGE);
    return 0;
}
static int unpack_copy(void *ctx, void *dst) {
    const UnpackCopy *c = ctx;
    if (c->bad) return c->bad;
    memcpy(dst, c->buf, PS5_MEM_UNIT);
    return 0;
}

static void pk_drop(PackBlob *b) {   // any thread: to the free list
    PackBlob *head = __atomic_load_n(&pk_free, __ATOMIC_RELAXED);
    do b->next = head;
    while (!__atomic_compare_exchange_n(&pk_free, &head, b, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

static void pk_unpacked(PackBlob *b, RangeKind kind, int cause, uint64_t ns) {
    __atomic_sub_fetch(&packed_units[kind], 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&pk_packed_bytes, b->csize, __ATOMIC_RELAXED);
    __atomic_add_fetch(&pk_unpacks, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&pk_unpack_ns, ns, __ATOMIC_RELAXED);
    __atomic_add_fetch(&pk_unpack_total_ns, ns, __ATOMIC_RELAXED);
    uint64_t m = __atomic_load_n(&pk_unpack_max_ns, __ATOMIC_RELAXED);
    while (ns > m && !__atomic_compare_exchange_n(&pk_unpack_max_ns, &m, ns, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    if ((unsigned)cause < PLAT_BACK_N) __atomic_add_fetch(&pk_unpack_cause[cause], 1, __ATOMIC_RELAXED);
    uint32_t tid = plat_thread_id();
    for (int i = 0; i < PK_THREADS; i++) {
        uint32_t t = __atomic_load_n(&pk_thr[i].tid, __ATOMIC_ACQUIRE);
        if (!t) {
            uint32_t z = 0;
            if (__atomic_compare_exchange_n(&pk_thr[i].tid, &z, tid, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                char nm[24];
                if (!plat_sample_self_name(nm, sizeof nm) || !nm[0]) memcpy(nm, "?", 2);
                memcpy(pk_thr[i].name, nm, sizeof nm);
                t = tid;
            } else t = z;
        }
        if (t == tid) {
            __atomic_add_fetch(&pk_thr[i].n, 1, __ATOMIC_RELAXED);
            break;
        }
    }
    pk_drop(b);
}

// Whether the guest may write some page of the native page at off in unit (ps5_mixed_back_fill maps it read-write).
static bool native_rw(const Ps5MixedBlock *unit, uint64_t off) {
    for (size_t i = off / PAGE; i < (off + PS5_MEM_PAGE) / PAGE; ++i)
        if (unit->pages[i] == PS5_GUEST_RW) return true;
    return false;
}

// MKW_UNPACK_BATCH (perf.c, "ab"): a unit's backing makes its page protections in one batch (ps5_mem_batch_*), one
// sceKernelMprotect per run of equal mode, not one per 16 KiB page in ps5_mixed_back_fill and again per armed page
// below: up to 8 calls of 70-100 us per unpacked unit, outside every counter. Backing split of 28/11/2026 (backsplit):
// in the frames over 40 ms the unpacks took 19.5 ms against 10.4 for their commits' steps (allocation, maps, fill),
// in the 94 ms frame 84 against 28.
static volatile int back_batch_on;
static uint64_t back_total_ns;   // every backing's whole time (plat_mem_cost_ns)
int plat_mem_zero_pool_mode(int on) { return ps5_mem_zero_pool(on); }
int plat_mem_fill_window_mode(int on) { return ps5_mem_fill_window(on); }
int plat_mem_dmem_zone_mode(int on) { return ps5_mem_dmem_zone(on); }
int plat_mem_guest_slab_mode(int on) { return ps5_mem_guest_slab(on); }
int plat_mem_dmem_bestfit_mode(int on) { return ps5_mem_dmem_bestfit(on); }
void plat_mem_guest_slab_trim(void) { ps5_mem_guest_slab_trim(); }
void *plat_mem_alloc_host(size_t bytes, uint64_t *token) {
    size_t sz = (bytes + PS5_MEM_UNIT - 1) & ~(size_t)(PS5_MEM_UNIT - 1);
    if (!sz) sz = PS5_MEM_UNIT;
    int64_t phys = -1;
    void *p = ps5_mem_map_host(sz, PS5_MEM_UNIT, &phys);
    if (!p) return NULL;
    if (token) *token = (uint64_t)phys;
    return p;
}
void plat_mem_free_host(void *ptr, size_t bytes, uint64_t token) {
    if (!ptr) return;
    size_t sz = (bytes + PS5_MEM_UNIT - 1) & ~(size_t)(PS5_MEM_UNIT - 1);
    if (!sz) sz = PS5_MEM_UNIT;
    ps5_mem_unmap_host(ptr, sz, (int64_t)token);
}
int plat_mem_commit_run_mode(int on) { return ps5_mem_commit_run_mode(on); }
int plat_mem_map_probe(char *out, size_t cap) {
    ps5_mem_map_probe(out, cap);
    return 1;
}
void plat_mem_zero_pool_stats(uint64_t out[7]) { ps5_mem_zero_pool_stats(out); }
int plat_mem_unpack_batch_mode(int on) {
    __atomic_store_n(&back_batch_on, on ? 1 : 0, __ATOMIC_RELEASE);
    return 0;
}

// The backings since plat_mem_slow_back_take (MKW_TRACE=perf's slow frame lines): how many units, how many of them
// unpacks, the span of their addresses, their whole time, and the slowest one. Atomics only (the fault handler); the
// slowest's fields are written after a winning compare of its time, so a race between two can mix them (diagnosis).
// The race's slowest frames carried 37-63 ms of unpacks with 33-93 ms of protection changes (parm runs, 30/11/2026)
// and the ledger cannot tell one long call from a region faulted in unit by unit.
static struct {
    uint64_t n, n_pk, ns, lo, hi, slow_ns, slow_addr;
    int slow_pk, slow_cause, slow_kind;
} bk_slow = {.lo = UINT64_MAX};
static void back_note(uint64_t addr, uint64_t ns, int pk, int cause, int kind) {
    __atomic_add_fetch(&bk_slow.n, 1, __ATOMIC_RELAXED);
    if (pk) __atomic_add_fetch(&bk_slow.n_pk, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&bk_slow.ns, ns, __ATOMIC_RELAXED);
    uint64_t v = __atomic_load_n(&bk_slow.lo, __ATOMIC_RELAXED);
    while (addr < v && !__atomic_compare_exchange_n(&bk_slow.lo, &v, addr, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    v = __atomic_load_n(&bk_slow.hi, __ATOMIC_RELAXED);
    while (addr > v && !__atomic_compare_exchange_n(&bk_slow.hi, &v, addr, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    v = __atomic_load_n(&bk_slow.slow_ns, __ATOMIC_RELAXED);
    while (ns > v) {
        if (__atomic_compare_exchange_n(&bk_slow.slow_ns, &v, ns, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            bk_slow.slow_addr = addr, bk_slow.slow_pk = pk, bk_slow.slow_cause = cause, bk_slow.slow_kind = kind;
            break;
        }
    }
}

int plat_mem_slow_back_take(char *out, size_t cap, uint64_t min_ns) {
    uint64_t n = __atomic_exchange_n(&bk_slow.n, 0, __ATOMIC_RELAXED), npk = __atomic_exchange_n(&bk_slow.n_pk, 0, __ATOMIC_RELAXED);
    uint64_t ns = __atomic_exchange_n(&bk_slow.ns, 0, __ATOMIC_RELAXED);
    uint64_t lo = __atomic_exchange_n(&bk_slow.lo, UINT64_MAX, __ATOMIC_RELAXED), hi = __atomic_exchange_n(&bk_slow.hi, 0, __ATOMIC_RELAXED);
    uint64_t sns = __atomic_exchange_n(&bk_slow.slow_ns, 0, __ATOMIC_RELAXED), sa = bk_slow.slow_addr;
    int spk = bk_slow.slow_pk, sc = bk_slow.slow_cause, sk = bk_slow.slow_kind;
    if (!n || ns < min_ns) return 0;
    static const char *const cause[] = {"write fault", "read fault", "runtime read", "import", "commit"};
    static const char *const kinds[] = {"heap", "alias", "other"};
    snprintf(out, cap, "%llu units (%llu unpacks) in %.2f ms over %#llx-%#llx; slowest %#llx %.2f ms (%s, %s, %s)",
             (unsigned long long)n, (unsigned long long)npk, ns / 1e6, (unsigned long long)lo,
             (unsigned long long)(hi + PS5_MEM_UNIT), (unsigned long long)sa, sns / 1e6, spk ? "unpack" : "fresh",
             (unsigned)sc < PLAT_BACK_N ? cause[sc] : "?", (unsigned)sk < 3 ? kinds[sk] : "?");
    return 1;
}

// MKW_OOM_WAIT (default 1): a fault whose unit cannot be backed (direct memory exhausted) waits for the memory governor
// instead of stopping the game. The Knockout Tour's out-of-memory stop is agl::TextureDataMgr's compaction writing a
// moved block into fresh units (memcpy from main+0x4c4e00, the thread at main+0xeb7a0; texown1d-ko 04/12/2026: direct
// memory available 0 of 12,096 MiB, the governor's hard pass every tick, freeing little since evicted textures stay in
// their VMA blocks). The handler asks for relief (oom_hook: a flag the governor's thread takes, vk_mem_upload.c),
// sleeps OOM_SLEEP_US and returns, so the access faults again and retries; after OOM_TRIES in a row on this thread it
// stops as before. Earlier tries log nothing (oom_quiet), the last as before. A stall instead of a crash.
enum { OOM_TRIES = 400, OOM_SLEEP_US = 10000 };   // ~4 s
static _Thread_local int oom_quiet;
static _Thread_local uint32_t oom_tries;
static void (*oom_hook)(uint64_t need);
static volatile int oom_wait_on = -1;
static uint64_t oom_waits, oom_wait_ns, oom_stops;
void plat_mem_oom_hook(void (*fn)(uint64_t need)) { __atomic_store_n(&oom_hook, fn, __ATOMIC_RELEASE); }
void plat_mem_oom_wait_mode(int on) { __atomic_store_n(&oom_wait_on, on ? 1 : 0, __ATOMIC_RELEASE); }
void plat_mem_oom_stats(uint64_t out[3]) {
    out[0] = __atomic_load_n(&oom_waits, __ATOMIC_RELAXED), out[1] = __atomic_load_n(&oom_wait_ns, __ATOMIC_RELAXED);
    out[2] = __atomic_load_n(&oom_stops, __ATOMIC_RELAXED);
}

// The same wait for the runtime's own large blocks: the title heap is direct memory too (ps5_sys.c), and its malloc
// needs one free area as large as the block. Issue 119 (ps5-0.5.0, 3 players, third race): the queue order's 7.1 MiB
// copy of a held submission was refused with 23 MiB free in areas of 1 MiB, and the game stopped at once.
#ifndef OOM_REALLOC
#define OOM_REALLOC realloc
#else
void *OOM_REALLOC(void *p, size_t n);   // (the host test's, which refuses on demand)
#endif
void *plat_realloc_wait(void *p, size_t n) {
    void *q = OOM_REALLOC(p, n);
    void (*oh)(uint64_t) = __atomic_load_n(&oom_hook, __ATOMIC_ACQUIRE);
    if (q || !n || !oh || __atomic_load_n(&oom_wait_on, __ATOMIC_ACQUIRE) != 1) return q;
    uint64_t w0 = plat_now_ns();
    __atomic_add_fetch(&oom_waits, 1, __ATOMIC_RELAXED);
    for (int i = 0; !q && i < OOM_TRIES; i++) {
        oh(n);
        usleep(OOM_SLEEP_US);
        q = OOM_REALLOC(p, n);
    }
    __atomic_add_fetch(&oom_wait_ns, plat_now_ns() - w0, __ATOMIC_RELAXED);
    if (!q) __atomic_add_fetch(&oom_stops, 1, __ATOMIC_RELAXED);
    return q;
}

// dctx: a decompression context the caller already holds (and gives back itself), -1 to take one here
static bool back_unit_locked_dc(Ps5MixedBlock *unit, RangeKind kind, int in_signal, int cause, int dctx) {
    if (unit->backing.committed) return true;
    PackBlob *pk = unit->pack;
    uint64_t bt0 = plat_now_ns();
    uint64_t t0 = pk ? bt0 : 0;
    Ps5MemCommitReport rep = {0};
    Ps5ProtBatch ub, *outer = NULL;
    int batched = __atomic_load_n(&back_batch_on, __ATOMIC_ACQUIRE);
    if (batched) outer = ps5_mem_batch_swap(NULL), ps5_mem_batch_begin(&ub);
    int rc;
    if (pk) {   // decompressed before the commit, outside its fill's lock (pk_decompress)
        int di = dctx >= 0 ? dctx : pk_dctx_take();
        UnpackCopy uc = {pk_dctx[di].buf, pk_decompress(pk, pk_dctx[di].buf, pk_dctx[di].d, unit->backing.address)};
        rc = ps5_mixed_back_fill(unit, &rep, unpack_copy, &uc);
        if (dctx < 0) pk_dctx_give(di);
    } else {
        rc = ps5_mixed_back_report(unit, &rep);
    }
    if (rc && batched) ps5_mem_batch_end(), ps5_mem_batch_swap(outer);
    // The guest modes' protections land before the early-read pages' own calls below, as without the batch: flushed
    // after them, a page's mode would undo its early-read protection. The armed pages' then go in the batch again.
    if (!rc && batched && ps5_mem_batch_flush()) prot_watch_mark_written(unit->backing.address, PS5_MEM_UNIT);
    if (rc) {
        if (pk && !rep.allocation_status && !rep.private_status && !rep.private_unmap_status && !rep.mapping_status)
            fprintf(stderr, "PS5 memory unpack %#llx failed: its packed bytes do not decompress (%u bytes)\n",
                    (unsigned long long)unit->backing.address, pk->csize);
        const char *call = rep.allocation_status ? "sceKernelAllocateDirectMemory"
                           : rep.private_status ? "sceKernelMapDirectMemory (private)"
                           : rep.private_unmap_status ? "sceKernelMunmap (private)"
                           : (rep.fixed_attempted && rep.mapping_status) ? "sceKernelMapDirectMemory"
                           : "ps5_mixed_back";
        int err = rep.allocation_status ? rep.allocation_status
                  : rep.private_status ? rep.private_status
                  : rep.private_unmap_status ? rep.private_unmap_status
                  : (rep.fixed_attempted && rep.mapping_status) ? rep.mapping_status : rc;
        if (!oom_quiet) log_backed_totals(call, unit->backing.address, err, in_signal);   // (only the last try's)
        return false;
    }
    __atomic_add_fetch(&backed_units[kind], 1, __ATOMIC_RELAXED);
    if (pk) {   // the same bytes again, not growth: counted as an unpack, not by cause
        unit->pack = NULL;
        unit->pk_unpack_ms = (uint32_t)plat_now_ms() | 1;
        if (unit->pk_bounces < PK_BOUNCE_MAX) unit->pk_bounces++;
        pk_unpacked(pk, kind, cause, plat_now_ns() - t0);
    } else if ((unsigned)cause < PLAT_BACK_N)
        __atomic_add_fetch(&backed_by_cause[cause], 1, __ATOMIC_RELAXED);
    for (uint64_t off = 0; off < PS5_MEM_UNIT; off += PS5_MEM_PAGE) {
        uint64_t p = unit->backing.address + off;
        if (prot_watch_is_early(p)) {
            int prot = prot_watch_has_gpu(p, PS5_MEM_PAGE)
                           ? (PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE)
                           : 0;
            sceKernelMprotect((void *)(uintptr_t)p, PS5_MEM_PAGE, prot);
        } else if (prot_watch_is_armed(p) && native_rw(unit, off)) {
            // A unit given back and backed again (MKW_PACK's unpack, a zero unit's release) is mapped by the guest's
            // modes alone, read-write where the guest may write. A page the write watch armed before the release still
            // reads armed, so the game's writes to it would not fault and the textures there would never see them
            // (issue 11, 0.3.0: glyphs drawn into the font cache after a Grand Prix showed the ones they replaced).
            // Read-only again, as the watch expects; if that fails, counted as written instead.
            if (ps5_mem_protect_native(&unit->backing, off, PS5_MEM_PAGE, PS5_MEM_READ))
                prot_watch_mark_written(p, PS5_MEM_PAGE);
        }
    }
    if (batched) {   // the unit's protections now; a failed one: the whole unit counts as written
        if (ps5_mem_batch_end()) prot_watch_mark_written(unit->backing.address, PS5_MEM_UNIT);
        ps5_mem_batch_swap(outer);
    }
    uint64_t bdt = plat_now_ns() - bt0;
    __atomic_add_fetch(&back_total_ns, bdt, __ATOMIC_RELAXED);
    back_note(unit->backing.address, bdt, pk != NULL, cause, (int)kind);
    prot_watch_touch(unit->backing.address, PS5_MEM_UNIT);   // the pages not armed: written
    size_t total = __atomic_load_n(&backed_units[RANGE_HEAP], __ATOMIC_RELAXED) +
                   __atomic_load_n(&backed_units[RANGE_ALIAS], __ATOMIC_RELAXED) +
                   __atomic_load_n(&backed_units[RANGE_OTHER], __ATOMIC_RELAXED);
    size_t target = __atomic_load_n(&next_log_units, __ATOMIC_RELAXED);
    if (total >= target &&
        __atomic_compare_exchange_n(&next_log_units, &target, target + LOG_EVERY_UNITS, false,
                                      __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        log_backed_totals("summary", unit->backing.address, 0, in_signal);
    }
    return true;
}
static bool back_unit_locked(Ps5MixedBlock *unit, RangeKind kind, int in_signal, int cause) {
    return back_unit_locked_dc(unit, kind, in_signal, cause, -1);
}

// Fresh contiguous-run backing (ps5_mem_commit_run): a run of all-RW, unpacked, unarmed, non-early units is backed in
// one direct-memory allocation, one zeroing map (outside fw_spin), and one fixed guest map. Cuts 350-unit fresh-pool
// write bursts (~27 ms and 15-19 spin sleeps in gpmake1-1 frames 54700/54703) by ~8-32x.
static bool unit_fresh_batchable(const Ps5MixedBlock *u) {
    if (!u->backing.reserved || u->live_pages != PS5_MEM_UNIT / PAGE || u->backing.committed ||
        u->backing.allocated || u->backing.relocated || u->pack)
        return false;
    for (size_t i = 0; i < PS5_MEM_UNIT / PAGE; i++)
        if (u->pages[i] != PS5_GUEST_RW) return false;
    for (uint64_t off = 0; off < PS5_MEM_UNIT; off += PS5_MEM_PAGE) {
        uint64_t p = u->backing.address + off;
        if (prot_watch_is_early(p) || prot_watch_is_armed(p)) return false;
    }
    return true;
}

// MKW_FAULT_RUN (default 0; "ab"): a write fault's fresh run (above: the two units before it backed) is as long as
// the walk behind it allows, 8, 16 or 32 units (512 KiB to 2 MiB, one slab), instead of always 8; and with
// MKW_GUEST_SLAB a run is taken from a partial slab rather than declined (ps5_mem_commit_run_partial). T-006
// (06/12/2026): 54 frames over 33.3 ms were fresh-commit storms of ~365 units a frame at ~121 us each, the cost of single
// commits (allocation, fill-window map, fixed map: 779 + 479 ms of maps); a run of n costs about one unit's calls.
// Never past the range, never over a unit that is not fresh, all-RW and unarmed (unit_fresh_batchable: memory the
// guest mapped read-write and has not touched; it reads zeros as a fault would have given it), never over a unit
// another thread holds (trylock), never more than PS5_MEM_UNIT * FR_MAX. The units committed ahead of the walk the
// game does not reach stay committed zeros, packed or released by the governor as any cold unit.
enum { FR_LOOK = 16, FR_MAX = 32 };
static volatile int fr_on;
static uint64_t fr_st[5];   // walks seen, runs committed, their units, runs too short (< 2), runs failed
int ps5_fault_run_cap(int behind) { return behind >= 16 ? 32 : behind >= 8 ? 16 : 8; }
int plat_mem_fault_run_mode(int on) {
    __atomic_store_n(&fr_on, on ? 1 : 0, __ATOMIC_RELEASE);
    return ps5_mem_commit_run_partial(on);
}
void plat_mem_fault_run_stats(uint64_t out[10]) {
    for (int i = 0; i < 5; i++) out[i] = __atomic_exchange_n(&fr_st[i], 0, __ATOMIC_RELAXED);
    ps5_mem_commit_run_stats(out + 5);
}
int plat_mem_commit_split_mode(int on) { return ps5_mem_commit_run_split_mode(on); }
void plat_mem_commit_split_stats(uint64_t out[3]) { ps5_mem_commit_run_split_stats(out); }

// MKW_BACK_HOLD_ORDER (default 0; "ab"): in plat_mem_back_hold_as, run prot_watch_hold(addr, n) before the backing
// loop rather than after it. Discarded texheap units (MKW_TEXHEAP_HOOKS) stay write-watch armed from vk_mem_cold_freeze:
// running prot_watch_hold afterwards left PW_ARMED set during the loop, causing unit_fresh_batchable to reject all
// 500-1,069 units (82 us/unit single commits instead of 12 us/unit 32-unit runs) and back_unit_locked to mprotect(READ)
// each unit right before prot_watch_hold mprotect(RW)d it (14-19 ms prot_hold; T-019, ss-m1-20261207-151317).
static volatile int bho_on;
int plat_mem_back_hold_order_mode(int on) {
    __atomic_store_n(&bho_on, on ? 1 : 0, __ATOMIC_RELEASE);
    return 0;
}

// Commit a locked run u[0..n) via ps5_mem_commit_run (or split across partial slabs / fresh OS slab when
// MKW_COMMIT_SPLIT is on) and update backing counters. Caller unlocks u[0..n).
static bool commit_fresh_run_locked(Ps5MixedBlock *const *u, int n, RangeKind kind, int in_signal, int cause) {
    Ps5MemBlock *b[32];
    for (int i = 0; i < n; i++) b[i] = &u[i]->backing;
    uint64_t bt0 = plat_now_ns();
    int done = 0;
    if (!ps5_mem_commit_run_split_on()) {
        if (ps5_mem_commit_run(b, n)) return false;
        done = n;
    } else {
        while (done < n) {
            int rem = n - done;
            if (rem >= 2) {
                int k = 0;
                if (!ps5_mem_commit_run_part(b + done, rem, &k) && k > 0) {
                    done += k;
                    continue;
                }
                if (done == 0) return false;   // nothing committed: caller falls back to single-unit path
            }
            // Trailing single unit (or remainder after an earlier sub-run succeeded): commit individually.
            if (ps5_mem_commit(b[done], NULL)) break;
            done++;
        }
    }
    uint64_t bdt = plat_now_ns() - bt0;
    __atomic_add_fetch(&backed_units[kind], (size_t)done, __ATOMIC_RELAXED);
    if ((unsigned)cause < PLAT_BACK_N) __atomic_add_fetch(&backed_by_cause[cause], (uint64_t)done, __ATOMIC_RELAXED);
    __atomic_add_fetch(&back_total_ns, bdt, __ATOMIC_RELAXED);
    for (int i = 0; i < done; i++) {
        back_note(u[i]->backing.address, i == 0 ? bdt : 0, 0, cause, (int)kind);
        prot_watch_touch(u[i]->backing.address, PS5_MEM_UNIT);
    }
    size_t total = __atomic_load_n(&backed_units[RANGE_HEAP], __ATOMIC_RELAXED) +
                   __atomic_load_n(&backed_units[RANGE_ALIAS], __ATOMIC_RELAXED) +
                   __atomic_load_n(&backed_units[RANGE_OTHER], __ATOMIC_RELAXED);
    size_t target = __atomic_load_n(&next_log_units, __ATOMIC_RELAXED);
    if (total >= target &&
        __atomic_compare_exchange_n(&next_log_units, &target, target + LOG_EVERY_UNITS, false,
                                      __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        log_backed_totals("summary", u[0]->backing.address, 0, in_signal);
    }
    return done == n;
}

static VmRange **range_slot(uint64_t address) {
    VmRange **slot = &ranges;
    while (*slot && (*slot)->end <= address) slot = &(*slot)->next;
    return slot;
}

static VmRange *find_range_lockfree(uint64_t address) {
    for (VmRange *r = __atomic_load_n(&ranges, __ATOMIC_ACQUIRE); r;
         r = __atomic_load_n(&r->next, __ATOMIC_ACQUIRE)) {
        if (address < r->base) return NULL;
        if (address < r->end) return r;
    }
    return NULL;
}

static Ps5MixedBlock *find_unit_lockfree(const VmRange *range, uint64_t address) {
    if (!range || range->host || !range->chunks || address < range->base || address >= range->end) return NULL;
    size_t cidx = (size_t)((address - range->base) >> CHUNK_SHIFT);
    Ps5MixedBlock *chunk = __atomic_load_n(&range->chunks[cidx], __ATOMIC_ACQUIRE);
    if (!chunk) return NULL;
    size_t uidx = (size_t)(((address - range->base) & (CHUNK_SIZE - 1)) / PS5_MEM_UNIT);
    return &chunk[uidx];
}

// Page-protection changes by caller (diagnosis, 60 fps work 15/11/2026: the game's threads spent ~10 ms a frame of CPU in
// change_locked, ps5_pw_protect and ps5_mixed_protect in a race). plat_mem_protect and plat_mem_early_protect count
// by their caller's return address; the write watch's own calls by kind (1 a fault's unprotect, 2 an arm).
// perf.c logs the table every 600 frames (plat_mem_protect_stats).
#define PSTAT_N 64
static struct { uintptr_t ra; uint64_t n, ns; } pstat[PSTAT_N];
static uint64_t pstat_kind_ns[PLAT_MEM_COST_N];   // never reset: plat_mem_cost_ns (by PLAT_MEM_COST_PROT_* kind)

static void pstat_add(uintptr_t ra, uint64_t ns, int kind) {
    __atomic_add_fetch(&pstat_kind_ns[kind], ns, __ATOMIC_RELAXED);
    __atomic_add_fetch(&pstat_kind_ns[PLAT_MEM_COST_PROT_CALLS], 1, __ATOMIC_RELAXED);
    for (uint32_t i = (uint32_t)((ra >> 4) * 0x9e3779b1u) % PSTAT_N, k = 0; k < PSTAT_N; k++, i = (i + 1) % PSTAT_N) {
        uintptr_t cur = __atomic_load_n(&pstat[i].ra, __ATOMIC_ACQUIRE);
        if (!cur) {
            uintptr_t z = 0;
            if (!__atomic_compare_exchange_n(&pstat[i].ra, &z, ra, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) cur = z;
            else cur = ra;
        }
        if (cur == ra) {
            __atomic_add_fetch(&pstat[i].n, 1, __ATOMIC_RELAXED);
            __atomic_add_fetch(&pstat[i].ns, ns, __ATOMIC_RELAXED);
            return;
        }
    }
}

void plat_mem_cost_ns(uint64_t out[PLAT_MEM_COST_N]) {
    for (int i = 0; i < PLAT_MEM_COST_N; i++) out[i] = __atomic_load_n(&pstat_kind_ns[i], __ATOMIC_RELAXED);
    out[PLAT_MEM_COST_UNPACK] = __atomic_load_n(&pk_unpack_total_ns, __ATOMIC_RELAXED);
    uint64_t ct[PS5_COMMIT_N];
    ps5_mem_commit_times(ct);
    out[PLAT_MEM_COST_BACK_ALLOC] = ct[PS5_COMMIT_ALLOC], out[PLAT_MEM_COST_BACK_PRIVMAP] = ct[PS5_COMMIT_PRIVMAP];
    out[PLAT_MEM_COST_BACK_FILL] = ct[PS5_COMMIT_FILL], out[PLAT_MEM_COST_BACK_FIXED] = ct[PS5_COMMIT_FIXED];
    out[PLAT_MEM_COST_BACK_FRESH] = ct[PS5_COMMIT_FRESH_NS], out[PLAT_MEM_COST_BACK_FRESH_N] = ct[PS5_COMMIT_FRESH_N];
    out[PLAT_MEM_COST_BACK_TOTAL] = __atomic_load_n(&back_total_ns, __ATOMIC_RELAXED);
    out[PLAT_MEM_COST_SPIN_WAIT] = ct[PS5_COMMIT_SPIN_NS], out[PLAT_MEM_COST_SPIN_SLEEPS] = ct[PS5_COMMIT_SPIN_SLEEPS];
    uint64_t sp[2 * PS5_SPIN_N];
    ps5_spin_times(sp);
    out[PLAT_MEM_COST_SPIN_UNIT] = sp[PS5_SPIN_UNIT], out[PLAT_MEM_COST_SPIN_FW] = sp[PS5_SPIN_FW];
    out[PLAT_MEM_COST_SPIN_SLAB] = sp[PS5_SPIN_SLAB], out[PLAT_MEM_COST_SPIN_ZP] = sp[PS5_SPIN_ZP];
    out[PLAT_MEM_COST_SPIN_DCTX] = sp[PS5_SPIN_DCTX];
}

void plat_mem_protect_stats(void (*emit)(uintptr_t ra, uint64_t n, uint64_t ns, void *ctx), void *ctx) {
    for (int i = 0; i < PSTAT_N; i++) {
        uintptr_t ra = __atomic_load_n(&pstat[i].ra, __ATOMIC_ACQUIRE);
        if (!ra) continue;
        uint64_t n = __atomic_exchange_n(&pstat[i].n, 0, __ATOMIC_RELAXED);
        uint64_t ns = __atomic_exchange_n(&pstat[i].ns, 0, __ATOMIC_RELAXED);
        if (n) emit(ra, n, ns, ctx);
    }
}

static int ps5_pw_protect(uint64_t addr, size_t size, int rw) {
    int prot = rw ? (PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE) : PS5_KERNEL_PROT_CPU_READ;
    if (prot_watch_has_gpu(addr, size)) prot |= PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE;
    uint64_t t0 = plat_now_ns();
    int ok = sceKernelMprotect((void *)(uintptr_t)addr, size, prot) == 0;
    pstat_add(rw == 3 ? 3 : rw ? 1 : 2, plat_now_ns() - t0,   // 3: a hold's unprotect (prot_watch_hold)
              rw == 3 ? PLAT_MEM_COST_PROT_HOLD : rw ? PLAT_MEM_COST_PROT_FAULT : PLAT_MEM_COST_PROT_ARM);
    return ok;
}

static int ps5_pw_state(uint64_t addr) {
    VmRange *r = find_range_lockfree(addr);
    Ps5MixedBlock *u = find_unit_lockfree(r, addr);
    if (!u || !u->backing.reserved || !u->backing.committed || !u->live_pages) return PLAT_MEM_RESERVED;
    size_t first = ((addr - u->backing.address) / PS5_MEM_PAGE) * (PS5_MEM_PAGE / PAGE);
    bool any_rw = false, any_read = false;
    for (size_t i = first; i < first + (PS5_MEM_PAGE / PAGE); ++i) {
        Ps5GuestPage p = (Ps5GuestPage)__atomic_load_n(&u->pages[i], __ATOMIC_RELAXED);
        if (p == PS5_GUEST_RW) { any_rw = true; break; }
        if (p == PS5_GUEST_READ) any_read = true;
    }
    return any_rw ? PLAT_PROT_RW : any_read ? PLAT_PROT_READ : PLAT_PROT_NONE;
}

static struct sigaction *prev_action_for(int sig) {
    switch (sig) {
    case SIGSEGV: return &prev_sigsegv;
    case SIGBUS:  return &prev_sigbus;
    case SIGILL:  return &prev_sigill;
    case SIGFPE:  return &prev_sigfpe;
    default:      return NULL;
    }
}

// Fault storms (MKW_TRACE=perf, perf.c): per frame, the 2 MiB regions the game's writes faulted in, write-watch
// unprotects (w) and unit backings (b: a packed unit's unpack, or a unit's first commit), how many hit the page right
// after the region's previous one (seq), and the instructions that wrote. The protsplit bench (28/11/2026) found the
// 1 % low's protection frames to be 130-374 fault unprotects in one frame (~20 normally) at the usual cost each, with
// unpacks in the same frames: whether they are sequential runs and the same regions every lap decides the fix.
// Lock-free and async-signal-safe (claimed slots, relaxed counts); plat_mem_storm_take clears the tables while other
// threads may still add (a diagnostic: a few counts can land in the wrong frame).
enum { STORM_REGS = 64, STORM_PCS = 32 };
static struct { uint64_t key; uint32_t n[2], seq; uint64_t last; } storm_reg[STORM_REGS];
static struct { uint64_t key; uint32_t n; } storm_pc[STORM_PCS];
static uint32_t storm_total;

static void storm_note(uint64_t addr, uint64_t pc, int kind) {
    uint64_t key = (addr >> 21) + 1, page = addr & ~(uint64_t)(PS5_MEM_PAGE - 1);
    __atomic_add_fetch(&storm_total, 1, __ATOMIC_RELAXED);
    for (uint32_t i = (uint32_t)(key * 0x9e3779b1u) % STORM_REGS, k = 0; k < STORM_REGS; k++, i = (i + 1) % STORM_REGS) {
        uint64_t cur = __atomic_load_n(&storm_reg[i].key, __ATOMIC_ACQUIRE), z = 0;
        if (!cur && __atomic_compare_exchange_n(&storm_reg[i].key, &z, key, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            cur = key;
        else if (!cur)
            cur = z;
        if (cur != key) continue;
        __atomic_add_fetch(&storm_reg[i].n[kind], 1, __ATOMIC_RELAXED);
        if (__atomic_exchange_n(&storm_reg[i].last, page, __ATOMIC_RELAXED) + PS5_MEM_PAGE == page)
            __atomic_add_fetch(&storm_reg[i].seq, 1, __ATOMIC_RELAXED);
        break;
    }
    if (!pc) return;
    for (uint32_t i = (uint32_t)((pc >> 2) * 0x9e3779b1u) % STORM_PCS, k = 0; k < STORM_PCS; k++, i = (i + 1) % STORM_PCS) {
        uint64_t cur = __atomic_load_n(&storm_pc[i].key, __ATOMIC_ACQUIRE), z = 0;
        if (!cur && __atomic_compare_exchange_n(&storm_pc[i].key, &z, pc, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            cur = pc;
        else if (!cur)
            cur = z;
        if (cur != pc) continue;
        __atomic_add_fetch(&storm_pc[i].n, 1, __ATOMIC_RELAXED);
        break;
    }
}

int plat_mem_storm_take(char *out, size_t cap, uint32_t min_faults) {
    uint32_t total = __atomic_exchange_n(&storm_total, 0, __ATOMIC_RELAXED);
    int want = total >= min_faults && cap;
    size_t o = 0;
    if (want) o += (size_t)snprintf(out, cap, "%u faults;", total);
    // the 6 busiest regions, then the 4 busiest writers, each emptied as it is read
    for (int r = 0; r < 6; r++) {
        int best = -1;
        uint32_t bn = 0;
        for (int i = 0; i < STORM_REGS; i++) {
            uint32_t n = storm_reg[i].n[0] + storm_reg[i].n[1];
            if (storm_reg[i].key && n > bn) best = i, bn = n;
        }
        if (best < 0) break;
        if (want && o < cap)
            o += (size_t)snprintf(out + o, cap - o, " %#llx w %u b %u seq %u;",
                                  (unsigned long long)((storm_reg[best].key - 1) << 21), storm_reg[best].n[0],
                                  storm_reg[best].n[1], storm_reg[best].seq);
        storm_reg[best].n[0] = storm_reg[best].n[1] = 0;
    }
    if (want && o < cap) o += (size_t)snprintf(out + o, cap - o, " writers:");
    uintptr_t base = plat_exe_base();
    for (int r = 0; r < 4; r++) {
        int best = -1;
        uint32_t bn = 0;
        for (int i = 0; i < STORM_PCS; i++)
            if (storm_pc[i].key && storm_pc[i].n > bn) best = i, bn = storm_pc[i].n;
        if (best < 0) break;
        if (want && o < cap)
            o += (size_t)snprintf(out + o, cap - o, " exe+%#llx %u", (unsigned long long)(storm_pc[best].key - base), bn);
        storm_pc[best].n = 0;
    }
    for (int i = 0; i < STORM_REGS; i++) storm_reg[i].key = 0, storm_reg[i].n[0] = storm_reg[i].n[1] = 0, storm_reg[i].seq = 0, storm_reg[i].last = 0;
    for (int i = 0; i < STORM_PCS; i++) storm_pc[i].key = 0, storm_pc[i].n = 0;
    if (o >= cap && cap) out[cap - 1] = 0;
    return want;
}

// MKW_UNPACK_PAR=N (default 0; "ab" as N or 0): N helper threads unpack ahead of a sequential walk through packed
// memory. The race's slowest frames left after the texture work were unpack bursts: one region of 100-440 packed units
// read or written in one frame by a game or replay thread, ~90 us a unit (~80 of it decompression), 17-45 ms a burst,
// at the same points of each race (pmake*, acache*, 01/12/2026: 409 bursts of 50 units or more, 259 of them write
// faults on alias pools). An unpack fault whose unit follows a backed one (the walk) queues the next UP_AHEAD packed
// units of its range; the helpers back them as any runtime read would (back_unit_locked under the unit's lock), so
// the walk finds them backed or waits on the unit's lock for the one in progress. The decompression is outside the
// fill window's lock (pk_decompress), so they run side by side, up to PK_DCTX at once. A queued unit the walk never
// reaches is backed for nothing (packed again once cold). A single helper with the decompression inside that lock
// (MKW_UNPACK_AHEAD, 28/11/2026) scored as noise.
enum { UP_SLOTS = 512, UP_AHEAD = 24, UP_MAX_HELPERS = 8 };
static volatile uint64_t up_slot[UP_SLOTS];      // queued unit addresses, 0 free
static volatile int up_helpers;                  // active (MKW_UNPACK_PAR), 0 off
static int up_started;
static volatile uint64_t up_queued_n, up_done_n, up_skip_n, up_full_n;
// MKW_UNPACK_YIELD (default 0; "ab"): the helpers never make a faulting thread wait. A helper takes a decompression
// context before the unit's lock and only with a try, never context 0 (a fault's: the game's threads and the replay's
// read faults share PK_DCTX = 4 contexts with the 4 helpers, which could hold all of them), and leaves a unit whose lock
// is taken to whoever holds it. Before, a helper took the unit's lock first and then waited for a context behind the
// other helpers and the faults, so a game thread faulting on that unit waited on its lock for the whole queue: T-006
// (06/12/2026) found 37 % of the unpack storms' time in spin waits, 1,493 sleeps in 15 frames, ~100 a frame.
static volatile int up_yield;
static volatile uint64_t up_noctx_n, up_busy_n;   // put back for want of a context, left to a lock holder

static int up_queue(uint64_t addr) {   // signal-safe; 0 full
    static volatile uint32_t at;
    uint32_t i0 = __atomic_fetch_add(&at, 1, __ATOMIC_RELAXED);
    for (uint32_t k = 0; k < 32; k++) {
        uint64_t z = 0;
        if (__atomic_compare_exchange_n(&up_slot[(i0 + k) % UP_SLOTS], &z, addr, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            __atomic_add_fetch(&up_queued_n, 1, __ATOMIC_RELAXED);
            return 1;
        }
    }
    __atomic_add_fetch(&up_full_n, 1, __ATOMIC_RELAXED);   // (crowded: the walk unpacks it itself)
    return 0;
}

// The fault handler, after it unpacked unit (base) of range r: ahead of a sequential walk, the next packed units
static void up_ahead(VmRange *r, uint64_t base) {
    if (!__atomic_load_n(&up_helpers, __ATOMIC_RELAXED) || base < r->base + PS5_MEM_UNIT) return;
    Ps5MixedBlock *prev = find_unit_lockfree(r, base - PS5_MEM_UNIT);
    if (!prev || !prev->backing.committed) return;   // not a walk: the unit before it is not backed
    for (int k = 1; k <= UP_AHEAD; k++) {
        uint64_t a = base + (uint64_t)k * PS5_MEM_UNIT;
        if (a >= r->end) break;
        Ps5MixedBlock *u = find_unit_lockfree(r, a);
        if (!u || !u->pack || u->backing.committed) break;   // the packed run ends
        if (__atomic_exchange_n(&u->pk_queued, 1, __ATOMIC_ACQ_REL)) continue;   // queued already
        if (!up_queue(a)) __atomic_store_n(&u->pk_queued, 0, __ATOMIC_RELEASE);   // (not queued: may be later)
    }
}

static void up_main(void *arg) {
    int me = (int)(intptr_t)arg;
    plat_thread_background();
    plat_thread_priority(PLAT_PRIO_ABOVE_NORMAL);   // (a game thread waits on what it unpacks)
    for (;;) {
        if (me >= __atomic_load_n(&up_helpers, __ATOMIC_RELAXED)) { usleep(2000); continue; }
        int took = 0, noctx = 0;
        for (uint32_t i = 0; i < UP_SLOTS; i++) {
            uint64_t a = __atomic_load_n(&up_slot[i], __ATOMIC_ACQUIRE);
            if (!a || !__atomic_compare_exchange_n(&up_slot[i], &a, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
            took = 1;
            VmRange *r = find_range_lockfree(a);
            Ps5MixedBlock *u = r ? find_unit_lockfree(r, a) : NULL;
            if (!u) continue;
            int di = -1;
            if (__atomic_load_n(&up_yield, __ATOMIC_ACQUIRE)) {
                if (!__atomic_load_n(&u->pack, __ATOMIC_ACQUIRE) || __atomic_load_n(&u->backing.committed, __ATOMIC_ACQUIRE)) {
                    __atomic_add_fetch(&up_skip_n, 1, __ATOMIC_RELAXED);   // the walk got there first
                    __atomic_store_n(&u->pk_queued, 0, __ATOMIC_RELEASE);
                    continue;
                }
                di = pk_dctx_try(1);
                if (di < 0) {   // every helper context busy: back in its slot for a later pass (or dropped if taken)
                    uint64_t z = 0;
                    if (!__atomic_compare_exchange_n(&up_slot[i], &z, a, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
                        __atomic_store_n(&u->pk_queued, 0, __ATOMIC_RELEASE);
                    __atomic_add_fetch(&up_noctx_n, 1, __ATOMIC_RELAXED);
                    noctx = 1;
                    break;
                }
                if (!unit_trylock(u)) {   // a fault (or another backing) has it: it unpacks the unit itself
                    pk_dctx_give(di);
                    __atomic_add_fetch(&up_busy_n, 1, __ATOMIC_RELAXED);
                    __atomic_store_n(&u->pk_queued, 0, __ATOMIC_RELEASE);
                    continue;
                }
            } else {
                unit_lock(u);
            }
            if (u->backing.reserved && u->live_pages && !u->backing.committed && u->pack) {
                Ps5ProtBatch *outer = ps5_mem_batch_swap(NULL);
                back_unit_locked_dc(u, r->kind, 0, PLAT_BACK_RT_READ, di);
                ps5_mem_batch_swap(outer);
                __atomic_add_fetch(&up_done_n, 1, __ATOMIC_RELAXED);
            } else {
                __atomic_add_fetch(&up_skip_n, 1, __ATOMIC_RELAXED);   // the walk got there first
            }
            __atomic_store_n(&u->pk_queued, 0, __ATOMIC_RELEASE);
            unit_unlock(u);
            if (di >= 0) pk_dctx_give(di);
        }
        if (noctx) usleep(100);
        else if (!took) usleep(250);
    }
}

int plat_mem_unpack_par_mode(int n) {
    if (n < 0) n = 0;
    if (n > UP_MAX_HELPERS) n = UP_MAX_HELPERS;
    if (n > PK_DCTX) n = PK_DCTX;   // (more would wait on the decompression contexts)
    while (up_started < n) {
        if (!plat_thread_spawn(up_main, (void *)(intptr_t)up_started, "unpack ahead", 0)) break;
        up_started++;
    }
    __atomic_store_n(&up_helpers, n < up_started ? n : up_started, __ATOMIC_RELEASE);
    return 0;
}
int plat_mem_unpack_yield_mode(int on) {
    __atomic_store_n(&up_yield, on ? 1 : 0, __ATOMIC_RELEASE);
    return 0;
}
void plat_mem_unpack_yield_stats(uint64_t out[2]) {
    out[0] = __atomic_exchange_n(&up_noctx_n, 0, __ATOMIC_RELAXED), out[1] = __atomic_exchange_n(&up_busy_n, 0, __ATOMIC_RELAXED);
}
void plat_mem_unpack_par_stats(uint64_t out[4]) {
    out[0] = __atomic_exchange_n(&up_queued_n, 0, __ATOMIC_RELAXED), out[1] = __atomic_exchange_n(&up_done_n, 0, __ATOMIC_RELAXED);
    out[2] = __atomic_exchange_n(&up_skip_n, 0, __ATOMIC_RELAXED), out[3] = __atomic_exchange_n(&up_full_n, 0, __ATOMIC_RELAXED);
}

static void fault_handler(int sig, siginfo_t *si, void *uc) {
    ucontext_t *u = (ucontext_t *)uc;
#ifdef __PROSPERO__
    uint64_t rip = (uint64_t)u->uc_mcontext.mc_rip;
    uint64_t rsp = (uint64_t)u->uc_mcontext.mc_rsp;
    uint64_t err = (uint64_t)u->uc_mcontext.mc_err;
#elif defined(__linux__)
    uint64_t rip = (uint64_t)u->uc_mcontext.gregs[REG_RIP];
    uint64_t rsp = (uint64_t)u->uc_mcontext.gregs[REG_RSP];
    uint64_t err = (uint64_t)u->uc_mcontext.gregs[REG_ERR];
#else
    (void)u;
    uint64_t rip = 0, rsp = 0, err = 0;
#endif
    uint64_t addr = si ? (uint64_t)(uintptr_t)si->si_addr : 0;
    bool is_write = (err & 2) != 0;
    bool is_exec = (err & 16) != 0;

    bool back_failed = false;
    // A protect batch open on this thread (change) must not swallow the protections this handler makes.
    Ps5ProtBatch *batch = ps5_mem_batch_swap(NULL);
    if (sig == SIGSEGV || sig == SIGBUS) {
        VmRange *r = find_range_lockfree(addr);
        Ps5MixedBlock *unit = find_unit_lockfree(r, addr);
        if (unit) {
            bool was_backed = __atomic_load_n(&unit->backing.committed, __ATOMIC_ACQUIRE);
            unit_lock(unit);
            bool committed = unit->backing.reserved && unit->live_pages != 0;
            Ps5GuestPage st = ps5_mixed_state(unit, addr);
            bool perm_ok = is_write ? (st == PS5_GUEST_RW) : (st >= PS5_GUEST_READ);
            if (committed && perm_ok && !unit->backing.committed) {
                bool was_packed = unit->pack != NULL;
                // Sequential fresh write walk: if the two preceding units are already committed, batch-commit up to 8
                // (MKW_FAULT_RUN: 8-32 by the walk behind) consecutive fresh all-RW units in one syscall run using
                // non-blocking trylocks (signal-safe).
                bool backed = false;
                if (!was_packed && is_write && ps5_mem_commit_run_on() && unit_fresh_batchable(unit) &&
                    unit->backing.address >= r->base + 2 * (uint64_t)PS5_MEM_UNIT) {
                    uint64_t base = unit->backing.address;
                    Ps5MixedBlock *p1 = find_unit_lockfree(r, base - PS5_MEM_UNIT);
                    Ps5MixedBlock *p2 = find_unit_lockfree(r, base - 2 * (uint64_t)PS5_MEM_UNIT);
                    if (p1 && p2 && __atomic_load_n(&p1->backing.committed, __ATOMIC_ACQUIRE) &&
                        __atomic_load_n(&p2->backing.committed, __ATOMIC_ACQUIRE)) {
                        int cap = 8, fr = __atomic_load_n(&fr_on, __ATOMIC_ACQUIRE);
                        if (fr) {   // MKW_FAULT_RUN: the longer the walk behind it, the longer the run
                            int c = 2;
                            for (; c < FR_LOOK && base >= r->base + (uint64_t)(c + 1) * PS5_MEM_UNIT; c++) {
                                Ps5MixedBlock *pc = find_unit_lockfree(r, base - (uint64_t)(c + 1) * PS5_MEM_UNIT);
                                if (!pc || !__atomic_load_n(&pc->backing.committed, __ATOMIC_ACQUIRE)) break;
                            }
                            cap = ps5_fault_run_cap(c);
                            __atomic_add_fetch(&fr_st[0], 1, __ATOMIC_RELAXED);
                        }
                        Ps5MixedBlock *run[FR_MAX];
                        run[0] = unit;
                        int nr = 1;
                        for (int k = 1; k < cap; k++) {
                            uint64_t na = base + (uint64_t)k * PS5_MEM_UNIT;
                            if (na >= r->end) break;
                            Ps5MixedBlock *nx = find_unit_lockfree(r, na);
                            if (!nx || !unit_trylock(nx)) break;
                            if (!unit_fresh_batchable(nx)) {
                                unit_unlock(nx);
                                break;
                            }
                            run[nr++] = nx;
                        }
                        if (nr >= 2) backed = commit_fresh_run_locked(run, nr, r->kind, 1, PLAT_BACK_WRITE_FAULT);
                        if (fr) {
                            if (nr < 2) __atomic_add_fetch(&fr_st[3], 1, __ATOMIC_RELAXED);
                            else if (backed) __atomic_add_fetch(&fr_st[1], 1, __ATOMIC_RELAXED),
                                             __atomic_add_fetch(&fr_st[2], (uint64_t)nr, __ATOMIC_RELAXED);
                            else __atomic_add_fetch(&fr_st[4], 1, __ATOMIC_RELAXED);
                        }
                        for (int k = 1; k < nr; k++) unit_unlock(run[k]);
                    }
                }
                if (!backed)
                    backed = back_unit_locked(unit, r->kind, 1, is_write ? PLAT_BACK_WRITE_FAULT : PLAT_BACK_READ_FAULT);
                if (backed && was_packed) up_ahead(r, unit->backing.address);   // (MKW_UNPACK_PAR)
                storm_note(addr, rip, 1);
                // An armed page is read-only again (back_unit_locked): the retry faults once more and prot_watch_fault
                // takes it as any watched write. Marked here, it would stay read-only with nothing to unprotect it.
                uint64_t pg = addr & ~(uint64_t)(PS5_MEM_PAGE - 1);
                if (backed && is_write && !prot_watch_is_armed(pg)) prot_watch_mark_written(pg, PS5_MEM_PAGE);
                unit_unlock(unit);
                if (backed) {   // Retry the faulting access now that the unit is backed.
                    oom_tries = 0, oom_quiet = 0;
                    ps5_mem_batch_swap(batch);
                    return;
                }
                // MKW_OOM_WAIT: ask the governor for memory, wait a little and retry, up to OOM_TRIES in a row.
                void (*oh)(uint64_t) = __atomic_load_n(&oom_hook, __ATOMIC_ACQUIRE);
                if (oh && __atomic_load_n(&oom_wait_on, __ATOMIC_ACQUIRE) == 1 && oom_tries + 1 < OOM_TRIES) {
                    uint64_t w0 = plat_now_ns();
                    oom_tries++;
                    oom_quiet = oom_tries + 1 < OOM_TRIES;   // the next try's failure is logged only if it is the last
                    if (oom_tries == 1) __atomic_add_fetch(&oom_waits, 1, __ATOMIC_RELAXED);
                    oh(PS5_MEM_UNIT);
                    usleep(OOM_SLEEP_US);
                    __atomic_add_fetch(&oom_wait_ns, plat_now_ns() - w0, __ATOMIC_RELAXED);
                    ps5_mem_batch_swap(batch);
                    return;
                }
                if (oom_tries) __atomic_add_fetch(&oom_stops, 1, __ATOMIC_RELAXED);
                oom_quiet = 0;
                // Backing a committed guest unit failed (OOM / VM map limit). Never fall through to
                // thaw_fault (which sees an RW guest page and returns 1, causing an infinite fault loop).
                back_failed = true;
            } else if (committed && perm_ok && unit->backing.committed) {
                if (prot_watch_is_early(addr)) {
                    unit_unlock(unit);
                } else if (is_write && prot_watch_fault(addr)) {
                    unit_unlock(unit);
                    storm_note(addr, rip, 0);
                    ps5_mem_batch_swap(batch);
                    return;
                } else if (!was_backed) {
                    // Another thread backed this unit (or a commit run covering it) while we waited on unit_lock.
                    // Retrying once here handles RANGE_OTHER too (thaw_fault only covers watched heap/alias).
                    unit_unlock(unit);
                    ps5_mem_batch_swap(batch);
                    return;
                } else {
                    unit_unlock(unit);
                }
            } else {
                unit_unlock(unit);
            }
        }
    }

    if (sig == SIGSEGV || sig == SIGBUS) plat_fault_guarded();   // a guarded copy (fault_guard.c): no hook, back to it
    plat_fault_write = is_write ? 1 : 0;
    plat_fault_pc = rip;
    plat_fault_ret = (rsp && !(rsp & 7)) ? *(const uint64_t *)(uintptr_t)rsp : 0;

    if (!back_failed && (sig == SIGSEGV || sig == SIGBUS)) {
        int (*fault_fn)(uint64_t) = __atomic_load_n(&g_fault_hook, __ATOMIC_ACQUIRE);
        plat_fault_uc = uc;   // (plat_fault_emulate_load)
        int retry = fault_fn && fault_fn(addr);
        plat_fault_uc = NULL;
        if (retry) {
#ifdef __PROSPERO__
            plat_fault_step_arm((uint64_t *)&u->uc_mcontext.mc_rflags);   // (the hook asked for one instruction)
#elif defined(__linux__)
            plat_fault_step_arm((uint64_t *)&u->uc_mcontext.gregs[REG_EFL]);
#endif
            ps5_mem_batch_swap(batch);
            return;
        }
        int (*watch_fn)(uint64_t, uint64_t) = __atomic_load_n(&g_watch_hook, __ATOMIC_ACQUIRE);
        if (is_write && watch_fn && watch_fn(addr, rip)) { ps5_mem_batch_swap(batch); return; }
    }

    if (!back_failed)   // inside plat_guard_run (a plugin's callback): it ends there, the process goes on
        plat_guard_fault(sig, rip, sig == SIGSEGV || sig == SIGBUS ? (is_write ? 1 : 0) : -1, addr);
    void (*crash_fn)(const PlatCrash *) = __atomic_load_n(&g_crash_hook, __ATOMIC_ACQUIRE);
    if (crash_fn) {
        PlatCrash c = {
            .what = back_failed ? "direct memory backing failed" :
                    sig == SIGSEGV ? "access violation" :
                    sig == SIGBUS  ? "bus error" :
                    sig == SIGILL  ? "illegal instruction" : "arithmetic exception",
            .code = (uint32_t)sig,
            .rip = rip,
            .offset = rip,   // the eboot's load base is not known here: report the absolute rip
            .access = -1,
            .ret = plat_fault_ret,
            .module = "no module",
        };
        if (sig == SIGSEGV || sig == SIGBUS) {
            c.access = is_exec ? 8 : is_write ? 1 : 0;
            c.addr = addr;
        }
        crash_fn(&c);
    }
    if (back_failed) {
        fflush(NULL);
        _exit(1);
    }

    struct sigaction *prev = prev_action_for(sig);
    if (prev) sigaction(sig, prev, NULL);
    else signal(sig, SIG_DFL);
}

// The debug trap after an instruction the fault hook let through (plat_fault_step); any other SIGTRAP as by default.
static void trap_handler(int sig, siginfo_t *si, void *uc) {
    (void)si;
    ucontext_t *u = (ucontext_t *)uc;
#ifdef __PROSPERO__
    if (plat_fault_step_trap((uint64_t *)&u->uc_mcontext.mc_rflags)) return;
#elif defined(__linux__)
    if (plat_fault_step_trap((uint64_t *)&u->uc_mcontext.gregs[REG_EFL])) return;
#else
    (void)u;
#endif
    signal(sig, SIG_DFL);
    raise(sig);
}

static void ensure_alt_stack(void) {
    stack_t cur = {0};
    if (sigaltstack(NULL, &cur) == 0 && !(cur.ss_flags & SS_DISABLE) && cur.ss_size >= ALT_STACK_BYTES) return;
    void *mem = malloc(ALT_STACK_BYTES);
    if (!mem) return;
    stack_t ss = {.ss_sp = mem, .ss_size = ALT_STACK_BYTES};
    if (sigaltstack(&ss, NULL) != 0) free(mem);
}

static void install_signal_handlers(void) {
    prot_watch_init(PS5_MEM_PAGE, ps5_pw_protect, ps5_pw_state);
    struct sigaction sa = {0};
    sa.sa_sigaction = fault_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigaction(SIGSEGV, &sa, &prev_sigsegv);
    sigaction(SIGBUS, &sa, &prev_sigbus);
    sigaction(SIGILL, &sa, &prev_sigill);
    sigaction(SIGFPE, &sa, &prev_sigfpe);
    struct sigaction st = {0};
    st.sa_sigaction = trap_handler;
    sigemptyset(&st.sa_mask);
    st.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    if (!sigaction(SIGTRAP, &st, NULL)) plat_fault_step_init();
}

static void fault_install(void) {
    ensure_alt_stack();
    pthread_once(&fault_once, install_signal_handlers);
}

static bool pending_overlap(uint64_t address, uint64_t end) {
    for (const VmRange *range = cleanup_pending; range; range = range->next)
        if (address < range->end && range->base < end) return true;
    return false;
}

static void discard_unexpected(VmRange *range, void *address, size_t bytes) {
    if (address && !sdk_ok("release unexpected mapping", (uintptr_t)address, bytes,
                           sceKernelMunmap(address, bytes))) {
        *range = (VmRange){.base = (uintptr_t)address, .end = (uintptr_t)address + bytes,
                           .next = cleanup_pending};
        cleanup_pending = range;
    } else free(range);
}

int plat_mem_reserve(uint64_t address, uint64_t bytes, int watch) {
    fault_install();
    if (!address || !bytes || (address | bytes) % PS5_MEM_UNIT ||
        address >= address_limit || bytes > address_limit - address) return 0;
    size_t chunk_count = (size_t)((bytes + CHUNK_SIZE - 1) >> CHUNK_SHIFT);
    VmRange *range = calloc(1, sizeof *range);
    Ps5MixedBlock *volatile *chunks = calloc(chunk_count, sizeof *chunks);
    if (!range || !chunks) {
        free((void *)chunks);
        free(range);
        return 0;
    }
    RangeKind kind = RANGE_OTHER;
    if (bytes == (1ull << 36)) kind = RANGE_ALIAS;
    else if (watch && bytes >= (4ull << 30)) kind = RANGE_HEAP;

    pthread_mutex_lock(&vm_lock);
    VmRange **slot = range_slot(address);
    bool exact = false;
    void *unexpected = NULL;
    if (!stopped && (!*slot || (*slot)->base >= address + bytes) && !pending_overlap(address, address + bytes)) {
        void *placed = (void *)(uintptr_t)address;
        int result = sceKernelReserveVirtualRange(&placed, bytes, 0, PS5_MEM_UNIT);
        if (sdk_ok("reserve", address, bytes, result)) {
            exact = placed == (void *)(uintptr_t)address;
            if (!exact) {
                fprintf(stderr, "PS5 memory reserve %#llx relocated to %p\n", (unsigned long long)address, placed);
                unexpected = placed;
            }
        }
    }
    if (exact) {
        *range = (VmRange){
            .base = address,
            .end = address + bytes,
            .chunks = chunks,
            .chunk_count = chunk_count,
            .kind = kind,
            .next = *slot,
        };
        __atomic_store_n(slot, range, __ATOMIC_RELEASE);
        if (watch) prot_watch_reserve(address, bytes);
    } else {
        free((void *)chunks);
        discard_unexpected(range, unexpected, bytes);
    }
    pthread_mutex_unlock(&vm_lock);
    return exact;
}

void *plat_mem_alloc(size_t bytes) {
    if (!bytes || bytes > SIZE_MAX - (PS5_MEM_PAGE - 1)) return NULL;
    bytes = (bytes + PS5_MEM_PAGE - 1) & ~(size_t)(PS5_MEM_PAGE - 1);
    VmRange *range = calloc(1, sizeof *range);
    if (!range) return NULL;
    pthread_mutex_lock(&vm_lock);
    void *mapped = stopped ? MAP_FAILED :
                   mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped != MAP_FAILED) {
        uint64_t base = (uintptr_t)mapped;
        VmRange **slot = range_slot(base);
        // A hint-free allocation could land in a hole left by a lost guest
        // slot. Keep that address unavailable to either allocator.
        if ((*slot && (*slot)->base < base + bytes) || pending_overlap(base, base + bytes)) {
            discard_unexpected(range, mapped, bytes);
            mapped = MAP_FAILED;
        } else {
            *range = (VmRange){.base = base, .end = base + bytes, .host = true, .next = *slot};
            __atomic_store_n(slot, range, __ATOMIC_RELEASE);
        }
    } else free(range);
    pthread_mutex_unlock(&vm_lock);
    return mapped == MAP_FAILED ? NULL : mapped;
}

// Caller must hold vm_lock.
static Ps5MixedBlock *find_unit(VmRange *range, uint64_t address, bool create) {
    uint64_t base = address & ~(uint64_t)(PS5_MEM_UNIT - 1);
    size_t cidx = (size_t)((base - range->base) >> CHUNK_SHIFT);
    Ps5MixedBlock *chunk = __atomic_load_n(&range->chunks[cidx], __ATOMIC_ACQUIRE);
    if (!chunk) {
        if (!create) return NULL;
        chunk = calloc(CHUNK_UNITS, sizeof *chunk);
        if (!chunk) return NULL;
        uint64_t chunk_base = range->base + ((uint64_t)cidx << CHUNK_SHIFT);
        for (size_t i = 0; i < CHUNK_UNITS; ++i) {
            uint64_t uaddr = chunk_base + (uint64_t)i * PS5_MEM_UNIT;
            if (uaddr >= range->end) break;
            // The full window owns this unit. There is no separate reservation call.
            chunk[i].backing = (Ps5MemBlock){.address = uaddr, .reserved = true};
        }
        __atomic_store_n(&range->chunks[cidx], chunk, __ATOMIC_RELEASE);
    }
    size_t uidx = (size_t)(((base - range->base) & (CHUNK_SIZE - 1)) / PS5_MEM_UNIT);
    return &chunk[uidx];
}

// MKW_DECOMMIT_RUN (perf.c, 1 in the PS5 profile): a decommit releases whole units with backing up to 32 in a row
// with one unmap (ps5_mem_decommit_run) instead of one unmap per unit after a protection change per native page. Each unmap costs
// ~42 us on the console where one of 2 MiB costs 14.5 (MKW_MAP_PROBE, 28/11/2026): the deferred release of the game's
// 21 MiB pools held frz_lock ~47 ms, and the write-back thaws and the game's next MapPhysicalMemory waited behind it
// (the race's 60-95 ms frames). 0 none, -1 the decommit failed.
static volatile int dc_run_on;
int plat_mem_decommit_run_mode(int on) {
    __atomic_store_n(&dc_run_on, on ? 1 : 0, __ATOMIC_RELEASE);
    return 0;
}
static int64_t decommit_units(VmRange *range, uint64_t at, uint64_t end) {
    enum { RUN = 32 };
    if (!__atomic_load_n(&dc_run_on, __ATOMIC_ACQUIRE)) return 0;
    Ps5MixedBlock *u[RUN];
    Ps5MemBlock *b[RUN];
    int n = 0;
    for (uint64_t a = at; n < RUN && a + PS5_MEM_UNIT <= end; a += PS5_MEM_UNIT) {
        Ps5MixedBlock *x = find_unit(range, a, false);
        if (!x) break;
        unit_lock(x);
        if (!x->backing.committed || x->backing.relocated || x->backing.address != a) {
            unit_unlock(x);
            break;
        }
        u[n] = x, b[n] = &x->backing, n++;
    }
    if (!n) return 0;
    int result = ps5_mem_decommit_run(b, n);
    if (result == PS5_MEM_BAD_REQUEST || (result && b[0]->committed)) {   // nothing changed: page by page instead
        for (int i = 0; i < n; i++) unit_unlock(u[i]);
        return 0;
    }
    for (int i = 0; i < n; i++) {
        Ps5MixedBlock *x = u[i];
        memset(x->pages, PS5_GUEST_RESERVED, sizeof x->pages);
        x->live_pages = 0;
        x->pk_bounces = 0, x->pk_unpack_ms = 0;   // decommitted address reused later carries new data, not old history
        prot_watch_mark_written(x->backing.address, PS5_MEM_UNIT);   // as the page path marks each native page
        __atomic_sub_fetch(&backed_units[range->kind], 1, __ATOMIC_RELAXED);
        if (x->pack) {   // a unit with no page left has nothing to unpack
            PackBlob *pb = x->pack;
            x->pack = NULL;
            __atomic_sub_fetch(&packed_units[range->kind], 1, __ATOMIC_RELAXED);
            __atomic_sub_fetch(&pk_packed_bytes, pb->csize, __ATOMIC_RELAXED);
            pk_drop(pb);
        }
        unit_unlock(x);
    }
    if (result) {
        sdk_ok("decommit", at, (uint64_t)n * PS5_MEM_UNIT, result);
        return -1;
    }
    return (int64_t)n * PS5_MEM_UNIT;
}

typedef enum { COMMIT, DECOMMIT, PROTECT } Change;
static bool change(uint64_t address, uint64_t bytes, Change action, int protection) {
    if (!bytes || (address | bytes) % PAGE || bytes > UINT64_MAX - address) return false;
    uint64_t end = address + bytes;
    VmRange *range = *range_slot(address);
    if (!range || address < range->base || end > range->end) return false;
    if (range->host) {
        // The dispatch table is native-page aligned. A partial native page
        // may contain other live host data.
        if (action != PROTECT || (address | bytes) % PS5_MEM_PAGE) return false;
        const int flags[] = {0, PS5_KERNEL_PROT_CPU_READ, PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE};
        return sdk_ok("protect host", address, bytes,
                      sceKernelMprotect((void *)(uintptr_t)address, bytes, flags[protection]));
    }

    // Reject invalid spans before making any changes. Only native pages that lie in the span as a whole lose their
    // access: one shared with a neighbour keeps the widest mode of its parts (ps5_mixed.c change_native). A thread's
    // stack may begin 4 KiB after a pool the GPU uses.
    const uint64_t in_lo = (address + PS5_MEM_PAGE - 1) & ~(uint64_t)(PS5_MEM_PAGE - 1),
                   in_hi = end & ~(uint64_t)(PS5_MEM_PAGE - 1);
    if ((action == DECOMMIT || (action == PROTECT && protection == PLAT_PROT_NONE)) && in_lo < in_hi &&
        prot_watch_has_gpu(in_lo, in_hi - in_lo))
        return false;
    // Each page's state under its unit's lock: a release of the unit's backing (plat_mem_reclaim_zeros, of frozen
    // units only, or plat_mem_release_*) unmaps it and reserves it again under that lock, and in between the page
    // reads FREE. Read without it, a frozen region's thaw found such a page and was refused ("memory: thawing ...
    // failed", 15/11/2026, the governor's zero reclaim running).
    for (uint64_t at = address; at < end; at += PAGE) {
        Ps5MixedBlock *unit = find_unit(range, at, false);
        if (unit) unit_lock(unit);
        Ps5GuestPage state = unit ? ps5_mixed_state(unit, at) : PS5_GUEST_RESERVED;
        if (unit) unit_unlock(unit);
        if (state == PS5_GUEST_FREE || (action == PROTECT && state == PS5_GUEST_RESERVED)) {
            fprintf(stderr, "PS5 memory %s %#llx+%#llx refused: page %#llx is %s\n",
                    action == COMMIT ? "commit" : action == DECOMMIT ? "decommit" : "protect",
                    (unsigned long long)address, (unsigned long long)bytes, (unsigned long long)at,
                    state == PS5_GUEST_FREE ? "free (no reservation)" : "reserved (not committed)");
            return false;
        }
    }

    // Commits stay lazy per 64 KiB unit regardless of span size: MKW's
    // nninitStartup commits the entire 8 GiB heap in one 2 MiB-aligned call,
    // so eager backing of >= 2 MiB spans would exhaust direct memory immediately.
    // PROTECT: one sceKernelMprotect per run of native pages left in one mode (ps5_mem_batch_begin), the units held
    // locked, in address order, until the flush. Nothing else holds two unit locks.
    Ps5ProtBatch batch;
    Ps5MixedBlock *held[64];
    int nheld = 0, batching = action == PROTECT;
    if (batching) ps5_mem_batch_begin(&batch);
#define CHANGE_RELEASE()                                                                                               \
    do {                                                                                                               \
        int berr_ = batching ? ps5_mem_batch_flush() : 0;                                                              \
        for (int k_ = 0; k_ < nheld; k_++) unit_unlock(held[k_]);                                                      \
        nheld = 0;                                                                                                     \
        if (berr_) {                                                                                                   \
            sdk_ok("protect", address, bytes, berr_);                                                                  \
            ok_all = false;                                                                                            \
        }                                                                                                              \
    } while (0)
    bool ok_all = true;
    for (uint64_t at = address; at < end; at += PAGE) {
        if (action == DECOMMIT && !(at % PS5_MEM_UNIT)) {
            int64_t done = decommit_units(range, at, end);
            if (done < 0) return false;
            if (done) {
                at += (uint64_t)done - PAGE;
                continue;
            }
        }
        Ps5MixedBlock *unit = find_unit(range, at, action == COMMIT);
        if (!unit) {
            if (action == DECOMMIT) continue;
            if (batching) { CHANGE_RELEASE(); ps5_mem_batch_end(); }
            return false;
        }
        if (!batching) {
            unit_lock(unit);
        } else if (!nheld || held[nheld - 1] != unit) {
            if (nheld == (int)(sizeof held / sizeof *held)) CHANGE_RELEASE();
            if (!ok_all) { ps5_mem_batch_end(); return false; }
            unit_lock(unit);
            held[nheld++] = unit;
        }
        const size_t offset = at - unit->backing.address;
        Ps5GuestPage state = ps5_mixed_state(unit, at);
        bool was_committed = unit->backing.committed;
        int result;
        if (action == DECOMMIT)
            result = state == PS5_GUEST_RESERVED ? 0 : ps5_mixed_decommit(unit, offset);
        else if (state == PS5_GUEST_RESERVED)
            result = ps5_mixed_commit_lazy(unit, offset);
        else
            result = ps5_mixed_protect(unit, offset, (Ps5GuestPage)(PS5_GUEST_NONE + protection));
        if (!result) {
            if (action == DECOMMIT && state != PS5_GUEST_RESERVED)
                prot_watch_mark_written(at & ~(uint64_t)(PS5_MEM_PAGE - 1), PS5_MEM_PAGE);
            else if (action == PROTECT && protection == PLAT_PROT_RW && unit->backing.committed &&
                     prot_watch_is_armed(at))
                result = ps5_mem_protect_native(&unit->backing,
                                                (at - unit->backing.address) & ~(uint64_t)(PS5_MEM_PAGE - 1),
                                                PS5_MEM_PAGE, PS5_MEM_READ);
        }
        if (action == DECOMMIT && was_committed && !unit->backing.committed) {
            __atomic_sub_fetch(&backed_units[range->kind], 1, __ATOMIC_RELAXED);
            if (!unit->live_pages) unit->pk_bounces = 0, unit->pk_unpack_ms = 0;
        }
        // A packed unit (MKW_PACK): a page decommitted now reads zero when committed again, so its packed bytes must
        // not come back; and a unit with no page left has nothing to unpack.
        if (!result && unit->pack && state != PS5_GUEST_RESERVED && action == DECOMMIT) {
            PackBlob *b = unit->pack;
            b->zmask |= 1u << (offset / PAGE);
            if (!unit->live_pages) {
                unit->pack = NULL;
                unit->pk_bounces = 0, unit->pk_unpack_ms = 0;
                __atomic_sub_fetch(&packed_units[range->kind], 1, __ATOMIC_RELAXED);
                __atomic_sub_fetch(&pk_packed_bytes, b->csize, __ATOMIC_RELAXED);
                pk_drop(b);
            }
        }
        if (!batching) unit_unlock(unit);
        if (!sdk_ok(action == COMMIT ? "commit" : action == DECOMMIT ? "decommit" : "protect", at, PAGE, result)) {
            if (batching) { CHANGE_RELEASE(); ps5_mem_batch_end(); }
            return false;
        }
    }
    if (batching) { CHANGE_RELEASE(); ps5_mem_batch_end(); }
#undef CHANGE_RELEASE
    return ok_all;
}

// The slowest change_locked call since plat_mem_slow_vm_take (MKW_TRACE=perf's slow frame lines): its caller and range,
// its wait for vm_lock and the change_locked caller holding it as the wait began (0: another taker of vm_lock), and its
// own time under the lock. The race's slowest frames carried 33-93 ms of protection changes beside unpacks (parm runs,
// 30/11/2026: 73.7 and 117.9 ms frames) that the per-kind totals cannot split into waiting and kernel time.
static struct {
    uint64_t total, wait, addr, bytes;
    uintptr_t ra, hra;
    int act, hact;
} vm_slow;                                  // vm_lock
static volatile uintptr_t vm_holder_ra;     // the change_locked caller holding vm_lock, 0 none
static volatile int vm_holder_act;

static int change_locked(uint64_t address, uint64_t bytes, Change action, int protection, uintptr_t ra) {
    uint64_t t0 = plat_now_ns(), wait = 0;
    uintptr_t hra = 0;
    int hact = 0;
    if (pthread_mutex_trylock(&vm_lock)) {
        hra = __atomic_load_n(&vm_holder_ra, __ATOMIC_RELAXED), hact = __atomic_load_n(&vm_holder_act, __ATOMIC_RELAXED);
        pthread_mutex_lock(&vm_lock);
        wait = plat_now_ns() - t0;
    }
    __atomic_store_n(&vm_holder_ra, ra, __ATOMIC_RELAXED), __atomic_store_n(&vm_holder_act, (int)action, __ATOMIC_RELAXED);
    bool ok = change(address, bytes, action, protection);
    uint64_t total = plat_now_ns() - t0;
    if (total > vm_slow.total)
        vm_slow.total = total, vm_slow.wait = wait, vm_slow.addr = address, vm_slow.bytes = bytes, vm_slow.ra = ra,
        vm_slow.hra = hra, vm_slow.act = (int)action, vm_slow.hact = hact;
    __atomic_store_n(&vm_holder_ra, 0, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&vm_lock);
    return ok;
}

int plat_mem_slow_vm_take(char *out, size_t cap, uint64_t min_ns) {
    if (pthread_mutex_trylock(&vm_lock)) return 0;   // (held: the record waits for the next present)
    typeof(vm_slow) v = vm_slow;
    memset(&vm_slow, 0, sizeof vm_slow);
    pthread_mutex_unlock(&vm_lock);
    if (v.total < min_ns) return 0;
    static const char *const act[] = {"commit", "decommit", "protect"};
    snprintf(out, cap, "%s %#llx+%#llx by exe+%#llx: %.2f ms, vm_lock wait %.2f ms (holder: %s by exe+%#llx)",
             (unsigned)v.act < 3 ? act[v.act] : "change", (unsigned long long)v.addr, (unsigned long long)v.bytes,
             (unsigned long long)(v.ra - plat_exe_base()), v.total / 1e6, v.wait / 1e6,
             !v.wait ? "none" : !v.hra ? "other" : (unsigned)v.hact < 3 ? act[v.hact] : "change",
             (unsigned long long)(v.hra ? v.hra - plat_exe_base() : 0));
    return 1;
}

__attribute__((noinline)) int plat_mem_commit(uint64_t address, size_t bytes) {
    return change_locked(address, bytes, COMMIT, PLAT_PROT_RW, (uintptr_t)__builtin_return_address(0));
}
__attribute__((noinline)) int plat_mem_decommit(uint64_t address, uint64_t bytes) {
    return change_locked(address, bytes, DECOMMIT, 0, (uintptr_t)__builtin_return_address(0));
}
__attribute__((noinline)) int plat_mem_protect(uint64_t address, uint64_t bytes, int protection) {
    uint64_t t0 = plat_now_ns();
    int ok = protection >= PLAT_PROT_NONE && protection <= PLAT_PROT_RW &&
             change_locked(address, bytes, PROTECT, protection, (uintptr_t)__builtin_return_address(0));
    pstat_add((uintptr_t)__builtin_return_address(0), plat_now_ns() - t0, PLAT_MEM_COST_PROT_CHANGE);
    return ok;
}

size_t plat_mem_early_page_size(void) { return PS5_MEM_PAGE; }
size_t plat_mem_watch_page(void) { return PS5_MEM_PAGE; }   // prot_watch_init(PS5_MEM_PAGE, ...)

static PlatEarlyResult early_protect_failed(uint64_t lo, uint64_t restore_hi, int on) {
    if (!on) return PLAT_EARLY_UNRESTORED;
    if (restore_hi > lo &&
        plat_mem_early_protect(lo, (size_t)(restore_hi - lo), 0, 0) != PLAT_EARLY_OK)
        return PLAT_EARLY_UNRESTORED;
    return PLAT_EARLY_FAILED;
}

// Mark a run before arming to keep write-watch from changing the protection. Keep it marked until a restore succeeds.
static int early_protect_run(uint64_t lo, uint64_t hi, int prot, int on) {
    if (on)
        for (uint64_t p = lo; p < hi; p += PS5_MEM_PAGE) prot_watch_set_early(p, 1);
    if (sceKernelMprotect((void *)(uintptr_t)lo, (size_t)(hi - lo), prot) != 0) return 0;
    if (!on)
        for (uint64_t p = lo; p < hi; p += PS5_MEM_PAGE) prot_watch_set_early(p, 0);
    return 1;
}

static PlatEarlyResult early_protect(uint64_t addr, size_t n, int on, int restore_prot) {
    (void)restore_prot;
    if (!n || n > UINT64_MAX - (PS5_MEM_PAGE - 1) || addr > UINT64_MAX - n - (PS5_MEM_PAGE - 1))
        return on ? PLAT_EARLY_FAILED : PLAT_EARLY_UNRESTORED;
    uint64_t lo = addr & ~(uint64_t)(PS5_MEM_PAGE - 1);
    uint64_t hi = (addr + n + PS5_MEM_PAGE - 1) & ~(uint64_t)(PS5_MEM_PAGE - 1);
    // A run of equal protection goes across 64 KiB units in one sceKernelMprotect (~44 us each on the PS5): the
    // early-read watch's arms (memory_early.c flush_watch_run) were one call a unit, 85 us each, ~1.2 ms a frame in a
    // race (15/11/2026). The run's units stay locked, in address order, until it is made; a failure unlocks them all
    // before early_protect_failed, which locks units itself.
    Ps5MixedBlock *held[64];
    int nheld = 0;
    uint64_t run_lo = 0, run_hi = 0;
    int run_prot = -1;
#define EP_UNLOCK_ALL() do { for (int k_ = 0; k_ < nheld; k_++) unit_unlock(held[k_]); nheld = 0; } while (0)
#define EP_FLUSH() (run_lo < run_hi ? early_protect_run(run_lo, run_hi, run_prot, on) : 1)
    for (uint64_t p = lo; p < hi;) {
        VmRange *r = find_range_lockfree(p);
        Ps5MixedBlock *u = find_unit_lockfree(r, p);
        uint64_t u_end = (p & ~(uint64_t)(PS5_MEM_UNIT - 1)) + PS5_MEM_UNIT;
        if (u_end > hi) u_end = hi;
        if (!u || nheld == (int)(sizeof held / sizeof *held)) {   // the run ends here: made, then its units unlocked
            int ok = EP_FLUSH();
            uint64_t made_hi = run_hi;
            run_lo = run_hi = 0;
            EP_UNLOCK_ALL();
            if (!ok) return early_protect_failed(lo, made_hi, on);
            if (!u) {
                if (on) return early_protect_failed(lo, p, on);
                p = u_end;
                continue;
            }
        }
        unit_lock(u);
        held[nheld++] = u;
        if (!u->backing.reserved || !u->live_pages) {
            int ok = EP_FLUSH();
            uint64_t made_hi = run_hi;
            run_lo = run_hi = 0;
            if (!on)
                for (uint64_t q = p; q < u_end; q += PS5_MEM_PAGE) prot_watch_set_early(q, 0);
            EP_UNLOCK_ALL();
            if (!ok) return early_protect_failed(lo, made_hi, on);
            if (on) return early_protect_failed(lo, p, on);
            p = u_end;
            continue;
        }
        for (; p < u_end; p += PS5_MEM_PAGE) {
            size_t first = ((p - u->backing.address) / PS5_MEM_PAGE) * (PS5_MEM_PAGE / PAGE);
            bool any_rw = false, any_read = false;
            for (size_t i = first; i < first + (PS5_MEM_PAGE / PAGE); ++i) {
                Ps5GuestPage st = (Ps5GuestPage)__atomic_load_n(&u->pages[i], __ATOMIC_RELAXED);
                if (st == PS5_GUEST_RW) { any_rw = true; break; }
                if (st == PS5_GUEST_READ) any_read = true;
            }
            if (on && !any_rw && !any_read) {
                int ok = EP_FLUSH();
                uint64_t made_hi = run_lo < run_hi ? run_hi : p;
                EP_UNLOCK_ALL();
                (void)ok;
                return early_protect_failed(lo, made_hi, on);
            }
            if (!u->backing.committed) {   // no mapping to protect: the run stops before it
                if (!EP_FLUSH()) {
                    uint64_t made_hi = run_hi;
                    EP_UNLOCK_ALL();
                    return early_protect_failed(lo, made_hi, on);
                }
                run_lo = run_hi = 0;
                prot_watch_set_early(p, on != 0);
                continue;
            }
            int prot;
            if (on) {
                prot = prot_watch_has_gpu(p, PS5_MEM_PAGE)
                           ? (PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE)
                           : 0;
            } else {
                int rw = any_rw && !prot_watch_is_armed(p);
                prot = rw ? (PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE)
                          : (any_read || any_rw) ? PS5_KERNEL_PROT_CPU_READ
                                                 : 0;
                if ((any_read || any_rw) && prot_watch_has_gpu(p, PS5_MEM_PAGE))
                    prot |= PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE;
            }
            if (run_lo < run_hi && (prot != run_prot || run_hi != p)) {
                if (!early_protect_run(run_lo, run_hi, run_prot, on)) {
                    uint64_t made_hi = run_hi;
                    EP_UNLOCK_ALL();
                    return early_protect_failed(lo, made_hi, on);
                }
                run_lo = run_hi = 0;
                // The units before u held only that run: they can go (u may hold the next one).
                for (int k = 0; k < nheld - 1; k++) unit_unlock(held[k]);
                held[0] = held[nheld - 1], nheld = 1;
            }
            if (!run_hi) {
                run_lo = p;
                run_prot = prot;
            }
            run_hi = p + PS5_MEM_PAGE;
        }
    }
    {
        int ok = EP_FLUSH();
        uint64_t made_hi = run_hi;
        EP_UNLOCK_ALL();
        if (!ok) return early_protect_failed(lo, made_hi, on);
    }
#undef EP_FLUSH
#undef EP_UNLOCK_ALL
    return PLAT_EARLY_OK;
}

// Counted per native page, hashed: memory_early.c's page snapshots are good only while their page was not opened.
#define EARLY_GEN_N 64
static uint32_t early_gen[EARLY_GEN_N];

uint32_t plat_mem_early_gen(uint64_t addr) {
    return __atomic_load_n(&early_gen[(addr / PS5_MEM_PAGE) % EARLY_GEN_N], __ATOMIC_ACQUIRE);
}

__attribute__((noinline)) PlatEarlyResult plat_mem_early_protect(uint64_t addr, size_t n, int on, int restore_prot) {
    uint64_t t0 = plat_now_ns();
    PlatEarlyResult r = early_protect(addr, n, on, restore_prot);
    uint64_t first = addr / PS5_MEM_PAGE, count = n ? (addr + n - 1) / PS5_MEM_PAGE - first + 1 : 0;
    if (count > EARLY_GEN_N) first = 0, count = EARLY_GEN_N;
    for (uint64_t i = 0; i < count; i++)
        __atomic_add_fetch(&early_gen[(first + i) % EARLY_GEN_N], 1, __ATOMIC_RELEASE);
    pstat_add((uintptr_t)__builtin_return_address(0), plat_now_ns() - t0, PLAT_MEM_COST_PROT_EARLY);
    return r;
}

__attribute__((noinline)) int plat_mem_early_open_read(uint64_t addr, size_t n) {
    if (n != PS5_MEM_PAGE || addr & (PS5_MEM_PAGE - 1)) return 0;
    uint64_t t0 = plat_now_ns();
    Ps5MixedBlock *u = find_unit_lockfree(find_range_lockfree(addr), addr);
    if (!u) return 0;
    unit_lock(u);
    int ok = u->backing.reserved && u->live_pages && u->backing.committed;
    if (ok) {
        int prot = PS5_KERNEL_PROT_CPU_READ;
        if (prot_watch_has_gpu(addr, PS5_MEM_PAGE)) prot |= PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE;
        ok = sceKernelMprotect((void *)(uintptr_t)addr, n, prot) == 0;
    }
    unit_unlock(u);
    pstat_add((uintptr_t)__builtin_return_address(0), plat_now_ns() - t0, PLAT_MEM_COST_PROT_EARLY);
    return ok;
}

// MKW_PACK_OVERWRITE (nvn_api_core.c guest_write_hold): plat_mem_back_hold_as for a host copy or fill about to write
// all of [addr, addr + n) without reading it: a packed unit wholly inside that span and outside [src, src + srcn)
// (the copy's source; srcn 0 for a fill), every page of it guest-writable, drops its packed bytes and is backed fresh
// instead of decompressed (~80 of the ~90 us of an unpack, MKW_PACK). 259 of the 409 unpack bursts of 50 units or
// more in the 01/12/2026 runs were such holds (cause "write fault": ov_memcpy / ov_memset_host, MKW_MEMCPY_HOLD).
// Units the span covers in part, or the source overlaps, unpack as before. A thread reading the unit between this and
// the copy sees zeros instead of the old bytes: memory a copy is overwriting, which the game itself would race on.
static volatile uint64_t pk_overwritten;   // units dropped instead of unpacked (the pack summary)
static void (*thaw_fn)(uint64_t addr, size_t n);
int plat_mem_back_hold_over(uint64_t addr, size_t n, uint64_t src, size_t srcn) {
    if (!n || n > UINT64_MAX - addr) return plat_mem_back_hold_as(addr, n, PLAT_BACK_WRITE_FAULT);
    // Thaw frozen regions first so packed units flip PS5_GUEST_READ -> PS5_GUEST_RW before the overwrite check below
    // (every packed unit was packed while frozen; without thawing first, all_rw was always false and ko-sw4 f5643
    // decompressed 362 overwritten units in 71.7 ms before write-faulting to thaw them).
    void (*th)(uint64_t, size_t) = __atomic_load_n(&thaw_fn, __ATOMIC_ACQUIRE);
    if (th) th(addr, n);
    uint64_t end = addr + n;
    for (uint64_t at = (addr + PS5_MEM_UNIT - 1) & ~(uint64_t)(PS5_MEM_UNIT - 1); at + PS5_MEM_UNIT <= end;
         at += PS5_MEM_UNIT) {
        if (srcn && at < src + srcn && src < at + PS5_MEM_UNIT) continue;   // the copy reads it
        VmRange *r = find_range_lockfree(at);
        Ps5MixedBlock *u = r && !r->host ? find_unit_lockfree(r, at) : NULL;
        if (!u || !u->pack) continue;
        unit_lock(u);
        int all_rw = u->backing.reserved && u->live_pages && !u->backing.committed && u->pack != NULL;
        for (size_t i = 0; all_rw && i < PS5_MEM_UNIT / PAGE; i++) all_rw = u->pages[i] == PS5_GUEST_RW;
        if (all_rw) {
            PackBlob *b = u->pack;
            u->pack = NULL;
            u->pk_bounces = 0, u->pk_unpack_ms = 0;   // whole unit overwritten: fresh contents, not a read-back bounce
            __atomic_sub_fetch(&packed_units[r->kind], 1, __ATOMIC_RELAXED);
            __atomic_sub_fetch(&pk_packed_bytes, b->csize, __ATOMIC_RELAXED);
            pk_drop(b);
            __atomic_add_fetch(&pk_overwritten, 1, __ATOMIC_RELAXED);
        }
        unit_unlock(u);
    }
    return plat_mem_back_hold_as(addr, n, PLAT_BACK_WRITE_FAULT);   // the rest as before: fresh, or unpacked
}

int plat_mem_back_hold_as(uint64_t addr, size_t n, int cause) {
    if (!n) return 1;
    if (n > UINT64_MAX - addr) return 0;
    void (*eh)(uint64_t, size_t) = __atomic_load_n(&g_early_hold_hook, __ATOMIC_ACQUIRE);
    if (eh) eh(addr, n);
    int hold_first = __atomic_load_n(&bho_on, __ATOMIC_ACQUIRE);
    if (hold_first) prot_watch_hold(addr, n);
    uint64_t end = addr + n;
    uint64_t at = addr & ~(uint64_t)(PS5_MEM_UNIT - 1);
    while (at < end) {
        VmRange *r = find_range_lockfree(at);
        if (!r || r->host) {
            if (r && r->end > at) {
                at = (r->end + PS5_MEM_UNIT - 1) & ~(uint64_t)(PS5_MEM_UNIT - 1);
                continue;
            }
            at += PS5_MEM_UNIT;
            continue;
        }
        Ps5MixedBlock *u = find_unit_lockfree(r, at);
        if (u) {
            unit_lock(u);
            if (ps5_mem_commit_run_on() && unit_fresh_batchable(u) && at + PS5_MEM_UNIT < end) {
                enum { HOLD_RUN = 32 };
                Ps5MixedBlock *run[HOLD_RUN];
                run[0] = u;
                int nr = 1;
                for (uint64_t na = at + PS5_MEM_UNIT; nr < HOLD_RUN && na < end && na < r->end; na += PS5_MEM_UNIT) {
                    Ps5MixedBlock *nx = find_unit_lockfree(r, na);
                    if (!nx) break;
                    unit_lock(nx);
                    if (!unit_fresh_batchable(nx)) {
                        unit_unlock(nx);
                        break;
                    }
                    run[nr++] = nx;
                }
                if (nr >= 2 && commit_fresh_run_locked(run, nr, r->kind, 0, cause)) {
                    for (int k = 0; k < nr; k++) unit_unlock(run[k]);
                    at += (uint64_t)nr * PS5_MEM_UNIT;
                    continue;
                }
                for (int k = 1; k < nr; k++) unit_unlock(run[k]);
            }
            bool ok = true;
            if (u->backing.reserved && u->live_pages && !u->backing.committed)
                ok = back_unit_locked(u, r->kind, 0, cause);
            unit_unlock(u);
            if (!ok) {
                if (hold_first) prot_watch_release(addr, n);
                return 0;
            }
            at += PS5_MEM_UNIT;
        } else {
            // Skip the entire unallocated 16 MiB chunk.
            uint64_t next_chunk = r->base + (((at - r->base) >> CHUNK_SHIFT) + 1) * (uint64_t)CHUNK_SIZE;
            at = next_chunk < r->end ? next_chunk : r->end;
        }
    }
    if (!hold_first) prot_watch_hold(addr, n);
    return 1;
}

void plat_mem_thaw_hook(void (*fn)(uint64_t addr, size_t n)) { __atomic_store_n(&thaw_fn, fn, __ATOMIC_RELEASE); }

void plat_mem_early_resolve(uint64_t addr, size_t n) {
    if (!n) return;
    void (*eh)(uint64_t, size_t) = __atomic_load_n(&g_early_hold_hook, __ATOMIC_ACQUIRE);
    if (eh) eh(addr, n);
    void (*th)(uint64_t, size_t) = __atomic_load_n(&thaw_fn, __ATOMIC_ACQUIRE);
    if (th) th(addr, n);
}

int plat_mem_back_hold(uint64_t addr, size_t n) {
    return plat_mem_back_hold_as(addr, n, PLAT_BACK_RT_READ);
}

void plat_mem_back_release(uint64_t addr, size_t n) {
    if (n) prot_watch_release(addr, n);
}

int plat_mem_watch_info(uint64_t addr) { return prot_watch_page_info(addr); }
void plat_mem_gpu_import(uint64_t addr, size_t n, int on) { prot_watch_gpu_import(addr, n, on); }

int plat_mem_back(uint64_t addr, size_t n) {
    if (!plat_mem_back_hold(addr, n)) return 0;
    plat_mem_back_release(addr, n);
    return 1;
}

static int page_state(VmRange *range, uint64_t address, uint64_t *end) {
    if (!range || address < range->base) {
        *end = range ? range->base : UINT64_MAX;
        return PLAT_MEM_FREE;
    }
    if (range->host) {
        void *start = NULL, *finish = NULL;
        uint32_t flags = 0;
        if (sceKernelQueryMemoryProtection((void *)(uintptr_t)address, &start, &finish, &flags) ||
            (uintptr_t)start > address || (uintptr_t)finish <= address) {
            *end = range->end;
            return PLAT_MEM_FREE;
        }
        *end = (uintptr_t)finish < range->end ? (uintptr_t)finish : range->end;
        if (!(flags & PS5_KERNEL_PROT_CPU_READ)) return PLAT_PROT_NONE;
        return flags & PS5_KERNEL_PROT_CPU_WRITE ? PLAT_PROT_RW : PLAT_PROT_READ;
    }
    const uint64_t base = address & ~(uint64_t)(PS5_MEM_UNIT - 1);
    size_t cidx = (size_t)((base - range->base) >> CHUNK_SHIFT);
    Ps5MixedBlock *chunk = range->chunks[cidx];
    if (!chunk) {
        size_t next_c = cidx + 1;
        while (next_c < range->chunk_count && !range->chunks[next_c]) ++next_c;
        uint64_t next_addr = range->base + ((uint64_t)next_c << CHUNK_SHIFT);
        *end = next_addr < range->end ? next_addr : range->end;
        return PLAT_MEM_RESERVED;
    }
    Ps5MixedBlock *unit = &chunk[((base - range->base) & (CHUNK_SIZE - 1)) / PS5_MEM_UNIT];
    // Read under unit_lock (lock order vm_lock -> unit_lock, matching change()): ps5_mem_decommit in pk_unit and
    // plat_mem_reclaim_zeros briefly sets backing.reserved = false between munmap and reserve_exact under unit_lock.
    // Reading without unit_lock made thaw_locked see PLAT_MEM_FREE, skip a unit in the frozen 2 MiB region, and clear
    // frz[r] while that unit stayed PS5_GUEST_READ (ko-sw2b crash at 0x2505210000, 02/12/2026).
    unit_lock(unit);
    if (!unit->backing.reserved || !unit->live_pages) {
        int res = unit->backing.reserved ? PLAT_MEM_RESERVED : PLAT_MEM_FREE;
        unit_unlock(unit);
        *end = base + PS5_MEM_UNIT;
        return res;
    }
    size_t p = (size_t)((address - base) / PAGE);
    Ps5GuestPage st = (Ps5GuestPage)unit->pages[p];
    size_t q = p + 1;
    while (q < PS5_MEM_UNIT / PAGE && unit->pages[q] == st) ++q;
    unit_unlock(unit);
    *end = base + (uint64_t)q * PAGE;
    return st - PS5_GUEST_NONE;
}

static int state_locked(uint64_t address, uint64_t limit, uint64_t *end) {
    VmRange *range = *range_slot(address);
    int state = page_state(range, address, end);
    // Adjacent records or windows can have the same logical state.
    while (*end < limit) {
        if (range && *end >= range->end) range = range->next;
        uint64_t next;
        if (page_state(range, *end, &next) != state) break;
        *end = next;
    }
    if (*end > limit) *end = limit;
    return state;
}

int plat_mem_state(uint64_t address, uint64_t limit, uint64_t *end) {
    pthread_mutex_lock(&vm_lock);
    int state = state_locked(address, limit, end);
    pthread_mutex_unlock(&vm_lock);
    return state;
}

static bool readable_locked(uint64_t address, uint64_t bytes) {
    if (bytes > UINT64_MAX - address) return false;
    for (uint64_t at = address, end = address + bytes, next; at < end; at = next)
        if (state_locked(at, end, &next) < PLAT_PROT_READ) return false;
    return true;
}

int plat_mem_readable(uint64_t address, uint64_t bytes) {
    pthread_mutex_lock(&vm_lock);
    bool ok = readable_locked(address, bytes ? bytes : 1);
    pthread_mutex_unlock(&vm_lock);
    return ok;
}

int plat_mem_read(uint64_t address, void *out, size_t bytes) {
    if (!bytes) return 1;
    if (!out) return 0;
    pthread_mutex_lock(&vm_lock);
    bool ok = readable_locked(address, bytes);
    pthread_mutex_unlock(&vm_lock);
    if (!ok || !plat_mem_back(address, bytes)) return 0;
    pthread_mutex_lock(&vm_lock);
    ok = readable_locked(address, bytes);
    // Guarded: a page the early-read watch protects faults here with vm_lock held, and the fault hook's frz_lock is
    // held by mem_early_watch waiting for vm_lock (run 25's hang, fault_guard.c). The copy fails instead; mem_copy_out
    // then reads it the plain way, holding no platform lock.
    if (ok) ok = plat_mem_copy_guarded(out, (const void *)(uintptr_t)address, bytes);
    pthread_mutex_unlock(&vm_lock);
    return ok;
}

int plat_mem_peek(void *out, uint64_t address, size_t bytes) { return plat_mem_read(address, out, bytes); }
void *plat_aligned_alloc(size_t size, size_t alignment) {
    void *p = NULL;
    return posix_memalign(&p, alignment, size) ? NULL : p;
}
void plat_aligned_free(void *p) { free(p); }

int plat_mem_poke(uint64_t address, const void *src, size_t bytes) {
    (void)address; (void)src; (void)bytes;
    return 0; // Protected write-through is unavailable on this platform.
}
int plat_mem_replace_anon(uint64_t address, uint64_t bytes) {
    (void)address; (void)bytes;
    return 0; // The anonymous replacement path is Linux-only.
}
uint64_t plat_mem_written(uint64_t address, uint64_t bytes, uint64_t *pages, uint64_t max, int reset) {
    static int pt_reset_logged;
    int did_protect = 0;
    uint64_t got = prot_watch_written(address, bytes, pages, max, reset, &did_protect);
    if (did_protect && !__atomic_exchange_n(&pt_reset_logged, 1, __ATOMIC_ACQ_REL)) {
        int cpu_tot = 0, cpu_free = 0, gpu_tot = 0, gpu_free = 0;
        if (sceKernelGetPageTableStats(&cpu_tot, &cpu_free, &gpu_tot, &gpu_free) == 0)
            fprintf(stderr, "PS5 memory write-watch first reset: pt=cpu:%d/%d gpu:%d/%d\n",
                    cpu_free, cpu_tot, gpu_free, gpu_tot);
    }
    return got;
}

// MKW_SNAP_SCOPED (memory.c mem_written_any): a peek of the write watch, nothing protected (prot_watch_dirty).
int plat_mem_written_any(uint64_t address, uint64_t bytes) { return prot_watch_dirty(address, bytes); }
uint64_t plat_mem_write_watch_faults(int reset) { return prot_watch_faults(reset); }
uint64_t plat_mem_write_watch_repeats(int reset) { return prot_watch_repeat_faults(reset); }
uint64_t plat_mem_write_watch_hot_skips(int reset) { return prot_watch_hot_skips(reset); }

uint64_t plat_mem_populated(uint64_t address, uint64_t bytes, uint64_t (*runs)[2], uint64_t max) {
    if (!max || !bytes) return 0;
    if (bytes > UINT64_MAX - address) return UINT64_MAX;
    uint64_t lo = address & ~(uint64_t)(PAGE - 1);
    uint64_t hi = (address + bytes + PAGE - 1) & ~(uint64_t)(PAGE - 1);
    uint64_t got = 0;
    uint64_t at = lo;
    while (at < hi && got < max) {
        VmRange *r = find_range_lockfree(at);
        if (!r || r->host) return UINT64_MAX;
        uint64_t ubase = at & ~(uint64_t)(PS5_MEM_UNIT - 1);
        Ps5MixedBlock *u = find_unit_lockfree(r, ubase);
        if (!u) {
            uint64_t next_chunk = r->base + (((ubase - r->base) >> CHUNK_SHIFT) + 1) * (uint64_t)CHUNK_SIZE;
            at = next_chunk < hi ? next_chunk : hi;
            continue;
        }
        uint64_t uend = ubase + PS5_MEM_UNIT;
        uint64_t seg_lo = at > ubase ? at : ubase;
        uint64_t seg_hi = uend < hi ? uend : hi;
        // A packed unit holds data too (MKW_PACK): reading it unpacks it.
        if (__atomic_load_n(&u->backing.committed, __ATOMIC_ACQUIRE) || __atomic_load_n(&u->pack, __ATOMIC_ACQUIRE)) {
            if (got && runs[got - 1][1] == seg_lo) runs[got - 1][1] = seg_hi;
            else runs[got][0] = seg_lo, runs[got][1] = seg_hi, ++got;
        }
        at = seg_hi;
    }
    return got;
}

void plat_mem_early_hold_hook(void (*fn)(uint64_t addr, size_t n)) {
    __atomic_store_n(&g_early_hold_hook, fn, __ATOMIC_RELEASE);
}
void plat_mem_frozen_hook(int (*fn)(uint64_t addr)) {
    __atomic_store_n(&g_frozen_hook, fn, __ATOMIC_RELEASE);
}
void plat_mem_frozen_ms_hook(uint32_t (*fn)(uint64_t addr)) {
    __atomic_store_n(&g_frozen_ms_hook, fn, __ATOMIC_RELEASE);
}

uint64_t plat_mem_reclaim_zeros(uint64_t target_bytes, uint64_t *scanned_bytes, int cache) {
    int (*frozen_fn)(uint64_t) = __atomic_load_n(&g_frozen_hook, __ATOMIC_ACQUIRE);
    if (!frozen_fn) {
        if (scanned_bytes) *scanned_bytes = 0;
        return 0;
    }
    uint64_t scanned = 0, reclaimed = 0;
    for (VmRange *r = __atomic_load_n(&ranges, __ATOMIC_ACQUIRE); r && (!target_bytes || reclaimed < target_bytes);
         r = __atomic_load_n(&r->next, __ATOMIC_ACQUIRE)) {
        if (r->host || !r->chunks || (r->kind != RANGE_HEAP && r->kind != RANGE_ALIAS)) continue;
        for (size_t c = 0; c < r->chunk_count && (!target_bytes || reclaimed < target_bytes); ++c) {
            Ps5MixedBlock *chunk = __atomic_load_n(&r->chunks[c], __ATOMIC_ACQUIRE);
            if (!chunk) continue;
            for (size_t i = 0; i < CHUNK_UNITS && (!target_bytes || reclaimed < target_bytes); ++i) {
                Ps5MixedBlock *u = &chunk[i];
                if (!__atomic_load_n(&u->backing.committed, __ATOMIC_ACQUIRE)) continue;
                uint64_t uaddr = u->backing.address;
                uint32_t fz = (uint32_t)frozen_fn(uaddr);
                // A unit found not all zero in this same freeze is still so: frozen, nothing wrote it (a write thaws
                // first, and a new freeze has a new number). A stale or racy number only skips a unit, never frees one.
                if (!fz || (cache && __atomic_load_n(&u->nz_freeze, __ATOMIC_RELAXED) == fz) ||
                    prot_watch_has_gpu(uaddr, PS5_MEM_UNIT))
                    continue;
                unit_lock(u);
                bool can_scan = u->backing.committed && u->live_pages &&
                                !prot_watch_has_gpu(uaddr, PS5_MEM_UNIT) && frozen_fn(uaddr);
                for (size_t p = 0; can_scan && p < PS5_MEM_UNIT / PAGE; ++p)
                    if (u->pages[p] != PS5_GUEST_READ || prot_watch_is_early(uaddr + p * PAGE)) can_scan = false;
                if (can_scan) {
                    scanned += PS5_MEM_UNIT;
                    const uint64_t *q = (const uint64_t *)(uintptr_t)uaddr;
                    bool zero = true;
                    for (size_t k = 0; k < PS5_MEM_UNIT / sizeof(uint64_t); ++k) {
                        if (q[k]) { zero = false; break; }
                    }
                    // The number read after the scan: a thaw and refreeze during it leaves a different number, and
                    // the unit is scanned again next time.
                    if (!zero && (uint32_t)frozen_fn(uaddr) == fz) __atomic_store_n(&u->nz_freeze, fz, __ATOMIC_RELAXED);
                    if (zero) {
                        int rc = ps5_mem_decommit(&u->backing);
                        if (!u->backing.committed) {
                            __atomic_sub_fetch(&backed_units[r->kind], 1, __ATOMIC_RELAXED);
                            if (!u->backing.allocated) reclaimed += PS5_MEM_UNIT;
                        }
                        if (rc) sdk_ok("reclaim zero", uaddr, PS5_MEM_UNIT, rc);
                    }
                }
                unit_unlock(u);
            }
        }
    }
    if (scanned_bytes) *scanned_bytes = scanned;
    return reclaimed;
}

// MKW_PACK: plat_mem_pack and its census. The governor's thread only, but for the summary (the census's thread).
enum { SK_GPU, SK_EARLY, SK_YOUNG, SK_RATIO, SK_RATIO_KNOWN, SK_STORE, SK_OTHER, PK_SKIPS };
static ZSTD_CCtx *pk_cctx;
static uint8_t *pk_copy, *pk_cbuf;
static size_t pk_cbound;
static uint64_t pk_cursor;                        // where the last pass stopped: the next starts there
static uint64_t pk_pass_skip[PK_SKIPS], pk_pass_frozen;   // the pass running
static uint64_t pk_last_skip[PK_SKIPS], pk_last_frozen;   // the last pass's, for the summary
// Since the last summary (exchanged there).
static uint64_t pk_packs, pk_zeros, pk_raw_in, pk_comp_out, pk_pack_ns, pk_passes;

static bool pk_init(void) {
    static int state;   // 1 ready, -1 failed
    if (state) return state > 0;
    state = -1;
    size_t dsz = ZSTD_estimateDCtxSize();
    for (int i = 0; i < PK_DCTX; i++) {
        void *m = malloc(dsz);
        if (!m || !(pk_dctx[i].d = ZSTD_initStaticDCtx(m, dsz))) return false;
        if (!(pk_dctx[i].buf = malloc(PS5_MEM_UNIT))) return false;
    }
    pk_cbound = ZSTD_compressBound(PS5_MEM_UNIT);
    pk_cctx = ZSTD_createCCtx();
    pk_copy = malloc(PS5_MEM_UNIT);
    pk_cbuf = malloc(pk_cbound);
    if (!pk_cctx || !pk_copy || !pk_cbuf) return false;
    // The decompression contexts (~94 KiB each) and the packer's buffers are the store's too.
    __atomic_add_fetch(&pk_store_bytes, PK_DCTX * (dsz + PS5_MEM_UNIT) + PS5_MEM_UNIT + pk_cbound, __ATOMIC_RELAXED);
    state = 1;
    return true;
}

// Under the unit's lock: -1 when the unit can be packed in freeze fz, else why not. Every page read-only and the region
// still in freeze fz, at the copy and again at the release, means nothing wrote the unit in between: a thaw makes the
// pages read-write under this lock before any write, and freezing them again takes a new number (memory.c).
static int pk_check_locked(const Ps5MixedBlock *u, int (*frozen_fn)(uint64_t), uint32_t fz) {
    uint64_t a = u->backing.address;
    if (!u->backing.committed || !u->live_pages || u->pack || (uint32_t)frozen_fn(a) != fz) return SK_OTHER;
    if (prot_watch_has_gpu(a, PS5_MEM_UNIT)) return SK_GPU;
    for (size_t p = 0; p < PS5_MEM_UNIT / PAGE; ++p)
        if (u->pages[p] != PS5_GUEST_READ) return SK_OTHER;
    for (uint64_t off = 0; off < PS5_MEM_UNIT; off += PS5_MEM_PAGE)
        if (prot_watch_is_early(a + off)) return SK_EARLY;
    return -1;
}

static void pk_skip(int why) { pk_pass_skip[why]++; }

// One unit; 1 stops the pass (the store is full).
static int pk_unit(Ps5MixedBlock *u, RangeKind kind, const PlatPackParams *pp, int (*frozen_fn)(uint64_t),
                   uint32_t (*since_fn)(uint64_t), uint32_t now_ms, uint64_t *freed) {
    uint64_t a = u->backing.address;
    // Discard mode (MKW_PACK_TEXFREE_DISCARD): if a dead unit in a verified-free allocator block already carries a
    // PackBlob from an earlier lossless pass, drop that blob so its 1 MiB store slab can empty too.
    if (pp->discard && !__atomic_load_n(&u->backing.committed, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&u->pack, __ATOMIC_RELAXED)) {
        uint32_t fz = (uint32_t)frozen_fn(a);
        if (!fz) return 0;
        if (!pp->discard_ok) {
            uint32_t since = since_fn(a);
            if (!since || (int32_t)(now_ms - since) < (int32_t)pp->cold_ms) return pk_skip(SK_YOUNG), 0;
        }
        PackBlob *old = NULL;
        unit_lock(u);
        if (!u->backing.committed && u->pack && (uint32_t)frozen_fn(a) == fz &&
            !prot_watch_has_gpu(a, PS5_MEM_UNIT) && (!pp->discard_ok || pp->discard_ok(a, pp->discard_ctx))) {
            old = u->pack;
            __atomic_store_n(&u->pack, NULL, __ATOMIC_RELEASE);
            __atomic_store_n(&u->pk_bounces, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&u->pk_fail_freeze, 0, __ATOMIC_RELAXED);
            __atomic_sub_fetch(&packed_units[kind], 1, __ATOMIC_RELAXED);
            __atomic_sub_fetch(&pk_packed_bytes, old->csize, __ATOMIC_RELAXED);
        }
        unit_unlock(u);
        if (old) {
            uint64_t sb = old->bytes;
            pk_drop(old);
            *freed += sb;
            __atomic_add_fetch(&pk_zeros, 1, __ATOMIC_RELAXED);
            __atomic_store_n(&pk_ever, 1, __ATOMIC_RELAXED);
        }
        return 0;
    }
    if (!__atomic_load_n(&u->backing.committed, __ATOMIC_ACQUIRE) || __atomic_load_n(&u->pack, __ATOMIC_RELAXED))
        return 0;
    uint32_t fz = (uint32_t)frozen_fn(a);
    if (!fz) return 0;
    pk_pass_frozen++;
    // Compressed too little in this freeze: the same bytes now (a write thaws, and a new freeze has a new number).
    if (!pp->discard && __atomic_load_n(&u->pk_fail_freeze, __ATOMIC_RELAXED) == fz)
        return pk_skip(SK_RATIO_KNOWN), 0;
    if (prot_watch_has_gpu(a, PS5_MEM_UNIT)) return pk_skip(SK_GPU), 0;
    // Signed: a time made odd (| 1) may be 1 ms ahead of now_ms.
    uint32_t since = since_fn(a), up = __atomic_load_n(&u->pk_unpack_ms, __ATOMIC_RELAXED);
    // MKW_PACK_BACKOFF=2: a unit read back once stays unpacked. Moving the pack's work to other threads or into
    // slices changed nothing (28/11/2026: PACK_SLICE and an unpack-ahead thread, in-race A/Bs), so the lever left is
    // fewer pack and unpack cycles: memory a lap reads again is not cold, whatever its cold time.
    uint32_t bounces = __atomic_load_n(&u->pk_bounces, __ATOMIC_RELAXED);
    if (!pp->discard && pp->backoff == 2 && bounces) return pk_skip(SK_YOUNG), 0;
    if (!(pp->discard && pp->discard_ok)) {
        uint32_t cold = pp->discard ? pp->cold_ms
                        : pp->backoff == 3 && bounces ? 90000u
                                                      : (pp->cold_ms << (pp->backoff == 1 ? bounces : 0));
        if (!pp->discard && pp->backoff == 3 && bounces && pp->cold_ms > cold) cold = pp->cold_ms;
        if (!since || (int32_t)(now_ms - since) < (int32_t)cold || (up && (int32_t)(now_ms - up) < (int32_t)cold))
            return pk_skip(SK_YOUNG), 0;
    }

    PackBlob *b = NULL;
    size_t c = 0;
    int why = -1;
    if (!pp->discard) {
        uint64_t need = sizeof(PackBlob) + pk_cbound + (pp->verify ? PS5_MEM_UNIT : 0);
        if (__atomic_load_n(&pk_store_bytes, __ATOMIC_RELAXED) + need > pp->store_cap) return pk_skip(SK_STORE), 1;

        // The copy under the lock (another thread may release the unit), the compression outside it.
        unit_lock(u);
        why = pk_check_locked(u, frozen_fn, fz);
        if (why < 0) memcpy(pk_copy, (const void *)(uintptr_t)a, PS5_MEM_UNIT);
        unit_unlock(u);
        if (why >= 0) return pk_skip(why), 0;
        const uint64_t *q = (const uint64_t *)pk_copy;
        bool zero = true;
        for (size_t k = 0; k < PS5_MEM_UNIT / sizeof *q && zero; ++k) zero = !q[k];
        if (!zero) {   // all zero: released with no blob, as the zero reclaim does; it commits again zero-filled
            uint64_t t0 = plat_now_ns();
            c = ZSTD_compressCCtx(pk_cctx, pk_cbuf, pk_cbound, pk_copy, PS5_MEM_UNIT, 1);
            __atomic_add_fetch(&pk_pack_ns, plat_now_ns() - t0, __ATOMIC_RELAXED);
            if (ZSTD_isError(c) || c * 100 > (size_t)PS5_MEM_UNIT * PK_MAX_PCT) {
                __atomic_store_n(&u->pk_fail_freeze, fz, __ATOMIC_RELAXED);
                return pk_skip(SK_RATIO), 0;
            }
            uint32_t bslot = 0, rslot = 0;
            b = pks_alloc(sizeof *b + c, &bslot);
            uint8_t *raw = pp->verify && b ? pks_alloc(PS5_MEM_UNIT, &rslot) : NULL;
            if (!b || (pp->verify && !raw)) {
                pks_free(b), pks_free(raw);
                return pk_skip(SK_STORE), 1;
            }
            *b = (PackBlob){.raw = raw, .csize = (uint32_t)c, .bytes = bslot + rslot};
            memcpy(b->data, pk_cbuf, c);
            if (raw) memcpy(raw, pk_copy, PS5_MEM_UNIT);
        }
    }

    unit_lock(u);
    why = pk_check_locked(u, frozen_fn, fz);
    if (why < 0 && pp->discard && pp->discard_ok && !pp->discard_ok(a, pp->discard_ctx)) why = SK_OTHER;
    bool done = false;
    if (why < 0) {
        int rc = ps5_mem_decommit(&u->backing);
        if (!u->backing.committed) {
            done = true;
            __atomic_store_n(&u->pack, b, __ATOMIC_RELEASE);
            if (pp->discard) {
                __atomic_store_n(&u->pk_bounces, 0, __ATOMIC_RELAXED);
                __atomic_store_n(&u->pk_fail_freeze, 0, __ATOMIC_RELAXED);
            }
            __atomic_sub_fetch(&backed_units[kind], 1, __ATOMIC_RELAXED);
            if (b) {
                __atomic_add_fetch(&packed_units[kind], 1, __ATOMIC_RELAXED);
                __atomic_add_fetch(&pk_packed_bytes, c, __ATOMIC_RELAXED);
                __atomic_add_fetch(&pk_store_bytes, b->bytes, __ATOMIC_RELAXED);
            }
        }
        if (rc) sdk_ok("pack release", a, PS5_MEM_UNIT, rc);
    }
    unit_unlock(u);
    if (!done) {
        if (b) pks_free(b->raw), pks_free(b);
        return pk_skip(why >= 0 ? why : SK_OTHER), 0;
    }
    // What the pool got back: the unit less the store's slots for it (with MKW_PACK_VERIFY's copy, nothing).
    *freed += !b ? PS5_MEM_UNIT : b->bytes < PS5_MEM_UNIT ? PS5_MEM_UNIT - b->bytes : 0;
    if (b) {
        __atomic_add_fetch(&pk_packs, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&pk_raw_in, PS5_MEM_UNIT, __ATOMIC_RELAXED);
        __atomic_add_fetch(&pk_comp_out, c, __ATOMIC_RELAXED);
        __atomic_store_n(&pk_ever, 1, __ATOMIC_RELAXED);
    } else __atomic_add_fetch(&pk_zeros, 1, __ATOMIC_RELAXED);
    return 0;
}

// Discard mode (MKW_PACK_TEXFREE_DISCARD) with MKW_DECOMMIT_RUN on: the dead units from chunk[i] on, up to 32 in a
// row below end, released with one unmap (ps5_mem_decommit_run) instead of one per unit (pk_unit). Each unmap costs
// ~42 us on the console (MKW_MAP_PROBE, 28/11/2026), and a texture heap free block is typically many units long.
// Each unit passes pk_unit's discard checks under its lock (frozen in the same freeze for the cold time, every page
// read-only, no GPU or early-read watch) and stays locked until the unmap, in address order as decommit_units does.
// Returns how many units it released (0: fewer than 2 qualified, left to pk_unit).
static uint64_t pk_disc_runs, pk_disc_run_units;
static int pk_discard_run(Ps5MixedBlock *chunk, size_t i, uint64_t a, uint64_t end, RangeKind kind,
                          const PlatPackParams *pp, int (*frozen_fn)(uint64_t), uint32_t (*since_fn)(uint64_t),
                          uint32_t now_ms, uint64_t *freed) {
    enum { RUN = 32 };
    if (!__atomic_load_n(&dc_run_on, __ATOMIC_ACQUIRE)) return 0;
    Ps5MixedBlock *u[RUN];
    Ps5MemBlock *b[RUN];
    int n = 0;
    uint64_t want = pp->target_bytes > *freed ? pp->target_bytes - *freed : 0;
    for (; n < RUN && i + (size_t)n < CHUNK_UNITS && a + PS5_MEM_UNIT <= end && (uint64_t)n * PS5_MEM_UNIT < want;
         a += PS5_MEM_UNIT) {
        Ps5MixedBlock *x = &chunk[i + (size_t)n];
        if (!__atomic_load_n(&x->backing.committed, __ATOMIC_ACQUIRE) || __atomic_load_n(&x->pack, __ATOMIC_RELAXED))
            break;
        uint32_t fz = (uint32_t)frozen_fn(a), since = since_fn(a);
        uint32_t up = __atomic_load_n(&x->pk_unpack_ms, __ATOMIC_RELAXED);
        if (!fz) break;
        if (!pp->discard_ok &&
            (!since || (int32_t)(now_ms - since) < (int32_t)pp->cold_ms ||
             (up && (int32_t)(now_ms - up) < (int32_t)pp->cold_ms)))
            break;
        unit_lock(x);
        if (x->backing.relocated || x->backing.address != a || x->pack || pk_check_locked(x, frozen_fn, fz) >= 0 ||
            (pp->discard_ok && !pp->discard_ok(a, pp->discard_ctx))) {
            unit_unlock(x);
            break;
        }
        u[n] = x, b[n] = &x->backing, n++;
    }
    int result = n >= 2 ? ps5_mem_decommit_run(b, n) : PS5_MEM_BAD_REQUEST;
    if (result == PS5_MEM_BAD_REQUEST || (result && b[0]->committed)) {   // nothing changed: unit by unit instead
        for (int k = 0; k < n; k++) unit_unlock(u[k]);
        return 0;
    }
    // As pk_unit's discard release: no blob, so the next access commits the unit again zero-filled.
    for (int k = 0; k < n; k++) {
        Ps5MixedBlock *x = u[k];
        __atomic_store_n(&x->pk_bounces, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&x->pk_fail_freeze, 0, __ATOMIC_RELAXED);
        __atomic_sub_fetch(&backed_units[kind], 1, __ATOMIC_RELAXED);
        unit_unlock(x);
    }
    if (result) sdk_ok("pack release run", b[0]->address, (uint64_t)n * PS5_MEM_UNIT, result);
    *freed += (uint64_t)n * PS5_MEM_UNIT;
    __atomic_add_fetch(&pk_zeros, (uint64_t)n, __ATOMIC_RELAXED);
    __atomic_add_fetch(&pk_disc_runs, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&pk_disc_run_units, (uint64_t)n, __ATOMIC_RELAXED);
    return n;
}

// The units of HEAP and ALIAS ranges at [lo, hi), in address order; 1 when the pass stops (target, time or store),
// with pk_cursor where the next starts.
static int pk_walk(uint64_t lo, uint64_t hi, const PlatPackParams *pp, int (*frozen_fn)(uint64_t),
                   uint32_t (*since_fn)(uint64_t), uint64_t deadline, uint64_t *freed) {
    uint32_t now_ms = (uint32_t)plat_now_ms();
    unsigned n = 0;
    for (VmRange *r = __atomic_load_n(&ranges, __ATOMIC_ACQUIRE); r; r = __atomic_load_n(&r->next, __ATOMIC_ACQUIRE)) {
        if (r->base >= hi) break;
        if (r->end <= lo || r->host || !r->chunks || (r->kind != RANGE_HEAP && r->kind != RANGE_ALIAS)) continue;
        for (size_t c = 0; c < r->chunk_count; ++c) {
            uint64_t cbase = r->base + ((uint64_t)c << CHUNK_SHIFT);
            if (cbase >= hi) return 0;
            if (cbase + CHUNK_SIZE <= lo) continue;
            Ps5MixedBlock *chunk = __atomic_load_n(&r->chunks[c], __ATOMIC_ACQUIRE);
            if (!chunk) continue;
            for (size_t i = 0; i < CHUNK_UNITS; ++i) {
                Ps5MixedBlock *u = &chunk[i];
                uint64_t a = cbase + (uint64_t)i * PS5_MEM_UNIT;
                if (a < lo) continue;
                if (a >= hi || a >= r->end) break;
                if (*freed < pp->target_bytes && pp->discard) {
                    int took = pk_discard_run(chunk, i, a, hi < r->end ? hi : r->end, r->kind, pp, frozen_fn, since_fn,
                                              now_ms, freed);
                    if (took > 0) {
                        i += (size_t)took - 1;
                        n += (unsigned)took;
                        continue;
                    }
                }
                if (*freed >= pp->target_bytes || (!(++n & 63) && plat_now_ns() > deadline) ||
                    pk_unit(u, r->kind, pp, frozen_fn, since_fn, now_ms, freed)) {
                    pk_cursor = a + PS5_MEM_UNIT;
                    return 1;
                }
            }
        }
    }
    return 0;
}

uint64_t plat_mem_pack(const PlatPackParams *pp) {
    plat_mem_pack_collect();
    int (*frozen_fn)(uint64_t) = __atomic_load_n(&g_frozen_hook, __ATOMIC_ACQUIRE);
    uint32_t (*since_fn)(uint64_t) = __atomic_load_n(&g_frozen_ms_hook, __ATOMIC_ACQUIRE);
    if (!pp || !pp->target_bytes || !frozen_fn || !since_fn || !pk_init()) return 0;
    memset(pk_pass_skip, 0, sizeof pk_pass_skip);
    pk_pass_frozen = 0;
    uint64_t freed = 0, t0 = plat_now_ns(), deadline = pp->budget_us ? t0 + pp->budget_us * 1000ull : UINT64_MAX;
    // The store is direct memory (pks_alloc), so no floor of flexible memory holds the pass back any more.
    uint64_t start = pk_cursor;
    if (!pk_walk(start, UINT64_MAX, pp, frozen_fn, since_fn, deadline, &freed) &&
        !pk_walk(0, start, pp, frozen_fn, since_fn, deadline, &freed))
        pk_cursor = 0;
    for (int i = 0; i < PK_SKIPS; i++) __atomic_store_n(&pk_last_skip[i], pk_pass_skip[i], __ATOMIC_RELAXED);
    __atomic_store_n(&pk_last_frozen, pk_pass_frozen, __ATOMIC_RELAXED);
    __atomic_add_fetch(&pk_passes, 1, __ATOMIC_RELAXED);
    return freed;
}

// MKW_PACK_TEXFREE (vk_mem_upload.c pack_step): one pass over [lo, hi) only, the main pass's cursor left where it is.
// The caller freezes the regions first; the units' own checks (frozen, GPU, early-read, ratio, store) hold as in
// plat_mem_pack.
uint64_t plat_mem_pack_range(uint64_t lo, uint64_t hi, const PlatPackParams *pp) {
    int (*frozen_fn)(uint64_t) = __atomic_load_n(&g_frozen_hook, __ATOMIC_ACQUIRE);
    uint32_t (*since_fn)(uint64_t) = __atomic_load_n(&g_frozen_ms_hook, __ATOMIC_ACQUIRE);
    if (!pp || !pp->target_bytes || lo >= hi || !frozen_fn || !since_fn || !pk_init()) return 0;
    uint64_t freed = 0, cursor = pk_cursor;
    uint64_t deadline = pp->budget_us ? plat_now_ns() + pp->budget_us * 1000ull : UINT64_MAX;
    pk_walk(lo, hi, pp, frozen_fn, since_fn, deadline, &freed);
    pk_cursor = cursor;
    return freed;
}

void plat_mem_pack_collect(void) {
    for (PackBlob *b = __atomic_exchange_n(&pk_free, NULL, __ATOMIC_ACQUIRE), *next; b; b = next) {
        next = b->next;
        __atomic_sub_fetch(&pk_store_bytes, b->bytes, __ATOMIC_RELAXED);
        pks_free(b->raw);
        pks_free(b);
    }
}

static void pk_backed_note(char *out, size_t cap) {
    if (!cap) return;
    out[0] = 0;
    if (!__atomic_load_n(&pk_ever, __ATOMIC_RELAXED)) return;
    size_t units = 0, flex = 0;
    for (int i = 0; i < 3; i++) units += __atomic_load_n(&packed_units[i], __ATOMIC_RELAXED);
    int frc = sceKernelAvailableFlexibleMemorySize(&flex);
    snprintf(out, cap,
             ", packed %zu MiB in %.1f MiB (store %.1f MiB in %llu direct-memory slabs of 1 MiB; flex free %zu MiB)",
             (units * PS5_MEM_UNIT) >> 20, __atomic_load_n(&pk_packed_bytes, __ATOMIC_RELAXED) / 1048576.0,
             __atomic_load_n(&pk_store_bytes, __ATOMIC_RELAXED) / 1048576.0,
             (unsigned long long)__atomic_load_n(&pks_slabs, __ATOMIC_RELAXED), frc == 0 ? flex >> 20 : 0);
}

void plat_mem_pack_summary(char *out, size_t cap) {
    if (!cap) return;
    out[0] = 0;
    if (!__atomic_load_n(&pk_ever, __ATOMIC_RELAXED) && !__atomic_load_n(&pk_passes, __ATOMIC_RELAXED)) return;
#define X(v) __atomic_exchange_n(&(v), 0, __ATOMIC_RELAXED)
#define L(v) (unsigned long long)__atomic_load_n(&(v), __ATOMIC_RELAXED)
    uint64_t packs = X(pk_packs), zeros = X(pk_zeros), raw = X(pk_raw_in), comp = X(pk_comp_out), pns = X(pk_pack_ns);
    uint64_t passes = X(pk_passes), un = X(pk_unpacks), uns = X(pk_unpack_ns), umax = X(pk_unpack_max_ns);
    uint64_t uc[PLAT_BACK_N];
    for (int i = 0; i < PLAT_BACK_N; i++) uc[i] = X(pk_unpack_cause[i]);
    uint64_t vchk = X(pk_verify_checked), vbad = X(pk_verify_bad), vaddr = X(pk_verify_addr), fbad = L(pk_fill_bad);
    size_t units = 0;
    for (int i = 0; i < 3; i++) units += __atomic_load_n(&packed_units[i], __ATOMIC_RELAXED);
    uint64_t pb = __atomic_load_n(&pk_packed_bytes, __ATOMIC_RELAXED);
    int o = snprintf(out, cap,
                     "%zu units, %.1f MiB in %.1f MiB (%.2f); since the last: %llu passes, %llu packed (%.1f -> %.1f MiB, "
                     "%.0f us each), %llu zero released (%llu of them in %llu one-unmap runs), %llu dropped for an overwrite, %llu unpacked (mean %.0f us, max %.0f us; write fault %llu, read "
                     "fault %llu, runtime read %llu, import %llu, commit %llu); last pass: %llu frozen units, skipped gpu "
                     "%llu, early %llu, young %llu, ratio %llu (+%llu known), store %llu, other %llu; verify %llu checked, "
                     "%llu differed (first %#llx); %llu failed to decompress; unpacked by:",
                     units, (units * (double)PS5_MEM_UNIT) / 1048576.0, pb / 1048576.0,
                     units ? pb / (units * (double)PS5_MEM_UNIT) : 0.0, (unsigned long long)passes,
                     (unsigned long long)packs, raw / 1048576.0, comp / 1048576.0, packs ? pns / 1e3 / packs : 0.0,
                     (unsigned long long)zeros, (unsigned long long)X(pk_disc_run_units),
                     (unsigned long long)X(pk_disc_runs), (unsigned long long)X(pk_overwritten), (unsigned long long)un,
                     un ? uns / 1e3 / un : 0.0, umax / 1e3,
                     (unsigned long long)uc[PLAT_BACK_WRITE_FAULT], (unsigned long long)uc[PLAT_BACK_READ_FAULT],
                     (unsigned long long)uc[PLAT_BACK_RT_READ], (unsigned long long)uc[PLAT_BACK_IMPORT],
                     (unsigned long long)uc[PLAT_BACK_COMMIT], L(pk_last_frozen), L(pk_last_skip[SK_GPU]),
                     L(pk_last_skip[SK_EARLY]), L(pk_last_skip[SK_YOUNG]), L(pk_last_skip[SK_RATIO]),
                     L(pk_last_skip[SK_RATIO_KNOWN]), L(pk_last_skip[SK_STORE]), L(pk_last_skip[SK_OTHER]),
                     (unsigned long long)vchk, (unsigned long long)vbad, (unsigned long long)vaddr,
                     (unsigned long long)fbad);
    for (int i = 0; i < PK_THREADS && o > 0 && (size_t)o < cap; i++) {
        if (!__atomic_load_n(&pk_thr[i].tid, __ATOMIC_ACQUIRE)) break;
        uint64_t n = X(pk_thr[i].n);
        if (n) o += snprintf(out + o, cap - (size_t)o, " %s %llu", pk_thr[i].name, (unsigned long long)n);
    }
#undef X
#undef L
}

// ---- MKW_COLD_CENSUS: how much of the game's memory sits unwritten, by 64 KiB unit (count only, nothing changes)
// MKW_PACK packs only units of a frozen 2 MiB region (mem_frozen), and freeze candidates come only from the regions the
// replay checks for live textures and buffers (vk_mem_gen.c snap_regions): in four 1.8.0 Grand Prix runs (24/11/2026)
// it never found a frozen unit, while ~1.2 GiB of one pool is earlier courses' data (memgrow2, 16/11/2026). This
// measures what a unit-level cold tracker could pack before one is written: each committed unit of the heap and alias
// ranges is hashed in turn on the governor's thread (no page protection, so neither the game nor the write watch sees
// it), and a unit whose hash did not change for N seconds counts as cold for N. A sample of the cold ones is compressed
// as plat_mem_pack would (ZSTD level 1, PK_MAX_PCT) to estimate what packing them would give back. Reads are not seen:
// a cold unit the game still reads would unpack on its first read.
// Cap to 4 regions/tick with a 4 ms pause after each freeze: freezing 32 x 2 MiB back-to-back emitted 40-50 ms of
// prot_change TLB shootdowns in one race frame (ko-sw3-cr f6553..f32288), while 4 paced freezes keep per-frame
// prot_change <= 2 ms and still freeze ~16-32 MiB/s across a Knockout Tour.
enum { CC_BUCKETS = 5, CC_SAMPLE_EVERY = 16, CC_FEED_PER_STEP = 4 };   // regions frozen a tick at most
static const uint32_t cc_bucket_s[CC_BUCKETS] = {0, 30, 60, 120, 300};   // age at least this many seconds
static uint64_t cc_cursor;
static uint64_t cc_cycle_t0;
static uint64_t cc_units[3][CC_BUCKETS], cc_new[3], cc_zero[3], cc_skip[3], cc_packed[3];
static uint64_t cc_s_units, cc_s_raw, cc_s_comp, cc_s_fit, cc_ns, cc_cycles;

static uint64_t cc_hash(const uint64_t *q) {   // four independent lanes: ~1 byte a cycle less than a serial chain
    uint64_t a = 0x9e3779b97f4a7c15ull, b = 0xc2b2ae3d27d4eb4full, c = 0x165667b19e3779f9ull, d = 0x27d4eb2f165667c5ull;
    for (size_t k = 0; k < PS5_MEM_UNIT / sizeof *q; k += 4) {
        a = (a ^ q[k]) * 0x100000001b3ull, b = (b ^ q[k + 1]) * 0x100000001b3ull;
        c = (c ^ q[k + 2]) * 0x100000001b3ull, d = (d ^ q[k + 3]) * 0x100000001b3ull;
    }
    return a ^ (b >> 1) ^ (c << 3) ^ (d >> 5);
}

// One unit, its lock held: 1 when it was read (*h its hash, *zero), 0 when it cannot be read without a fault or a thaw.
static int cc_read_locked(Ps5MixedBlock *u, uint64_t a, uint64_t *h, bool *zero, bool sample) {
    if (!u->backing.committed || !u->live_pages || prot_watch_has_gpu(a, PS5_MEM_UNIT)) return 0;
    for (size_t p = 0; p < PS5_MEM_UNIT / PAGE; ++p)
        if (u->pages[p] < PS5_GUEST_READ || prot_watch_is_early(a + p * PAGE)) return 0;
    const uint64_t *q = (const uint64_t *)(uintptr_t)u->backing.address;
    *zero = true;
    for (size_t k = 0; k < PS5_MEM_UNIT / sizeof *q && *zero; ++k) *zero = !q[k];
    *h = *zero ? 0 : cc_hash(q);
    if (sample && !*zero) memcpy(pk_copy, q, PS5_MEM_UNIT);
    return 1;
}

// What cc_unit found: the cold feed freezes a 2 MiB region only when none of its units is CC_HOT or CC_SKIP.
enum { CC_NONE, CC_PACKED, CC_SKIP, CC_ZERO, CC_HOT, CC_COLD };

// One unit; cold for the feed when unchanged for at least freeze_s seconds. want_sample: run ZSTD ratio sampling
// for MKW_COLD_CENSUS diagnostics (skipped when only feeding MKW_PACK, avoiding extra CPU/L3 work mid-race).
static int cc_unit(Ps5MixedBlock *u, RangeKind kind, uint64_t a, uint32_t now_ms, uint32_t freeze_s, bool want_sample) {
    if (__atomic_load_n(&u->pack, __ATOMIC_ACQUIRE)) return cc_packed[kind]++, CC_PACKED;
    if (!__atomic_load_n(&u->backing.committed, __ATOMIC_ACQUIRE)) return CC_NONE;
    int32_t d = u->cc_changed_ms ? (int32_t)(now_ms - u->cc_changed_ms) : 0;   // signed: a stored | 1 can be 1 ms ahead
    uint32_t age_s = d > 0 ? (uint32_t)d / 1000u : 0;
    bool sample = want_sample && u->cc_changed_ms && age_s >= cc_bucket_s[1] && !((a / PS5_MEM_UNIT) % CC_SAMPLE_EVERY);
    uint64_t h = 0;
    bool zero = false;
    unit_lock(u);
    int ok = cc_read_locked(u, a, &h, &zero, sample);
    unit_unlock(u);
    if (!ok) return cc_skip[kind]++, CC_SKIP;
    if (zero) return cc_zero[kind]++, CC_ZERO;
    uint32_t h32 = (uint32_t)(h ^ h >> 32) | 1;
    if (!u->cc_changed_ms || u->cc_hash != h32) {   // first sight, or written since the last
        if (!u->cc_changed_ms) cc_new[kind]++;
        else cc_units[kind][0]++;
        u->cc_hash = h32, u->cc_changed_ms = now_ms | 1;
        return CC_HOT;
    }
    int b = CC_BUCKETS - 1;
    while (b > 0 && age_s < cc_bucket_s[b]) b--;
    cc_units[kind][b]++;
    if (sample) {
        size_t c = ZSTD_compressCCtx(pk_cctx, pk_cbuf, pk_cbound, pk_copy, PS5_MEM_UNIT, 1);
        if (!ZSTD_isError(c)) {
            cc_s_units++, cc_s_raw += PS5_MEM_UNIT, cc_s_comp += c;
            if (c * 100 <= (size_t)PS5_MEM_UNIT * PK_MAX_PCT) cc_s_fit++;
        }
    }
    return age_s >= freeze_s ? CC_COLD : CC_HOT;
}

// The cold feed (MKW_PACK): the 2 MiB region the walk is in, judged once the walk leaves it.
static uint64_t cc_reg = UINT64_MAX;
static int cc_reg_cold, cc_reg_bad;
static uint64_t cc_feed_frozen, cc_feed_refused, cc_feed_capped;

static uint64_t cc_region_end(int (*freeze_fn)(uint64_t), unsigned *budget) {
    uint64_t slept = 0;
    if (cc_reg != UINT64_MAX && freeze_fn && cc_reg_cold && !cc_reg_bad) {
        int (*frozen_fn)(uint64_t) = __atomic_load_n(&g_frozen_hook, __ATOMIC_ACQUIRE);
        int already = frozen_fn && frozen_fn(cc_reg);
        if (!already && !*budget) cc_feed_capped++;   // the next walk offers it again
        else if (!already) {
            (*budget)--;
            if (freeze_fn(cc_reg)) {
                cc_feed_frozen++;
                if (*budget) {   // space consecutive 2 MiB TLB shootdowns across frames
                    uint64_t s0 = plat_now_ns();
                    plat_sleep_ns(4000000);
                    slept = plat_now_ns() - s0;
                }
            } else cc_feed_refused++;
        }
    }
    cc_reg = UINT64_MAX, cc_reg_cold = cc_reg_bad = 0;
    return slept;
}

static void cc_summary(char *out, size_t cap, uint64_t cycle_ns) {
    const double M = (double)PS5_MEM_UNIT / 1048576.0;
    uint64_t cold[CC_BUCKETS] = {0}, all = 0;
    for (int k = 1; k < 3; k++)
        for (int b = 0; b < CC_BUCKETS; b++) cold[b] += cc_units[k][b], all += cc_units[k][b];
    // MiB unchanged for at least 30 s; what packing those would free at the sample's ratio, units that fit counted only
    double c30 = 0;
    for (int b = 1; b < CC_BUCKETS; b++) c30 += (double)cold[b] * M;
    double fit = cc_s_units ? (double)cc_s_fit / (double)cc_s_units : 0.0;
    double ratio = cc_s_raw ? (double)cc_s_comp / (double)cc_s_raw : 0.0;
    uint64_t heap30 = 0, alias30 = 0;
    for (int b = 1; b < CC_BUCKETS; b++) heap30 += cc_units[RANGE_HEAP][b], alias30 += cc_units[RANGE_ALIAS][b];
    snprintf(out, cap,
             "cycle %llu in %.1f s (%.1f ms of hashing); heap+alias units by time unchanged: <30 s %.1f MiB, "
             "30-60 s %.1f, 60-120 s %.1f, 120-300 s %.1f, >=300 s %.1f MiB (heap %.1f / alias %.1f MiB >=30 s); "
             "new %.1f, all zero %.1f, unreadable %.1f, packed %.1f MiB; cold sample %llu units: %.0f%% compress to "
             "<=%d%%, ratio %.2f -> packing the >=30 s ones would free ~%.1f MiB; cold feed: %llu regions frozen, %llu "
             "refused, %llu left for the next walk",
             (unsigned long long)cc_cycles, cycle_ns / 1e9, cc_ns / 1e6, cold[0] * M, cold[1] * M, cold[2] * M,
             cold[3] * M, cold[4] * M, heap30 * M, alias30 * M, (cc_new[1] + cc_new[2]) * M,
             (cc_zero[1] + cc_zero[2]) * M, (cc_skip[1] + cc_skip[2]) * M, (cc_packed[1] + cc_packed[2]) * M,
             (unsigned long long)cc_s_units, fit * 100.0, PK_MAX_PCT, ratio, c30 * fit * (1.0 - ratio),
             (unsigned long long)cc_feed_frozen, (unsigned long long)cc_feed_refused,
             (unsigned long long)cc_feed_capped);
    cc_feed_frozen = cc_feed_refused = cc_feed_capped = 0;
    (void)all;
    memset(cc_units, 0, sizeof cc_units), memset(cc_new, 0, sizeof cc_new), memset(cc_zero, 0, sizeof cc_zero);
    memset(cc_skip, 0, sizeof cc_skip), memset(cc_packed, 0, sizeof cc_packed);
    cc_s_units = cc_s_raw = cc_s_comp = cc_s_fit = cc_ns = 0;
}

int plat_mem_cold_census_step(uint32_t budget_us, uint32_t freeze_s, int (*freeze_fn)(uint64_t), char *out,
                              size_t cap) {
    if (!pk_init()) return 0;
    uint64_t t0 = plat_now_ns(), deadline = t0 + (uint64_t)budget_us * 1000ull, slept_ns = 0;
    if (!cc_cycle_t0) cc_cycle_t0 = t0;
    uint32_t now_ms = (uint32_t)plat_now_ms();
    unsigned n = 0, feed = CC_FEED_PER_STEP;
    int done = 1;   // the walk reached the end: a cycle is complete
    for (VmRange *r = __atomic_load_n(&ranges, __ATOMIC_ACQUIRE); r && done;
         r = __atomic_load_n(&r->next, __ATOMIC_ACQUIRE)) {
        if (r->end <= cc_cursor || r->host || !r->chunks || (r->kind != RANGE_HEAP && r->kind != RANGE_ALIAS)) continue;
        for (size_t c = 0; c < r->chunk_count && done; ++c) {
            uint64_t cbase = r->base + ((uint64_t)c << CHUNK_SHIFT);
            if (cbase + CHUNK_SIZE <= cc_cursor) continue;
            Ps5MixedBlock *chunk = __atomic_load_n(&r->chunks[c], __ATOMIC_ACQUIRE);
            if (!chunk) continue;
            for (size_t i = 0; i < CHUNK_UNITS; ++i) {
                uint64_t a = cbase + (uint64_t)i * PS5_MEM_UNIT;
                if (a < cc_cursor) continue;
                if (a >= r->end) break;
                if (!(++n & 15) && plat_now_ns() > deadline) { cc_cursor = a, done = 0; break; }
                if (a >> 21 != cc_reg >> 21) {
                    uint64_t s = cc_region_end(freeze_fn, &feed);
                    slept_ns += s, deadline += s;
                    cc_reg = a & ~((1ull << 21) - 1);
                }
                int k = cc_unit(&chunk[i], r->kind, a, now_ms, freeze_s, out != NULL && cap > 0);
                if (k == CC_COLD) cc_reg_cold++;
                else if (k == CC_HOT || k == CC_SKIP) cc_reg_bad = 1;
            }
        }
    }
    uint64_t elapsed = plat_now_ns() - t0;
    cc_ns += elapsed > slept_ns ? elapsed - slept_ns : 0;
    if (!done) return 0;
    (void)cc_region_end(freeze_fn, &feed);
    uint64_t now = plat_now_ns();
    cc_cycles++;
    if (out && cap) cc_summary(out, cap, now - cc_cycle_t0);
    else {
        cc_feed_frozen = cc_feed_refused = cc_feed_capped = 0;
        memset(cc_units, 0, sizeof cc_units), memset(cc_new, 0, sizeof cc_new), memset(cc_zero, 0, sizeof cc_zero);
        memset(cc_skip, 0, sizeof cc_skip), memset(cc_packed, 0, sizeof cc_packed);
        cc_s_units = cc_s_raw = cc_s_comp = cc_s_fit = cc_ns = 0;
    }
    cc_cursor = 0, cc_cycle_t0 = now;
    return out && cap ? 1 : 0;
}

uint64_t plat_mem_backed_bytes(uint64_t addr, uint64_t size) {
    if (!size || size > UINT64_MAX - addr) return 0;
    uint64_t end = addr + size;
    uint64_t at = addr & ~(uint64_t)(PS5_MEM_UNIT - 1);
    uint64_t total = 0;
    while (at < end) {
        VmRange *r = find_range_lockfree(at);
        if (!r || r->host) {
            if (r && r->end > at) {
                at = (r->end + PS5_MEM_UNIT - 1) & ~(uint64_t)(PS5_MEM_UNIT - 1);
                continue;
            }
            at += PS5_MEM_UNIT;
            continue;
        }
        Ps5MixedBlock *u = find_unit_lockfree(r, at);
        if (u) {
            if (__atomic_load_n(&u->backing.committed, __ATOMIC_RELAXED)) {
                uint64_t lo = at > addr ? at : addr;
                uint64_t hi = (at + PS5_MEM_UNIT) < end ? (at + PS5_MEM_UNIT) : end;
                if (hi > lo) total += hi - lo;
            }
            at += PS5_MEM_UNIT;
        } else {
            uint64_t next_chunk = r->base + (((at - r->base) >> CHUNK_SHIFT) + 1) * (uint64_t)CHUNK_SIZE;
            at = next_chunk < r->end ? next_chunk : r->end;
        }
    }
    return total;
}

uint64_t plat_mem_release_backing(uint64_t addr, uint64_t size, PlatBackingDiscarded discarded) {
    if (!size || size > UINT64_MAX - addr || addr > UINT64_MAX - (PS5_MEM_UNIT - 1)) return 0;
    uint64_t freed = 0;
    uint64_t lo = (addr + PS5_MEM_UNIT - 1) & ~(uint64_t)(PS5_MEM_UNIT - 1);
    uint64_t hi = (addr + size) & ~(uint64_t)(PS5_MEM_UNIT - 1);
    for (uint64_t at = lo; at < hi;) {
        VmRange *r = find_range_lockfree(at);
        if (!r || r->host) {
            if (r && r->end > at) {
                at = (r->end + PS5_MEM_UNIT - 1) & ~(uint64_t)(PS5_MEM_UNIT - 1);
                continue;
            }
            at += PS5_MEM_UNIT;
            continue;
        }
        Ps5MixedBlock *u = find_unit_lockfree(r, at);
        if (!u) {
            uint64_t next_chunk = r->base + (((at - r->base) >> CHUNK_SHIFT) + 1) * (uint64_t)CHUNK_SIZE;
            at = next_chunk < r->end ? next_chunk : r->end;
            continue;
        }
        int unmapped = 0;
        unit_lock(u);
        if (u->backing.reserved && u->backing.committed && u->live_pages &&
            !prot_watch_has_gpu(u->backing.address, PS5_MEM_UNIT)) {
            bool early = false;
            for (uint64_t p = u->backing.address; p < u->backing.address + PS5_MEM_UNIT; p += PS5_MEM_PAGE) {
                if (prot_watch_is_early(p)) { early = true; break; }
            }
            if (!early) {
                int result = ps5_mem_decommit(&u->backing);
                unmapped = !u->backing.committed;
                if (unmapped) {
                    __atomic_sub_fetch(&backed_units[r->kind], 1, __ATOMIC_RELAXED);
                    if (!u->backing.allocated) freed += PS5_MEM_UNIT;
                }
                if (result) sdk_ok("release backing", at, PS5_MEM_UNIT, result);
            }
        }
        unit_unlock(u);
        if (unmapped && discarded && !discarded(at, at + PS5_MEM_UNIT)) break;
        at += PS5_MEM_UNIT;
    }
    return freed;
}

// MKW_POOL_RELEASE (vk_memory.c): a finalized pool's whole units that hold only zeros. ps5_mem_commit zero-fills a unit
// it commits again (ps5_memory.c), so the game reads what it left there. Task 32: releasing every unit of a finalized
// pool discarded the character cards' bytes, which MKW keeps after the finalize and samples again (magenta bands).
uint64_t plat_mem_release_zero_backing(uint64_t addr, uint64_t size) {
    if (!size || size > UINT64_MAX - addr || addr > UINT64_MAX - (PS5_MEM_UNIT - 1)) return 0;
    uint64_t freed = 0;
    uint64_t lo = (addr + PS5_MEM_UNIT - 1) & ~(uint64_t)(PS5_MEM_UNIT - 1);
    uint64_t hi = (addr + size) & ~(uint64_t)(PS5_MEM_UNIT - 1);
    for (uint64_t at = lo; at < hi; at += PS5_MEM_UNIT) {
        VmRange *r = find_range_lockfree(at);
        if (!r || r->host) continue;
        Ps5MixedBlock *u = find_unit_lockfree(r, at);
        if (!u || !__atomic_load_n(&u->backing.committed, __ATOMIC_ACQUIRE)) continue;
        unit_lock(u);
        bool ok = u->backing.reserved && u->backing.committed && u->live_pages &&
                  !prot_watch_has_gpu(u->backing.address, PS5_MEM_UNIT);
        for (size_t p = 0; ok && p < PS5_MEM_UNIT / PAGE; ++p)   // readable and not early-watched: the scan reads it
            ok = u->pages[p] >= PS5_GUEST_READ && !prot_watch_is_early(u->backing.address + p * PAGE);
        const uint64_t *q = (const uint64_t *)(uintptr_t)u->backing.address;
        for (size_t k = 0; ok && k < PS5_MEM_UNIT / sizeof(uint64_t); ++k) ok = !q[k];
        if (ok) {
            int result = ps5_mem_decommit(&u->backing);
            if (!u->backing.committed) {
                __atomic_sub_fetch(&backed_units[r->kind], 1, __ATOMIC_RELAXED);
                if (!u->backing.allocated) freed += PS5_MEM_UNIT;
            }
            if (result) sdk_ok("release zero backing", at, PS5_MEM_UNIT, result);
        }
        unit_unlock(u);
    }
    return freed;
}

void plat_mem_back_causes(uint64_t out[PLAT_BACK_N]) {
    for (int i = 0; i < PLAT_BACK_N; i++)
        out[i] = (uint64_t)__atomic_load_n(&backed_by_cause[i], __ATOMIC_RELAXED) * PS5_MEM_UNIT;
}

void plat_mem_fault_hook(int (*fn)(uint64_t addr)) {
    fault_install();
    __atomic_store_n(&g_fault_hook, fn, __ATOMIC_RELEASE);
}
void plat_mem_watch_hook(int (*fn)(uint64_t addr, uint64_t rip)) {
    fault_install();
    __atomic_store_n(&g_watch_hook, fn, __ATOMIC_RELEASE);
}
void plat_crash_hook(void (*fn)(const PlatCrash *c)) {
    fault_install();
    __atomic_store_n(&g_crash_hook, fn, __ATOMIC_RELEASE);
}

static bool unmap(uint64_t address, uint64_t end) {
    return address == end || sdk_ok("shutdown unmap", address, end - address,
                                    sceKernelMunmap((void *)(uintptr_t)address, end - address));
}

static bool release_ranges(VmRange *range) {
    bool ok = true;
    while (range) {
        VmRange *next = range->next;
        uint64_t at = range->base;
        if (!range->host && range->chunks) {
            for (size_t c = 0; c < range->chunk_count; ++c) {
                Ps5MixedBlock *chunk = range->chunks[c];
                if (!chunk) continue;
                for (size_t i = 0; i < CHUNK_UNITS; ++i) {
                    Ps5MemBlock *unit = &chunk[i].backing;
                    uint64_t address = unit->address;
                    if (!unit->reserved && !unit->committed && !address) break;
                    if (unit->committed) __atomic_sub_fetch(&backed_units[range->kind], 1, __ATOMIC_RELAXED);
                    ok &= unmap(at, address);
                    // A slot lost on decommit has reserved=false. Release only its
                    // remaining physical or relocated ownership, never the hole.
                    ok &= sdk_ok("shutdown unit", address, PS5_MEM_UNIT, ps5_mem_release(unit));
                    at = address + PS5_MEM_UNIT;
                }
                free(chunk);
            }
            free((void *)range->chunks);
        }
        ok &= unmap(at, range->end);
        free(range);
        range = next;
    }
    return ok;
}

bool ps5_guest_memory_shutdown(void) {
    pthread_mutex_lock(&vm_lock);
    if (stopped) {
        pthread_mutex_unlock(&vm_lock);
        return false;
    }
    stopped = true;
    bool ok = release_ranges(ranges);
    ok &= release_ranges(cleanup_pending);
    ranges = cleanup_pending = NULL;
    prot_watch_shutdown();
    pthread_mutex_unlock(&vm_lock);
    return ok;
}
