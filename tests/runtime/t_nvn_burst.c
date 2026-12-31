// The NVN recording path's 150-frame burst fixes (runtime/gfx/nvn/api/nvn_api_cmd.c, T-017) built with the real
// command-buffer code and the copy index, and the platform, kernel and back end stubbed:
//  - Initialize / Begin / records / End / Finalize cycles: handles stay live and hold their records after Finalize;
//  - MKW_NVN_SWEEP_SLICE: a sliced copy-mark pass releases exactly the copies whose mark the game overwrote, like the
//    whole sweep, with copy_lock held per slice;
//  - the pin sweep reading copies without copy_lock while another thread records and releases them (ASan: a copy read
//    after it was freed fails the run), and the released copies freed once it is done;
//  - a contended copy_lock take is charged to nvn_lockw, an uncontended one is not;
//  - the MKW_TRACE=perf ledger kinds of the path are charged.
// Driven by test_nvn_burst.py; "pin" as the argument runs only the concurrent pin sweep (the negative control builds
// this against a copy of nvn_api_cmd.c without pin_hold and expects ASan to report a read after free).
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nvn_api_cmd.c"

// ---- platform stubs: PlatMutex as a pthread rwlock made on first use (zeroed storage is unlocked)
static pthread_mutex_t init_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_rwlock_t *rw_of(PlatMutex *m) {
    pthread_rwlock_t *p = __atomic_load_n((pthread_rwlock_t **)&m->p, __ATOMIC_ACQUIRE);
    if (p) return p;
    pthread_mutex_lock(&init_mu);
    if (!m->p) {
        p = malloc(sizeof *p);
        pthread_rwlock_init(p, NULL);
        __atomic_store_n((pthread_rwlock_t **)&m->p, p, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&init_mu);
    return m->p;
}
void plat_mutex_lock(PlatMutex *m) { pthread_rwlock_wrlock(rw_of(m)); }
void plat_mutex_unlock(PlatMutex *m) { pthread_rwlock_unlock(rw_of(m)); }
void *plat_realloc_wait(void *p, size_t n) { return realloc(p, n); }
int plat_mutex_trylock(PlatMutex *m) { return pthread_rwlock_trywrlock(rw_of(m)) == 0; }
void plat_mutex_lock_shared(PlatMutex *m) { pthread_rwlock_rdlock(rw_of(m)); }
void plat_mutex_unlock_shared(PlatMutex *m) { pthread_rwlock_unlock(rw_of(m)); }
int plat_mutex_trylock_shared(PlatMutex *m) { return pthread_rwlock_tryrdlock(rw_of(m)) == 0; }
uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
void plat_event_init(PlatEvent *e, int manual, int set) { (void)e, (void)manual, (void)set; }
void plat_event_set(PlatEvent *e) { (void)e; }
void plat_event_wait(PlatEvent *e) { (void)e; }
void plat_once(PlatOnce *o, void (*fn)(void *), void *arg) { (void)o, (void)fn, (void)arg; }
void plat_thread_background(void) {}
void plat_thread_priority(int p) { (void)p; }
PlatThread *plat_thread_new(PlatThreadFn fn, void *arg, const char *name) { (void)fn, (void)arg, (void)name; return NULL; }
static uint8_t ctl_mem[1 << 20];   // the game's control memory: the only memory plat_mem_state reports
int plat_mem_state(uint64_t a, uint64_t lim, uint64_t *end) {
    *end = lim;
    return a >= (uintptr_t)ctl_mem && a < (uintptr_t)ctl_mem + sizeof ctl_mem ? PLAT_PROT_RW : PLAT_MEM_FREE;
}

// ---- runtime stubs
unsigned rt_trace = RT_TRACE_PERF;
static const char *mode_slice = "0";
static const char *mode_copy_fast = NULL;
static int ab_now;
int rt_knob(const char *name, const char *def) {   // mode_* NULL: the variable unset, the code's default
    const char *m = !strcmp(name, "NVN_SWEEP_SLICE") ? (mode_slice ? mode_slice : def)
                    : !strcmp(name, "NVN_COPY_FAST") ? (mode_copy_fast ? mode_copy_fast : def)
                                                     : "1";   // copy marks, pin sweep: on
    return !strcmp(m, "ab") ? 2 : strcmp(m, "0") != 0;
}
int rt_ab(void) { return ab_now; }
const char *cfg_get(const char *k) { (void)k; return NULL; }
void rt_log(const char *fmt, ...) { (void)fmt; }
void rt_fatal(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    abort();
}
uint64_t rt_ticks(void) { return 0; }
uint64_t rt_call(Cpu *c, uint64_t fn, int n, ...) { (void)c, (void)fn, (void)n; abort(); }
void nvn_called(uint8_t *seen, const char *name) { (void)seen, (void)name; }
void nvn_guest_written(uint64_t a, uint64_t n) { (void)a, (void)n; }
int mem_early_on(void) { return 0; }
void mem_hold_layout(void) {}
void mem_release_layout(void) {}
static volatile uint64_t replayed_now;
uint64_t gfx_replayed_submits(void) { return replayed_now; }
static volatile int64_t lg[PERF_LG_N];
void perf_ledger(int kind, uint64_t ns) { __atomic_fetch_add(&lg[kind], (int64_t)ns, __ATOMIC_RELAXED); }

// ---- helpers: one command buffer driven through the API
static Cpu cpu;
static uint64_t call(void (*fn)(Cpu *), uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    cpu.x[0] = a0, cpu.x[1] = a1, cpu.x[2] = a2, cpu.x[3] = a3;
    fn(&cpu);
    return cpu.x[0];
}
static void cb_init(cmd_t *o) { call(nvnp_nvnCommandBufferInitialize, (uintptr_t)o, 0, 0, 0); }
static uint64_t record(cmd_t *o, uint8_t *ctl, size_t ctl_n, int nrec) {
    call(nvnp_nvnCommandBufferAddCommandMemory, (uintptr_t)o, 0, 0, 1 << 20);
    if (ctl) call(nvnp_nvnCommandBufferAddControlMemory, (uintptr_t)o, (uintptr_t)ctl, ctl_n, 0);
    call(nvnp_nvnCommandBufferBeginRecording, (uintptr_t)o, 0, 0, 0);
    for (int i = 0; i < nrec; i++) cmd_rec(o, OP_BARRIER, 8 + 8 * (i % 64));
    return call(nvnp_nvnCommandBufferEndRecording, (uintptr_t)o, 0, 0, 0);
}
static void cb_fin(cmd_t *o) { call(nvnp_nvnCommandBufferFinalize, (uintptr_t)o, 0, 0, 0); }
static int live(uint64_t h) { return nvn_handle_live(h); }
// The records of a copy are OP_BEGIN, nrec barriers, OP_END.
static void check_copy(uint64_t h, int nrec) {
    const uint8_t *p = (const uint8_t *)(uintptr_t)h;
    op_hdr hd;
    memcpy(&hd, p, sizeof hd);
    assert(hd.op == OP_BEGIN);
    size_t at = hd.size;
    for (int i = 0; i < nrec; i++) {
        memcpy(&hd, p + at, sizeof hd);
        assert(hd.op == OP_BARRIER);
        at += hd.size;
    }
    memcpy(&hd, p + at, sizeof hd);
    assert(hd.op == OP_END && at + hd.size == nvn_handle_bytes(h));
}

static void test_cycles(void) {
    static cmd_t o;
    for (int i = 0; i < 400; i++) {
        cb_init(&o);
        int nrec = i % 7 == 0 ? 3000 : 40;   // some recordings grow past 64 KiB (realloc of the buffer)
        uint64_t h = record(&o, ctl_mem + (size_t)(i % 64) * 4096, 4096, nrec);
        assert(live(h));
        check_copy(h, nrec);
        cb_fin(&o);
        check_copy(h, nrec);   // the handle outlives its recorder
    }
    printf("cycles: 400 recordings\n");
}

// N copies with marks in control memory; the marks of every third overwritten; one mark pass (whole or in slices)
// must release exactly those.
static void test_mark_sweep(const char *slice) {
    mode_slice = slice;
    enum { N = 900 };
    static uint64_t h[N];
    static cmd_t o;
    uint8_t *base = ctl_mem + (512 << 10);
    memset(base, 0, N * CTL_PER_RECORDING);
    cb_init(&o);
    call(nvnp_nvnCommandBufferAddControlMemory, (uintptr_t)&o, (uintptr_t)base, N * CTL_PER_RECORDING, 0);
    call(nvnp_nvnCommandBufferAddCommandMemory, (uintptr_t)&o, 0, 0, 1 << 20);
    for (int i = 0; i < N; i++) {
        call(nvnp_nvnCommandBufferBeginRecording, (uintptr_t)&o, 0, 0, 0);
        cmd_rec(&o, OP_BARRIER, 8);
        h[i] = call(nvnp_nvnCommandBufferEndRecording, (uintptr_t)&o, 0, 0, 0);
    }
    cb_fin(&o);
    for (int i = 0; i < N; i += 3) memset(base + (size_t)i * CTL_PER_RECORDING, 0xEE, 16);   // the game reused it
    replayed_now = UINT64_MAX / 2;
    int64_t sweep0 = lg[PERF_LG_NVN_MSWEEP];
    uint64_t passes0 = copy_sweeps;
    if (!strcmp(slice, "0")) {
        copy_mark_sweep();
    } else {
        int slices = 0;
        do copy_sweep_point(++nsubmits), slices++;
        while (copy_sweeps == passes0 && slices < 100000);
        assert(slices > 1);   // a pass took several slices
        printf("mark sweep in %d slices\n", slices);
    }
    assert(copy_sweeps == passes0 + 1 && lg[PERF_LG_NVN_MSWEEP] > sweep0);
    for (int i = 0; i < N; i++) assert(live(h[i]) == (i % 3 != 0));
    // what is left goes with its control memory
    call(nvnp_nvnCommandBufferAddControlMemory, (uintptr_t)&o, (uintptr_t)base, N * CTL_PER_RECORDING, 0);
    for (int i = 0; i < N; i++) assert(!live(h[i]));
}

// The pin sweep reads every copy's records while a recorder thread keeps making and releasing copies.
static volatile int stop;
static void *recorder(void *arg) {
    (void)arg;
    static cmd_t o;
    Cpu c = {0};
    uint8_t *ctl = ctl_mem + (256 << 10);
    for (int i = 0; !stop; i++) {
        c.x[0] = (uintptr_t)&o;
        nvnp_nvnCommandBufferInitialize(&c);
        c.x[0] = (uintptr_t)&o, c.x[1] = 0, c.x[2] = 0, c.x[3] = 1 << 20;
        nvnp_nvnCommandBufferAddCommandMemory(&c);
        c.x[0] = (uintptr_t)&o, c.x[1] = (uintptr_t)(ctl + (size_t)(i % 32) * 1024), c.x[2] = 1024;   // releases the last
        nvnp_nvnCommandBufferAddControlMemory(&c);
        for (int r = 0; r < 8; r++) {
            c.x[0] = (uintptr_t)&o;
            nvnp_nvnCommandBufferBeginRecording(&c);
            for (int k = 0; k < 20; k++) cmd_rec(&o, OP_BARRIER, 64);
            c.x[0] = (uintptr_t)&o;
            nvnp_nvnCommandBufferEndRecording(&c);
        }
        c.x[0] = (uintptr_t)&o;
        nvnp_nvnCommandBufferFinalize(&c);
    }
    return NULL;
}
static void test_pin_sweep_concurrent(const char *slice) {
    mode_slice = slice;
    replayed_now = UINT64_MAX / 2;   // released copies are freed at once unless the pin sweep reads them
    stop = 0;
    pthread_t t;
    pthread_create(&t, NULL, recorder, NULL);
    uint64_t end = plat_now_ns() + 1500000000ull;
    int sweeps = 0;
    while (plat_now_ns() < end) pin_sweep(), sweeps++;
    stop = 1;
    pthread_join(t, NULL);
    assert(!pin_hold);
    zombie_sweep_all(replayed_now, 1);   // what waited for the pin sweep goes at the next zombie sweep
    uint32_t left = __atomic_load_n(&nzombies, __ATOMIC_RELAXED);
    assert(left == 0);
    printf("pin sweep %s: %d sweeps beside a recorder\n", slice, sweeps);
}

static void *holder(void *arg) {
    (void)arg;
    cl_lock(0);
    __atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
    struct timespec ts = {0, 50000000};
    nanosleep(&ts, NULL);
    cl_unlock(0);
    return NULL;
}
static void test_lock_wait(void) {
    stop = 0;
    pthread_t t;
    pthread_create(&t, NULL, holder, NULL);
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) sched_yield();
    int64_t w0 = lg[PERF_LG_NVN_LOCKW];
    (void)nvn_handle_live(1);   // copy_lock shared, taken by the holder
    pthread_join(t, NULL);
    int64_t w1 = lg[PERF_LG_NVN_LOCKW];
    assert(w1 - w0 >= 10000000);   // waited for the holder's 50 ms (at least 10 ms of it)
    (void)nvn_handle_live(1);   // uncontended: not charged
    assert(lg[PERF_LG_NVN_LOCKW] == w1);
}

