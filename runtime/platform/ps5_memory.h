#ifndef MKW_PS5_MEMORY_H
#define MKW_PS5_MEMORY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// One CPU-only direct-memory unit. Initialize to zero and serialize calls and
// accesses to the mapping. SDK failures are returned unchanged.
typedef struct {
    uintptr_t address;
    void *relocated;
    int64_t physical;
    bool reserved;
    bool committed;
    bool allocated;
} Ps5MemBlock;

enum { PS5_MEM_PAGE = 0x4000, PS5_MEM_UNIT = 0x10000 };
enum { PS5_MEM_BAD_REQUEST = -1, PS5_MEM_RELOCATED = -2 };

typedef struct {
    bool attempted;
    int allocation_status;
    int64_t physical;
    bool any_attempted;
    void *any_address;
    int any_status;
    int any_unmap_status;
    int private_status;         // the private map that writes the unit's first contents (fill_private)
    int private_unmap_status;
    bool fixed_attempted;
    void *fixed_address;
    int mapping_status;
} Ps5MemCommitReport;

int ps5_mem_reserve(Ps5MemBlock *block, uintptr_t address);
// An optional report preserves raw SDK results even if cleanup also fails.
int ps5_mem_commit(Ps5MemBlock *block, Ps5MemCommitReport *report);
// The same with the unit's first contents written by fill(ctx, unit) instead of zeros, before any thread can see them.
// A fill's nonzero result fails the commit and is returned.
int ps5_mem_commit_fill(Ps5MemBlock *block, Ps5MemCommitReport *report, int (*fill)(void *ctx, void *unit), void *ctx);
// First try an OS-chosen map of the same unit and discard it before mapping at
// the owned reservation. A failed OS-chosen map does not suppress the fixed test.
int ps5_mem_commit_probe(Ps5MemBlock *block, Ps5MemCommitReport *report);
// Running totals in ns of the commits' steps, every thread (never reset): direct-memory allocation, the private map and
// its unmap, the fill (zeros for a fresh unit, the bytes of a packed one), the fixed map at the guest address; then the
// same commits' whole time and count for fresh units (no fill function) apart; then the time threads waited for the
// fault path's spin locks (ps5_spin_lock) and how many sleeps those waits took. plat_mem_cost_ns reads them.
enum { PS5_COMMIT_ALLOC, PS5_COMMIT_PRIVMAP, PS5_COMMIT_FILL, PS5_COMMIT_FIXED, PS5_COMMIT_FRESH_NS, PS5_COMMIT_FRESH_N,
       PS5_COMMIT_SPIN_NS, PS5_COMMIT_SPIN_SLEEPS, PS5_COMMIT_N };
void ps5_mem_commit_times(uint64_t out[PS5_COMMIT_N]);

