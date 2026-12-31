// Platform layer: threads, time, locks, atomics, files. Runtime code calls this instead of the OS; one implementation
// per OS (win32.c, linux.c). The FP control register lives in the per-architecture fp_*.h headers, inline, because
// lifted FP code touches it on every operation.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#if defined(__x86_64__) || defined(_M_X64)
#include "fp_x86.h"
#include <immintrin.h>
#endif

// ---- threads
typedef struct PlatThread PlatThread;
typedef void (*PlatThreadFn)(void *arg);

// Starts fn(arg) on a new thread named name (shown in debuggers and profilers; may be NULL). NULL on failure.
PlatThread *plat_thread_new(PlatThreadFn fn, void *arg, const char *name);
// The same with the stack size given: stack bytes reserved for the thread (0: PLAT_STACK_DEFAULT). The default is the
// same on every OS, so a thread that fits on Windows fits elsewhere.
#define PLAT_STACK_DEFAULT (16u << 20)
PlatThread *plat_thread_new_ex(PlatThreadFn fn, void *arg, const char *name, size_t stack);
// Starts a thread nobody joins (plat_thread_new_ex + plat_thread_detach). 1 on success.
int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack);
void plat_thread_join(PlatThread *t);     // waits for fn to return, then frees t
// Waits at most ns for fn to return: 1 when it did (t is freed), 0 when it still runs (t stays valid).
int plat_thread_join_ns(PlatThread *t, uint64_t ns);
void plat_thread_detach(PlatThread *t);   // frees t; the thread runs on
// Restricts t (NULL: the calling thread) to the logical processors in mask (bit n = processor n of the first group).
// Returns the previous mask, 0 on failure.
uint64_t plat_thread_affinity(PlatThread *t, uint64_t mask);
uint32_t plat_cpu_count(void);            // logical processors
uint64_t plat_thread_cpu_ns(uint32_t tid);  // CPU time of the thread with id tid (plat_thread_id) so far; 0 unknown
uint64_t plat_self_cpu_ns(void);            // CPU time of the calling thread, fine-grained (diagnosis); 0 unknown
// The logical processors the process may use (bit n = processor n, the first 64), into *all, and the lowest of each
// physical core among them into *first; returns the number of physical cores, 0 when unknown.
int plat_cpu_cores(uint64_t *all, uint64_t *first);
// The processors among all on the same physical core as processor cpu (cpu itself included); 1 << cpu when unknown.
uint64_t plat_cpu_core_of(int cpu);
// The processors among those the process may use that sit on its fastest cores: a hybrid CPU's performance cores
// (Intel 12th to 14th generation, AMD Zen 5 with Zen 5c), by the highest maximum clock on Linux and the highest
// efficiency class on Windows. Every processor when they are all alike or it cannot tell; 0 when unknown.
uint64_t plat_cpu_fast(void);
int plat_process_affinity(uint64_t mask);   // every thread of the process to the processors in mask; 1 on success
int plat_guest_affinity(uint64_t mask);     // PS5: the game's threads only (0: back to the process's mask); 0 elsewhere
// Runtime thread priorities on (1) or every runtime thread at the process's own priority (0); returns -1 where the
// priorities always apply (Linux, Windows). PS5 (ps5_threads.c): MKW_THREAD_PRIO, off by default (perf.c).
int plat_thread_priority_mode(int on);
int plat_tsc_clock_mode(int on);
// PS5 (ps5_memcmp.c): the title's memcmp with AVX2 (1) or the console's (0); returns -1 elsewhere. The probe times both.
int plat_memcmp_mode(int on);
void plat_memcmp_probe(void (*emit)(const char *line));
void plat_cond_probe(void);
void plat_lock_prof_mode(int on);
int plat_lock_fast_mode(int on);   // PS5: locks created from now on are the fast kind; returns how many exist already
int plat_lock_prio_inherit_mode(int mode);   // PS5: 1 PI on internal/cond mutexes, 2 also PI pthread_mutex_t for PlatMutex
int plat_pw_batch_mode(int on);
int plat_pw_hot_mode(int on);   // write watch: hot pages stay writable (MKW_PW_HOT); -1 without a write watch
int plat_pw_fault_batch_mode(int on);   // write watch: sequential faults unprotect a contiguous run (MKW_PW_FAULT_BATCH)
uint64_t plat_mem_write_watch_hot_skips(int reset);   // arms skipped for hot pages since the last reset
void plat_mem_pw_stats(uint64_t *calls, uint64_t *pages, int reset);

// Per-thread sampling by signal (sigsample.c, Linux and PS5; Windows has none): the runtime's threads in a registry,
// each one's CPU time read on the thread itself, and a sampler thread for the profiler.
// Runs in the signal handler; cpu_ns: the thread's CPU time since its previous sample (about 0 for a blocked thread).
// caller: first return address inside the executable when rip is outside it (0 otherwise).
typedef void (*PlatSampleHook)(uint32_t tid, int slot, uint64_t rip, uint64_t caller, uint64_t cpu_ns);
void plat_sample_add_self(const char *name);       // the calling thread joins the registry (thread start)
void plat_sample_remove_self(void);                // and leaves it (before it ends)
int64_t plat_sample_cpu_named(const char *name);   // CPU ns of the registered threads with that name, summed; -1 none
uint64_t plat_sample_cpu_tid(uint32_t tid);        // CPU ns of one registered thread; 0 unknown
int plat_sample_slot_name(int slot, char *out, size_t cap);   // the name of a registry slot (the hook's slot)
int plat_sample_self_name(char *out, size_t cap);
// fault_guard.c (Linux, PS5): copies n bytes and returns 1, or 0 when the copy faulted; no fault hook runs for that fault.
// For copies made with a platform lock held (the PS5's plat_mem_read): the fault hooks take frz_lock. The fault handlers
// call plat_fault_guarded first, which returns to the copy when one is in progress on the thread.
int plat_mem_copy_guarded(void *dst, const void *src, size_t n);
void plat_fault_guarded(void);
// Lets the faulting instruction run once, then calls fn(arg) on the same thread (x86 trap flag, Linux and PS5;
// fault_guard.c). Called from the fault hook, which then returns 1 (retry): 1 accepted, 0 not available (no single
// step on this system, or too many requests for one instruction). The platform's fault handler calls
// plat_fault_step_arm on the context it returns to after a hook that retried; its SIGTRAP handler calls
// plat_fault_step_trap (1: handled). plat_fault_step_init after the SIGTRAP handler is in place: 1 single step works.
int plat_fault_step(void (*fn)(uint64_t arg), uint64_t arg);
void plat_fault_step_arm(uint64_t *rflags);
int plat_fault_step_trap(uint64_t *rflags);
int plat_fault_step_init(void);
// Emulates the faulting instruction when it is a plain load into a general register or, as extra allows, a CMP or TEST
// with a memory operand (fault_guard.c, x86-64 Linux and PS5): rd reads its n bytes at ea (1 done); the register or flags are
// written and the instruction skipped. Called from the fault hook, which then returns 1. 0: no such instruction (or rd
// refused): nothing changed. plat_fault_uc: the context of the fault being handled on this thread (the platform's fault
// handler sets it around the hook).
enum { PLAT_EMU_CMP = 1, PLAT_EMU_TEST = 2 };
int plat_fault_emulate_load(uint64_t fault_addr, int extra, int (*rd)(uint64_t ea, size_t n, void *dst));
extern _Thread_local void *plat_fault_uc;
// The instruction bytes plat_fault_emulate_load decodes: from memory, or (the PS5, whose text is execute-only) from
// the executable's file. plat_code_file_init: read them from this ELF or fake SELF, loaded at base (ET_DYN). plat_code_init:
// what this platform does (PS5: its eboot) and plat_code_check, which compares read-only data read that way with
// memory: 1 the decoder can read code; 0 it must not be used. Outside the signal handlers.
int plat_code_file_init(const char *path, uint64_t base);
int plat_code_check(void);
int plat_code_init(void);
const char *plat_code_why(int *err);   // the step plat_code_init failed at, and its errno
// sigsample.c: each registered thread's stack (its interrupted rip first), read on the thread; emit runs on the caller.
int plat_sample_stacks(void (*emit)(const char *name, uint32_t tid, void *const *frames, int n, void *ctx), void *ctx);   // the calling thread's name in the registry; 0 when not in it
int plat_sample_start(uint32_t period_us, PlatSampleHook hook);   // SIGPROF to every registered thread each period
void plat_sample_filter(const char *name);   // only threads of that name are signalled; NULL or "": all
void plat_sample_stop(void);
// Holds the sampler's signal off the calling thread (1) and lets it in again (0, a pending one runs then): around a
// kernel copy into write-watched guest memory (plat_file_pread), which a signal made fail on Linux (t20-linux: a RomFS
// read returned -1 with userfaultfd write protection on its buffer, 14/11/2026). Calls nest only once.
void plat_sample_hold(int on);
// Called by a thread doing background work (pipeline builds, prewarming, video decoding): plat_process_affinity leaves
// it, and the threads it starts with plat_thread_new, on every processor the process had at start, so a hybrid CPU's
// efficiency cores keep that work while the frame's threads stay on the fast ones (vk_backend.c replay_core). Linux
// only; on Windows the process mask bounds every thread, so it does nothing there.
void plat_thread_background(void);

