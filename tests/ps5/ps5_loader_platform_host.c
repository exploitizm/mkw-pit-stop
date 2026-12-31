// Linux memory mappings model the SDK's 16 KiB protection and 64 KiB backing.
#define _GNU_SOURCE   // (dladdr)
#include <assert.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <ps5platform/kernel.h>

#include "guest_layout.h"
#include "platform.h"
#include "ps5_guest_memory.h"
#include "ps5_memory.h"
#include "prot_watch.h"
#include "memory_int.h"
#include "host.h"

enum { UNIT = PS5_KERNEL_DIRECT_ALIGNMENT, PAGE = 0x1000, ERROR = -41 };
uintptr_t plat_exe_base(void) { return 0; }

static const uint64_t sample = RT_ALIAS_BASE + (1ull << 30);
static const uint64_t unexpected = 176ull << 30;
static const uint64_t hint = 175ull << 30;
static bool units[16];
static unsigned allocations;
static bool lose_slot, foreign, pending;

static void *reserve_at(uint64_t address, size_t bytes, int protection) {
    void *p = mmap((void *)(uintptr_t)address, bytes, protection, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(p == (void *)(uintptr_t)address);
    return p;
}

static uintptr_t windows[8][2];   // the system-chosen reservations: a unit is filled there, so it may be stale first
static int nwindows;
static bool in_window(uintptr_t a) {
    for (int i = 0; i < nwindows; i++)
        if (a >= windows[i][0] && a < windows[i][1]) return true;
    return false;
}

int32_t sceKernelReserveVirtualRange(void **address, size_t bytes, int flags, size_t alignment) {
    uint64_t at = (uintptr_t)*address;
    assert(!flags && alignment == UNIT && !(at % UNIT) && !(bytes % UNIT));
    if (!at) {   // the system's choice (the zero pool's and the fill's windows), aligned as asked
        uint8_t *q = mmap(NULL, bytes + UNIT, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        assert(q != MAP_FAILED);
        uint8_t *a = (uint8_t *)(((uintptr_t)q + UNIT - 1) & ~(uintptr_t)(UNIT - 1));
        if (a > q) munmap(q, (size_t)(a - q));
        munmap(a + bytes, (size_t)(q + bytes + UNIT - (a + bytes)));
        *address = a;
        if (nwindows < 8) windows[nwindows][0] = (uintptr_t)a, windows[nwindows++][1] = (uintptr_t)a + bytes;
        return 0;
    }
    for (int i = 0; i < nwindows; i++)   // a window reserved again in place
        if (at == windows[i][0]) {
            *address = reserve_at(at, bytes, PROT_NONE);
            return 0;
        }
    if (at == hint) {
        *address = reserve_at(unexpected, bytes, PROT_NONE);
        pending = true;
        return 0;
    }
    if (at == sample && lose_slot) {
        foreign = true;
        *(volatile unsigned char *)reserve_at(at, bytes, PROT_READ | PROT_WRITE) = 0x6d;
        return ERROR;
    }
    *address = reserve_at(at, bytes, PROT_NONE);
    return 0;
}

int64_t sceKernelGetDirectMemorySize(void) { return sizeof units * UNIT; }

int32_t sceKernelAvailableDirectMemorySize(int64_t lo, int64_t hi, size_t align, int64_t *phys, size_t *avail) {
    (void)align;   // as the console seems to: the largest free run of the range
    size_t first = (size_t)lo / UNIT, last = (uint64_t)hi / UNIT < sizeof units ? (size_t)((uint64_t)hi / UNIT) : sizeof units;
    size_t best = 0, best_at = 0, run = 0;
    for (size_t i = first; i < last; ++i) {
        run = units[i] ? 0 : run + 1;
        if (run > best) best = run, best_at = i + 1 - run;
    }
    if (phys) *phys = (int64_t)(best_at * UNIT);
    if (avail) *avail = best * UNIT;
    return 0;
}

int32_t sceKernelAvailableFlexibleMemorySize(size_t *avail) {
    if (avail) *avail = 256ull << 20;
    return 0;
}

int32_t sceKernelConfiguredFlexibleMemorySize(size_t *cfg) {
    if (cfg) *cfg = 512ull << 20;
    return 0;
}

int sceKernelGetPageTableStats(int *cpu_total, int *cpu_free, int *gpu_total, int *gpu_free) {
    if (cpu_total) *cpu_total = 16384;
    if (cpu_free) *cpu_free = 12000;
    if (gpu_total) *gpu_total = 16384;
    if (gpu_free) *gpu_free = 12000;
    return 0;
}

// Physical memory is a shared file, so a unit mapped twice (ps5_memory.c's private fill map, then the fixed map) shows
// the same bytes in both. A unit allocated again holds a stale pattern until it is filled.
static const uint64_t STALE = 0xbabababababababaull;
static int phys_fd = -1;
static uint8_t *phys;

static void phys_init(void) {
    if (phys) return;
    phys_fd = memfd_create("ps5-direct", 0);
    assert(phys_fd >= 0 && !ftruncate(phys_fd, (off_t)(sizeof units * UNIT)));
    phys = mmap(NULL, sizeof units * UNIT, PROT_READ | PROT_WRITE, MAP_SHARED, phys_fd, 0);
    assert(phys != MAP_FAILED);
}

static pthread_mutex_t phys_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile unsigned alloc_calls;   // sceKernelAllocateDirectMemory calls that succeeded

int32_t sceKernelAllocateDirectMemory(int64_t lo, int64_t hi, size_t bytes, size_t alignment, int type, int64_t *offset) {
    assert(lo >= 0 && hi <= sceKernelGetDirectMemorySize() && lo < hi && bytes && !(bytes % UNIT) && alignment &&
           !(alignment % UNIT));
    assert(type == PS5_KERNEL_DIRECT_TYPE_CPU);
    size_t need = bytes / UNIT, align_u = alignment / UNIT, first = (size_t)lo / UNIT, last = (size_t)hi / UNIT;
    pthread_mutex_lock(&phys_lock);
    phys_init();
    for (size_t i = first; i + need <= last; ++i) {
        if (i % align_u) continue;
        bool ok = true;
        for (size_t k = 0; k < need; ++k)
            if (units[i + k]) { ok = false; break; }
        if (!ok) continue;
        memset(phys + i * UNIT, 0xba, bytes);
        for (size_t k = 0; k < need; ++k) units[i + k] = true;
        allocations += (unsigned)need;
        __atomic_add_fetch(&alloc_calls, 1, __ATOMIC_RELAXED);
        *offset = (int64_t)(i * UNIT);
        pthread_mutex_unlock(&phys_lock);
        return 0;
    }
    pthread_mutex_unlock(&phys_lock);
    return ERROR;
}

int32_t sceKernelReleaseDirectMemory(int64_t offset, size_t bytes) {
    assert(offset >= 0 && bytes && !(bytes % UNIT) && (size_t)offset + bytes <= sizeof units * UNIT);
    size_t first = (size_t)offset / UNIT, count = bytes / UNIT;
    pthread_mutex_lock(&phys_lock);
    for (size_t k = 0; k < count; ++k) {
        assert(units[first + k]);
        units[first + k] = false;
    }
    allocations -= (unsigned)count;
    pthread_mutex_unlock(&phys_lock);
    return 0;
}

static volatile unsigned private_maps;   // bumped in the fault handler too
static volatile int fail_zp_maps;        // test hook: fail next N zero-pool window/private maps to exercise error paths

int32_t sceKernelMapDirectMemory(void **address, size_t bytes, int protection, int flags, int64_t offset, size_t align) {
    assert(bytes && !(bytes % UNIT) && align == UNIT && offset >= 0 && (size_t)offset + bytes <= sizeof units * UNIT);
    for (size_t k = 0; k < bytes / UNIT; ++k) assert(units[(size_t)offset / UNIT + k]);
    assert(protection == (PROT_READ | PROT_WRITE));
    if (!flags) {   // OS-chosen: the private map that writes the unit's first contents
        assert(!*address);
        if (__atomic_load_n(&fail_zp_maps, __ATOMIC_ACQUIRE) > 0) {
            __atomic_sub_fetch(&fail_zp_maps, 1, __ATOMIC_ACQ_REL);
            return ERROR;
        }
        void *p = mmap(NULL, bytes, protection, MAP_SHARED, phys_fd, offset);
        assert(p != MAP_FAILED);
        *address = p;
        __atomic_add_fetch(&private_maps, 1, __ATOMIC_RELAXED);
        return 0;
    }
    assert(flags == PS5_KERNEL_MAP_FIXED);
    assert((uintptr_t)*address != unexpected && (!foreign || (uintptr_t)*address != sample));
    // Nothing stale may be seen at the guest address, even for an instant: the unit is filled before this map.
    const uint64_t *w = (const uint64_t *)(phys + offset);
    if (in_window((uintptr_t)*address)) {
        if (__atomic_load_n(&fail_zp_maps, __ATOMIC_ACQUIRE) > 0) {
            __atomic_sub_fetch(&fail_zp_maps, 1, __ATOMIC_ACQ_REL);
            return ERROR;
        }
        __atomic_add_fetch(&private_maps, 1, __ATOMIC_RELAXED);
    }
    for (size_t k = 0; !in_window((uintptr_t)*address) && k < bytes / sizeof *w; ++k) assert(w[k] != STALE);
    void *p = mmap(*address, bytes, protection, MAP_SHARED | MAP_FIXED, phys_fd, offset);
    assert(p == *address);
    return 0;
}

static unsigned munmap_calls;   // pk_discard_run: one unmap per run
int32_t sceKernelMunmap(void *address, size_t bytes) {
    uint64_t start = (uintptr_t)address;
    assert(!foreign || start >= sample + UNIT || start + bytes <= sample);
    if (start == unexpected && pending) {
        pending = false;
        return ERROR;
    }
    __atomic_add_fetch(&munmap_calls, 1, __ATOMIC_RELAXED);
    return munmap(address, bytes);
}

static unsigned early_protect_calls, early_protect_failures;

int32_t sceKernelMprotect(const void *address, size_t bytes, int protection) {
    assert(!((uintptr_t)address % PS5_KERNEL_PAGE_SIZE) && !(bytes % PS5_KERNEL_PAGE_SIZE));
    if (early_protect_failures) {
        assert(early_protect_calls < 8);
        unsigned call = early_protect_calls++;
        if (early_protect_failures & (1u << call)) {
            if (call == 1) assert(!mprotect((void *)address, PS5_KERNEL_PAGE_SIZE, PROT_NONE));
            return ERROR;
        }
    }
    return mprotect((void *)address, bytes, protection & (PROT_READ | PROT_WRITE));
}

int32_t sceKernelQueryMemoryProtection(void *address, void **start, void **end, uint32_t *protection) {
    FILE *maps = fopen("/proc/self/maps", "r");
    assert(maps);
    char line[256], perms[5];
    unsigned long lo, hi;
    while (fgets(line, sizeof line, maps)) {
        if (sscanf(line, "%lx-%lx %4s", &lo, &hi, perms) != 3 || (uintptr_t)address < lo ||
            (uintptr_t)address >= hi) continue;
        *start = (void *)lo;
        *end = (void *)hi;
        *protection = (perms[0] == 'r' ? PROT_READ : 0) | (perms[1] == 'w' ? PROT_WRITE : 0);
        fclose(maps);
        return 0;
    }
    fclose(maps);
    return ERROR;
}

void catchReturnFromMain(int status) { exit(status); }

static void state(uint64_t address, uint64_t limit, int expected, uint64_t next) {
    uint64_t end;
    assert(plat_mem_state(address, limit, &end) == expected && end == next);
}

static uint64_t hook_fault_addr, hook_watch_addr, hook_watch_rip, hook_crash_addr;
static int hook_fault_ret, hook_watch_ret;

static int test_fault_hook(uint64_t addr) {
    hook_fault_addr = addr;
    if (hook_fault_ret) plat_mem_protect(addr, PAGE, PLAT_PROT_RW);
    return hook_fault_ret;
}

static int test_watch_hook(uint64_t addr, uint64_t rip) {
    hook_watch_addr = addr;
    hook_watch_rip = rip;
    if (hook_watch_ret) plat_mem_protect(addr, PAGE, PLAT_PROT_RW);
    return hook_watch_ret;
}

static void test_oom_crash_hook(const PlatCrash *c) {
    // Verify fault_hook and watch_hook were NOT called when backing failed, and crash_hook was called.
    assert(hook_fault_addr == 0 && hook_watch_addr == 0);
    assert(c->addr == RT_LOW_BASE && c->access == 1);
    _exit(42);
}

static void check_early_page(uint64_t addr, uint32_t prot, int early) {
    void *lo, *hi;
    uint32_t actual;
    assert(!sceKernelQueryMemoryProtection((void *)(uintptr_t)addr, &lo, &hi, &actual));
    assert(actual == prot && prot_watch_is_early(addr) == early);
}

PlatMutex frz_lock;
_Thread_local int frz_held;
unsigned rt_trace;   // memory_int.h: frz_take notes frz_lock's holder only with MKW_TRACE=perf (memory.c)
void frz_note(uintptr_t site) { (void)site; }
void frz_unnote(void) {}
uint8_t *trapped;

static uint64_t test_watch_addr;
static int expect_rollback_fatal;

_Thread_local struct RtThread *tcur;
int kern_fault_in_game(uint64_t rip) { (void)rip; return 0; }
void mem_early_ev_note(int kind, uint64_t a, uint64_t w, uint64_t done, uint64_t pc) {
    (void)kind; (void)a; (void)w; (void)done; (void)pc;
}

const char *cfg_get(const char *key) { return !strcmp(key, "MKW_EARLY_READ") ? "1" : NULL; }
int rt_knob(const char *name, const char *def) { (void)name; return atoi(def); }
int rt_ab(void) { return 0; }
void rt_log(const char *fmt, ...) { (void)fmt; }
void hang_reporter(void (*report)(char *, int)) { (void)report; }
void prof_names_init(void) {}
int mem_trapped_init(void) { return trapped != NULL; }
int watched(uint64_t addr, uint64_t size) {
    return addr == test_watch_addr && size == 3 * PS5_KERNEL_PAGE_SIZE;
}
void mem_base_fill_locked(uint64_t addr) { (void)addr; abort(); }
void mem_spill_fill_locked(uint64_t p, int why) { (void)p, (void)why; abort(); }   // no spill on the PS5
void rt_fatal(const char *fmt, ...) {
    assert(expect_rollback_fatal && strstr(fmt, "rollback failed") && early_protect_calls == 4);
    const uint64_t addr = test_watch_addr;
    const size_t ep = PS5_KERNEL_PAGE_SIZE;
    check_early_page(addr, PROT_READ | PROT_WRITE, 0);
    check_early_page(addr + ep, PROT_NONE, 1);
    check_early_page(addr + 2 * ep, PROT_READ | PROT_WRITE, 1);
    assert(mem_early_pages == 3 * (int64_t)(ep / PAGE));
    for (uint64_t p = addr; p < addr + 3 * ep; p += PAGE) assert(trapped[p / PAGE] == 2);
    puts("early batch: runtime stopped before fallback with all guest trap entries intact");
    fflush(stdout);
    _exit(43);
}

static void test_early_batch(uint64_t addr) {
    const size_t ep = PS5_KERNEL_PAGE_SIZE;
    const unsigned rw = PROT_READ | PROT_WRITE;
    assert(plat_mem_commit(addr, 3 * ep));
    assert(plat_mem_back(addr, 3 * ep));
    // One backing unit with two native protection runs. A failed second run must also be restored.
    plat_mem_gpu_import(addr + ep, 2 * ep, 1);
    early_protect_calls = 0;
    early_protect_failures = 1u << 1;
    assert(plat_mem_early_protect(addr, 3 * ep, 1, 0) == PLAT_EARLY_FAILED);
    assert(early_protect_calls == 4);
    early_protect_failures = 0;
    for (unsigned i = 0; i < 3; ++i) check_early_page(addr + i * ep, rw, 0);
    puts("early batch: second run failed, both restores succeeded, three pages RW and unwatched");
    test_watch_addr = addr;
    size_t trap_size = (addr + 3 * ep) / PAGE;
    trapped = mmap(NULL, trap_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(trapped != MAP_FAILED);
    fflush(stdout);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        expect_rollback_fatal = 1;
        early_protect_calls = 0;
        early_protect_failures = (1u << 1) | (1u << 3);
        mem_early_watch(addr, 3 * ep, 1, 0);
        _exit(99);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 43);

    early_protect_calls = 0;
    early_protect_failures = 1u << 1;
    mem_early_watch(addr, 3 * ep, 1, 0);
    assert(early_protect_calls == 7);
    early_protect_failures = 0;
    for (unsigned i = 0; i < 3; ++i) check_early_page(addr + i * ep, PROT_NONE, 1);
    for (uint64_t p = addr; p < addr + 3 * ep; p += PAGE) assert(trapped[p / PAGE] == 2);
    assert(mem_early_pages == 3 * (int64_t)(ep / PAGE));
    mem_early_resolve_hold(addr, 3 * ep);
    for (unsigned i = 0; i < 3; ++i) check_early_page(addr + i * ep, rw, 0);
    for (uint64_t p = addr; p < addr + 3 * ep; p += PAGE) assert(trapped[p / PAGE] == 0);
    assert(mem_early_pages == 0);
    assert(!munmap(trapped, trap_size));
    trapped = NULL;
    puts("early batch: successful rollback allowed exactly three single-page retries");

    early_protect_calls = 0;
    early_protect_failures = (1u << 1) | (1u << 3);
    assert(plat_mem_early_protect(addr, 3 * ep, 1, 0) == PLAT_EARLY_UNRESTORED);
    assert(early_protect_calls == 4);
    early_protect_failures = 0;
    check_early_page(addr, rw, 0);
    check_early_page(addr + ep, PROT_NONE, 1);
    check_early_page(addr + 2 * ep, rw, 1);
    puts("early batch: second arm and second restore failed; native RW/NONE/RW, watch bits 0/1/1");
    assert(plat_mem_early_protect(addr, 3 * ep, 0, 0) == PLAT_EARLY_OK);
    plat_mem_gpu_import(addr + ep, 2 * ep, 0);
    // A closed page opened for reading only, as memory_early.c's page copies do; closing it moves its counter once.
    assert(plat_mem_early_protect(addr, ep, 1, 0) == PLAT_EARLY_OK);
    assert(!plat_mem_early_open_read(addr + 1, ep) && !plat_mem_early_open_read(addr, 2 * ep));
    assert(plat_mem_early_open_read(addr, ep));
    check_early_page(addr, PROT_READ, 1);
    uint32_t gen = plat_mem_early_gen(addr);
    assert(plat_mem_early_protect(addr, ep, 1, 0) == PLAT_EARLY_OK);
    assert(plat_mem_early_gen(addr) == gen + 1);
    check_early_page(addr, PROT_NONE, 1);
    assert(plat_mem_early_protect(addr, ep, 0, 0) == PLAT_EARLY_OK);
    assert(plat_mem_decommit(addr, 3 * ep));
}

static uint64_t discarded_lo, discarded_hi;
static int note_discard(uint64_t lo, uint64_t hi) {
    assert(!discarded_lo);
    discarded_lo = lo;
    discarded_hi = hi;
    return 1;
}

static void test_backing_release(uint64_t addr) {
    assert(plat_mem_commit(addr, 3 * UNIT));
    assert(plat_mem_back(addr, 3 * UNIT));
    volatile unsigned char *edge = (void *)(uintptr_t)addr;
    volatile unsigned char *imported = (void *)(uintptr_t)(addr + 2 * UNIT);
    *edge = 0xa5;
    *imported = 0x5a;
    plat_mem_gpu_import(addr + UNIT, 2 * UNIT, 1);
    assert(plat_mem_release_backing(addr + PAGE, 3 * UNIT - PAGE, note_discard) == 0);
    assert(!discarded_lo && *edge == 0xa5 && *imported == 0x5a && allocations == 3);
    plat_mem_gpu_import(addr + UNIT, UNIT, 0);
    assert(plat_mem_release_backing(addr + PAGE, 3 * UNIT - PAGE, note_discard) == UNIT);
    assert(discarded_lo == addr + UNIT && discarded_hi == addr + 2 * UNIT);
    assert(*edge == 0xa5 && *imported == 0x5a && allocations == 2);
    plat_mem_gpu_import(addr + 2 * UNIT, UNIT, 0);
    assert(plat_mem_decommit(addr, 3 * UNIT));
    puts("GPU-only backing: zero reclaimed for imported units; one eligible unit reclaimed exactly 65536 bytes");
}

// MKW_PACK: frozen units packed (compressible), released (zero) or skipped (random bytes, GPU-imported); a read
// unpacks the same bytes; a page decommitted while packed reads zero once committed again; a unit decommitted whole drops
// its blob.
static uint64_t pack_lo, pack_hi;
static uint32_t pack_since;
static int pack_frozen(uint64_t a) { return a >= pack_lo && a < pack_hi ? 7 : 0; }
static uint32_t pack_frozen_ms(uint64_t a) { return pack_frozen(a) ? pack_since : 0; }
uint32_t plat_thread_id(void) { return 1; }
// Helper threads (MKW_ZERO_POOL's zeroing thread, MKW_UNPACK_PAR's helpers) as detached pthreads
typedef struct { PlatThreadFn fn; void *arg; } SpawnArg;
static void *spawn_run(void *p) {
    SpawnArg a = *(SpawnArg *)p;
    free(p);
    a.fn(a.arg);
    return NULL;
}
int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    (void)name, (void)stack;
    SpawnArg *a = malloc(sizeof *a);
    pthread_t t;
    if (!a) return 0;
    *a = (SpawnArg){fn, arg};
    if (pthread_create(&t, NULL, spawn_run, a)) return free(a), 0;
    pthread_detach(t);
    return 1;
}
void plat_thread_background(void) {}
void plat_thread_priority(int prio) { (void)prio; }
int plat_sample_self_name(char *out, size_t cap) {
    snprintf(out, cap, "test");
    return 1;
}

static void fill_text(uint8_t *p, uint32_t seed) {
    for (size_t i = 0; i < UNIT; i++) p[i] = (uint8_t)("packed guest unit "[(i + seed) % 18] + (i / 4096));
}

// MKW_UNPACK_PAR: a run of packed units read in order; once the walk is seen (the unit before backed), helpers unpack
// the units ahead of it, and every byte reads back as written whoever unpacked it.
static void test_unpack_par(uint64_t addr) {
    enum { N = 12 };
    static uint8_t want[N][UNIT];
    assert(plat_mem_commit(addr, N * UNIT) && plat_mem_back(addr, N * UNIT));
    for (int u = 0; u < N; u++) fill_text(want[u], (uint32_t)u * 3 + 1), memcpy((void *)(uintptr_t)(addr + u * UNIT), want[u], UNIT);
    assert(plat_mem_protect(addr, N * UNIT, PLAT_PROT_READ));
    pack_lo = addr, pack_hi = addr + N * UNIT;
    pack_since = ((uint32_t)plat_now_ms() - 10000) | 1;
    plat_mem_frozen_hook(pack_frozen);
    plat_mem_frozen_ms_hook(pack_frozen_ms);
    PlatPackParams pp = {.target_bytes = 64 * UNIT, .store_cap = 64ull << 20, .cold_ms = 5000};
    char line[1024];
    plat_mem_pack_summary(line, sizeof line);   // (the counts since the last summary: earlier tests' cleared)
    plat_mem_pack(&pp);
    plat_mem_pack_summary(line, sizeof line);
    assert(strstr(line, "12 packed"));
    assert(!plat_mem_unpack_par_mode(2));
    uint64_t st[4];
    plat_mem_unpack_par_stats(st);
    for (int u = 0; u < N; u++) {
        assert(!memcmp((void *)(uintptr_t)(addr + u * UNIT), want[u], UNIT));
        if (u == 1) plat_sleep_ns(20000000);   // the walk seen at unit 1: the helpers unpack ahead meanwhile
    }
    plat_mem_unpack_par_stats(st);
    assert(st[0] >= 1 && st[1] >= 1);   // queued, and some unpacked by the helpers
    assert(!plat_mem_unpack_par_mode(0));
    pack_lo = pack_hi = 0;
    assert(plat_mem_decommit(addr, N * UNIT));
    plat_mem_pack_collect();
}

// MKW_PACK_OVERWRITE: a fill over three packed units and part of a fourth drops the three whole ones (backed fresh,
// read as zeros before the fill writes them) and unpacks the fourth; a copy's source unit is unpacked, not dropped.
static void test_thaw_rw(uint64_t a, size_t n) {
    uint64_t lo = a & ~(uint64_t)(UNIT - 1), hi = (a + n + UNIT - 1) & ~(uint64_t)(UNIT - 1);
    assert(plat_mem_protect(lo, (size_t)(hi - lo), PLAT_PROT_RW));
}

static void test_pack_overwrite(uint64_t addr) {
    enum { N = 5 };
    static uint8_t want[N][UNIT];
    assert(plat_mem_commit(addr, N * UNIT) && plat_mem_back(addr, N * UNIT));
    for (int u = 0; u < N; u++) fill_text(want[u], (uint32_t)u * 7 + 2), memcpy((void *)(uintptr_t)(addr + u * UNIT), want[u], UNIT);
    assert(plat_mem_protect(addr, N * UNIT, PLAT_PROT_READ));   // as a freeze leaves them
    pack_lo = addr, pack_hi = addr + N * UNIT;
    pack_since = ((uint32_t)plat_now_ms() - 10000) | 1;
    plat_mem_frozen_hook(pack_frozen);
    plat_mem_frozen_ms_hook(pack_frozen_ms);
    PlatPackParams pp = {.target_bytes = 64 * UNIT, .store_cap = 64ull << 20, .cold_ms = 5000};
    plat_mem_pack(&pp);
    char line[1024];
    plat_mem_pack_summary(line, sizeof line);
    assert(strstr(line, "5 packed"));
    // Exercise real-world frozen-packed overwrite: units stay PLAT_PROT_READ until plat_mem_back_hold_over invokes thaw_fn.
    plat_mem_thaw_hook(test_thaw_rw);
    // a fill of units 0-2 and half of unit 3; unit 4 is a copy's source inside the span's reach
    uint64_t dst = addr, n = 3 * UNIT + UNIT / 2;
    assert(plat_mem_back_hold_over(dst, n, addr + 4 * UNIT, UNIT));
    plat_mem_thaw_hook(NULL);
    memset((void *)(uintptr_t)dst, 0x5a, n);
    plat_mem_back_release(dst, n);
    for (int u = 0; u < 3; u++)
        for (size_t i = 0; i < UNIT; i++) assert(((uint8_t *)(uintptr_t)(addr + u * UNIT))[i] == 0x5a);
    assert(!memcmp((void *)(uintptr_t)(addr + 3 * UNIT + UNIT / 2), want[3] + UNIT / 2, UNIT / 2));   // unpacked
    assert(!memcmp((void *)(uintptr_t)(addr + 4 * UNIT), want[4], UNIT));
    plat_mem_pack_summary(line, sizeof line);
    assert(strstr(line, "3 dropped for an overwrite") && strstr(line, "2 unpacked"));
    pack_lo = pack_hi = 0;
    assert(plat_mem_decommit(addr, N * UNIT));
    plat_mem_pack_collect();
}

// MKW_OOM_WAIT: with direct memory exhausted, a write to a unit that cannot be backed asks for relief (the hook), waits
// and retries instead of stopping; a helper frees two units meanwhile, as the governor's emergency pass would.
static volatile int oom_asked;
static uint64_t oom_fill_lo;
static void oom_hook_test(uint64_t need) { (void)need; __atomic_store_n(&oom_asked, 1, __ATOMIC_RELEASE); }
static void *oom_helper(void *arg) {
    (void)arg;
    while (!__atomic_load_n(&oom_asked, __ATOMIC_ACQUIRE)) usleep(1000);
    assert(plat_mem_decommit(oom_fill_lo, 2 * UNIT));
    return NULL;
}
static void test_oom_wait(uint64_t addr) {
    enum { MAXU = 32 };
    uint64_t fill = addr + UNIT;
    int n = 0;
    assert(plat_mem_commit(addr, (MAXU + 1) * UNIT));
    while (n < MAXU && plat_mem_back(fill + (uint64_t)n * UNIT, UNIT)) n++;   // every unit of direct memory taken
    assert(n > 2 && n < MAXU);
    oom_fill_lo = fill;
    plat_mem_oom_hook(oom_hook_test);
    plat_mem_oom_wait_mode(1);
    pthread_t t;
    assert(!pthread_create(&t, NULL, oom_helper, NULL));
    ((volatile uint8_t *)(uintptr_t)addr)[123] = 7;   // unit 0: no memory until the helper frees two
    assert(((volatile uint8_t *)(uintptr_t)addr)[123] == 7);
    pthread_join(t, NULL);
    uint64_t st[3];
    plat_mem_oom_stats(st);
    assert(oom_asked && st[0] == 1 && st[1] > 0 && st[2] == 0);
    plat_mem_oom_wait_mode(0);
    plat_mem_oom_hook(NULL);
    assert(plat_mem_decommit(addr, (MAXU + 1) * UNIT));
}

// plat_realloc_wait: a refused block asks for relief with its size and retries; refused to the end it gives NULL with
// the old block whole, and with the wait off or nothing asked for it is realloc alone.
static int refuse, realloc_tries;
static uint64_t realloc_asked;
void *oom_realloc_test(void *p, size_t n) {
    realloc_tries++;
    if (refuse && refuse-- > 0) return NULL;
    return realloc(p, n);
}
static void realloc_hook_test(uint64_t need) { realloc_asked = need; }
static void test_realloc_wait(void) {
    uint64_t a[3], b[3];
    plat_mem_oom_stats(a);
    refuse = 1, realloc_tries = 0;
    assert(!plat_realloc_wait(NULL, 100) && realloc_tries == 1);   // no hook: at once
    plat_mem_oom_hook(realloc_hook_test);
    plat_mem_oom_wait_mode(0);
    refuse = 1, realloc_tries = 0;
    assert(!plat_realloc_wait(NULL, 100) && realloc_tries == 1);
    plat_mem_oom_wait_mode(1);
    refuse = 3, realloc_tries = 0;
    uint8_t *p = plat_realloc_wait(NULL, 100);
    assert(p && realloc_tries == 4 && realloc_asked == 100);
    memset(p, 0x5a, 100);
    refuse = 2;
    p = plat_realloc_wait(p, 5000);
    assert(p && p[0] == 0x5a && p[99] == 0x5a && realloc_asked == 5000);
    refuse = 1 << 20, realloc_tries = 0;
    assert(!plat_realloc_wait(p, 9000) && realloc_tries == 401 && p[99] == 0x5a);
    refuse = 0;
    free(p);
    plat_mem_oom_stats(b);
    assert(b[0] - a[0] == 3 && b[1] > a[1] && b[2] - a[2] == 1);
    plat_mem_oom_wait_mode(0);
    plat_mem_oom_hook(NULL);
}

static void test_pack(uint64_t addr) {
    static uint8_t want[4][UNIT];
    fill_text(want[0], 0);                                       // packs
    memset(want[1], 0, UNIT);                                    // released, no blob
    for (size_t i = 0; i < UNIT; i++) want[2][i] = (uint8_t)(rand() >> 7);   // does not compress: kept
    fill_text(want[3], 5);                                       // GPU-imported: kept, then packed once released
    assert(plat_mem_commit(addr, 4 * UNIT) && plat_mem_back(addr, 4 * UNIT) && allocations == 4);
    for (int u = 0; u < 4; u++) memcpy((void *)(uintptr_t)(addr + u * UNIT), want[u], UNIT);
    assert(plat_mem_protect(addr, 4 * UNIT, PLAT_PROT_READ));   // as a freeze leaves them
    plat_mem_gpu_import(addr + 3 * UNIT, UNIT, 1);
    pack_lo = addr, pack_hi = addr + 4 * UNIT;
    pack_since = ((uint32_t)plat_now_ms() - 10000) | 1;          // frozen 10 s ago
    plat_mem_frozen_hook(pack_frozen);
    plat_mem_frozen_ms_hook(pack_frozen_ms);
    PlatPackParams pp = {.target_bytes = 64 * UNIT, .store_cap = 64ull << 20, .cold_ms = 5000, .verify = 1};
    char line[1024];
    plat_mem_pack_summary(line, sizeof line);                    // nothing yet: no pass ran
    assert(!line[0]);
    // Two units' backing released; the pool gets back only the zero one's: with MKW_PACK_VERIFY the packed one's store
    // slots (its blob and a whole copy) take more than the unit.
    assert(plat_mem_pack(&pp) == UNIT && allocations == 2);
    plat_mem_pack_summary(line, sizeof line);
    assert(strstr(line, "1 units, 0.1 MiB") && strstr(line, "1 packed") && strstr(line, "1 zero released"));
    assert(strstr(line, "4 frozen units, skipped gpu 1") && strstr(line, "ratio 1 "));
    uint64_t runs[4][2];
    // The packed unit holds data, the released zero unit does not.
    assert(plat_mem_populated(addr, 4 * UNIT, runs, 4) == 2 && runs[0][0] == addr && runs[0][1] == addr + UNIT &&
           runs[1][0] == addr + 2 * UNIT && runs[1][1] == addr + 4 * UNIT);
    // A read of the packed unit faults and unpacks it; the zero unit commits zero-filled. Both are written through a
    // private map before the guest address shows them (the map model checks that nothing stale is left).
    unsigned maps_before = private_maps;
    for (int u = 0; u < 3; u++) assert(!memcmp((void *)(uintptr_t)(addr + u * UNIT), want[u], UNIT));
    assert(allocations == 4 && private_maps == maps_before + 2);
    plat_mem_pack_summary(line, sizeof line);
    assert(strstr(line, "0 units") && strstr(line, "1 unpacked") && strstr(line, "read fault 1") &&
           strstr(line, "1 checked, 0 differed") && strstr(line, "0 failed") && strstr(line, "test 1"));
    // Just unpacked: young again. The zero unit is packed again (released), the random one is known not to compress.
    assert(plat_mem_pack(&pp) == UNIT && allocations == 3);
    plat_mem_pack_summary(line, sizeof line);
    assert(strstr(line, "young 1") && strstr(line, "(+1 known)"));
    // Released by the GPU: packs; a page decommitted while packed reads zero once committed again, the rest unpacks.
    plat_mem_gpu_import(addr + 3 * UNIT, UNIT, 0);
    assert(plat_mem_pack(&pp) == 0 && allocations == 2);   // packed (backing released), nothing net with the copy
    assert(plat_mem_decommit(addr + 3 * UNIT + PAGE, PAGE) && plat_mem_commit(addr + 3 * UNIT + PAGE, PAGE));
    assert(plat_mem_back(addr + 3 * UNIT, UNIT) && allocations == 3);   // a runtime path unpacks too
    memset(want[3] + PAGE, 0, PAGE);
    assert(!memcmp((void *)(uintptr_t)(addr + 3 * UNIT), want[3], UNIT));
    plat_mem_pack_summary(line, sizeof line);
    assert(strstr(line, "runtime read 1") && strstr(line, "1 checked, 0 differed"));
    // Packed, then decommitted whole: the blob goes, nothing is unpacked.
    pack_since = ((uint32_t)plat_now_ms() - 10000) | 1;
    PlatPackParams young = pp;
    young.cold_ms = 0;
    plat_sleep_ns(3000000);   // the unpack times are made odd, up to 1 ms ahead
    plat_mem_pack(&young);   // with the verify copy, packing gives nothing net back (counted 0)
    plat_mem_pack_summary(line, sizeof line);
    assert(strstr(line, "1 packed"));
    assert(plat_mem_decommit(addr, 4 * UNIT));
    plat_mem_pack_collect();
    plat_mem_pack_summary(line, sizeof line);
    assert(strstr(line, "0 units") && strstr(line, "0 unpacked") && !allocations);
    plat_mem_frozen_hook(NULL);
    plat_mem_frozen_ms_hook(NULL);
    puts("pack: compressible unit packed and read back, zero unit released, random and GPU units kept; zeroed page and "
         "whole decommit honoured");
}

// MKW_PACK and the write watch (issue 11, 0.3.0: menu text garbled after a Grand Prix): a unit whose pages the watch had
// armed is packed, its region thawed, then unpacked by a read or by a write. Every later write to it must still show in
// plat_mem_written: the unpack maps the unit read-write by the guest's modes, and an armed page left so takes writes
// with no fault, so the texture there never learns of them.
static void test_pack_watch(uint64_t addr) {
    // plat_mem_written counts 4 KiB guest pages; the watch arms its own (16 KiB on the console).
    const uint64_t wp = plat_mem_watch_page(), per = wp / PAGE, max = UNIT / PAGE;
    assert(UNIT / wp >= 2);
    static uint8_t text[UNIT];
    uint64_t got[UNIT / PAGE];
    fill_text(text, 3);
    assert(plat_mem_commit(addr, UNIT) && plat_mem_back(addr, UNIT));
    memcpy((void *)(uintptr_t)addr, text, UNIT);
    pack_lo = addr, pack_hi = addr + UNIT;
    plat_mem_frozen_hook(pack_frozen);
    plat_mem_frozen_ms_hook(pack_frozen_ms);
    for (int by_write = 0; by_write < 2; by_write++) {
        plat_mem_written(addr, UNIT, got, max, 1);   // armed: every page read-only, nothing written
        assert(plat_mem_written(addr, UNIT, got, max, 0) == 0);
        assert(plat_mem_protect(addr, UNIT, PLAT_PROT_READ));   // frozen
        pack_since = ((uint32_t)plat_now_ms() - 10000) | 1;
        plat_sleep_ns(3000000);   // past the last unpack's time (odd, up to 1 ms ahead)
        PlatPackParams pp = {.target_bytes = 64 * UNIT, .store_cap = 64ull << 20, .cold_ms = 0};
        assert(plat_mem_pack(&pp) > 0);   // the unit less its blob's store slots
        assert(plat_mem_protect(addr, UNIT, PLAT_PROT_RW));   // thawed while packed: no backing to protect
        volatile uint8_t *g = (volatile uint8_t *)(uintptr_t)addr;
        if (by_write) g[5] ^= 1;                                    // unpacked by a write to the first watch page
        else assert(g[5] == text[5]);                               // unpacked by a read
        assert(plat_mem_written(addr, UNIT, got, max, 0) == (by_write ? per : 0));
        g[wp + 7] ^= 1;   // the second watch page, already backed: its write must reach the watch
        uint64_t n = plat_mem_written(addr, UNIT, got, max, 0);
        assert(n == (by_write ? 2 : 1) * per && got[n - per] == addr + wp);
        if (by_write) g[5] ^= 1;
        g[wp + 7] ^= 1;
        assert(!memcmp((const void *)(uintptr_t)addr, text, UNIT));
    }
    plat_mem_frozen_hook(NULL);
    plat_mem_frozen_ms_hook(NULL);
    assert(plat_mem_decommit(addr, UNIT));
    plat_mem_pack_collect();
    puts("pack and write watch: an armed unit unpacked by a read or a write reports every later write");
}

static int feed_n;
static uint64_t feed_at;
static int feed_stub(uint64_t a) { return feed_n++, feed_at = a, 1; }

// MKW_COLD_CENSUS: counts only. 8 text units, 2 zero and 2 unreadable text ones (PROT_NONE): the first walk sees the
// text ones for the first time, the second finds them unchanged (<30 s), and after a write one of them changed again.
static void test_cold_census(uint64_t addr) {
    enum { TEXT = 8, ZERO = 2, NONE = 2, ALL = TEXT + ZERO + NONE };   // the model has 16 units
    static uint8_t buf[UNIT];
    assert(plat_mem_commit(addr, ALL * UNIT) && plat_mem_back(addr, ALL * UNIT));
    for (int u = 0; u < TEXT; u++) fill_text(buf, u), memcpy((void *)(uintptr_t)(addr + u * UNIT), buf, UNIT);
    memset((void *)(uintptr_t)(addr + TEXT * UNIT), 0, ZERO * UNIT);
    for (int u = TEXT + ZERO; u < ALL; u++)
        fill_text(buf, 100 + u), memcpy((void *)(uintptr_t)(addr + u * UNIT), buf, UNIT);
    unsigned before = allocations;
    assert(plat_mem_protect(addr + (TEXT + ZERO) * UNIT, NONE * UNIT, PLAT_PROT_NONE));
    char line[1024];
    while (!plat_mem_cold_census_step(1000000, 60, NULL, line, sizeof line)) {}
    assert(strstr(line, "new 0.5, all zero 0.1, unreadable 0.1"));
    while (!plat_mem_cold_census_step(1000000, 60, NULL, line, sizeof line)) {}
    assert(strstr(line, "<30 s 0.5 MiB") && strstr(line, "new 0.0,"));
    ((volatile uint8_t *)(uintptr_t)addr)[17] ^= 0xff;   // one unit written
    while (!plat_mem_cold_census_step(1000000, 60, NULL, line, sizeof line)) {}
    assert(strstr(line, "<30 s 0.5 MiB") && allocations == before);   // nothing backed, released or packed by it
    // The cold feed (MKW_PACK): a 2 MiB region is offered only when none of its units is unreadable or changed. The
    // unreadable units made readable are new in the next walk, so the region goes in the one after.
    assert(plat_mem_protect(addr + (TEXT + ZERO) * UNIT, NONE * UNIT, PLAT_PROT_RW));
    feed_n = 0;
    while (!plat_mem_cold_census_step(1000000, 0, feed_stub, line, sizeof line)) {}
    assert(!feed_n && strstr(line, "0 regions frozen"));
    while (!plat_mem_cold_census_step(1000000, 0, feed_stub, line, sizeof line)) {}
    assert(feed_n == 1 && feed_at == (addr & ~((2ull << 20) - 1)) && strstr(line, "1 regions frozen, 0 refused"));
    assert(plat_mem_decommit(addr, ALL * UNIT));
    puts("cold census: new, zero and unreadable units counted, unchanged ones aged, nothing backed or released; "
         "a region offered to the feed once all its units are unchanged");
}

// prot_watch_dirty (plat_mem_written_any): 4 KiB sub-page spans (<16 KiB native page or ending mid-page) must check
// the covering 16 KiB page instead of truncating the page count to zero.
static void test_prot_watch_subpage(uint64_t addr) {
    uint64_t pages[64];
    assert(plat_mem_commit(addr, UNIT) && plat_mem_back(addr, UNIT));
    assert(prot_watch_written(addr, UNIT, pages, 64, 1, NULL) != UINT64_MAX);
    assert(prot_watch_dirty(addr, PAGE) == 0);
    assert(prot_watch_dirty(addr, PS5_KERNEL_PAGE_SIZE + PAGE) == 0);
    *(volatile uint8_t *)(uintptr_t)addr = 0x11;
    assert(prot_watch_dirty(addr, PAGE) == 1);
    assert(prot_watch_written(addr, UNIT, pages, 64, 1, NULL) != UINT64_MAX);
    assert(prot_watch_dirty(addr, PS5_KERNEL_PAGE_SIZE + PAGE) == 0);
    *(volatile uint8_t *)(uintptr_t)(addr + PS5_KERNEL_PAGE_SIZE) = 0x22;
    assert(prot_watch_dirty(addr, PS5_KERNEL_PAGE_SIZE + PAGE) == 1);
    assert(plat_mem_decommit(addr, UNIT));
    puts("prot_watch_dirty: sub-16 KiB and tail-4 KiB spans report writes accurately");
}

// MKW_ZERO_POOL: a decommitted unit stays allocated in the pool; the next commit takes it zeroed (whether the pool's
// thread zeroed it first or not) and allocates nothing; turned off, the pool gives every unit back. The build sets the
// pool's memory thresholds to 0 and "never", so the model's 1 MiB neither trims it nor gets units allocated ahead.
static unsigned live_allocations(void) { return __atomic_load_n(&allocations, __ATOMIC_ACQUIRE); }
static uint64_t pool_ready(void) {
    uint64_t st[7];
    ps5_mem_zero_pool_stats(st);
    return st[5];
}
static void test_zero_pool(uint64_t addr) {
    assert(!ps5_mem_zero_pool(1));
    unsigned before = live_allocations();
    for (int round = 0; round < 2; round++) {
        assert(plat_mem_commit(addr, 2 * UNIT) && plat_mem_back(addr, 2 * UNIT));
        assert(live_allocations() == before + 2);
        memset((void *)(uintptr_t)addr, 0x77, 2 * UNIT);
        assert(plat_mem_decommit(addr, 2 * UNIT));
        assert(live_allocations() == before + 2);   // kept, not released
        if (!round)   // the first time the thread zeroes both first; the second time the commit may meet one unzeroed
            for (int i = 0; i < 5000 && pool_ready() < 2; i++) plat_sleep_ns(1000000);
        assert(plat_mem_commit(addr, 2 * UNIT) && plat_mem_back(addr, 2 * UNIT));
        assert(live_allocations() == before + 2);   // taken from the pool
        const uint64_t *w = (const uint64_t *)(uintptr_t)addr;
        for (size_t k = 0; k < 2 * UNIT / sizeof *w; k++) assert(!w[k]);
        assert(plat_mem_decommit(addr, 2 * UNIT));
    }
    assert(!ps5_mem_zero_pool(0));
    for (int i = 0; i < 5000 && live_allocations() != before; i++) plat_sleep_ns(1000000);
    assert(live_allocations() == before);
    puts("zero pool: decommitted units recycled zeroed, no allocation; off gives them back");
}

// MKW_DECOMMIT_RUN: units with backing in a row released by one unmap, a half-covered unit page by page; the run's
// pages read zero when committed again, its physical units are given back and its guest pages are reserved again.
static void test_decommit_run(uint64_t addr) {
    assert(!plat_mem_decommit_run_mode(1));
    unsigned before = live_allocations();
    assert(plat_mem_commit(addr, 4 * UNIT) && plat_mem_back(addr, 4 * UNIT));
    assert(live_allocations() == before + 4);
    memset((void *)(uintptr_t)addr, 0x5c, 4 * UNIT);
    // three whole units and half of the fourth
    assert(plat_mem_decommit(addr, 3 * UNIT + UNIT / 2));
    assert(live_allocations() == before + 1);
    state(addr, addr + 3 * UNIT + UNIT / 2, PLAT_MEM_RESERVED, addr + 3 * UNIT + UNIT / 2);
    assert(((volatile uint8_t *)(uintptr_t)addr)[3 * UNIT + UNIT / 2] == 0x5c);   // the rest of the fourth kept
    assert(plat_mem_commit(addr, 3 * UNIT) && plat_mem_back(addr, 3 * UNIT));
    const uint64_t *w = (const uint64_t *)(uintptr_t)addr;
    for (size_t k = 0; k < 3 * UNIT / sizeof *w; k++) assert(!w[k]);
    assert(plat_mem_decommit(addr, 4 * UNIT));
    assert(live_allocations() == before);
    assert(!plat_mem_decommit_run_mode(0));
    puts("decommit run: three units released by one unmap, a half unit page by page; zero when committed again");
}

// MKW_FILL_WINDOW: fresh units zeroed and packed units' bytes written through the shared window read the same at their
// guest addresses; a unit decommitted while its slot still maps it is released only after the window's flush; off,
// the window goes and nothing stays allocated.
static void test_fill_window(uint64_t addr) {
    assert(!ps5_mem_fill_window(1));
    unsigned before = live_allocations();
    for (int round = 0; round < 8; round++) {   // 8 x 6 single-unit backs: past the window's 32 slots
        assert(plat_mem_commit(addr, 6 * UNIT));
        for (int u = 0; u < 6; u++) assert(plat_mem_back(addr + (uint64_t)u * UNIT, UNIT));
        const uint64_t *w = (const uint64_t *)(uintptr_t)addr;
        for (size_t k = 0; k < 6 * UNIT / sizeof *w; k++) assert(!w[k]);
        memset((void *)(uintptr_t)addr, 0x3d, 6 * UNIT);
        assert(plat_mem_decommit(addr, 6 * UNIT));
        assert(live_allocations() == before);
    }
    assert(ps5_mem_fill_window_flushes() >= 1);
    assert(!ps5_mem_fill_window(0));
    puts("fill window: 48 units zeroed through the window, released after its flushes, nothing left allocated");
}

typedef struct {
    uint64_t base;
    size_t n;
    volatile int stop;
    int bad_state;
} StateRaceCtx;

static void *state_race_reader(void *arg) {
    StateRaceCtx *c = arg;
    while (!__atomic_load_n(&c->stop, __ATOMIC_ACQUIRE)) {
        for (uint64_t a = c->base, end; a < c->base + c->n; a = end) {
            int st = plat_mem_state(a, c->base + c->n, &end);
            if (st != PLAT_PROT_READ) {
                __atomic_store_n(&c->bad_state, st, __ATOMIC_RELEASE);
                return NULL;
            }
        }
    }
    return NULL;
}

typedef struct {
    uint64_t base;
    int units;
    uint8_t tag;
    volatile int *go;
} RunFaultCtx;

static void *run_fault_writer(void *arg) {
    RunFaultCtx *c = arg;
    while (!__atomic_load_n(c->go, __ATOMIC_ACQUIRE)) {}
    for (int u = 0; u < c->units; u++)
        *(volatile uint8_t *)(uintptr_t)(c->base + (uint64_t)u * UNIT + c->tag) = c->tag;
    return NULL;
}

static void test_state_decommit_race(uint64_t base) {
    // Reproduces ko-sw2b's 0x2505210000 crash: plat_mem_state (called by thaw_locked) racing with ps5_mem_decommit in
    // plat_mem_reclaim_zeros. Without unit_lock in page_state(), plat_mem_state observes backing.reserved == false and
    // returns PLAT_MEM_FREE, causing thaw_locked to skip thawing the unit while clearing frz[r].
    assert(plat_mem_commit(base, 4 * UNIT));
    assert(plat_mem_protect(base, 4 * UNIT, PLAT_PROT_READ));
    pack_lo = base, pack_hi = base + 4 * UNIT;
    plat_mem_frozen_hook(pack_frozen);
    StateRaceCtx ctx = {.base = base, .n = 4 * UNIT, .bad_state = PLAT_PROT_READ};
    pthread_t th;
    assert(!pthread_create(&th, NULL, state_race_reader, &ctx));
    for (int iter = 0; iter < 150 && __atomic_load_n(&ctx.bad_state, __ATOMIC_ACQUIRE) == PLAT_PROT_READ; iter++) {
        assert(plat_mem_back(base, 4 * UNIT));
        uint64_t scanned = 0;
        assert(plat_mem_reclaim_zeros(4 * UNIT, &scanned, 0) == 4 * UNIT);
    }
    __atomic_store_n(&ctx.stop, 1, __ATOMIC_RELEASE);
    assert(!pthread_join(th, NULL));
    assert(ctx.bad_state == PLAT_PROT_READ);
    pack_lo = pack_hi = 0;
    assert(plat_mem_decommit(base, 4 * UNIT));
}

static void test_commit_run_concurrent(uint64_t base) {
    assert(!plat_mem_commit_run_mode(1));
    assert(plat_mem_commit(base, 6 * UNIT));
    // Touch units 0 and 1 first so unit 2 triggers the fault-handler commit run while two threads race on units 2..5.
    *(volatile uint8_t *)(uintptr_t)(base) = 0x11;
    *(volatile uint8_t *)(uintptr_t)(base + UNIT) = 0x22;
    volatile int go = 0;
    RunFaultCtx a = {.base = base + 2 * UNIT, .units = 4, .tag = 1, .go = &go};
    RunFaultCtx b = {.base = base + 2 * UNIT, .units = 4, .tag = 2, .go = &go};
    pthread_t t1, t2;
    assert(!pthread_create(&t1, NULL, run_fault_writer, &a));
    assert(!pthread_create(&t2, NULL, run_fault_writer, &b));
    __atomic_store_n(&go, 1, __ATOMIC_RELEASE);
    assert(!pthread_join(t1, NULL) && !pthread_join(t2, NULL));
    for (int u = 2; u < 6; u++) {
        assert(*(volatile uint8_t *)(uintptr_t)(base + (uint64_t)u * UNIT + 1) == 1);
        assert(*(volatile uint8_t *)(uintptr_t)(base + (uint64_t)u * UNIT + 2) == 2);
    }
    // Partial decommit of one unit out of the multi-unit commit run, then recommit and rewrite.
    assert(plat_mem_decommit(base + 3 * UNIT, UNIT));
    assert(plat_mem_commit(base + 3 * UNIT, UNIT));
    *(volatile uint8_t *)(uintptr_t)(base + 3 * UNIT) = 0x77;
    assert(*(volatile uint8_t *)(uintptr_t)(base + 3 * UNIT) == 0x77);
    assert(*(volatile uint8_t *)(uintptr_t)(base + 4 * UNIT + 1) == 1);
    assert(plat_mem_decommit(base, 6 * UNIT));
    assert(!plat_mem_commit_run_mode(0));
}


// MKW_GUEST_SLAB: top-down aligned physical slabs (4-unit / 256 KiB in the 16-unit model), best-fit partial reuse,
// COMMIT_RUN inside slabs, whole-slab return to direct memory, and fallback when no aligned slab fits.
static void test_guest_slab(uint64_t base) {
    assert(allocations == 0);
    assert(!plat_mem_commit_run_mode(0));
    assert(!plat_mem_guest_slab_mode(1));

    // 1. Fault 5 units sequentially: slab allocator allocates 2 top-down 4-unit slabs (physical slots [12..15] and
    //    [8..11]), leaving low physical units [0..7] completely untouched for GPU/VMA.
    assert(plat_mem_commit(base, 12 * UNIT));
    for (int i = 0; i < 5; i++) {
        volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)(base + (uint64_t)i * UNIT);
        p[0] = (uint8_t)(0x40 + i);
        p[UNIT - 1] = (uint8_t)(0x80 + i);
    }
    for (int u = 0; u < 8; u++) assert(!units[u]);
    uint64_t st[5];
    ps5_mem_guest_slab_stats(st);
    assert(st[0] == 2 && st[1] == 3 && st[4] == 0);   // 2 active slabs, 3 free units in slab #2, 0 fallbacks

    // 2. Best-fit packing: decommit unit 0 (slab #1 now has 1 free while slab #2 has 3 free). Next single commit must
    //    refill slab #1 (1 free -> 0 free), leaving slab #2 at 3 free so decommitting unit 4 empties slab #2 completely!
    assert(plat_mem_decommit(base + 0 * UNIT, UNIT));
    ps5_mem_guest_slab_stats(st);
    assert(st[0] == 2 && st[1] == 4);
    *(volatile uint8_t *)(uintptr_t)(base + 5 * UNIT) = 0xaa;
    ps5_mem_guest_slab_stats(st);
    assert(st[0] == 2 && st[1] == 3);
    assert(plat_mem_decommit(base + 4 * UNIT, UNIT));
    plat_mem_guest_slab_trim();
    ps5_mem_guest_slab_stats(st);
    assert(st[0] == 1 && st[1] == 0 && st[3] >= 1);
    assert(allocations == 4);   // only slab #1 (4 units) held in direct memory

    // 3. COMMIT_RUN inside slabs: batched 4-unit commit lands in slab #2 ([8..11]), low [0..7] stay untouched!
    assert(!plat_mem_commit_run_mode(1));
    assert(plat_mem_back_hold(base + 6 * UNIT, 4 * UNIT));
    for (int u = 0; u < 8; u++) assert(!units[u]);
    for (int i = 6; i < 10; i++) {
        volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)(base + (uint64_t)i * UNIT);
        assert(p[0] == 0);
        p[0] = (uint8_t)(0xc0 + i);
        assert(p[0] == (uint8_t)(0xc0 + i));
    }
    assert(plat_mem_decommit(base, 12 * UNIT));
    plat_mem_guest_slab_trim();
    ps5_mem_guest_slab_stats(st);
    assert(st[0] == 0 && st[1] == 0 && allocations == 0);

    // 4. Fallback when every 4-unit slab has 1 unit occupied by a foreign (VMA/GPU) allocation: guest commits still
    //    succeed via 64 KiB fallback and release cleanly without corrupting the slab table.
    assert(!plat_mem_commit_run_mode(0));
    int64_t foreign_phys[4];
    for (int s = 0; s < 4; s++) {
        assert(!sceKernelAllocateDirectMemory(s * 4 * UNIT, (s + 1) * 4 * UNIT, UNIT, UNIT,
                                              PS5_KERNEL_DIRECT_TYPE_CPU, &foreign_phys[s]));
    }
    assert(plat_mem_commit(base, 3 * UNIT));
    uint64_t fb_before = st[4];
    for (int i = 0; i < 3; i++) {
        volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)(base + (uint64_t)i * UNIT);
        p[0] = (uint8_t)(0x11 + i);
        assert(p[0] == (uint8_t)(0x11 + i));
    }
    ps5_mem_guest_slab_stats(st);
    assert(st[4] == fb_before + 3 && st[0] == 0);
    assert(plat_mem_decommit(base, 3 * UNIT));
    for (int s = 0; s < 4; s++) assert(!sceKernelReleaseDirectMemory(foreign_phys[s], UNIT));

    // 5. Zero-pool map failure under GUEST_SLAB=1: zp_zero_batch must return failed units through slab_free_unit so
    //    the slab table stays consistent and the slab drains completely (no leaked slab bit or physical double-use).
    //    (ZP_TOP_AVAIL=UINT64_MAX in this test disables allocate-ahead, so commit+decommit 4 units to feed zp_dirty.)
    assert(!ps5_mem_zero_pool(1));
    assert(plat_mem_commit(base, 4 * UNIT));
    for (int i = 0; i < 4; i++) ((volatile uint8_t *)(uintptr_t)(base + (uint64_t)i * UNIT))[0] = (uint8_t)(0x50 + i);
    __atomic_store_n(&fail_zp_maps, 4, __ATOMIC_RELEASE);
    assert(plat_mem_decommit(base, 4 * UNIT));
    for (int tries = 0; tries < 250 && __atomic_load_n(&fail_zp_maps, __ATOMIC_ACQUIRE) > 0; tries++)
        plat_sleep_ns(2000000);
    assert(__atomic_load_n(&fail_zp_maps, __ATOMIC_ACQUIRE) == 0);
    assert(!ps5_mem_zero_pool(0));
    for (int tries = 0; tries < 250; tries++) {
        plat_mem_guest_slab_trim();
        ps5_mem_guest_slab_stats(st);
        if (ps5_mem_zero_pool_bytes() == 0 && st[0] == 0 && st[1] == 0 && allocations == 0) break;
        plat_sleep_ns(2000000);
    }
    assert(ps5_mem_zero_pool_bytes() == 0 && st[0] == 0 && st[1] == 0 && allocations == 0);
    assert(!plat_mem_guest_slab_mode(0));
    assert(allocations == 0);
    puts("guest slab: top-down slabs keep low direct memory free, best-fit packing returns emptied slabs, commit_run and fragmented fallback release cleanly");
}

