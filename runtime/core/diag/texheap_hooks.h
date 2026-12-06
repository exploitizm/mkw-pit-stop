// Event-driven texture-heap free/alloc tracking (MKW_TEXHEAP_HOOKS, game 1.8.0).
//
// Replaces lockless walks of agl::TextureDataMgr's compacting heap + wall-clock freeze heuristics with
// lock-free per-64 KiB-unit generation counters and GPU completion-serial gating. All hook entry points
// run on the game thread with zero allocations, zero blocking locks, zero mprotect, and zero GPU waits.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define TEXHEAP_UNIT_SHIFT 16u
#define TEXHEAP_UNIT_SIZE  (1ull << TEXHEAP_UNIT_SHIFT)   // 64 KiB
#define TEXHEAP_CHUNK_UNITS 32u                            // 2 MiB = 32 x 64 KiB
#define TEXHEAP_MAX_UNITS  49152u                          // up to 3 GiB managed region (~582 KiB static BSS)

typedef struct {
    uint64_t heap_start;
    uint64_t heap_size;
    uint64_t ctrl_addr;
    uint32_t unit_count;
    uint64_t inits;
    uint64_t allocs;
    uint64_t frees;
    uint64_t free_units;
    uint64_t partial_skips;
    uint64_t discard_units;
    uint64_t discard_bytes;
    uint64_t discard_2m_chunks;
    uint64_t gen_skips;
    uint64_t serial_defers;
    uint64_t currently_free_units;
} TexHeapHookStats;

// Reset all state (used by host unit tests).
void texheap_hooks_reset(void);

// Returns 1 when MKW_TEXHEAP_HOOKS is enabled and the control object has been captured at boot.
int texheap_hooks_ready(void);

// Returns the captured control-object guest address (0 before init).
uint64_t texheap_hooks_ctrl(void);

// Pure state-machine entry points (called by the 1.8.0 host hooks and by host unit tests).
void texheap_hooks_on_init(uint64_t ctrl, uint64_t heap_start, uint64_t heap_size);
void texheap_hooks_on_alloc(uint64_t ctrl, uint64_t start, uint64_t size);
void texheap_hooks_on_free(uint64_t ctrl, uint64_t start, uint64_t size, uint64_t gpu_submit_serial);

// Governor-side discard callback context and check (safe to call under platform unit_lock).
typedef struct {
    uint64_t gpu_done_serial;
    uint64_t gen_skips;
    uint64_t serial_defers;
} TexHeapDiscardCtx;

// Returns 1 if the 64 KiB unit at `addr` is still FREE (not reallocated) and its free_serial <= gpu_done_serial.
int texheap_hooks_discard_ok(uint64_t addr, void *ctx);

// Callback invoked by texheap_hooks_consume for each coalesced ready range [addr, addr + size).
// Should return bytes actually discarded (or 0 if already unbacked / skipped).
// Sets `*range_done = 1` when all units in the range are now unbacked (so they need not be re-scanned
// until reallocated and freed again), or `0` to keep them pending for a future governor pass.
typedef uint64_t (*TexHeapDiscardFn)(uint64_t addr, uint64_t size, int is_2m, TexHeapDiscardCtx *dctx,
                                     int *range_done, void *user);

// Governor consumer: scans pending freed units top-down (whole 2 MiB chunks first, then 64 KiB runs)
// gated by `gpu_done_serial`, invoking `fn` up to `budget_bytes` (0 = unlimited).
// Returns total bytes reported discarded by `fn`.
uint64_t texheap_hooks_consume(uint64_t gpu_done_serial, uint64_t budget_bytes, TexHeapDiscardFn fn, void *user);

// Snapshot current counters (lock-free).
void texheap_hooks_stats(TexHeapHookStats *out);