// Interrupting a thread (kernel.c's asynchronous preemption). A thread makes its own handle; another thread stops it
// wherever it runs, reads where it is, may send it elsewhere, and lets it go on. While it is stopped the caller must not
// wait for anything the stopped thread could hold.
typedef struct PlatIntr PlatIntr;
PlatIntr *plat_intr_self(void);           // NULL on failure
void plat_intr_free(PlatIntr *t);
// Stops t and reads its instruction and stack pointers: 1 when stopped, 0 when it did not stop in time (a thread
// blocked in the OS); t then runs on untouched.
int plat_intr_stop(PlatIntr *t, uint64_t *rip, uint64_t *rsp);
// Lets a stopped t go on: at to when to is nonzero, else where it stopped. 0 when the redirection failed (t then goes
// on where it stopped).
int plat_intr_resume(PlatIntr *t, uint64_t to);

// Fibers: execution contexts with stacks of their own that threads switch between; a fiber may resume on another
// thread. Each switch keeps the callee-saved registers and the floating-point control state.
typedef struct PlatFiber PlatFiber;
PlatFiber *plat_fiber_self(void);         // the calling thread's own context as a fiber, once before its first switch
void plat_fiber_unself(void);             // the calling thread stops being a fiber (it is on its own context again)
// A fiber that runs fn(arg) on a stack of stack bytes (reserved, committed as it grows); fn never returns.
PlatFiber *plat_fiber_new(size_t stack, void (*fn)(void *arg), void *arg);
void plat_fiber_switch(PlatFiber *to);    // from the fiber the calling thread runs
void plat_fiber_free(PlatFiber *f);       // a fiber nobody runs
// Scheduling priority, Windows' seven levels: of the calling thread, or of t. On Linux a thread lowered without the
// right to raise its priority again (CAP_SYS_NICE, or an RLIMIT_NICE of 20) could never return to normal, and the
// runtime lowers threads that later take shared locks at normal priority; without that right every change is skipped
// and threads keep the normal priority. Levels above normal need the same right.
enum { PLAT_PRIO_IDLE = -15, PLAT_PRIO_LOWEST = -2, PLAT_PRIO_BELOW_NORMAL = -1, PLAT_PRIO_NORMAL = 0,
       PLAT_PRIO_ABOVE_NORMAL = 1, PLAT_PRIO_HIGHEST = 2, PLAT_PRIO_TIME_CRITICAL = 15 };
void plat_thread_priority(int prio);
void plat_thread_set_priority(PlatThread *t, int prio);
int plat_thread_priority_get(void);       // the calling thread's level
void plat_threads_log(void (*emit)(const char *line));   // emits one line per live OS thread (tid, name, mask, prio)
void plat_yield(void);                    // gives the rest of the time slice to another ready thread
static inline void plat_pause(void) {     // spin-wait hint
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#elif defined(__aarch64__)
    __asm__ volatile("yield");
#endif
}
// A cheap cycle-like counter for diagnostic timings (ratios between parts of one operation): the TSC on x86-64, the
// generic timer's virtual count on AArch64 (CNTVCT_EL0, tens of MHz: coarser, the same use).
static inline uint64_t plat_cycles(void) {
#if defined(__x86_64__) || defined(_M_X64)
    return __rdtsc();
#elif defined(__aarch64__)
    uint64_t v;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return 0;
#endif
}

// ---- time
uint64_t plat_now_ns(void);               // monotonic, high resolution, arbitrary epoch
uint64_t plat_counter(void);              // the OS's raw monotonic counter (QPC on Windows), plat_counter_hz per second
uint64_t plat_counter_hz(void);
void plat_timer_1ms(void);                // asks the OS for timed waits accurate to 1 ms or better (call before threads)
// t * num / den for a fixed num / den without a 128-bit division per call (__udivti3 took 5% of the game's running
// samples through plat_now_ns and rt_ticks): t * q + (t * f >> 64) with q = num / den and f = (num % den) * 2^64 / den.
// Monotonic in t and at most one below the exact quotient while t * (num % den) / den fits 64 bits.
typedef struct { uint64_t q, f; } PlatScale;
static inline PlatScale plat_scale(uint64_t num, uint64_t den) {
    return (PlatScale){num / den, (uint64_t)(((unsigned __int128)(num % den) << 64) / den)};
}
static inline uint64_t plat_scaled(PlatScale s, uint64_t t) {
    return t * s.q + (uint64_t)(((unsigned __int128)t * s.f) >> 64);
}
void plat_sleep_ns(uint64_t ns);          // returns no earlier than ns later; overshoot well under 1 ms
// Frame pacing against an absolute plat_now_ns deadline: high-resolution wait, then yield across the timer's wake-up
// margin. A deadline in the past returns immediately, so a stalled frame does not add another relative sleep.
void plat_sleep_until_ns(uint64_t deadline);
// Sleeps about ns on the OS's high-resolution timer without spinning: wakes up to PLAT_WAIT_LATE_NS late, never early.
void plat_wait_ns(uint64_t ns);
#ifdef _WIN32
#define PLAT_WAIT_LATE_NS 500000u   // high-resolution waitable timer
#else
#define PLAT_WAIT_LATE_NS 60000u    // clock_nanosleep with a 1 us timer slack (plat_timer_1ms), scheduler wakeup
#endif
static inline uint64_t plat_now_ms(void) { return plat_now_ns() / 1000000u; }
void plat_sleep_ms(uint32_t ms);          // coarse sleep: the scheduler's granularity, no spinning

// ---- locks and condition variables. A PlatMutex is a reader-writer lock taken exclusively (plat_mutex_lock) or
// shared (plat_mutex_lock_shared), not recursive, like Windows' SRW lock it is on Windows. Zero-initialised storage is
// a valid unlocked lock and an empty condition variable (PLAT_MUTEX_INIT / PLAT_COND_INIT spell it).
typedef struct { void *p; } PlatMutex;
typedef struct { void *p; } PlatCond;
#define PLAT_MUTEX_INIT {0}
#define PLAT_COND_INIT {0}
void plat_mutex_init(PlatMutex *m);
void plat_mutex_lock(PlatMutex *m);
void plat_mutex_lock_from(PlatMutex *m, uintptr_t ra);   // ra: the caller MKW_LOCK_PROF names (plat_rmutex_lock's)
int plat_mutex_trylock(PlatMutex *m);     // 1 when acquired
void plat_mutex_unlock(PlatMutex *m);
int plat_lock_report(int holds, char *buf, int size);   // MKW_LOCK_PROF=1: the locks waited on (holds, Linux only: kept
                                                       // while a thread slept on them) longest since the last call