// MKW_DMEM_BESTFIT: with a small free area low and a large one at the top, a new guest slab goes into the small one
// (the old placement steps down from the top, into the large one), and an area taken since the scan is a miss that
// falls back to the old placement.
static void test_dmem_bestfit(uint64_t base) {
    assert(allocations == 0);
    assert(!plat_mem_commit_run_mode(0));
    int64_t foreign = -1, stolen = -1;
    assert(!sceKernelAllocateDirectMemory(4 * UNIT, 8 * UNIT, 4 * UNIT, UNIT, PS5_KERNEL_DIRECT_TYPE_CPU, &foreign));
    assert(foreign == 4 * UNIT);   // free: [0, 4) and [8, 16)
    assert(!plat_mem_dmem_bestfit_mode(1));
    assert(!plat_mem_guest_slab_mode(1));
    assert(plat_mem_dmem_free_total() == 12 * UNIT);   // the governor's scan lists the areas
    assert(plat_mem_commit(base, UNIT));
    *(volatile uint8_t *)(uintptr_t)base = 0x5a;
    for (int u = 0; u < 4; u++) assert(units[u]);
    for (int u = 8; u < 16; u++) assert(!units[u]);
    uint64_t bf[3];
    ps5_mem_dmem_bestfit_stats(bf);
    assert(bf[0] == 1 && bf[1] == 0 && bf[2] == 2);
    char out[768];
    plat_mem_backed_summary(out, sizeof out);
    assert(strstr(out, "best fit 1 placed (0 listed areas found taken, 1 listed)"));   // its own scan
    assert(strstr(out, "by size: 0 MiB in 1 <2"));
    assert(plat_mem_decommit(base, UNIT));
    plat_mem_guest_slab_trim();
    assert(allocations == 4);

    // A listed area taken since the scan: one miss, then the old placement (the top of [8, 16)).
    assert(plat_mem_dmem_free_total() == 12 * UNIT);
    assert(!sceKernelAllocateDirectMemory(0, 4 * UNIT, 4 * UNIT, UNIT, PS5_KERNEL_DIRECT_TYPE_CPU, &stolen));
    assert(plat_mem_commit(base, UNIT));
    *(volatile uint8_t *)(uintptr_t)base = 0x5b;
    ps5_mem_dmem_bestfit_stats(bf);
    assert(bf[1] >= 1);
    for (int u = 12; u < 16; u++) assert(units[u]);
    assert(*(volatile uint8_t *)(uintptr_t)base == 0x5b);
    assert(plat_mem_decommit(base, UNIT));
    plat_mem_guest_slab_trim();
    assert(!sceKernelReleaseDirectMemory(stolen, 4 * UNIT));
    assert(!sceKernelReleaseDirectMemory(foreign, 4 * UNIT));
    assert(!plat_mem_guest_slab_mode(0));
    assert(!plat_mem_dmem_bestfit_mode(0));
    assert(allocations == 0);
    puts("dmem best fit: a new slab fills the small free area and leaves the large one whole; a stale listing falls back");
}