// The spin locks of the guest fault path (a unit's lock, MKW_FILL_WINDOW's, MKW_ZERO_POOL's, MKW_PACK's decompression
// contexts): spin while the holder is likely running, then sleep, so that a holder off its CPU gets one back. A pure
// spin froze the game twice on 30/11/2026 (frames 1372 and 1374, menus): 8 guest threads spun in fw_lock on all 8 CPUs
// of CCX-0, where MKW_PS5_CCX pins guest threads, for minutes, and the lock was never let go. Its holder is not in those
// logs (the hang watch lists threads with no CPU only in the kernel log); every other thread waited on a condition
// variable, so it was a guest thread off its CPU: the PS5 scheduler neither preempts a running thread for a woken one
// nor moves a queued one while no CPU of its mask is idle (the CCX livelock of 2310222c). Signal-safe (nanosleep,
// errno kept), for the fault handler.
// Which lock a wait was for (ps5_spin_times, MKW_TRACE=perf's spin_* ledger entries): T-006 (06/12/2026) found 37 % of
// the unpack storms' time in these waits and could not say which lock they were.
enum { PS5_SPIN_OTHER, PS5_SPIN_UNIT, PS5_SPIN_FW, PS5_SPIN_SLAB, PS5_SPIN_ZP, PS5_SPIN_DCTX, PS5_SPIN_N };
typedef struct {
    uint64_t t0;       // first failed try, 0 none yet
    uint32_t sleeps;
    uint32_t id;       // PS5_SPIN_*: the lock waited for (0 when not said)
} Ps5SpinWait;
void ps5_spin_wait(Ps5SpinWait *w);         // one step of the wait, after a failed try
void ps5_spin_done(const Ps5SpinWait *w);   // the lock is taken: the wait into the PS5_COMMIT_SPIN_* totals and w->id's
void ps5_spin_lock_slow(volatile void *lock);
void ps5_spin_lock_slow_id(volatile void *lock, int id);
static inline void ps5_spin_lock_id(volatile void *lock, int id) {   // a byte for __atomic_test_and_set, cleared to unlock
    if (__builtin_expect(__atomic_test_and_set(lock, __ATOMIC_ACQUIRE), 0)) ps5_spin_lock_slow_id(lock, id);
}
static inline void ps5_spin_lock(volatile void *lock) { ps5_spin_lock_id(lock, PS5_SPIN_OTHER); }
// Running totals (never reset) of the waits by lock: ns[PS5_SPIN_N] then sleeps[PS5_SPIN_N].
void ps5_spin_times(uint64_t out[2 * PS5_SPIN_N]);
static inline void ps5_spin_unlock(volatile void *lock) { __atomic_clear((volatile char *)lock, __ATOMIC_RELEASE); }
typedef enum { PS5_MEM_NONE, PS5_MEM_READ, PS5_MEM_RW } Ps5MemProt;
int ps5_mem_protect_native(Ps5MemBlock *block, size_t offset, size_t bytes, Ps5MemProt protection);
// A protect batch (one per thread): while one is open, ps5_mem_protect_native records each native page's final mode and
// the flush makes one sceKernelMprotect per run of equal mode. A frozen 2 MiB region's thaw was ~128 calls of ~44 us
// each, 9-10 ms on the game thread that wrote it (15/11/2026). The caller keeps the pages' units locked until the
// flush, so nobody sees the bookkeeping ahead of the protection.
enum { PS5_PROT_BATCH_PAGES = 512 };   // 8 MiB of native pages: a flush comes first when a page falls outside
typedef struct {
    uintptr_t base;   // first native page of the batch
    int n;            // pages from base with a slot (-1: no change)
    int err;          // the first failed call's result
    int16_t prot[PS5_PROT_BATCH_PAGES];
} Ps5ProtBatch;
void ps5_mem_batch_begin(Ps5ProtBatch *batch);
int ps5_mem_batch_flush(void);   // the first error since the last flush, 0 if none
int ps5_mem_batch_end(void);     // flushes and closes the thread's batch
Ps5ProtBatch *ps5_mem_batch_swap(Ps5ProtBatch *batch);   // the fault handler: protections it makes take effect now
int ps5_mem_protect(Ps5MemBlock *block, size_t offset, size_t bytes, bool writable);
int ps5_mem_decommit(Ps5MemBlock *block);
// The same for n committed units in a row (blocks[i] at blocks[0]'s address + i units): one unmap and, where it lands in
// place, one reservation for the whole run. MKW_MAP_PROBE, 28/11/2026 on the console: 32 unmaps of 64 KiB took 1,353 us
// against 14.5 for one of 2 MiB (maps cost ~2 us either way). The caller holds every unit's lock.
// Commit up to 32 contiguous fresh (zeroed) units in one direct-memory allocation, one private zeroing map, and one
// fixed guest map; each block may still be decommitted and released individually afterwards (MKW_MAP_PROBE, 28/11/2026).
// On failure nothing is left committed and the caller falls back to single-unit commits. Caller holds every unit's lock.
int ps5_mem_commit_run(Ps5MemBlock *const *blocks, int n);
// MKW_COMMIT_SPLIT: commit up to n contiguous fresh units (at least 2 when splitting across partial slabs, or a fresh
// OS slab when partial slabs are checkerboarded below the hard cap); *committed receives the units committed (0 on error).
int ps5_mem_commit_run_part(Ps5MemBlock *const *blocks, int n, int *committed);
int ps5_mem_commit_run_split_mode(int on);
bool ps5_mem_commit_run_split_on(void);
// Since the last call: runs split into sub-runs, partial-slab sub-runs committed, fresh-slab fallbacks.
void ps5_mem_commit_run_split_stats(uint64_t out[3]);
int ps5_mem_decommit_run(Ps5MemBlock *const *blocks, int n);
int ps5_mem_release(Ps5MemBlock *block);
// MKW_ZERO_POOL: released units are kept and zeroed on a thread of their own ("zeropool"), and fresh commits take one
// instead of allocating and zeroing their own (ps5_memory.c). on 0 gives the kept units back. -1: no thread.
int ps5_mem_zero_pool(int on);
uint64_t ps5_mem_zero_pool_bytes(void);   // held by the pool now (free for the guest's commits)
// since the last call: taken zeroed, taken not yet zeroed, missed (pool empty), recycled, zeroed by the thread; then
// the units zeroed and waiting now
void ps5_mem_zero_pool_stats(uint64_t out[7]);
// MKW_FILL_WINDOW: units' first contents written through one shared window, unmapped once per 32 (ps5_memory.c)
int ps5_mem_fill_window(int on);
int ps5_mem_dmem_zone(int on);         // MKW_DMEM_ZONE: small units from the top of direct memory down
int ps5_mem_guest_slab(int on);        // MKW_GUEST_SLAB: 2 MiB top-down physical slabs for 64 KiB guest units
void ps5_mem_guest_slab_trim(void);    // release cached empty guest slabs back to direct memory
void ps5_mem_guest_slab_stats(uint64_t out[5]);   // active slabs, free units in partial, os allocs, os frees, fallbacks
int64_t ps5_mem_guest_slab_floor(void);   // the lowest slab placed by stepping down (-1: none yet)
int ps5_mem_dmem_bestfit(int on);     // MKW_DMEM_BESTFIT: slabs and high-zone pieces into the smallest free area first
int ps5_mem_dmem_bestfit_on(void);
// The free areas a scan found ({first byte, bytes} each; scratch: n entries), kept for MKW_DMEM_BESTFIT's placement.
void ps5_mem_dmem_holes_publish(const int64_t (*areas)[2], int n, uint64_t *scratch);
// MKW_DMEM_BESTFIT's placements, listed areas found taken since, and areas the last scan listed.
void ps5_mem_dmem_bestfit_stats(uint64_t out[3]);
int ps5_mem_commit_run_mode(int on);   // MKW_COMMIT_RUN: ps5_mem_commit_run allowed
// MKW_FAULT_RUN: with MKW_GUEST_SLAB, a run declined for the free units partial slabs hold is taken from a partial slab
// with that many free in a row instead (no new slab), and declined only when none has them.
int ps5_mem_commit_run_partial(int on);
// Since the last call: runs committed, their units, runs declined (bad request: slab rule or no partial room), runs
// taken from a partial slab under the free-units rule, runs failed otherwise (allocation, map).
void ps5_mem_commit_run_stats(uint64_t out[5]);
bool ps5_mem_commit_run_on(void);
uint64_t ps5_mem_fill_window_flushes(void);   // since the last call
// MKW_MAP_PROBE: one 2 MiB fixed map against 32 of 64 KiB, their unmaps, a part released on its own; the line into out
void ps5_mem_map_probe(char *out, size_t cap);
// Direct memory for the runtime's own use (MKW_PACK's store) at an OS-chosen address aligned to align: bytes and align
// multiples of PS5_MEM_UNIT. NULL when the memory or the map fails (nothing kept). The host model (not __PROSPERO__)
// takes it from the C heap, so its tests' direct-memory counts stay those of the guest.
void *ps5_mem_map_host(size_t bytes, size_t align, int64_t *physical);
int ps5_mem_unmap_host(void *at, size_t bytes, int64_t physical);

#endif