uint64_t plat_lock_waited_ns(void);   // MKW_LOCK_PROF=1: this thread's lock waits so far, summed (0 off)
void plat_mutex_lock_shared(PlatMutex *m);
int plat_mutex_trylock_shared(PlatMutex *m);   // 1 when acquired
void plat_mutex_unlock_shared(PlatMutex *m);
void plat_cond_init(PlatCond *c);
void plat_cond_wait(PlatCond *c, PlatMutex *m);   // m held exclusively
int plat_cond_wait_ns(PlatCond *c, PlatMutex *m, uint64_t ns);   // 0 on timeout (spurious wakeups return 1 too)
static inline int plat_cond_wait_ms(PlatCond *c, PlatMutex *m, uint32_t ms) {
    return plat_cond_wait_ns(c, m, (uint64_t)ms * 1000000u);
}
void plat_cond_signal(PlatCond *c);
void plat_cond_broadcast(PlatCond *c);

// A mutex the thread that holds it may take again; unlocked as many times as locked. Zero-initialised is unlocked.
typedef struct { PlatMutex m; uint32_t owner, depth; } PlatRMutex;
#define PLAT_RMUTEX_INIT {PLAT_MUTEX_INIT, 0, 0}
void plat_rmutex_lock(PlatRMutex *m);
void plat_rmutex_unlock(PlatRMutex *m);
int plat_rmutex_trylock(PlatRMutex *m);   // 1 when acquired (or already held by this thread)

// One-time initialisation: the first caller runs fn(arg), every other caller waits until it returned. Zero-initialised
// (PLAT_ONCE_INIT) has not run.
typedef struct { volatile int32_t state; } PlatOnce;
#define PLAT_ONCE_INIT {0}
void plat_once(PlatOnce *o, void (*fn)(void *arg), void *arg);

// An event: set wakes its waiters; an auto-reset event lets one waiter through and clears itself, a manual-reset one
// stays set until reset.
typedef struct { PlatMutex m; PlatCond c; int set, manual; } PlatEvent;
void plat_event_init(PlatEvent *e, int manual, int initially_set);
void plat_event_set(PlatEvent *e);
void plat_event_wait(PlatEvent *e);
int plat_event_wait_ns(PlatEvent *e, uint64_t ns);   // 1 when the event was set, 0 on timeout

// ---- atomics: full barriers, explicit widths (Windows' Interlocked* operate on 32-bit LONG). The value returned is
// noted per function: new for inc/dec/add, previous for xadd/xchg/cas/or.
#define PLAT_SC __ATOMIC_SEQ_CST
static inline int32_t plat_inc32(volatile int32_t *p) { return __atomic_add_fetch(p, 1, PLAT_SC); }
static inline int32_t plat_dec32(volatile int32_t *p) { return __atomic_sub_fetch(p, 1, PLAT_SC); }
static inline int32_t plat_add32(volatile int32_t *p, int32_t v) { return __atomic_add_fetch(p, v, PLAT_SC); }
static inline int32_t plat_xadd32(volatile int32_t *p, int32_t v) { return __atomic_fetch_add(p, v, PLAT_SC); }
static inline int32_t plat_xchg32(volatile int32_t *p, int32_t v) { return __atomic_exchange_n(p, v, PLAT_SC); }
static inline int32_t plat_cas32(volatile int32_t *p, int32_t xchg, int32_t cmp) {
    __atomic_compare_exchange_n(p, &cmp, xchg, 0, PLAT_SC, PLAT_SC);
    return cmp;
}
static inline int64_t plat_inc64(volatile int64_t *p) { return __atomic_add_fetch(p, 1, PLAT_SC); }
static inline int64_t plat_dec64(volatile int64_t *p) { return __atomic_sub_fetch(p, 1, PLAT_SC); }
static inline int64_t plat_add64(volatile int64_t *p, int64_t v) { return __atomic_add_fetch(p, v, PLAT_SC); }
static inline int64_t plat_xadd64(volatile int64_t *p, int64_t v) { return __atomic_fetch_add(p, v, PLAT_SC); }
static inline int64_t plat_xchg64(volatile int64_t *p, int64_t v) { return __atomic_exchange_n(p, v, PLAT_SC); }
static inline int64_t plat_or64(volatile int64_t *p, int64_t v) { return __atomic_fetch_or(p, v, PLAT_SC); }
static inline int64_t plat_cas64(volatile int64_t *p, int64_t xchg, int64_t cmp) {
    __atomic_compare_exchange_n(p, &cmp, xchg, 0, PLAT_SC, PLAT_SC);
    return cmp;
}
static inline void *plat_xchgp(void *volatile *p, void *v) { return __atomic_exchange_n(p, v, PLAT_SC); }
static inline void *plat_casp(void *volatile *p, void *xchg, void *cmp) {
    __atomic_compare_exchange_n(p, &cmp, xchg, 0, PLAT_SC, PLAT_SC);
    return cmp;
}

// ---- the title's lifecycle (common.c holds the values; the PS5's ps5_lifecycle.c writes them, elsewhere they stay 0).
// paused: the system has the screen and the pads (PS5 Home, Control Center, a suspend under way); the pads' threads
// send nothing that belongs to a race and the hang watch does not count it. resume_gen: bumped after each pause or
// clock gap ends, so a pacer or a timer that keeps a last time restarts from now instead of seeing one long frame.
// One relaxed load each: hot paths may read them every frame.
extern volatile int32_t plat_life_paused_v, plat_life_resume_gen_v;
static inline int plat_life_paused(void) { return __atomic_load_n(&plat_life_paused_v, __ATOMIC_RELAXED); }
static inline uint32_t plat_life_resume_gen(void) {
    return (uint32_t)__atomic_load_n(&plat_life_resume_gen_v, __ATOMIC_RELAXED);
}