// MKW_FAULT_RUN: the run cap ramps with the walk behind it; a write walk commits runs that stop at a unit that is not
// fresh (a read-only page) and at the end of what the guest committed, every byte reads zero before the game writes it;
// with MKW_GUEST_SLAB, a run the free-units rule would decline comes from a partial slab (no new slab) instead.
static void test_fault_run(uint64_t base) {
    assert(ps5_fault_run_cap(2) == 8 && ps5_fault_run_cap(7) == 8 && ps5_fault_run_cap(8) == 16);
    assert(ps5_fault_run_cap(15) == 16 && ps5_fault_run_cap(16) == 32 && ps5_fault_run_cap(1000) == 32);
    assert(allocations == 0);
    assert(!plat_mem_commit_run_mode(1) && !plat_mem_fault_run_mode(1));
    uint64_t st[10];
    plat_mem_fault_run_stats(st);   // (cleared)
    assert(plat_mem_commit(base, 12 * UNIT));
    assert(plat_mem_protect(base + 9 * UNIT, PAGE, PLAT_PROT_READ));   // unit 9: not all read-write, never in a run
    unsigned before = __atomic_load_n(&alloc_calls, __ATOMIC_RELAXED);
    for (int u = 0; u < 12; u++) {
        volatile uint8_t *q = (volatile uint8_t *)(uintptr_t)(base + (uint64_t)u * UNIT + PAGE);
        q[0] = (uint8_t)(0x30 + u);   // a write first: the walk's faults are write faults
        assert(q[1] == 0 && q[UNIT - PAGE - 1] == 0);
    }
    // u0, u1 alone; u2 starts a run, cut at u9 (2..8); u9 alone; u10 a run to the end of the commit (10..11)
    assert(__atomic_load_n(&alloc_calls, __ATOMIC_RELAXED) == before + 5);
    plat_mem_fault_run_stats(st);
    assert(st[0] == 2 && st[1] == 2 && st[2] == 9 && st[3] == 0 && st[4] == 0);
    for (int u = 0; u < 12; u++) {
        volatile uint8_t *q = (volatile uint8_t *)(uintptr_t)(base + (uint64_t)u * UNIT + PAGE);
        assert(q[0] == (uint8_t)(0x30 + u) && q[1] == 0);
    }
    assert(*(volatile uint8_t *)(uintptr_t)(base + 9 * UNIT) == 0);
    assert(plat_mem_decommit(base, 12 * UNIT));
    assert(allocations == 0);

    // Partial slab: one 4-unit slab half free (2 units in a row) meets the free-units rule (2 in this model).
    assert(!plat_mem_guest_slab_mode(1));
    assert(plat_mem_commit(base, 6 * UNIT));
    assert(plat_mem_back_hold(base, 4 * UNIT));   // one run: one new slab, full
    assert(plat_mem_decommit(base + 2 * UNIT, 2 * UNIT) && plat_mem_commit(base + 2 * UNIT, 2 * UNIT));
    uint64_t sl[5];
    ps5_mem_guest_slab_stats(sl);
    assert(sl[0] == 1 && sl[1] == 2);
    plat_mem_fault_run_stats(st);
    assert(!plat_mem_fault_run_mode(0));   // as before: the run is declined, two single commits
    assert(plat_mem_back_hold(base + 2 * UNIT, 2 * UNIT));
    plat_mem_fault_run_stats(st);
    assert(st[5] == 0 && st[7] == 1 && st[8] == 0);
    assert(plat_mem_decommit(base + 2 * UNIT, 2 * UNIT) && plat_mem_commit(base + 2 * UNIT, 2 * UNIT));
    assert(!plat_mem_fault_run_mode(1));   // now one run out of the partial slab, no new slab
    assert(plat_mem_back_hold(base + 2 * UNIT, 2 * UNIT));
    plat_mem_fault_run_stats(st);
    assert(st[5] == 1 && st[6] == 2 && st[7] == 0 && st[8] == 1);
    ps5_mem_guest_slab_stats(sl);
    assert(sl[0] == 1 && sl[1] == 0);
    for (int u = 0; u < 4; u++) {
        volatile uint8_t *q = (volatile uint8_t *)(uintptr_t)(base + (uint64_t)u * UNIT);
        if (u >= 2) assert(q[0] == 0 && q[UNIT - 1] == 0);
        q[0] = (uint8_t)(0x60 + u);
    }
    for (int u = 0; u < 4; u++) assert(*(volatile uint8_t *)(uintptr_t)(base + (uint64_t)u * UNIT) == (uint8_t)(0x60 + u));
    // A run the partial slabs cannot hold (3 in a row: none has them) is still declined, nothing allocated for it.
    assert(plat_mem_decommit(base + 1 * UNIT, UNIT) && plat_mem_decommit(base + 3 * UNIT, UNIT));
    assert(plat_mem_commit(base + 1 * UNIT, UNIT) && plat_mem_commit(base + 3 * UNIT, UNIT));
    ps5_mem_guest_slab_stats(sl);
    assert(sl[0] == 1 && sl[1] == 2);   // free units 1 and 3: two, not in a row
    // (then unit 3 alone into the partial slab's free unit, and 4..5 a run of their own: the rule no longer holds)
    assert(plat_mem_back_hold(base + 3 * UNIT, 3 * UNIT));
    plat_mem_fault_run_stats(st);
    assert(st[5] == 1 && st[6] == 2 && st[7] == 1 && st[8] == 0);
    for (int u = 3; u < 6; u++) assert(*(volatile uint8_t *)(uintptr_t)(base + (uint64_t)u * UNIT + 7) == 0);
    assert(plat_mem_decommit(base, 6 * UNIT));
    plat_mem_guest_slab_trim();
    assert(!plat_mem_fault_run_mode(0) && !plat_mem_commit_run_mode(0) && !plat_mem_guest_slab_mode(0));
    assert(allocations == 0);
    puts("fault run: caps 8/16/32, runs stop at a unit not fresh and at the commit's end, partial-slab runs, all zeros");
}