static void test_copy_fast(void) {
    // Default off when unset.
    k_copy_fast = -1;
    mode_copy_fast = NULL;
    assert(!copy_fast_on());

    // Enable MKW_NVN_COPY_FAST=1.
    k_copy_fast = -1;
    mode_copy_fast = "1";
    assert(copy_fast_on());

    // 1. AddCommandMemory with empty cmd_pages takes 0 locks: prove it does not block while copy_lock is held exclusively.
    assert(__atomic_load_n(&cmd_pages_n, __ATOMIC_ACQUIRE) == 0);
    cmd_t o = {0};
    pool_t pool = {0};
    static uint8_t cmd_buf[128 << 10];
    pool.mem = cmd_buf;
    call(nvnp_nvnCommandBufferInitialize, (uintptr_t)&o, 0, 0, 0);
    cl_lock(0);
    call(nvnp_nvnCommandBufferAddCommandMemory, (uintptr_t)&o, (uintptr_t)&pool, 0, sizeof cmd_buf);
    cl_unlock(0);

    // 2. With MKW_NVN_COPY_FAST=1, AddControlMemory, EndRecording and nvn_handle_live use per-shard locks and do NOT
    //    take global copy_lock: prove all three succeed while global copy_lock is held exclusively!
    uint8_t *ctl_a = ctl_mem + (512 << 10);
    uint8_t *ctl_b = ctl_mem + (640 << 10);
    cl_lock(0);
    call(nvnp_nvnCommandBufferAddControlMemory, (uintptr_t)&o, (uintptr_t)ctl_a, 4096, 0);
    call(nvnp_nvnCommandBufferBeginRecording, (uintptr_t)&o, 0, 0, 0);
    cmd_rec(&o, OP_BARRIER, 16);
    uint64_t h_a = call(nvnp_nvnCommandBufferEndRecording, (uintptr_t)&o, 0, 0, 0);
    assert(live(h_a));
    call(nvnp_nvnCommandBufferAddControlMemory, (uintptr_t)&o, (uintptr_t)ctl_b, 4096, 0);
    assert(live(h_a));   // non-overlapping range left h_a live
    // 3. Overlapping AddControlMemory retires h_a cleanly (and frees outside all locks) even while copy_lock is held.
    call(nvnp_nvnCommandBufferAddControlMemory, (uintptr_t)&o, (uintptr_t)ctl_a, 4096, 0);
    assert(!live(h_a));
    cl_unlock(0);

    // 4. Command-memory-only recording (no control memory): cmd_pages_n goes 0 -> 1 -> 0 and retires on AddCommandMemory.
    call(nvnp_nvnCommandBufferFinalize, (uintptr_t)&o, 0, 0, 0);
    call(nvnp_nvnCommandBufferInitialize, (uintptr_t)&o, 0, 0, 0);
    call(nvnp_nvnCommandBufferAddCommandMemory, (uintptr_t)&o, (uintptr_t)&pool, 0, sizeof cmd_buf);
    call(nvnp_nvnCommandBufferBeginRecording, (uintptr_t)&o, 0, 0, 0);
    cmd_rec(&o, OP_BARRIER, 16);
    o.ctl = NULL, o.ctl_size = 0;   // no control memory -> keyed in cmd_pages
    uint64_t h_cmd = call(nvnp_nvnCommandBufferEndRecording, (uintptr_t)&o, 0, 0, 0);
    assert(live(h_cmd) && __atomic_load_n(&cmd_pages_n, __ATOMIC_ACQUIRE) == 1);
    call(nvnp_nvnCommandBufferAddCommandMemory, (uintptr_t)&o, (uintptr_t)&pool, 0, sizeof cmd_buf);
    assert(!live(h_cmd) && __atomic_load_n(&cmd_pages_n, __ATOMIC_ACQUIRE) == 0);
    call(nvnp_nvnCommandBufferFinalize, (uintptr_t)&o, 0, 0, 0);

    // 5. Concurrent recorder + pin sweep with MKW_NVN_COPY_FAST=1 under ASan/UBSan.
    k_slice = -1;
    test_pin_sweep_concurrent("1");
    printf("copy fast: empty cmd_pages lockless, shared-first release_copies, unlocked frees ok\n");
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "pin")) {   // the negative control's run
        test_pin_sweep_concurrent("1");
        printf("ok\n");
        return 0;
    }
    mode_slice = NULL;
    assert(sweep_slice_on());   // MKW_NVN_SWEEP_SLICE unset: on (the default)
    k_slice = -1;
    mode_slice = "0";
    test_cycles();
    assert(lg[PERF_LG_NVN_END] > 0 && lg[PERF_LG_NVN_RECS] == 400 && lg[PERF_LG_NVN_KIB] > 0 && lg[PERF_LG_NVN_FIN] > 0 &&
           lg[PERF_LG_NVN_MEM] > 0 && lg[PERF_LG_NVN_ALLOC] > 0);
    // the switch is read once per run (as in the runtime): each mode below resets the cached value
    test_mark_sweep("0");
    k_slice = -1;
    test_mark_sweep("1");
    test_pin_sweep_concurrent("1");
    k_slice = -1;
    test_pin_sweep_concurrent("0");   // the whole sweep under copy_lock, the diagnosis mode
    test_lock_wait();
    test_copy_fast();
    printf("ok\n");
    return 0;
}