// ---- virtual memory: ranges reserved at fixed addresses below 2^39, their pages committed, decommitted and protected
// at 4 KiB granularity.
enum { PLAT_PROT_NONE, PLAT_PROT_READ, PLAT_PROT_RW };
enum { PLAT_MEM_FREE = -2, PLAT_MEM_RESERVED = -1 };   // plat_mem_state besides PLAT_PROT_* for committed pages
// Reserves [addr, addr + n) inaccessible, exactly there: 0 when any of it is taken. watch: writes to its pages are
// tracked for plat_mem_written.
int plat_mem_reserve(uint64_t addr, uint64_t n, int watch);
// n bytes of read-write memory anywhere, zero, backed only as pages are first written (plat_mem_protect may seal them);
// NULL on failure. Kept until exit.
void *plat_mem_alloc(size_t n);
int plat_mem_commit(uint64_t addr, size_t n);             // read-write pages inside a reserved range; 1 on success
int plat_mem_decommit(uint64_t addr, uint64_t n);          // contents dropped: committed again, the pages read zero
int plat_mem_protect(uint64_t addr, uint64_t n, int prot); // committed pages only; 1 on success
// Ensures committed guest pages in [addr, addr + n) have physical backing before a kernel write (pread/recv) or
// Vulkan host-pointer import, which returns EFAULT/error instead of faulting on unbacked pages. No-op on Linux/Windows.
int plat_mem_back(uint64_t addr, size_t n);
int plat_mem_back_hold(uint64_t addr, size_t n);
// Everything the runtime made inaccessible over [addr, addr + n) given back: the early-read watches (the hook
// plat_mem_back_hold runs) and the base and read traps and frozen regions (plat_mem_thaw_hook: memory.c mem_thaw). A
// game thread's submit may watch a buffer's page, or the shadow sync base-trap it, while a kernel write into it is in
// progress, and the write fails (EFAULT, or ENOMEM through WSL's 9p: t26-peek1, 14/11/2026): a failed read calls this
// and retries.
void plat_mem_early_resolve(uint64_t addr, size_t n);
void plat_mem_thaw_hook(void (*fn)(uint64_t addr, size_t n));
enum { PLAT_BACK_WRITE_FAULT, PLAT_BACK_READ_FAULT, PLAT_BACK_RT_READ, PLAT_BACK_IMPORT, PLAT_BACK_COMMIT, PLAT_BACK_N };
int plat_mem_back_hold_as(uint64_t addr, size_t n, int cause);
// MKW_PACK_OVERWRITE: the same for a host copy or fill about to write all of [addr, addr + n) without reading it
// (src, srcn: the copy's source; 0 for a fill): packed units it overwrites whole are not decompressed (PS5)
int plat_mem_back_hold_over(uint64_t addr, size_t n, uint64_t src, size_t srcn);
void plat_mem_back_release(uint64_t addr, size_t n);
uint64_t plat_mem_backed_bytes(uint64_t addr, uint64_t size);
// Returns bytes physically released. The optional callback receives each discarded span and may stop the scan.
typedef int (*PlatBackingDiscarded)(uint64_t lo, uint64_t hi);
uint64_t plat_mem_release_backing(uint64_t addr, uint64_t size, PlatBackingDiscarded discarded);
// The same for the whole units of [addr, addr + size) that hold only zero bytes: a later access commits them again,
// zero-filled, so the contents are what they were. Returns bytes physically released.
uint64_t plat_mem_release_zero_backing(uint64_t addr, uint64_t size);
// PS5: page-protection calls by caller since the last call (count, ns); ra 1 and 2 are the write watch's unprotect and
// arm. Nothing elsewhere.
void plat_mem_protect_stats(void (*emit)(uintptr_t ra, uint64_t n, uint64_t ns, void *ctx), void *ctx);
// Running totals of page-protection calls by kind (ns) and PACK unpacks (ns), every thread, and the protection calls'
// count (PS5; zeros elsewhere): perf.c differences them per frame for its cost ledger. Kinds: the write watch's fault
// unprotect, arm and hold unprotect (prot_watch.c), change_locked (freeze, thaw, plat_mem_protect) and the early-read
// watch (plat_mem_early_*).
// Then the unit commits' steps on every thread (ps5_memory.c, fresh and unpacked alike): direct-memory allocation, the
// private map and unmap, the fill, the fixed map; the fresh units' whole commits and their count; the waits for the
// fault path's spin locks and the sleeps they took (ps5_spin_lock); then those waits by lock: a unit's, the fill
// window's, the guest slabs', the zero pool's, MKW_PACK's decompression contexts (ps5_memory.h PS5_SPIN_*).
enum { PLAT_MEM_COST_PROT_FAULT, PLAT_MEM_COST_PROT_ARM, PLAT_MEM_COST_PROT_HOLD, PLAT_MEM_COST_PROT_CHANGE,
       PLAT_MEM_COST_PROT_EARLY, PLAT_MEM_COST_UNPACK, PLAT_MEM_COST_PROT_CALLS, PLAT_MEM_COST_BACK_ALLOC,
       PLAT_MEM_COST_BACK_PRIVMAP, PLAT_MEM_COST_BACK_FILL, PLAT_MEM_COST_BACK_FIXED, PLAT_MEM_COST_BACK_FRESH,
       PLAT_MEM_COST_BACK_FRESH_N, PLAT_MEM_COST_BACK_TOTAL, PLAT_MEM_COST_SPIN_WAIT, PLAT_MEM_COST_SPIN_SLEEPS,
       PLAT_MEM_COST_SPIN_UNIT, PLAT_MEM_COST_SPIN_FW, PLAT_MEM_COST_SPIN_SLAB, PLAT_MEM_COST_SPIN_ZP,
       PLAT_MEM_COST_SPIN_DCTX, PLAT_MEM_COST_N };