// MKW_COMMIT_SPLIT: when partial slabs hold >= PS5_SLAB_RUN_FREE free units and no single partial slab has a
// contiguous run of length n, split across the largest contiguous partial-slab runs >= 2 (zero new OS slabs, zero
// declines); when partial slabs are checkerboarded (no run >= 2) and free_units < PS5_SLAB_RUN_FREE_HARD with n >= 4,
// fall back to a fresh OS slab instead of declining to 1-unit syscalls.
static void test_commit_split(uint64_t base) {
    assert(allocations == 0);
    assert(!plat_mem_guest_slab_mode(1) && !plat_mem_commit_run_mode(1) && !plat_mem_fault_run_mode(1));
    assert(!plat_mem_commit_split_mode(1));
    uint64_t st[10], sp[3], sl[5];
    plat_mem_fault_run_stats(st);
    plat_mem_commit_split_stats(sp);

    // Case A: Two 4-unit slabs, each with 2 contiguous free units (4 free total >= PS5_SLAB_RUN_FREE=2).
    // A 4-unit run splits into 2x 2-unit partial-slab runs with 0 new OS slabs and 0 declines.
    assert(plat_mem_commit(base, 12 * UNIT));
    assert(plat_mem_back_hold(base, 4 * UNIT));             // slab 0 full
    assert(plat_mem_back_hold(base + 4 * UNIT, 4 * UNIT));  // slab 1 full
    assert(plat_mem_decommit(base + 2 * UNIT, 2 * UNIT) && plat_mem_commit(base + 2 * UNIT, 2 * UNIT));
    assert(plat_mem_decommit(base + 6 * UNIT, 2 * UNIT) && plat_mem_commit(base + 6 * UNIT, 2 * UNIT));
    ps5_mem_guest_slab_stats(sl);
    assert(sl[0] == 2 && sl[1] == 4);
    plat_mem_fault_run_stats(st);
    plat_mem_commit_split_stats(sp);
    assert(plat_mem_back_hold(base + 8 * UNIT, 4 * UNIT));
    plat_mem_fault_run_stats(st);
    plat_mem_commit_split_stats(sp);
    ps5_mem_guest_slab_stats(sl);
    assert(st[5] == 2 && st[6] == 4 && st[7] == 0 && st[8] == 2);   // 2 partial runs of 2 units, 0 declines
    assert(sp[0] >= 1 && sp[1] >= 1 && sp[2] == 0);                 // split across partial slabs, 0 fresh-slab fallbacks
    assert(sl[0] == 2 && sl[1] == 0);                               // still 2 slabs, both now full
    for (int u = 8; u < 12; u++) {
        volatile uint8_t *q = (volatile uint8_t *)(uintptr_t)(base + (uint64_t)u * UNIT);
        assert(q[0] == 0 && q[UNIT - 1] == 0);
        q[0] = (uint8_t)(0x70 + u);
    }
    for (int u = 8; u < 12; u++) assert(*(volatile uint8_t *)(uintptr_t)(base + (uint64_t)u * UNIT) == (uint8_t)(0x70 + u));

    // Case B: Checkerboarded partial slab (free units 1 and 3: max contiguous run = 1, free_units = 2 >= RUN_FREE).
    // A 4-unit run falls back to 1 fresh OS slab (0 declines, sp[2] == 1).
    assert(plat_mem_decommit(base, 12 * UNIT));
    plat_mem_guest_slab_trim();
    assert(allocations == 0);
    assert(plat_mem_commit(base, 8 * UNIT));
    assert(plat_mem_back_hold(base, 4 * UNIT));
    assert(plat_mem_decommit(base + 1 * UNIT, UNIT) && plat_mem_decommit(base + 3 * UNIT, UNIT));
    assert(plat_mem_commit(base + 1 * UNIT, UNIT) && plat_mem_commit(base + 3 * UNIT, UNIT));
    ps5_mem_guest_slab_stats(sl);
    assert(sl[0] == 1 && sl[1] == 2);
    plat_mem_fault_run_stats(st);
    plat_mem_commit_split_stats(sp);
    assert(plat_mem_back_hold(base + 4 * UNIT, 4 * UNIT));
    plat_mem_fault_run_stats(st);
    plat_mem_commit_split_stats(sp);
    assert(st[5] == 1 && st[6] == 4 && st[7] == 0);   // 1 fresh-slab run of 4 units, 0 declines
    assert(sp[2] == 1);                               // fresh-slab fallback counted
    for (int u = 4; u < 8; u++) assert(*(volatile uint8_t *)(uintptr_t)(base + (uint64_t)u * UNIT + 5) == 0);

    assert(plat_mem_decommit(base, 8 * UNIT));
    plat_mem_guest_slab_trim();
    assert(!plat_mem_commit_split_mode(0) && !plat_mem_fault_run_mode(0) && !plat_mem_commit_run_mode(0) &&
           !plat_mem_guest_slab_mode(0));
    assert(allocations == 0);
    puts("commit split: partial-slab runs split with 0 declines and 0 new slabs; checkerboard falls back to fresh slab");
}

// MKW_BACK_HOLD_ORDER: plat_mem_back_hold_as holds write-watch before its backing loop so armed discarded units
// (e.g. MKW_TEXHEAP_HOOKS after vk_mem_cold_freeze + plat_mem_pack_range(discard=1) + thaw) batch-commit in runs
// with 0 prot_hold mprotects, while unaligned boundary pages outside [addr, addr + n) keep their armed protection.
static void test_back_hold_order(uint64_t base) {
    assert(allocations == 0);
    assert(!plat_mem_commit_run_mode(1));
    uint64_t pages[64];
    uint64_t st[10], costs0[PLAT_MEM_COST_N], costs1[PLAT_MEM_COST_N];
    pack_lo = base, pack_hi = base + 4 * UNIT;
    plat_mem_frozen_hook(pack_frozen);
    plat_mem_frozen_ms_hook(pack_frozen_ms);

    // Helper sequence: arm write-watch, freeze, discard via plat_mem_pack_range(discard=1), thaw -> unbacked + PW_ARMED.
    assert(plat_mem_commit(base, 4 * UNIT));
    assert(plat_mem_back_hold(base, 4 * UNIT));
    plat_mem_back_release(base, 4 * UNIT);

    // 1. With MKW_BACK_HOLD_ORDER=0: PW_ARMED blocks unit_fresh_batchable -> 0 commit runs, prot_hold > 0.
    assert(prot_watch_written(base, 4 * UNIT, pages, 64, 1, NULL) != UINT64_MAX);
    assert(plat_mem_protect(base, 4 * UNIT, PLAT_PROT_READ));
    pack_since = ((uint32_t)plat_now_ms() - 10000) | 1;
    PlatPackParams pp = {.target_bytes = 4 * UNIT, .cold_ms = 0, .discard = 1};
    assert(plat_mem_pack_range(base, base + 4 * UNIT, &pp) == 4 * UNIT);
    assert(plat_mem_protect(base, 4 * UNIT, PLAT_PROT_RW));
    assert(prot_watch_is_armed(base) && prot_watch_is_armed(base + 3 * UNIT));
    assert(!plat_mem_back_hold_order_mode(0));
    plat_mem_fault_run_stats(st);
    plat_mem_cost_ns(costs0);
    assert(plat_mem_back_hold(base, 4 * UNIT));
    plat_mem_fault_run_stats(st);
    plat_mem_cost_ns(costs1);
    assert(st[5] == 0);   // 0 commit runs (all 4 fell back to single-unit commits)
    assert(costs1[PLAT_MEM_COST_PROT_HOLD] > costs0[PLAT_MEM_COST_PROT_HOLD]);
    plat_mem_back_release(base, 4 * UNIT);

    // 2. Re-arm, freeze, discard, thaw, then enable MKW_BACK_HOLD_ORDER=1: 1 commit run of 4 units, 0 prot_hold.
    assert(prot_watch_written(base, 4 * UNIT, pages, 64, 1, NULL) != UINT64_MAX);
    assert(plat_mem_protect(base, 4 * UNIT, PLAT_PROT_READ));
    pack_since = ((uint32_t)plat_now_ms() - 10000) | 1;
    assert(plat_mem_pack_range(base, base + 4 * UNIT, &pp) == 4 * UNIT);
    assert(plat_mem_protect(base, 4 * UNIT, PLAT_PROT_RW));
    assert(prot_watch_is_armed(base) && prot_watch_is_armed(base + 3 * UNIT));
    assert(!plat_mem_back_hold_order_mode(1));
    plat_mem_fault_run_stats(st);
    plat_mem_cost_ns(costs0);
    assert(plat_mem_back_hold(base, 4 * UNIT));
    plat_mem_fault_run_stats(st);
    plat_mem_cost_ns(costs1);
    assert(st[5] == 1 && st[6] == 4);   // 1 batched commit run of all 4 units
    assert(costs1[PLAT_MEM_COST_PROT_HOLD] == costs0[PLAT_MEM_COST_PROT_HOLD]);
    assert(!prot_watch_is_armed(base) && !prot_watch_is_armed(base + 3 * UNIT));
    for (int u = 0; u < 4; u++) {
        volatile uint8_t *q = (volatile uint8_t *)(uintptr_t)(base + (uint64_t)u * UNIT);
        assert(q[0] == 0 && q[UNIT - 1] == 0);
        q[0] = (uint8_t)(0x90 + u);
        assert(q[0] == (uint8_t)(0x90 + u));
    }
    plat_mem_back_release(base, 4 * UNIT);

    // 3. Unaligned boundary: holding [base + 16 KiB, base + 2*UNIT) must leave outer [base, base + 16 KiB) armed.
    assert(prot_watch_written(base, 4 * UNIT, pages, 64, 1, NULL) != UINT64_MAX);
    assert(plat_mem_protect(base, 4 * UNIT, PLAT_PROT_READ));
    pack_since = ((uint32_t)plat_now_ms() - 10000) | 1;
    assert(plat_mem_pack_range(base, base + 4 * UNIT, &pp) == 4 * UNIT);
    assert(plat_mem_protect(base, 4 * UNIT, PLAT_PROT_RW));
    assert(plat_mem_back_hold(base + PS5_KERNEL_PAGE_SIZE, 2 * UNIT - PS5_KERNEL_PAGE_SIZE));
    assert(prot_watch_is_armed(base));                          // outer 16 KiB page stays armed
    assert(!prot_watch_is_armed(base + PS5_KERNEL_PAGE_SIZE));  // inner pages unarmed and writable
    assert(!prot_watch_is_armed(base + UNIT));
    *(volatile uint8_t *)(uintptr_t)(base + PS5_KERNEL_PAGE_SIZE) = 0x55;
    *(volatile uint8_t *)(uintptr_t)(base + UNIT) = 0x66;
    assert(*(volatile uint8_t *)(uintptr_t)(base + PS5_KERNEL_PAGE_SIZE) == 0x55);
    assert(*(volatile uint8_t *)(uintptr_t)(base + UNIT) == 0x66);
    plat_mem_back_release(base + PS5_KERNEL_PAGE_SIZE, 2 * UNIT - PS5_KERNEL_PAGE_SIZE);

    pack_lo = pack_hi = 0;
    assert(plat_mem_decommit(base, 4 * UNIT));
    assert(!plat_mem_back_hold_order_mode(0) && !plat_mem_commit_run_mode(0));
    assert(allocations == 0);
    puts("back hold order: armed discarded units batch-commit with 0 prot_hold; outer boundary page stays armed");
}