void plat_mem_cost_ns(uint64_t out[PLAT_MEM_COST_N]);
// The fault storm since the last call (PS5; 0 elsewhere): with min_faults or more, the busiest regions and writers into
// out and 1; the tables are cleared either way (ps5_guest_memory.c storm_note).
int plat_mem_storm_take(char *out, size_t cap, uint32_t min_faults);
// The slowest commit, decommit or protect (plat_mem_*) since the last call, when it took min_ns or more (PS5; 0
// elsewhere): its caller, range, vm_lock wait and the holder then, into out and 1 (ps5_guest_memory.c vm_slow).
int plat_mem_slow_vm_take(char *out, size_t cap, uint64_t min_ns);
// The unit backings since the last call, when they took min_ns or more in all (PS5; 0 elsewhere): count, unpacks, the
// span of their addresses and the slowest one, into out and 1 (ps5_guest_memory.c bk_slow).
int plat_mem_slow_back_take(char *out, size_t cap, uint64_t min_ns);
int plat_mem_unpack_batch_mode(int on);   // MKW_UNPACK_BATCH (PS5; -1 elsewhere)
int plat_mem_zero_pool_mode(int on);      // MKW_ZERO_POOL (PS5; -1 elsewhere)
int plat_mem_decommit_run_mode(int on);   // MKW_DECOMMIT_RUN (PS5; -1 elsewhere)
int plat_mem_fill_window_mode(int on);    // MKW_FILL_WINDOW (PS5; -1 elsewhere)
int plat_mem_dmem_zone_mode(int on);      // MKW_DMEM_ZONE (PS5; -1 elsewhere)
int plat_mem_guest_slab_mode(int on);     // MKW_GUEST_SLAB: 2 MiB top-down slabs for guest units (PS5; -1 elsewhere)
int plat_mem_dmem_bestfit_mode(int on);    // MKW_DMEM_BESTFIT: smallest free area first (PS5; -1 elsewhere)
void plat_mem_guest_slab_trim(void);      // PS5: release cached empty guest slabs
// Large temporary host buffers (e.g. 2560x1440 VP9 decoder frame/NV12 buffers): on PS5, mapped directly from direct
// memory (64 KiB aligned) so they bypass dlmalloc's 64 MiB mspace segments (which failed under 36-48 MiB largest free
// in ko-sw11 at EdEmblem_SV01_00.webm) and return 100% of their memory immediately on free. Elsewhere: malloc/free.
void *plat_mem_alloc_host(size_t bytes, uint64_t *token);
void plat_mem_free_host(void *ptr, size_t bytes, uint64_t token);
int plat_mem_commit_run_mode(int on);     // MKW_COMMIT_RUN (PS5; -1 elsewhere)
int plat_mem_unpack_par_mode(int n);      // MKW_UNPACK_PAR: n helper threads unpack ahead (PS5; -1 elsewhere)
void plat_mem_unpack_par_stats(uint64_t out[4]);   // queued, unpacked, skipped, queue full since the last call
int plat_mem_unpack_yield_mode(int on);   // MKW_UNPACK_YIELD: the helpers never make a fault wait (PS5; -1 elsewhere)
void plat_mem_unpack_yield_stats(uint64_t out[2]);   // put back for want of a context, left to a lock holder
int plat_mem_fault_run_mode(int on);      // MKW_FAULT_RUN: write faults' fresh runs up to 32 units (PS5; -1 elsewhere)
// Since the last call: walks seen, runs committed, their units, runs too short, runs failed; then
// ps5_mem_commit_run's runs, units, declined, from a partial slab, failed (every caller). Zeros elsewhere.
void plat_mem_fault_run_stats(uint64_t out[10]);
int plat_mem_commit_split_mode(int on);   // MKW_COMMIT_SPLIT: split declined partial-slab runs / fresh-slab fallback (PS5; -1 elsewhere)
void plat_mem_commit_split_stats(uint64_t out[3]);   // splits, partial sub-runs, fresh-slab fallbacks since last call
int plat_mem_back_hold_order_mode(int on);   // MKW_BACK_HOLD_ORDER: hold write-watch before backing loop in plat_mem_back_hold_as (PS5; -1 elsewhere)
int plat_mem_map_probe(char *out, size_t cap);          // MKW_MAP_PROBE (PS5; nothing elsewhere)
// since the last call: taken zeroed, taken not yet zeroed, missed, recycled, zeroed; units ready now (0s elsewhere)
void plat_mem_zero_pool_stats(uint64_t out[7]);
void plat_mem_back_causes(uint64_t out[PLAT_BACK_N]);
int plat_mem_watch_info(uint64_t addr);
void plat_mem_gpu_import(uint64_t addr, size_t n, int on);
void plat_mem_census_log(const char *tag);                 // PS5: logs memory & page-table census; no-op elsewhere
uint64_t plat_mem_dmem_avail(void);                        // PS5: free direct memory in bytes; UINT64_MAX elsewhere
// PS5: all free direct memory, summed over its free areas (plat_mem_dmem_avail is the largest one only); a lower bound
// when the scan was cut short. UINT64_MAX elsewhere, or when another scan is running.
uint64_t plat_mem_dmem_free_total(void);
// The compact performance overlay's direct-memory headroom (MKW_PERF_OVERLAY=compact, ui/menu/menu.cpp): while
// plat_mem_dmem_watch(1) holds, the memory headroom thread (gfx/vk/mem/vk_headroom.c, every 200-500 ms, off the
// frame's threads) calls plat_mem_dmem_watch_tick, which reads the free areas once a second. plat_mem_dmem_last gives the
// last free total and largest area found by that or any other caller of plat_mem_dmem_free_total / plat_mem_dmem_avail,
// and when (plat_now_ns): atomic loads only, no system call and no lock, so the present thread can call it. Returns 0
// when nothing was read yet, and always outside the PS5.
void plat_mem_dmem_watch(int on);
void plat_mem_dmem_watch_tick(void);
int plat_mem_dmem_last(uint64_t *free_total, uint64_t *largest, uint64_t *at_ns);
void plat_mem_backed_summary(char *out, size_t cap);     // PS5: guest backed memory and free dmem, one line; "" elsewhere
// MKW_BENCH's memory report (core/diag/bench_mem.c): what a platform can say about memory pressure, -1 where it cannot
// (all of it outside the PS5, whose process and system memory bench_mem.c reads with plat_process_memory/plat_mem_info).
typedef struct {
    int64_t dmem_free, dmem_largest;   // PS5: free direct memory over all its areas, and its largest area (bytes)
    int64_t guest_backed, flex_free;   // PS5: the guest's backed memory; free flexible memory (the C heap's)
    int32_t pt_cpu_free, pt_cpu_total, pt_gpu_free, pt_gpu_total;   // PS5: page-table pool units
} PlatMemPressure;
void plat_mem_pressure(PlatMemPressure *p);
size_t plat_mem_early_page_size(void);                     // protection granularity for early-read watch (4 KiB or 16 KiB)
// Granularity of the write watch (plat_mem_written): a write anywhere in such a page reports all of its 4 KiB pages as
// written. 16 KiB on the PS5 (PS5_MEM_PAGE) and under Linux MKW_PROT_WATCH with MKW_EARLY_16K; 4 KiB elsewhere.
size_t plat_mem_watch_page(void);
typedef enum {
    PLAT_EARLY_FAILED,       // arming failed and the prior state was restored
    PLAT_EARLY_OK,
    PLAT_EARLY_UNRESTORED,   // a restore failed; callers must stop without retrying or clearing trap state
} PlatEarlyResult;
PlatEarlyResult plat_mem_early_protect(uint64_t addr, size_t n, int on, int restore_prot);
// A closed native page made readable but not writable, for a copy: a writer still faults, and waits for the caller's
// lock. The caller closes it again with plat_mem_early_protect(on 1). 0: not possible here. plat_mem_early_gen: changes
// whenever plat_mem_early_protect touches this native page (or another that shares its counter).
int plat_mem_early_open_read(uint64_t addr, size_t n);
uint32_t plat_mem_early_gen(uint64_t addr);
void plat_mem_early_hold_hook(void (*fn)(uint64_t addr, size_t n));
void plat_mem_frozen_hook(int (*fn)(uint64_t addr));
// Frees frozen units that are all zero, up to target_bytes (0 no limit). cache: skip units found not all zero earlier
// in the same freeze (mem_frozen's number), which cannot have changed since.
uint64_t plat_mem_reclaim_zeros(uint64_t target_bytes, uint64_t *scanned_bytes, int cache);
// MKW_PACK (PS5; nothing elsewhere): frozen guest units cold for a while are compressed into a store in the C heap and
// their direct memory given back; the next access to one (a fault, or plat_mem_back* before a system call or import)
// decompresses it before it retries, so it reads the same bytes. Units the GPU imported or the early-read watch holds
// are never packed. plat_mem_pack runs on the memory governor's thread only.
typedef struct {
    uint64_t target_bytes;   // stop once this much direct memory is given back
    uint64_t store_cap;      // the store (blobs, headers, verify copies) at most this many bytes
    uint32_t cold_ms;        // frozen at least this long, and not unpacked for this long
    uint32_t budget_us;      // stop after this long (0 none)
    int verify;              // keep each unit's bytes too and compare them on unpack (MKW_PACK_VERIFY)
    int backoff;             // a unit unpacked again waits twice as long, each time; 2: never packed again (MKW_PACK_BACKOFF)
    int discard;             // release backing (and any packed blob) without compressing: caller proved bytes are dead
    // Optional per-unit re-check called under the platform unit lock right before discarding (MKW_TEXHEAP_HOOKS).
    // When non-NULL with discard != 0, bypasses wall-clock cold_ms and requires discard_ok(unit_addr, discard_ctx) != 0.
    int (*discard_ok)(uint64_t addr, void *ctx);
    void *discard_ctx;
} PlatPackParams;
uint64_t plat_mem_pack(const PlatPackParams *p);   // bytes of direct memory given back
uint64_t plat_mem_pack_range(uint64_t lo, uint64_t hi, const PlatPackParams *p);   // the same over [lo, hi) only
void plat_mem_pack_collect(void);                  // frees the blobs of units unpacked since (the governor's thread)
// MKW_OOM_WAIT (PS5): a fault whose unit cannot be backed calls fn (signal-safe: set a flag) and retries for ~4 s before
// stopping the game. mode: on or off (the switch); stats: [0] waits begun, [1] their ns, [2] that still stopped.
void plat_mem_oom_hook(void (*fn)(uint64_t need));
void plat_mem_oom_wait_mode(int on);
void plat_mem_oom_stats(uint64_t out[3]);
// realloc (malloc with p NULL) for the runtime's own large blocks: refused, it asks for relief and retries as that
// fault does (PS5 with MKW_OOM_WAIT; elsewhere realloc alone). NULL, p untouched, once the tries are over. Not under a
// lock the memory governor takes (tex_lock, the upload's cmd_lock, a shadow's).
void *plat_realloc_wait(void *p, size_t n);
// One line for the census: what is packed now, and the packs, unpacks and skips since the last call (which resets
// them); "" when nothing was ever packed.
void plat_mem_pack_summary(char *out, size_t cap);
// The cold tracker (MKW_COLD_CENSUS, MKW_PACK): hashes the game's committed 64 KiB units in turn for at most
// budget_us; 1 when a walk over them all ends, with its line in out (time unchanged per unit, what packing the cold
// ones would give back). With freeze_fn, a 2 MiB region whose units are all unchanged for freeze_s seconds, zero,
// packed or not backed (one of them unchanged) is offered to it to freeze (1 frozen): MKW_PACK packs units of frozen
// regions only.
int plat_mem_cold_census_step(uint32_t budget_us, uint32_t freeze_s, int (*freeze_fn)(uint64_t), char *out,
                              size_t cap);