static void test_memory(void) {
    uint64_t boundary = sample + UNIT, tail = boundary - PAGE;
    uint64_t alias_end = RT_ALIAS_BASE + RT_ALIAS_SIZE;
    assert(plat_mem_reserve(RT_MODULE_BASE, RT_KERNEL_BASE - RT_MODULE_BASE, 0));
    assert(plat_mem_reserve(RT_KERNEL_BASE, RT_KERNEL_SIZE, 0));
    assert(plat_mem_reserve(RT_HOSTFN_BASE, RT_HOSTFN_SIZE, 0));
    assert(plat_mem_reserve(RT_ALIAS_BASE, RT_ALIAS_SIZE, 1));
    assert(plat_mem_reserve(RT_LOW_BASE, RT_LOW_SIZE, 1));
    test_early_batch(RT_ALIAS_BASE);
    test_backing_release(RT_ALIAS_BASE + 4 * UNIT);
    test_pack(RT_ALIAS_BASE + 8 * UNIT);
    test_unpack_par(RT_ALIAS_BASE + 64 * UNIT);
    test_pack_overwrite(RT_ALIAS_BASE + 96 * UNIT);
    test_oom_wait(RT_ALIAS_BASE + 192 * UNIT);
    test_realloc_wait();
    // Batched fresh-unit commit (ps5_mem_commit_run): 6 units backed in one alloc+map call, all zero, single-unit
    // decommit still releases cleanly afterwards; then sequential write faults batch after 2 committed predecessors.
    // MKW_COMMIT_RUN switches it on (default off).
    {
        assert(!plat_mem_commit_run_mode(1));
        uint64_t base = RT_ALIAS_BASE + 104 * UNIT;
        assert(plat_mem_commit(base, 6 * UNIT));
        unsigned before = __atomic_load_n(&alloc_calls, __ATOMIC_RELAXED);
        assert(plat_mem_back_hold(base, 6 * UNIT));
        assert(__atomic_load_n(&alloc_calls, __ATOMIC_RELAXED) == before + 1);
        for (size_t i = 0; i < 6 * UNIT; i += 4096) assert(*(volatile uint64_t *)(uintptr_t)(base + i) == 0);
        // Individual unit decommit from a multi-unit allocation still works.
        assert(plat_mem_decommit(base + UNIT, UNIT));
        assert(plat_mem_decommit(base, 6 * UNIT));
        // Sequential write walk: units 0 and 1 back individually, unit 2 triggers batched commit of units 2..5.
        assert(plat_mem_commit(base, 6 * UNIT));
        before = __atomic_load_n(&alloc_calls, __ATOMIC_RELAXED);
        for (int u = 0; u < 6; u++) *(volatile uint8_t *)(uintptr_t)(base + (uint64_t)u * UNIT) = (uint8_t)(u + 1);
        assert(__atomic_load_n(&alloc_calls, __ATOMIC_RELAXED) == before + 3);   // u0, u1, then [u2..u5] in 1 call
        for (int u = 0; u < 6; u++) assert(*(volatile uint8_t *)(uintptr_t)(base + (uint64_t)u * UNIT) == (uint8_t)(u + 1));
        assert(plat_mem_decommit(base, 6 * UNIT));
    }
    // pk_bounces reset on decommit + backoff=0 (texfree_pack) repacking a bounced unit.
    {
        uint64_t base = RT_ALIAS_BASE + 112 * UNIT;
        static uint8_t want[UNIT];
        fill_text(want, 19);
        assert(plat_mem_commit(base, UNIT) && plat_mem_back(base, UNIT));
        memcpy((void *)(uintptr_t)base, want, UNIT);
        assert(plat_mem_protect(base, UNIT, PLAT_PROT_READ));
        pack_lo = base, pack_hi = base + UNIT;
        pack_since = ((uint32_t)plat_now_ms() - 10000) | 1;
        plat_mem_frozen_hook(pack_frozen);
        plat_mem_frozen_ms_hook(pack_frozen_ms);
        PlatPackParams pp = {.target_bytes = 4 * UNIT, .store_cap = 64ull << 20, .cold_ms = 5000, .backoff = 2};
        assert(plat_mem_pack_range(base, base + UNIT, &pp) > 0);
        // Read unpacks it and sets pk_bounces = 1; backoff=2 now skips it.
        assert(!memcmp((void *)(uintptr_t)base, want, UNIT));
        assert(plat_mem_pack_range(base, base + UNIT, &pp) == 0);
        // backoff=0 (texfree_pack path) still packs it once cold (wait 2 ms past pk_unpack_ms's | 1 odd rounding).
        plat_sleep_ns(2000000);
        pp.backoff = 0, pp.cold_ms = 0;
        assert(plat_mem_pack_range(base, base + UNIT, &pp) > 0);
        assert(!memcmp((void *)(uintptr_t)base, want, UNIT));
        // Decommit clears pk_bounces so fresh data at the same VA packs under backoff=2 again.
        assert(plat_mem_decommit(base, UNIT));
        assert(plat_mem_commit(base, UNIT) && plat_mem_back(base, UNIT));
        memcpy((void *)(uintptr_t)base, want, UNIT);
        assert(plat_mem_protect(base, UNIT, PLAT_PROT_READ));
        pp.backoff = 2, pp.cold_ms = 5000;
        assert(plat_mem_pack_range(base, base + UNIT, &pp) > 0);
        pack_lo = pack_hi = 0;
        assert(plat_mem_decommit(base, UNIT));
        plat_mem_pack_collect();
    }
    // PlatPackParams.discard (MKW_PACK_TEXFREE_DISCARD): releases incompressible units without ZSTD or store slabs,
    // drops pre-existing PackBlobs, and refuses young or unfrozen units.
    {
        uint64_t base = RT_ALIAS_BASE + 114 * UNIT;
        static uint8_t rand_buf[UNIT], comp_buf[UNIT];
        uint32_t rng = 0x12345678u;
        for (size_t i = 0; i < UNIT; i++) {
            rng ^= rng << 13, rng ^= rng >> 17, rng ^= rng << 5;
            rand_buf[i] = (uint8_t)rng;
        }
        fill_text(comp_buf, 23);
        assert(plat_mem_commit(base, 2 * UNIT) && plat_mem_back(base, 2 * UNIT));
        memcpy((void *)(uintptr_t)base, rand_buf, UNIT);
        memcpy((void *)(uintptr_t)(base + UNIT), comp_buf, UNIT);
        assert(plat_mem_protect(base, 2 * UNIT, PLAT_PROT_READ));
        pack_lo = base, pack_hi = base + 2 * UNIT;
        pack_since = ((uint32_t)plat_now_ms() - 10000) | 1;
        plat_mem_frozen_hook(pack_frozen);
        plat_mem_frozen_ms_hook(pack_frozen_ms);
        // Normal ZSTD pack skips unit 0 (incompressible SK_RATIO) and packs unit 1 into store.
        PlatPackParams pp = {.target_bytes = 4 * UNIT, .store_cap = 64ull << 20, .cold_ms = 2000, .backoff = 0};
        uint64_t f0 = plat_mem_pack_range(base, base + UNIT, &pp);
        assert(f0 == 0);   // rejected by SK_RATIO
        assert(plat_mem_pack_range(base + UNIT, base + 2 * UNIT, &pp) > 0);
        // Young discard refuses both units.
        PlatPackParams dp = {.target_bytes = 4 * UNIT, .store_cap = 0, .cold_ms = 60000, .discard = 1};
        assert(plat_mem_pack_range(base, base + 2 * UNIT, &dp) == 0);
        // Cold discard releases incompressible unit 0 (full UNIT, bypassing SK_RATIO and store_cap=0) AND drops unit 1's PackBlob.
        dp.cold_ms = 2000;
        assert(plat_mem_pack_range(base, base + UNIT, &dp) == UNIT);
        assert(plat_mem_pack_range(base + UNIT, base + 2 * UNIT, &dp) > 0);
        plat_mem_pack_collect();
        // Reading both discarded units commits fresh zeros (not old rand_buf / comp_buf).
        for (size_t i = 0; i < UNIT; i++) {
            assert(((const uint8_t *)(uintptr_t)base)[i] == 0);
            assert(((const uint8_t *)(uintptr_t)(base + UNIT))[i] == 0);
        }
        // Unfrozen unit is never discarded.
        assert(plat_mem_protect(base, UNIT, PLAT_PROT_RW));
        memcpy((void *)(uintptr_t)base, rand_buf, UNIT);
        assert(plat_mem_protect(base, UNIT, PLAT_PROT_READ));
        pack_lo = pack_hi = 0;
        assert(plat_mem_pack_range(base, base + UNIT, &dp) == 0);
        assert(!memcmp((void *)(uintptr_t)base, rand_buf, UNIT));
        assert(plat_mem_decommit(base, 2 * UNIT));
        plat_mem_pack_collect();
    }
    // Discard with MKW_DECOMMIT_RUN (pk_discard_run): 4 dead units go back in one unmap and read back zero; a unit
    // written meanwhile (thawed: read-write) ends the run and keeps its bytes.
    {
        uint64_t base = RT_ALIAS_BASE + 116 * UNIT;
        static uint8_t keep[UNIT];
        fill_text(keep, 29);
        assert(!plat_mem_decommit_run_mode(1));
        assert(plat_mem_commit(base, 4 * UNIT) && plat_mem_back(base, 4 * UNIT));
        for (int u = 0; u < 4; u++) memset((void *)(uintptr_t)(base + (uint64_t)u * UNIT), 0x40 + u, UNIT);
        assert(plat_mem_protect(base, 4 * UNIT, PLAT_PROT_READ));
        pack_lo = base, pack_hi = base + 4 * UNIT;
        pack_since = ((uint32_t)plat_now_ms() - 10000) | 1;
        plat_mem_frozen_hook(pack_frozen);
        plat_mem_frozen_ms_hook(pack_frozen_ms);
        PlatPackParams dp = {.target_bytes = 8 * UNIT, .store_cap = 0, .cold_ms = 2000, .discard = 1};
        unsigned before = __atomic_load_n(&munmap_calls, __ATOMIC_RELAXED);
        assert(plat_mem_pack_range(base, base + 4 * UNIT, &dp) == 4 * UNIT);
        unsigned unmaps = __atomic_load_n(&munmap_calls, __ATOMIC_RELAXED) - before;
        assert(unmaps >= 1 && unmaps <= 2);   // the run's unmap (+ one only if its reservation landed elsewhere)
        for (size_t i = 0; i < 4 * UNIT; i += 4096) assert(((const uint8_t *)(uintptr_t)base)[i] == 0);
        // Unit 1 written (read-write) breaks the run: units 0, 2 and 3 go one by one, unit 1 keeps its bytes.
        assert(plat_mem_protect(base, 4 * UNIT, PLAT_PROT_RW));
        memcpy((void *)(uintptr_t)(base + UNIT), keep, UNIT);
        assert(plat_mem_protect(base, UNIT, PLAT_PROT_READ));
        assert(plat_mem_protect(base + 2 * UNIT, 2 * UNIT, PLAT_PROT_READ));
        assert(plat_mem_pack_range(base, base + 4 * UNIT, &dp) == 3 * UNIT);   // 0 alone, then 2-3 as a run
        assert(!memcmp((void *)(uintptr_t)(base + UNIT), keep, UNIT));
        pack_lo = pack_hi = 0;
        assert(plat_mem_decommit(base, 4 * UNIT));
        assert(!plat_mem_decommit_run_mode(0));
        plat_mem_pack_collect();
    }
    // MKW_DMEM_ZONE: top-down packing in 2-unit steps leaves the low physical range contiguous and reuses high holes.
    {
        assert(!plat_mem_commit_run_mode(0));
        assert(!ps5_mem_dmem_zone(1));
        uint64_t base = RT_ALIAS_BASE + 120 * UNIT;
        assert(plat_mem_commit(base, 7 * UNIT));
        for (int u = 0; u < 6; u++) assert(plat_mem_back(base + (uint64_t)u * UNIT, UNIT));
        // Units 0..9 (bottom 10) must stay completely free; top 6 (10..15) are occupied.
        int64_t free_phys = -1;
        size_t free_avail = 0;
        assert(!sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), UNIT, &free_phys, &free_avail));
        assert(free_phys == 0 && free_avail == 10 * UNIT);
        // Free the first unit (which landed in the top 2-unit band) and allocate a 7th: must reuse the high hole.
        assert(plat_mem_decommit(base, UNIT));
        assert(plat_mem_back(base + 6 * UNIT, UNIT));
        assert(!sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), UNIT, &free_phys, &free_avail));
        assert(free_phys == 0 && free_avail == 10 * UNIT);
        assert(plat_mem_decommit(base + UNIT, 6 * UNIT));
        assert(!ps5_mem_dmem_zone(0));
    }
    test_state_decommit_race(RT_ALIAS_BASE + 128 * UNIT);
    test_commit_run_concurrent(RT_ALIAS_BASE + 136 * UNIT);
    test_guest_slab(RT_ALIAS_BASE + 144 * UNIT);
    test_dmem_bestfit(RT_ALIAS_BASE + 144 * UNIT);
    test_fault_run(RT_ALIAS_BASE + 160 * UNIT);
    test_commit_split(RT_ALIAS_BASE + 160 * UNIT);
    // MKW_UNPACK_YIELD: the same walk through packed units with the helpers yielding to faults: every byte as written
    assert(!plat_mem_unpack_yield_mode(1));
    test_unpack_par(RT_ALIAS_BASE + 64 * UNIT);
    assert(!plat_mem_unpack_yield_mode(0));
    {
        uint64_t y[2];
        plat_mem_unpack_yield_stats(y);
        printf("unpack yield: helpers unpacked ahead, every byte as written; put back %llu, left to a fault %llu\n",
               (unsigned long long)y[0], (unsigned long long)y[1]);
    }
    test_pack_watch(RT_ALIAS_BASE + 24 * UNIT);
    test_cold_census(RT_ALIAS_BASE + 32 * UNIT);
    test_prot_watch_subpage(RT_ALIAS_BASE + 48 * UNIT);
    test_back_hold_order(RT_ALIAS_BASE + 176 * UNIT);
    test_zero_pool(RT_ALIAS_BASE + 52 * UNIT);
    test_decommit_run(RT_ALIAS_BASE + 56 * UNIT);
    test_fill_window(RT_ALIAS_BASE + 64 * UNIT);
    assert(!allocations && !plat_mem_reserve(sample, UNIT, 0));
    assert(!plat_mem_reserve(hint, UNIT, 0));
    assert(!plat_mem_reserve(unexpected, UNIT, 0) && !plat_mem_commit(unexpected, PAGE));

    state(alias_end, RT_LOW_BASE + PAGE, PLAT_MEM_FREE, RT_LOW_BASE);
    state(RT_ALIAS_BASE, alias_end, PLAT_MEM_RESERVED, alias_end);
    // Demand backing: commit records RW state without allocating physical DMEM yet.
    assert(plat_mem_commit(tail, PAGE) && allocations == 0);
    assert(!plat_mem_protect(tail, 2 * PAGE, PLAT_PROT_READ));
    state(tail, boundary, PLAT_PROT_RW, boundary);
    assert(plat_mem_commit(tail, 2 * PAGE) && allocations == 0);
    state(RT_ALIAS_BASE, alias_end, PLAT_MEM_RESERVED, tail);
    state(tail, alias_end, PLAT_PROT_RW, boundary + PAGE);
    // First touch triggers SIGSEGV demand-backing for the unit, zeroing it first.
    *(volatile unsigned char *)(uintptr_t)(boundary - 1) = 0xa5;
    assert(allocations == 1);
    *(volatile unsigned char *)(uintptr_t)boundary = 0x5a;
    assert(allocations == 2);
    assert(plat_mem_protect(tail, PAGE, PLAT_PROT_READ));
    unsigned char bytes[2] = {0};
    assert(plat_mem_read(boundary - 1, bytes, sizeof bytes) && bytes[0] == 0xa5 && bytes[1] == 0x5a);
    assert(plat_mem_protect(tail, PAGE, PLAT_PROT_NONE));
    assert(!plat_mem_read(boundary - 1, bytes, sizeof bytes) && bytes[0] == 0xa5 && bytes[1] == 0x5a);
    uint64_t written, populated[1][2];
    assert(!plat_mem_readable(UINT64_MAX, 2));
    assert(plat_mem_written(tail, PAGE, &written, 1, 0) == 1 && written == tail);
    assert(plat_mem_populated(tail, PAGE, populated, 1) == 1 && populated[0][0] == tail && populated[0][1] == tail + PAGE);

    // Protect-before-back + explicit plat_mem_back() + decommit before back.
    assert(plat_mem_commit(RT_MODULE_BASE, 3 * PAGE) && allocations == 2);
    assert(plat_mem_protect(RT_MODULE_BASE, 2 * PAGE, PLAT_PROT_READ) && allocations == 2);
    state(RT_MODULE_BASE, RT_MODULE_BASE + UNIT, PLAT_PROT_READ, RT_MODULE_BASE + 2 * PAGE);
    assert(plat_mem_back(RT_MODULE_BASE, 3 * PAGE) && allocations == 3);
    *(volatile unsigned char *)(uintptr_t)(RT_MODULE_BASE + 2 * PAGE) = 0x21;
    assert(plat_mem_read(RT_MODULE_BASE + 2 * PAGE, bytes, 1) && bytes[0] == 0x21);
    assert(plat_mem_decommit(RT_MODULE_BASE, 3 * PAGE) && allocations == 2);
    state(RT_MODULE_BASE, RT_MODULE_BASE + UNIT, PLAT_MEM_RESERVED, RT_MODULE_BASE + UNIT);

    // Fault and watch hooks fire on protection violations of backed pages.
    plat_mem_fault_hook(test_fault_hook);
    plat_mem_watch_hook(test_watch_hook);
    hook_fault_ret = 1;
    *(volatile unsigned char *)(uintptr_t)tail = 0x11; // tail is PLAT_PROT_NONE -> fault_hook
    assert(hook_fault_addr == tail);
    assert(plat_mem_protect(tail, PAGE, PLAT_PROT_NONE));
    hook_fault_ret = 0;
    hook_watch_ret = 1;
    *(volatile unsigned char *)(uintptr_t)tail = 0x12; // fault_hook returns 0 -> watch_hook
    assert(hook_watch_addr == tail && hook_watch_rip != 0);
    plat_mem_fault_hook(NULL);
    plat_mem_watch_hook(NULL);
    (void)hook_crash_addr;

    // Partial decommit clears only the slice being reused, and recommit comes back zeroed.
    assert(plat_mem_commit(tail - PAGE, PAGE));
    *(volatile unsigned char *)(uintptr_t)(tail - PAGE) = 0x31;
    assert(plat_mem_decommit(tail, PAGE) && allocations == 2);
    assert(plat_mem_commit(tail, PAGE) && allocations == 2);
    assert(plat_mem_read(tail, bytes, 1) && !bytes[0]);
    assert(plat_mem_read(tail - PAGE, bytes, 1) && bytes[0] == 0x31);
    assert(plat_mem_decommit(tail - PAGE, PAGE));
    lose_slot = true;
    assert(!plat_mem_decommit(tail, PAGE) && allocations == 1);
    state(sample, boundary + PAGE, PLAT_MEM_FREE, boundary);
    assert(!plat_mem_commit(tail, PAGE) && !plat_mem_readable(tail, 1));
    assert(plat_mem_read(boundary, bytes, 1) && bytes[0] == 0x5a);

    // Backing failure in fault_handler must NOT call fault_hook/watch_hook; it must invoke crash_hook and exit.
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        for (size_t i = 0; i < sizeof units; ++i) units[i] = true; // exhaust DMEM
        hook_fault_addr = 0;
        hook_watch_addr = 0;
        hook_fault_ret = 1; // would loop forever if fault_handler fell through to thaw_fault
        hook_watch_ret = 1;
        plat_mem_fault_hook(test_fault_hook);
        plat_mem_watch_hook(test_watch_hook);
        plat_crash_hook(test_oom_crash_hook);
        assert(plat_mem_commit(RT_LOW_BASE, PAGE));
        *(volatile unsigned char *)(uintptr_t)RT_LOW_BASE = 0x77;
        _exit(99);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 42);

    uint64_t host = (uintptr_t)plat_mem_alloc(3 * PS5_KERNEL_PAGE_SIZE);
    assert(host);
    uint64_t aligned = (host + PS5_KERNEL_PAGE_SIZE - 1) & ~(uint64_t)(PS5_KERNEL_PAGE_SIZE - 1);
    assert(!plat_mem_protect(aligned, PAGE, PLAT_PROT_READ));
    assert(plat_mem_protect(aligned, PS5_KERNEL_PAGE_SIZE, PLAT_PROT_READ));
    state(aligned, aligned + PS5_KERNEL_PAGE_SIZE, PLAT_PROT_READ, aligned + PS5_KERNEL_PAGE_SIZE);
    void *small = plat_aligned_alloc(53, 64);
    assert(small && !((uintptr_t)small % 64));
    plat_aligned_free(small);

    assert(ps5_guest_memory_shutdown() && !allocations);
    assert(!plat_mem_reserve(RT_LOW_BASE, UNIT, 0));
    assert(*(volatile unsigned char *)(uintptr_t)sample == 0x6d);
    assert(!munmap((void *)(uintptr_t)sample, UNIT));
    void *lo, *hi;
    uint32_t prot;
    assert(sceKernelQueryMemoryProtection((void *)(uintptr_t)unexpected, &lo, &hi, &prot));
    assert(sceKernelQueryMemoryProtection((void *)(uintptr_t)boundary, &lo, &hi, &prot));
}

static void *test_contended_lock(void *arg) {
    PlatMutex *lock = arg;
    assert(!plat_mutex_trylock(lock));
    assert(plat_mutex_trylock_shared(lock));
    plat_mutex_unlock_shared(lock);
    return NULL;
}

// MKW_PS5_FAST_LOCK under load: writers and readers on a few locks. A lost wakeup hangs here (the test's timeout); a
// broken exclusion shows in the counters, which only the holders of the lock may touch.
enum { FL_LOCKS = 3, FL_THREADS = 8, FL_ROUNDS = 60000 };
static PlatMutex fl_lock[FL_LOCKS];
static uint64_t fl_a[FL_LOCKS], fl_b[FL_LOCKS], fl_writes;
static void *fast_lock_worker(void *arg) {
    uint64_t r = (uintptr_t)arg * 2654435761u + 1;
    for (int i = 0; i < FL_ROUNDS; i++) {
        r ^= r << 13, r ^= r >> 7, r ^= r << 17;
        int k = (int)(r % FL_LOCKS);
        if (r >> 60 < 5) {
            plat_mutex_lock(&fl_lock[k]);
            fl_a[k]++;
            if (!(r >> 20 & 15)) sched_yield();
            fl_b[k]++;
            __atomic_fetch_add(&fl_writes, 1, __ATOMIC_RELAXED);
            plat_mutex_unlock(&fl_lock[k]);
        } else if (r >> 56 & 1 || !plat_mutex_trylock_shared(&fl_lock[k])) {
            plat_mutex_lock_shared(&fl_lock[k]);
            assert(fl_a[k] == fl_b[k]);
            if (!(r >> 20 & 31)) sched_yield();
            assert(fl_a[k] == fl_b[k]);
            plat_mutex_unlock_shared(&fl_lock[k]);
        } else {
            assert(fl_a[k] == fl_b[k]);
            plat_mutex_unlock_shared(&fl_lock[k]);
        }
    }
    return NULL;
}
static void test_fast_lock(void) {
    plat_lock_fast_mode(1);
    pthread_t t[FL_THREADS];
    for (uintptr_t i = 0; i < FL_THREADS; i++) assert(!pthread_create(&t[i], NULL, fast_lock_worker, (void *)(i + 1)));
    for (int i = 0; i < FL_THREADS; i++) assert(!pthread_join(t[i], NULL));
    uint64_t sum = 0;
    for (int k = 0; k < FL_LOCKS; k++) assert(fl_a[k] == fl_b[k]), sum += fl_a[k];
    assert(sum == fl_writes && sum);
    plat_lock_fast_mode(0);
    puts("fast lock: eight threads, three locks: no hang, exclusion held");
}