// When the region holding addr was frozen (memory.c mem_frozen_ms: plat_now_ms at the freeze, | 1), 0 not frozen.
void plat_mem_frozen_ms_hook(uint32_t (*fn)(uint64_t addr));
// Committed pages' contents dropped from RAM, their state and protection kept: they read zero when made accessible
// again (Linux, MADV_DONTNEED). 1 on success; 0 where the platform cannot (Windows, for now).
int plat_mem_drop(uint64_t addr, uint64_t n);
int plat_mem_replace_anon(uint64_t addr, uint64_t n);      // fresh read-write pages over a range (Linux); 1 on success
// A label for an anonymous range in /proc/self/smaps ("[anon:NAME]", Linux), so a memory census (tools/run/memwatch.py)
// tells the game's memory, the runtime's and the driver's apart; a no-op elsewhere or on failure.
void plat_mem_name(const void *p, size_t n, const char *name);
// Bytes of the page-aligned range [p, p+n) in RAM now (mincore, Linux); -1 where it cannot be told. For diagnostics.
int64_t plat_mem_resident(const void *p, size_t n);
// Writes n bytes at addr through the page protection (committed pages of a reservation, even inaccessible ones), as the
// kernel would; no fault reaches the hooks. 1 on success; 0 where the platform cannot (Windows).
int plat_mem_poke(uint64_t addr, const void *src, size_t n);
int plat_mem_peek(void *dst, uint64_t addr, size_t n);      // reads through the protection (Linux; Windows: memcpy)
int64_t plat_threads_cpu_ns_named(const char *name);   // CPU time of this process's threads so named; -1 unknown
// A write-fault hook that runs before the others and also gets the faulting host instruction (diagnostic write
// watches, nvn2.c MKW_GEN_WATCH); 1: handled, the write retries.
void plat_mem_watch_hook(int (*fn)(uint64_t addr, uint64_t rip));
// The page at addr: PLAT_PROT_* when committed, else PLAT_MEM_RESERVED or PLAT_MEM_FREE (not reserved by us). *end
// gets the end of the run of pages in the same state, at most limit.
int plat_mem_state(uint64_t addr, uint64_t limit, uint64_t *end);
// The pages of a watched reservation written since the last reset, up to max page addresses into pages, in address
// order; reset: those reported start over as unwritten. UINT64_MAX when writes to the range are not tracked.
uint64_t plat_mem_written(uint64_t addr, uint64_t n, uint64_t *pages, uint64_t max, int reset);
uint64_t plat_mem_write_watch_faults(int reset);
uint64_t plat_mem_write_watch_repeats(int reset);   // of those faults, on pages that faulted in their previous cycle
// Runs of pages in [addr, addr + n) that hold data (present or swapped out, not the shared zero page), up to max
// {start, end} pairs into runs, in address order; no write-watch state changes. UINT64_MAX where the platform cannot
// tell (Windows). The capture of runtime/gfx/cap reads only these: the rest of a reservation reads zero.
uint64_t plat_mem_populated(uint64_t addr, uint64_t n, uint64_t (*runs)[2], uint64_t max);
// A write that faulted on a read-only page at addr goes to fn first; fn returns 1 when it made the page writable and
// the write should run again, 0 to let the fault go on (to the crash handler). One hook per process. On Linux reads
// that fault on an inaccessible page go to fn too (memory.c read traps).
void plat_mem_fault_hook(int (*fn)(uint64_t addr));
// A read or a write that faulted goes to fn before anything else (Windows' lazy commit, memory.c lazy_fault; write: 1
// for a write): 1 when the page is committed now, by fn or by another thread's fault, and the access should run again.
// Not called on Linux, which commits on touch by itself.
void plat_mem_lazy_hook(int (*fn)(uint64_t addr, int write));
// The fault the hook is called for, on its thread (Linux; MKW_EARLY_READ tells reads from writes and names the code):
// a write, and the faulting instruction's address.
extern _Thread_local int plat_fault_write;
extern _Thread_local uint64_t plat_fault_pc;
extern _Thread_local uint64_t plat_fault_ret;   // the word at the stack top: a leaf function's return address
// Starts this program again with the same arguments and ends this process with the new one's exit code (Windows), or
// replaces this process with it (Linux). Environment changes made before the call are passed on.
_Noreturn void plat_reexec(void);

// A crash in this executable's own code (an access violation, an illegal instruction, a division by zero, a stack
// overflow) goes to fn, which reports it and must end the process. Faults in other modules (drivers) are left to the
// OS. The write-fault hook above runs first.
typedef struct {
    const char *what;          // "access violation", "illegal instruction", ...
    uint32_t code;             // the Windows exception code or the signal number
    uintptr_t rip, offset;     // the faulting instruction, and its offset in its module
    int access;                // the data access that faulted: 0 read, 1 write, 8 execute; -1 when not an access
    uint64_t addr;             // its address when access >= 0
    const char *module;        // where rip is: "mkw", "mkwgame" or "no module" (offset is then rip); NULL: mkw
    uintptr_t ret;             // rip in no module: the word at rsp, the caller's return address after a wild call
} PlatCrash;
void plat_crash_hook(void (*fn)(const PlatCrash *c));
// Runs fn(arg) on this thread and returns 1. If a fault of the kinds above except a stack overflow happens inside it,
// in any module, and no memory hook takes it, fn is abandoned where it faulted and this returns 0 with the fault in
// *why: for a plugin's callback that must not end the game (the "ui" extension's pages, ui/shell/registry). What fn
// held (locks, memory) stays held; nothing of the runtime's may be locked inside it. Nests; the innermost one takes the
// fault. Linux and PS5: fault_guard.c (the fault handlers call plat_guard_fault last); Windows: win32_mem.c.
int plat_guard_run(void (*fn)(void *arg), void *arg, PlatCrash *why);
// From a fault handler, after every memory hook said no and before the crash is reported (Linux, PS5): ends the
// innermost plat_guard_run of this thread with that fault, when there is one; returns otherwise.
void plat_guard_fault(int sig, uintptr_t rip, int access, uint64_t addr);
// Windows: is hardware-enforced stack protection (CET shadow stacks) on for this process: 1 yes, 0 no, -1 not
// reported (older Windows, and always on Linux). Logged at start: a silent 0xC0000409 exit was seen only on Windows.
int plat_shadow_stack(void);
int plat_mem_read(uint64_t addr, void *out, size_t n);    // copies n bytes, 0 instead of faulting on unmapped memory
int plat_mem_readable(uint64_t addr, uint64_t n);         // every page of [addr, addr + n) can be read; no fault
void *plat_aligned_alloc(size_t size, size_t align);      // free with plat_aligned_free; NULL on failure
void plat_aligned_free(void *p);

// ---- process
_Noreturn void plat_exit(int code);       // ends the process at once: other threads stop, no atexit handlers run
int plat_setenv(const char *name, const char *value);    // value NULL or "" removes it; 1 on success
uint32_t plat_process_id(void);
// CPU time of the process since it started (user and kernel), and wall time since it started, in ns; 0 when unknown.
uint64_t plat_process_cpu_ns(void);
uint64_t plat_process_uptime_ns(void);
uint64_t plat_unix_time_ns(void);         // wall clock, ns since 1970
void plat_local_time(struct tm *out);      // the wall clock now in the local time zone
// The range of the Windows CRT's localtime_s and gmtime_s (1970 to 3000), which glibc exceeds: the game's time
// service reports times outside it as invalid on both hosts.
#define PLAT_TIME_MAX 32535215999ll
int plat_localtime(int64_t unix_s, struct tm *out);   // a POSIX time in the local time zone; 0 out of range
int plat_gmtime(int64_t unix_s, struct tm *out);      // the same in UTC
long plat_tz_west(void);                  // the local zone's standard offset, seconds west of UTC (UTC-5: 18000)

// Runs this executable again with the same arguments and env_name=env_value added to its environment, for probes that
// expect the child to stop with a fatal. Its stdout and stderr go into out (NUL-terminated, the rest discarded); waits
// at most timeout_ms (0: no limit) and kills it after that. Returns the exit code, -1 when it could not start.
int plat_run_self(const char *env_name, const char *env_value, char *out, size_t cap, uint32_t timeout_ms);