// ps5_spin_lock (the fault path's spin locks): exclusion under contention, on a byte lock and on an int one (a unit's
// lock); and a long hold puts its waiters to sleep instead of keeping their CPUs. The console's hang (30/11/2026) needs a
// scheduler that never gives a ready holder a CPU back, which Linux's does not reproduce: the waiters' CPU time stands in.
enum { SL_THREADS = 8, SL_ROUNDS = 20000, SL_HOLD_MS = 40 };
static char sl_byte;
static volatile int sl_int;
static uint64_t sl_a, sl_b;
static volatile int sl_go;
static uint64_t sl_cpu_ns[SL_THREADS];
static uint64_t thread_cpu_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static void *spin_worker(void *arg) {
    uintptr_t i = (uintptr_t)arg;
    for (int r = 0; r < SL_ROUNDS; r++) {
        volatile void *l = (r + i) & 1 ? (volatile void *)&sl_byte : (volatile void *)&sl_int;
        uint64_t *v = (r + i) & 1 ? &sl_a : &sl_b;
        ps5_spin_lock(l);
        uint64_t x = *v;
        if (!(r & 255)) sched_yield();   // a holder off its CPU now and then
        *v = x + 1;
        ps5_spin_unlock(l);
    }
    return NULL;
}
static void *spin_waiter(void *arg) {
    uintptr_t i = (uintptr_t)arg;
    while (!__atomic_load_n(&sl_go, __ATOMIC_ACQUIRE)) sched_yield();
    uint64_t c0 = thread_cpu_ns();
    ps5_spin_lock(&sl_byte);
    sl_cpu_ns[i] = thread_cpu_ns() - c0;
    ps5_spin_unlock(&sl_byte);
    return NULL;
}
static void test_spin_lock(void) {
    pthread_t t[SL_THREADS];
    for (uintptr_t i = 0; i < SL_THREADS; i++) assert(!pthread_create(&t[i], NULL, spin_worker, (void *)i));
    for (int i = 0; i < SL_THREADS; i++) assert(!pthread_join(t[i], NULL));
    assert(sl_a + sl_b == (uint64_t)SL_THREADS * SL_ROUNDS && !sl_byte && !sl_int);
    uint64_t before[PS5_COMMIT_N], after[PS5_COMMIT_N];
    ps5_mem_commit_times(before);
    ps5_spin_lock(&sl_byte);   // held for SL_HOLD_MS while SL_THREADS threads wait
    for (uintptr_t i = 0; i < SL_THREADS; i++) assert(!pthread_create(&t[i], NULL, spin_waiter, (void *)i));
    __atomic_store_n(&sl_go, 1, __ATOMIC_RELEASE);
    struct timespec hold = {0, SL_HOLD_MS * 1000000l};
    while (nanosleep(&hold, &hold)) {}
    ps5_spin_unlock(&sl_byte);
    uint64_t worst = 0;
    for (int i = 0; i < SL_THREADS; i++) {
        assert(!pthread_join(t[i], NULL));
        if (sl_cpu_ns[i] > worst) worst = sl_cpu_ns[i];
    }
    ps5_mem_commit_times(after);
    uint64_t sleeps = after[PS5_COMMIT_SPIN_SLEEPS] - before[PS5_COMMIT_SPIN_SLEEPS];
    uint64_t waited = after[PS5_COMMIT_SPIN_NS] - before[PS5_COMMIT_SPIN_NS];
    // a pure spin keeps each waiter on its CPU for the whole hold (40 ms each); sleeping, ~0.2 ms of spin and the sleeps'
    // system calls
    assert(worst < SL_HOLD_MS * 1000000ull / 4);
    assert(sleeps >= SL_THREADS && waited >= (uint64_t)SL_THREADS * SL_HOLD_MS * 1000000ull / 2);
    printf("spin lock: %d threads x %d rounds exclusive; %d waiters behind a %d ms hold slept %llu times, "
           "most CPU %.2f ms\n", SL_THREADS, SL_ROUNDS, SL_THREADS, SL_HOLD_MS, (unsigned long long)sleeps,
           worst / 1e6);
}

// ps5_spin_times: a wait is counted under the lock it was for, and only there.
static void *spin_id_waiter(void *arg) {
    (void)arg;
    ps5_spin_lock_id(&sl_byte, PS5_SPIN_DCTX);
    ps5_spin_unlock(&sl_byte);
    return NULL;
}
static void test_spin_ids(void) {
    uint64_t b[2 * PS5_SPIN_N], a[2 * PS5_SPIN_N], c[PLAT_MEM_COST_N];
    ps5_spin_times(b);
    ps5_spin_lock_id(&sl_byte, PS5_SPIN_FW);   // taken at once: no wait to count
    pthread_t t;
    assert(!pthread_create(&t, NULL, spin_id_waiter, NULL));
    struct timespec hold = {0, 5000000l};
    while (nanosleep(&hold, &hold)) {}
    ps5_spin_unlock(&sl_byte);
    assert(!pthread_join(t, NULL));
    ps5_spin_times(a);
    assert(a[PS5_SPIN_DCTX] - b[PS5_SPIN_DCTX] >= 2500000ull && a[PS5_SPIN_N + PS5_SPIN_DCTX] > b[PS5_SPIN_N + PS5_SPIN_DCTX]);
    for (int i = 0; i < PS5_SPIN_N; i++)
        if (i != PS5_SPIN_DCTX) assert(a[i] == b[i]);
    plat_mem_cost_ns(c);
    assert(c[PLAT_MEM_COST_SPIN_DCTX] == a[PS5_SPIN_DCTX]);
    puts("spin ids: a wait counted under its lock only");
}

// The log's total of free direct memory adds up every free area, not only the largest.
static void test_dmem_scan(void) {
    bool saved[sizeof units];
    memcpy(saved, units, sizeof units);
    memset(units, 1, sizeof units);
    // Free: unit 1, units 3-4 and units 6-9 (the model's direct memory is 1 MiB, so the MiB total only rounds to 0).
    units[1] = units[3] = units[4] = units[6] = units[7] = units[8] = units[9] = false;
    char out[384];
    plat_mem_backed_summary(out, sizeof out);
    assert(strstr(out, "all free areas: 0 MiB in 3,"));
    // MKW_BENCH's sampler (plat_mem_pressure) adds up the same areas on its own scan buffer, and reads the largest
    PlatMemPressure p;
    plat_mem_pressure(&p);
    assert(p.dmem_free == 7 * (int64_t)UNIT && p.dmem_largest == 4 * (int64_t)UNIT);
    assert(p.guest_backed >= 0 && p.flex_free == (256ll << 20));
    assert(p.pt_cpu_free == 12000 && p.pt_cpu_total == 16384 && p.pt_gpu_free == 12000 && p.pt_gpu_total == 16384);
    memcpy(units, saved, sizeof units);
    puts("dmem scan: three free areas found, by the log and by plat_mem_pressure");
}

static void test_io_and_mutex(void) {
    uint64_t size;
    uint8_t *bytes = plat_file_read("binary", &size);
    assert(bytes && size == 8 && !memcmp(bytes, "mkw\0test", 9));
    free(bytes);
    assert(!plat_file_read("empty", &size) && !size);
    assert(!plat_file_read(".", &size) && !size);
    plat_file_mkdir_p("test\\nested");
    assert(plat_dir_exists("test/nested") && !plat_file_exists("test/nested"));
    assert(plat_file_size("binary") == 8 && plat_file_size("missing") < 0);
    uint64_t before = plat_now_ns();
    plat_sleep_ns(1000);
    assert(plat_now_ns() >= before + 1000);

    PlatMutex lock = PLAT_MUTEX_INIT;
    pthread_t thread;
    plat_mutex_lock_shared(&lock);
    assert(!pthread_create(&thread, NULL, test_contended_lock, &lock));
    assert(!pthread_join(thread, NULL));
    plat_mutex_unlock_shared(&lock);
    assert(plat_mutex_trylock(&lock));
    plat_mutex_unlock(&lock);
}

// plat_fault_step (fault_guard.c, MKW_EARLY_SIBLING_STEP): a fault hook opens the page and asks for one instruction;
// the access completes with the page's bytes, and the page is closed again right after it, so the next access faults.
static uint64_t step_page;
static volatile unsigned step_faults, step_closes;   // (changed in the signal handlers: volatile, or -O2 keeps them in registers across the faulting read)
static void step_close(uint64_t page) {
    assert(page == step_page && !mprotect((void *)(uintptr_t)page, PS5_KERNEL_PAGE_SIZE, PROT_NONE));
    step_closes++;
}
static int step_hook(uint64_t addr) {
    if (addr - step_page >= PS5_KERNEL_PAGE_SIZE) return 0;
    step_faults++;
    assert(plat_fault_step(step_close, step_page));
    assert(!mprotect((void *)(uintptr_t)step_page, PS5_KERNEL_PAGE_SIZE, PROT_READ | PROT_WRITE));
    return 1;
}

static void test_fault_step(void) {
    plat_mem_fault_hook(step_hook);   // (installs the handlers, SIGTRAP's and its self-test too)
    assert(plat_fault_step_init() == 1);
    void *m = mmap(NULL, PS5_KERNEL_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(m != MAP_FAILED);
    step_page = (uintptr_t)m;
    ((volatile unsigned char *)m)[PAGE + 5] = 0x5a;
    assert(!mprotect(m, PS5_KERNEL_PAGE_SIZE, PROT_NONE));
    for (unsigned i = 1; i <= 3; i++) {
        assert(((volatile unsigned char *)m)[PAGE + 5] == 0x5a);
        assert(step_faults == i && step_closes == i);
    }
    plat_mem_fault_hook(NULL);
    assert(!munmap(m, PS5_KERNEL_PAGE_SIZE));
    puts("fault step: three reads of a closed page went through, each closing it again after its instruction");
}

// plat_fault_emulate_load (fault_guard.c, MKW_EARLY_SIBLING_EMU): a load from a closed page is emulated by the fault
// hook, which reads through the protection (here: opens and closes the page around the copy, as memory_early.c's
// sibling_read does) and the page stays closed: every read faults. The forms of the PS5 race's six reader sites, then
// SIB addressing, sign extension and a byte load that keeps the register's upper bytes.
static uint64_t emu_page;
static volatile unsigned emu_faults;
static int emu_read(uint64_t ea, size_t n, void *dst) {
    assert(!mprotect((void *)(uintptr_t)emu_page, PS5_KERNEL_PAGE_SIZE, PROT_READ));
    memcpy(dst, (const void *)(uintptr_t)ea, n);
    assert(!mprotect((void *)(uintptr_t)emu_page, PS5_KERNEL_PAGE_SIZE, PROT_NONE));
    return 1;
}
static int emu_hook(uint64_t addr) {
    if (addr - emu_page >= PS5_KERNEL_PAGE_SIZE) return 0;
    emu_faults++;
    assert(plat_fault_emulate_load(addr, 0, emu_read));
    return 1;
}

static void test_fault_emulate(void) {
    // the code bytes from the executable's file, as the PS5 reads them (its text is execute-only): this test's ELF
    Dl_info self;
    assert(dladdr((void *)test_fault_emulate, &self) && self.dli_fbase);
    assert(plat_code_file_init("/proc/self/exe", (uintptr_t)self.dli_fbase) && plat_code_check());
    assert(!plat_code_file_init("/proc/self/maps", 0));   // (not an ELF: refused, the file reads kept)
    plat_mem_fault_hook(emu_hook);
    uint8_t *m = mmap(NULL, PS5_KERNEL_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(m != MAP_FAILED);
    emu_page = (uintptr_t)m;
    uint8_t *b = m + PAGE;   // (the sibling 4 KiB page)
    for (int i = 0; i < 0x200; i++) b[i] = (uint8_t)(0x80 + i);
    memcpy(b + 0x10, &(uint64_t){0x1122334455667788ull}, 8);
    memcpy(b + 0x100, &(uint64_t){0x99aabbccddeeff00ull}, 8);
    memcpy(m + 0x3000 + 0x8a0, &(uint32_t){0xdeadbeef}, 4);
    assert(!mprotect(m, PS5_KERNEL_PAGE_SIZE, PROT_NONE));
    uint64_t r, base = (uintptr_t)b;
    unsigned f = emu_faults;
    __asm__ volatile("movq %1, %%rax\n\tmovq 0x10(%%rax), %%rax\n\tmovq %%rax, %0" : "=r"(r) : "r"(base) : "rax", "memory");
    assert(r == 0x1122334455667788ull && emu_faults == ++f);   // 48 8b 40 10
    __asm__ volatile("movq %1, %%rdi\n\tmovq $-1, %%r9\n\tmovzbl 0x4a(%%rdi), %%r9d\n\tmovq %%r9, %0" : "=r"(r) : "r"(base) : "rdi", "r9", "memory");
    assert(r == (uint8_t)(0x80 + 0x4a) && emu_faults == ++f);   // 44 0f b6 4f 4a
    __asm__ volatile("movq %1, %%r13\n\tmovq $-1, %%rax\n\tmovl 0x58a0(%%r13), %%eax\n\tmovq %%rax, %0" : "=r"(r) : "r"((uintptr_t)m - 0x58a0 + 0x38a0) : "rax", "r13", "memory");
    assert(r == 0xdeadbeef && emu_faults == ++f);   // 41 8b 85 a0 58 00 00
    __asm__ volatile("movq %1, %%rax\n\tmovq $-1, %%rcx\n\tmovzwl 0x8(%%rax), %%ecx\n\tmovq %%rcx, %0" : "=r"(r) : "r"(base) : "rax", "rcx", "memory");
    assert(r == (uint16_t)(0x88 | 0x89 << 8) && emu_faults == ++f);   // 0f b7 48 08
    __asm__ volatile("movq %1, %%rcx\n\tmovq 0x100(%%rcx), %%rcx\n\tmovq %%rcx, %0" : "=r"(r) : "r"(base) : "rcx", "memory");
    assert(r == 0x99aabbccddeeff00ull && emu_faults == ++f);   // 48 8b 89 00 01 00 00
    __asm__ volatile("movq %1, %%rcx\n\tmovq $-1, %%r8\n\tmovl 0x10(%%rcx), %%r8d\n\tmovq %%r8, %0" : "=r"(r) : "r"(base) : "rcx", "r8", "memory");
    assert(r == 0x55667788 && emu_faults == ++f);   // 44 8b 41 10
    __asm__ volatile("movq %1, %%r8\n\tmovq $2, %%rdi\n\tmovq 0x0(%%r8,%%rdi,8), %%rdi\n\tmovq %%rdi, %0" : "=r"(r) : "r"(base) : "rdi", "r8", "memory");
    assert(r == 0x1122334455667788ull && emu_faults == ++f);   // SIB: base + index * 8
    __asm__ volatile("movq %1, %%rax\n\tmovsbq 0x4a(%%rax), %%rax\n\tmovq %%rax, %0" : "=r"(r) : "r"(base) : "rax", "memory");
    assert(r == (uint64_t)(int64_t)(int8_t)(0x80 + 0x4a) && emu_faults == ++f);   // movsx, REX.W
    __asm__ volatile("movq %1, %%rax\n\tmovabsq $0x0102030405060708, %%r10\n\tmovb 0x4a(%%rax), %%r10b\n\tmovq %%r10, %0" : "=r"(r) : "r"(base) : "rax", "r10", "memory");
    assert(r == (0x0102030405060700ull | (uint8_t)(0x80 + 0x4a)) && emu_faults == ++f);   // a byte, upper bytes kept
    plat_mem_fault_hook(NULL);
    assert(!munmap(m, PS5_KERNEL_PAGE_SIZE));
    puts("fault emulate: nine loads from a closed page, their code read from the executable file, read its bytes into their registers, the page closed throughout");
}

int main(void) {
    test_memory();
    test_io_and_mutex();
    test_fast_lock();
    test_spin_lock();
    test_spin_ids();
    test_dmem_scan();
    test_fault_step();
    test_fault_emulate();
}