// ---- local IPC: a byte stream to another program on this machine (Discord's Rich Presence). Windows: the named pipe
// \\.\pipe\<name>; elsewhere the Unix socket <name> in $XDG_RUNTIME_DIR, $TMPDIR or /tmp, or in the app/
// com.discordapp.Discord/ (Flatpak) or snap.discord/ (Snap) folder under them. One thread uses a connection at a time.
typedef struct PlatIpc PlatIpc;
PlatIpc *plat_ipc_open(const char *name);   // NULL when nobody listens; never waits for a busy server
int plat_ipc_send(PlatIpc *c, const void *data, size_t n);   // blocks until all n bytes are written; 1 on success
// What has arrived, without waiting: bytes read (at most cap), 0 when nothing is there, -1 when the connection is gone.
long plat_ipc_recv(PlatIpc *c, void *buf, size_t cap);
void plat_ipc_close(PlatIpc *c);

// ---- randomness
int plat_random(void *out, size_t n);     // cryptographically random bytes; 1 on success
// The system's name for the user playing, UTF-8 (PS5: the PSN online ID of the user who started the title); 0 when the
// system has none (desktop).
int plat_user_name(char *out, size_t n);

// ---- files. Paths are UTF-8 with either separator; each implementation converts to what the OS wants.
int plat_file_exists(const char *path);                   // 1 for a file (not a directory)
int plat_dir_exists(const char *path);                    // 1 for a directory
// path made absolute against the working directory (not resolved further); 0 when it does not fit cap.
int plat_full_path(const char *path, char *out, size_t cap);
void plat_file_mkdir_p(const char *path);                 // creates every missing directory of path, itself included
// Whole file into a malloc'd buffer with a NUL after the last byte; NULL when missing, empty or over 1 GiB.
uint8_t *plat_file_read(const char *path, uint64_t *size);
int plat_file_write(const char *path, const void *data, size_t n);   // create or truncate; 1 when all n bytes landed
int plat_file_replace(const char *from, const char *to);  // rename, replacing to (write-through); 1 on success
// Writes path.<pid>.<tid>.tmp, flushes it to the disk and renames it over path: a crash leaves the old file or the new
// one, never a torn or zero-filled one. 1 on success.
int plat_file_write_atomic(const char *path, const void *data, size_t n);
// Deletes the path.<pid>.<tid>.tmp files plat_file_write_atomic left behind in processes that are gone (killed while
// writing: 410 MB of pipeline caches in build/ on 06/11/2026). Returns how many.
int plat_file_atomic_cleanup(const char *path);
int plat_process_alive(uint32_t pid);                     // 1 while a process with that id exists
int plat_file_sync(FILE *f);                              // fflush, then the file's data to the disk; 1 on success
// fseek and ftell with 64-bit offsets (a long is 32 bits on Windows).
#ifdef _WIN32
static inline int plat_fseek64(FILE *f, int64_t off, int whence) { return _fseeki64(f, off, whence); }
static inline int64_t plat_ftell64(FILE *f) { return _ftelli64(f); }
#else
static inline int plat_fseek64(FILE *f, int64_t off, int whence) { return fseeko(f, (off_t)off, whence); }
static inline int64_t plat_ftell64(FILE *f) { return (int64_t)ftello(f); }
#endif
void plat_file_delete(const char *path);
int64_t plat_file_size(const char *path);                 // bytes of a file, -1 when missing or unreadable
// Last write time of a file or a directory in the OS's units (as PlatFileId.write_time), only to compare two paths of
// one volume; 0 when missing. A directory's moves when an entry in it is created, renamed or removed.
uint64_t plat_path_write_time(const char *path);
int plat_file_set_readonly(const char *path, int on);     // sets or clears the read-only attribute; 1 on success
// An exclusive lock on path (created if missing), held until the process ends: 1 taken, 0 when another process holds
// it, -1 when the file cannot be opened. The OS drops it when the process dies, however it dies.
int plat_file_lock(const char *path);
// A file that only grows and other processes may read meanwhile: each write lands whole at its end, from any thread,
// and reaches the file even if the process dies right after (no user-space buffer, no flush to the disk).
typedef struct PlatAppend PlatAppend;
PlatAppend *plat_append_open(const char *path);           // creates or truncates path; NULL on failure
int plat_append_write(PlatAppend *f, const void *data, size_t n);   // 1 when all n bytes landed
void plat_append_sync(PlatAppend *f);                     // best-effort fsync/flush before an abrupt exit
int plat_append_close(PlatAppend *f);                     // closes f (NULL: nothing); 1 when the OS took every write
// Calls cb(name, ctx) for each file in dir whose name ends in ext (".in"); name has no directory part. cb returns 0 to
// stop. Returns 0 when dir cannot be listed.
int plat_file_list(const char *dir, const char *ext, int (*cb)(const char *name, void *ctx), void *ctx);
// Open files for positional reads: any thread, in parallel on one handle, no file pointer.
typedef struct PlatFile PlatFile;
PlatFile *plat_file_open(const char *path);               // read-only; NULL when missing or unreadable
// The same without the OS's file cache (reads go to the disk into the buffer): offsets, sizes and buffers aligned to
// the sector size.
PlatFile *plat_file_open_unbuffered(const char *path);
void plat_file_close(PlatFile *f);
// Bytes read at off (0 at or past the end of the file), -1 on an I/O error, -2 when the OS refused to write into buf
// (a read-only page).
int64_t plat_file_pread(PlatFile *f, void *buf, uint32_t n, uint64_t off);
// A read-write file of the runtime's own in dir, gone when the process ends however it ends (Linux: never linked);
// NULL where the platform cannot (Windows, for now). For pages taken out of RAM (core/memory/memory_spill.c).
PlatFile *plat_file_scratch(const char *dir);
// What changes when the file is replaced or written: its volume, file id, size, last write and creation (on Linux,
// status change) times in the OS's units. 0 on failure.
typedef struct { uint64_t volume, file_id, size, write_time, create_time; } PlatFileId;
int plat_file_id(PlatFile *f, PlatFileId *out);
const void *plat_file_map(PlatFile *f);                   // a read-only view of the whole file, kept until exit; NULL

// ---- the host file system under the game's save data (fs_host.c). Calls that can fail return PLAT_FS_OK (0) or the
// reason; other processes may open the same files meanwhile.
enum { PLAT_FS_OK, PLAT_FS_NOT_FOUND, PLAT_FS_EXISTS, PLAT_FS_NOT_EMPTY, PLAT_FS_BUSY, PLAT_FS_ERROR };
enum { PLAT_FS_MISSING = -1, PLAT_FS_FILE, PLAT_FS_DIR, PLAT_FS_LINK };   // plat_fs_kind; LINK: a symbolic link or
                                                                         // reparse point, never followed
int plat_fs_kind(const char *path);
int plat_fs_mkdir(const char *path);                      // PLAT_FS_EXISTS when something is there
int plat_fs_os_error(void);   // the OS error code (GetLastError, errno) of this thread's last failed plat_fs_* call
int plat_fs_rmdir(const char *path);                      // an empty directory (a read-only one too), or a link to one
int plat_fs_unlink(const char *path);                     // a file or a link; a read-only one too
// Renames a file or directory; never replaces (PLAT_FS_EXISTS). durable: the change is on the disk at return.
int plat_fs_rename(const char *from, const char *to, int durable);
int plat_fs_link(const char *existing, const char *path); // a hard link
int plat_fs_links(const char *path);                      // the file's hard link count, 0 when unknown
void plat_fs_sync_dir(const char *path);                  // a directory's entries to the disk, as far as the FS allows
// Why dir could not be renamed, for the log: into out "no permission to rename it" when this process may not delete
// it, else the programs holding a file under it ("explorer.exe 1234, ..."), else an empty string. Windows refuses to
// rename a directory with any file open under it; elsewhere out is always empty.
void plat_fs_busy_reason(const char *dir, char *out, size_t cap);
// cb(name, kind, size, ctx) for each entry of dir but "." and ".."; cb returns 0 to stop. The listing's error.
int plat_fs_list(const char *dir, int (*cb)(const char *name, int kind, uint64_t size, void *ctx), void *ctx);
// The same where the listing itself does not carry sizes (POSIX readdir): the kind from the entry's type, the size
// PLAT_FS_SIZE_UNKNOWN, no stat per entry. The PS5's RomFS index walked 205,660 files with one lstat each in 29-31 s
// (every console run, 15-16/11/2026); the caller asks a file's size when it needs it.
#define PLAT_FS_SIZE_UNKNOWN UINT64_MAX
int plat_fs_list_names(const char *dir, int (*cb)(const char *name, int kind, uint64_t size, void *ctx), void *ctx);
// An existing file for reading and, with write, writing; *err (may be NULL) gets the reason on failure.
PlatFile *plat_fs_open(const char *path, int write, int *err);
PlatFile *plat_fs_create(const char *path, int *err);     // a new file for writing; PLAT_FS_EXISTS when there
int64_t plat_file_pwrite(PlatFile *f, const void *buf, uint32_t n, uint64_t off);   // bytes written, -1 on error
int plat_file_set_size(PlatFile *f, uint64_t size);       // PLAT_FS_*
int plat_file_fsync(PlatFile *f);                         // the file's data to the disk; 1 on success
int plat_temp_dir(char *out, size_t cap);                 // the user's temporary directory, no trailing separator
int plat_exe_path(char *out, size_t cap);                 // path of the running executable; 0 on failure
uintptr_t plat_exe_base(void);                            // where the executable is loaded
// The module (executable or library) holding code address addr: its file name without directories into name, its load
// address into *base. 0 when none.
int plat_module_of(uintptr_t addr, char *name, size_t cap, uintptr_t *base);
#define PLAT_PATH_MAX 1024   // path buffers of the runtime
// The last directory separator in path ('/' or '\\'), NULL when there is none.
static inline char *plat_last_sep(const char *path) {
    char *last = NULL;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') last = (char *)p;
    return last;
}
// Environment variable as UTF-8 into out; its length, or 0 when unset, empty or too long for cap.
size_t plat_getenv(const char *name, char *out, size_t cap);
// The user's UI language as a BCP-47 tag ("ru-RU", "en-US"); "" when the system gives none. Valid for the process.
const char *plat_ui_language(void);
// The user's regional format (locale) as a BCP-47 tag; "" when the system gives none. Valid for the process.
const char *plat_user_locale(void);
uint32_t plat_thread_id(void);                            // id of the calling thread, for unique file names
// The host's time zone as an IANA name ("Europe/Madrid") into out; 0 when the system gives none.
int plat_time_zone(char *out, size_t cap);
// A system font file with the glyphs of a language ("ja", "ko", "zh-Hans", "zh-Hant", "th"): the menu shows each
// language's name in its own script. Copies the UTF-8 path into out; 0 when the system has none.
int plat_font_path(const char *lang, char *out, size_t cap);
// The operating system and its build ("Windows 10.0.28000") into out; 0 when unknown.
int plat_os_version(char *out, size_t cap);
// The file the process's stderr (the log) goes to, as a UTF-8 path; 0 when stderr is not a file (a console, a pipe).
int plat_stderr_path(char *out, size_t cap);

// ---- desktop: the in-game menu's "Copy system info" and "Open log folder"
int plat_clipboard_set(const char *utf8);                 // replaces the clipboard's text; 1 on success
int plat_open_folder(const char *path);                   // shows the folder in the file manager; 1 on success
// Hands an address (http:, https:, steam: on the PC; the caller checked what it is made of) to the system's handler
// for it, the browser as a rule, without waiting for it: xdg-open, ShellExecute, the PS5's web browser. 1 when the
// system took it; whether a window then opened is not known.
int plat_open_url(const char *url);
// A desktop shortcut named name that starts exe with dir as its working directory, each system in its own way: a .lnk
// made by the shell's IShellLink on Windows; a .desktop entry on the XDG desktop folder on Linux, executable and marked
// trusted so KDE and GNOME start it without asking, with a copy in ~/.local/share/applications for the menu. Writes the
// shortcut's path to out. 1 on success.
int plat_desktop_shortcut(const char *name, const char *exe, const char *dir, char *out, size_t cap);
// Makes exe the user's handler of scheme: URLs (GameBanana's 1-Click), run as `exe arg URL`; only rewritten when it
// differs. 1 when registered.
int plat_url_scheme(const char *scheme, const char *label, const char *exe, const char *arg);

// ---- dynamic libraries: a library some machines lack (a GPU vendor's), loaded at run time. A bare name is searched
// in the system directories only. NULL when missing.
void *plat_lib_open(const char *name);
void *plat_lib_sym(void *lib, const char *name);

// ---- machine load for the performance overlay (perfmon.c's sampling thread; each call can take milliseconds). A number
// the system does not give is -1.
typedef struct PlatLoad PlatLoad;
// Opens the counters: CPU times, the thermal zones, and the GPU engine and memory counters of the adapter whose LUID is
// gpu_luid (8 bytes, Vulkan's deviceLUID; NULL: the busiest adapter). Never NULL.
PlatLoad *plat_load_open(const uint8_t *gpu_luid);
void plat_load_close(PlatLoad *l);
// Since the previous call on l (the first call gives -1): CPU use of the machine and of this process, percent of all
// logical processors, and the hottest ACPI thermal zone in degrees Celsius.
void plat_cpu_load(PlatLoad *l, float *total_pct, float *proc_pct, float *temp_c);
// Since the previous call on l: the busiest GPU engine type in percent (as Task Manager shows it), and the adapter's
// dedicated memory in use in MB. Any GPU vendor.
void plat_gpu_load(PlatLoad *l, float *load_pct, float *vram_used_mb);
// The GPU's own memory in MiB (an integrated GPU's carve-out, set in the firmware: memory the system does not count as
// its RAM), for the adapter with Vulkan's vendor and device ids (Linux: amdgpu's mem_info_vram_total) or deviceLUID
// (Windows: DXGI's DedicatedVideoMemory). 0 when unknown.
uint64_t plat_gpu_vram_mib(uint32_t vendor, uint32_t device, const uint8_t *luid);
// Dedicated video memory this process uses as the OS counts it, in MiB (Windows: DXGI QueryVideoMemoryInfo, local
// segment, for the adapter plat_gpu_vram_mib saw); 0 when unknown (Linux).
uint64_t plat_gpu_process_vram_mib(void);
// Physical memory in MB: in use and installed on the machine, and this process's working set.
void plat_mem_info(float *used_mb, float *total_mb, float *proc_mb);
// This process's memory in bytes: resident (the working set) and private (Windows: committed private bytes; Linux: the
// resident anonymous pages). 0 when unknown.
void plat_process_memory(uint64_t *resident, uint64_t *private_bytes);
// Hands the C heap's free pages back to the system after a large release of small blocks.
void plat_heap_trim(void);
// PS5 (MKW_HEAP_GRAIN, heap_grain.h): sets the title heap's segment size from the largest free area of direct memory,
// so it can still grow when that area is under the SDK's 16 MiB. 1 when it changed (note says how), -1 when refused, else
// 0; does nothing elsewhere.
int plat_heap_guard(uint64_t largest, char *note, size_t cap);
// PS5 (MKW_HEAP_PIECES, ps5_heap_pieces.c): a heap block no single free area of direct memory holds is mapped from several
// (1) or refused (0); returns what it was. Stats: bytes mapped so, their pieces, blocks made, blocks refused. Elsewhere
// nothing, and zeros.
int plat_heap_pieces_mode(int v);
void plat_heap_pieces_stats(uint64_t out[4]);
// The C heap in bytes: in use, free inside it, and what it has mapped (all arenas); 0 when unknown (Windows).
void plat_heap_stats(uint64_t *in_use, uint64_t *free_bytes, uint64_t *mapped);

