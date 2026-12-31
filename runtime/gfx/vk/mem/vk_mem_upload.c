#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "heap_census.h"
#include "texheap_hooks.h"
#include "gfx.h"
#include "hangwatch.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_pool_index.h"
#include "vk.h"
#include "vk_exec.h"
#include "vk_mem_internal.h"
#include "platform/platform.h"

// ---------------------------------------------------------------- upload batches and deferred destruction
typedef struct { VkBuffer buf; VmaAllocation alloc; } Staging;
typedef struct {
    VkCommandBuffer cb;
    VkFence fence;
    uint64_t seq;
    Staging *stg;
    int nstg, cap;
    VkDeviceSize stg_bytes;   // staging the batch holds (vk_upload_flush_over)
    uint64_t texels;          // ASTC texels its dispatches decode (vk_upload_work)
    uint32_t calls;           // vk_upload_begin calls that recorded into it
    uint32_t ops;             // ASTC regions / dispatches recorded into it (vk_upload_work_ops)
    int ut;                   // MKW_UPLOAD_TIME slot, -1: untimed
    uint32_t crumb;           // its start mark (diag/vk_crumbs.c), 0 none
} Batch;

enum { DEAD_IMAGE = 1, DEAD_IMAGE_VMA, DEAD_VIEW, DEAD_BUFFER_VMA, DEAD_CALL };
// seq: the upload batch, tl: the submission part (vk_sync_part_done) and fence: the submission (timeline value) that may
// still use it; vma: NULL = the runtime's; use: MKW_GPU_GUARD, the newest part that named it (vk_mem_defer_use)
typedef struct { int kind; uint64_t handle; VmaAllocation alloc; uint64_t seq, tl, fence; VmaAllocator vma; uint64_t use; } Dead;

// Lock order: the queue lock, then sp_lock (vk_sparse.c: vk_sparse_order takes it under the queue lock), then cmd_lock
// (slot_get records each new slot's zero fill here under sp_lock). vk_upload_flush, the one place that submits under
// cmd_lock, takes the queue lock first. Taking it under cmd_lock made a cycle, the likeliest cause of the PS5's stop
// after "sparse bind 2" (run 5, 13/11/2026; MKW_HANG_WATCH names the threads if it comes back): the replay thread
// holds the queue lock and waits for sp_lock (vk_sparse_order, after its memory census, which on the PS5 makes several
// kernel calls with the queue lock held), a game thread holds sp_lock and waits for cmd_lock (vk_sparse_remap ->
// slot_get -> vk_upload_begin), and a thread sending an upload batch holds cmd_lock and waits for the queue lock.
static PlatRMutex cmd_lock;
static uint32_t cmd_owner;               // the thread holding cmd_lock, for the hang watch (read with no lock)
static _Thread_local int cmd_depth;
// MKW_TRACE=perf: cmd_lock takes that had to wait, and wait_and_collect's GPU waits (read and reset by
// vk_upload_wait_stats): an ASTC upload's recording took up to 1.9 s under the texture lock (run uptime, 16/11/2026).
static uint64_t ct_n, ct_ns, ct_max, wc_n, wc_ns, wc_max;
static inline __attribute__((always_inline)) void cmd_take(void) {
    const char *prev = hang_mark("upload: cmd_lock waiting");
    if ((rt_trace & RT_TRACE_PERF) && !plat_rmutex_trylock(&cmd_lock)) {
        uint64_t t0 = plat_now_ns();
        plat_rmutex_lock(&cmd_lock);
        uint64_t dt = plat_now_ns() - t0;
        ct_n++, ct_ns += dt;
        if (dt > ct_max) ct_max = dt;
    } else if (!(rt_trace & RT_TRACE_PERF)) {
        plat_rmutex_lock(&cmd_lock);
    }
    hang_mark(prev);
    if (!cmd_depth++) __atomic_store_n(&cmd_owner, hang_tid(), __ATOMIC_RELAXED);
}
static inline __attribute__((always_inline)) void cmd_give(void) {
    if (!--cmd_depth) __atomic_store_n(&cmd_owner, 0, __ATOMIC_RELAXED);
    plat_rmutex_unlock(&cmd_lock);
}
uint32_t vk_upload_owner(void) { return __atomic_load_n(&cmd_owner, __ATOMIC_RELAXED); }
static int depth;                     // vk_upload_begin calls not yet ended: a flush inside one would end its cb
static PlatOnce cmd_once = PLAT_ONCE_INIT;
static VkCommandPool cmd_pool;
static Batch open_b;
static int open_active;
static Batch *inflight;
static int ninflight, cap_inflight;
static Batch *spare;                  // completed batches whose command buffer and fence are reused
static int nspare, cap_spare;
static int fence_waiters;   // flushes waiting for a batch's fence without cmd_lock (vk_upload_flush)
static uint64_t next_seq, done_seq;   // batches handed out / completed (all batches up to done_seq)
static Dead *dead;
static int ndead, cap_dead;
static uint64_t tl_noted;             // newest part value vk_sync.c reported submitted

static void cmd_init(void *p) {
    (void)p;
    return;
}

void vk_mem_grow(void **arr, int *cap, size_t elem) {
    *cap = *cap ? *cap * 2 : 16;
    void *n = realloc(*arr, (size_t)*cap * elem);
    if (!n) rt_fatal("vk: out of memory (upload bookkeeping)");
    *arr = n;
}

static void free_staging(VkCtx *c, Batch *b) {
    for (int i = 0; i < b->nstg; i++) vmaDestroyBuffer(c->vma, b->stg[i].buf, b->stg[i].alloc);
    b->nstg = 0;
}

// Batches complete in submission order (one queue): retire from the front while their fences are signalled.
static void retire(VkCtx *c, int wait_all) {
    int k = 0;
    for (; k < ninflight; k++) {
        Batch *b = &inflight[k];
        if (wait_all) {
            const char *prev = hang_mark_val("upload retire: vkWaitForFences", b->seq);
            vkWaitForFences(c->device, 1, &b->fence, VK_TRUE, UINT64_MAX);
            hang_mark(prev);
        }
        else if (vkGetFenceStatus(c->device, b->fence) != VK_SUCCESS) break;
        free_staging(c, b);
        vk_uptime_done(b->ut, b->seq, b->stg_bytes, b->texels, b->calls);
        done_seq = b->seq;
        if (nspare == cap_spare) vk_mem_grow((void **)&spare, &cap_spare, sizeof *spare);
        spare[nspare++] = *b;
    }
    memmove(inflight, inflight + k, (size_t)(ninflight - k) * sizeof *inflight);
    ninflight -= k;
}

static void collect_locked(VkCtx *c) {
    retire(c, 0);
    uint64_t tl = vk_sync_part_done(), fdone = 0;
    if (c->timeline) vkGetSemaphoreCounterValue(c->device, c->timeline, &fdone);
    int k = 0;
    for (int i = 0; i < ndead; i++) {
        Dead *d = &dead[i];
        if (d->seq > done_seq || d->tl > tl || d->fence > fdone) { dead[k++] = *d; continue; }
        if (d->use && d->kind != DEAD_CALL)
            vk_guard_dead(d->kind == DEAD_VIEW ? "image view" : d->kind == DEAD_BUFFER_VMA ? "buffer" : "image",
                          d->handle, 0, d->use);
        switch (d->kind) {
        case DEAD_IMAGE: vkDestroyImage(c->device, (VkImage)(uintptr_t)d->handle, NULL); break;
        case DEAD_IMAGE_VMA: vmaDestroyImage(c->vma, (VkImage)(uintptr_t)d->handle, d->alloc); break;
        case DEAD_VIEW: vkDestroyImageView(c->device, (VkImageView)(uintptr_t)d->handle, NULL); break;
        case DEAD_BUFFER_VMA: vmaDestroyBuffer(d->vma ? d->vma : c->vma, (VkBuffer)(uintptr_t)d->handle, d->alloc); break;
        case DEAD_CALL: ((void (*)(void *))(uintptr_t)d->handle)((void *)d->alloc); break;
        }
    }
    ndead = k;
}

VkCommandBuffer vk_upload_begin(void) {
    plat_once(&cmd_once, cmd_init, NULL);
    cmd_take();
    VkCtx *c = vk_ctx();
    if (!c) rt_fatal("vk: upload before vk_init");
    depth++;
    if (open_active) {
        open_b.calls++;
        vk_uptime_call(open_b.ut, __builtin_return_address(0));
        return open_b.cb;
    }
    if (!cmd_pool) {
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                      .queueFamilyIndex = c->gfx_family};
        if (vkCreateCommandPool(c->device, &pi, NULL, &cmd_pool) != VK_SUCCESS) rt_fatal("vk: upload command pool");
    }
    retire(c, 0);
    memset(&open_b, 0, sizeof open_b);
    if (nspare && !fence_waiters) {   // a spare's fence may be one a flush waits for without cmd_lock
        Batch s = spare[--nspare];
        open_b.cb = s.cb, open_b.fence = s.fence, open_b.stg = s.stg, open_b.cap = s.cap;
        vkResetCommandBuffer(open_b.cb, 0);
        vkResetFences(c->device, 1, &open_b.fence);
    } else {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmd_pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkAllocateCommandBuffers(c->device, &ai, &open_b.cb) != VK_SUCCESS ||
            vkCreateFence(c->device, &fi, NULL, &open_b.fence) != VK_SUCCESS)
            rt_fatal("vk: upload command buffer");
    }
    vk_cb_begin(open_b.cb, "an upload batch", 0);   // cmd_lock held
    open_b.seq = ++next_seq;
    open_b.crumb = vk_crumb_begin(open_b.cb, VK_CRUMB_UPLOAD, (uint32_t)open_b.seq, 0, 0, 0, NULL, 0);
    open_b.calls = 1;
    open_b.ut = vk_uptime_begin(open_b.cb);
    vk_uptime_call(open_b.ut, __builtin_return_address(0));
    open_active = 1;
    return open_b.cb;
}

void vk_upload_end(void) {
    depth--;
    cmd_give();
}

void vk_upload_lock(void) {
    plat_once(&cmd_once, cmd_init, NULL);
    cmd_take();
}
void vk_upload_unlock(void) { cmd_give(); }

void vk_upload_work_ops(VkCommandBuffer cb, uint64_t texels, uint32_t ops) {
    cmd_take();
    if (open_active && open_b.cb == cb) open_b.texels += texels, open_b.ops += ops;
    cmd_give();
}

void vk_upload_work(VkCommandBuffer cb, uint64_t texels) { vk_upload_work_ops(cb, texels, 0); }

// Staging memory comes from a pool of its own that keeps STG_MIN_BLOCKS blocks from its first use (at boot). In the
// default pools VMA creates a block under the lock of its memory type (VmaBlockVector::Allocate), so a block made by
// the headroom thread (vk_headroom.c) or a burst of uploads held every staging allocation of the render thread: one
// took 47-50 ms, for a few bytes, in the first frame after a save load. Larger buffers than a block go to the default
// pool.
#ifdef MKW_PS5_NATIVE
// One 32 MiB block pre-allocated at boot covers up to 32 MiB single staging uploads (5.59-18.3 MiB 4065x4065/4096x4096
// textures failed in ko-sw20 when STG_BLOCK=8 MiB forced them onto the default heap0 pool while largest=4 MiB).
#define STG_BLOCK (32ull << 20)
#define STG_MIN_BLOCKS 1
#else
#define STG_BLOCK (64ull << 20)
#define STG_MIN_BLOCKS 2
#endif
static VmaPool stg_pool;
static int stg_pool_tried;

// Waits for the GPU up to the newest submission, its parts already sent (the one being recorded) and every upload batch
// in flight, then frees what they held.
void vk_upload_wait_stats(uint64_t out[6]) {   // cmd_lock waits (n, ns, max), wait_and_collect (n, ns, max); resets
    out[0] = ct_n, out[1] = ct_ns, out[2] = ct_max, out[3] = wc_n, out[4] = wc_ns, out[5] = wc_max;
    ct_n = ct_ns = ct_max = wc_n = wc_ns = wc_max = 0;
}
static void wait_and_collect_body(VkCtx *c);
static void wait_and_collect(VkCtx *c) {
    uint64_t t0 = plat_now_ns();
    wait_and_collect_body(c);
    uint64_t dt = plat_now_ns() - t0;
    wc_n++, wc_ns += dt;
    if (dt > wc_max) wc_max = dt;
}
static void wait_and_collect_body(VkCtx *c) {
    vk_sync_fence_wait(vk_sync_issued(), UINT64_MAX);
    cmd_take();
    uint64_t parts = tl_noted;
    cmd_give();
    vk_queue_lock();   // flush any deferred upload batches in parts[] before waiting on their fences
    vk_queue_unlock();
    vk_sync_part_wait(parts);
    cmd_take();
    retire(c, 1);
    collect_locked(c);
    cmd_give();
}

// --probe-vkmem: the next vk_staging_fail_test staging buffers fail as out of memory, so the relief paths (texture trim,
// waits) run as on a console low on memory; 0 in a game run.
int vk_staging_fail_test;
static VkResult create_staging(VkCtx *c, const VkBufferCreateInfo *bi, const VmaAllocationCreateInfo *aci, VkBuffer *b,
                               VmaAllocation *a, VmaAllocationInfo *info) {
    if (__atomic_load_n(&vk_staging_fail_test, __ATOMIC_RELAXED) > 0) {
        __atomic_sub_fetch(&vk_staging_fail_test, 1, __ATOMIC_RELAXED);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return vmaCreateBuffer(c->vma, bi, aci, b, a, info);
}

// NULL when out of memory and fatal is 0.
static void *staging(VkDeviceSize size, VkBuffer *buf, VmaAllocation *alloc, int fatal) {
    VkCtx *c = vk_ctx();
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size ? size : 16,
                             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo aci = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                   .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    if (!__atomic_load_n(&stg_pool_tried, __ATOMIC_ACQUIRE)) {
        plat_once(&cmd_once, cmd_init, NULL);
        cmd_take();
        if (!stg_pool_tried) {
            uint32_t type;
            VmaPoolCreateInfo pi = {.blockSize = STG_BLOCK, .minBlockCount = STG_MIN_BLOCKS};
            if (vmaFindMemoryTypeIndexForBufferInfo(c->vma, &bi, &aci, &type) == VK_SUCCESS) {
                pi.memoryTypeIndex = type;
                if (vmaCreatePool(c->vma, &pi, &stg_pool) != VK_SUCCESS) stg_pool = NULL;
            }
            rt_log("vk: staging pool %s (%d blocks of %llu MiB kept)", stg_pool ? "created" : "unavailable: default pool",
                   STG_MIN_BLOCKS, (unsigned long long)(STG_BLOCK >> 20));
            __atomic_store_n(&stg_pool_tried, 1, __ATOMIC_RELEASE);
        }
        cmd_give();
    }
    if (stg_pool && bi.size <= STG_BLOCK) aci.pool = stg_pool;
    VmaAllocationInfo info;
    VkBuffer b;
    VmaAllocation a;
    VkResult r = create_staging(c, &bi, &aci, &b, &a, &info);
    // Out of memory: the default pool (the staging pool's blocks may all be in use), then idle textures given back
    // (run-race6 stopped on a 341 KiB staging buffer with the heap full of them).
    if (r != VK_SUCCESS && aci.pool) aci.pool = NULL, r = create_staging(c, &bi, &aci, &b, &a, &info);
    for (int round = 0; r != VK_SUCCESS && round < 4 && vk_texture_trim(bi.size * 2 + (8ull << 20)); round++) {
        vk_mem_collect();
        r = create_staging(c, &bi, &aci, &b, &a, &info);
    }
    // Last: wait for the GPU up to the newest submission, its parts already sent (the one being recorded) and every
    // upload batch in flight, so finalized pools, released textures waiting for their fence (cap-race1 died with 454
    // of them and heap0 at its cap; img-par4 with 2 630) and the staging of finished batches are freed, then try once
    // more.
    if (r != VK_SUCCESS && (retiring_count() || dead_pending() || ninflight)) {
        wait_and_collect(c);
        r = create_staging(c, &bi, &aci, &b, &a, &info);
        rt_log("vk: staging of %llu bytes after waiting for the GPU and the upload batches: %s",
               (unsigned long long)size, r == VK_SUCCESS ? "made" : "still out of memory");
    }
    // No retry in device-local host-visible memory: outside a pool VMA already tries every memory type that fits once
    // the preferred one fails (heap1's host-visible types on the Radeon 660M; h0b, 07/11/2026: heap0 at 200 MiB
    // replays the race without failing). cap-race1, cap-race6 and img-par4 died with both heaps at their caps.
    if (r != VK_SUCCESS) {
        vk_oom_census("staging buffer");
        vram_log(0);
        if (!fatal) return NULL;
        rt_fatal("vk: staging buffer of %llu bytes failed (%d)", (unsigned long long)size, (int)r);
    }
    *buf = b;
    if (alloc) *alloc = a;   // the caller destroys it (vmaDestroyBuffer) after vk_upload_flush(1)
    else {
        if (open_b.nstg == open_b.cap) vk_mem_grow((void **)&open_b.stg, &open_b.cap, sizeof *open_b.stg);
        open_b.stg[open_b.nstg++] = (Staging){b, a};
        open_b.stg_bytes += size;
    }
    return info.pMappedData;
}

void *vk_staging(VkDeviceSize size, VkBuffer *buf, VmaAllocation *alloc) { return staging(size, buf, alloc, 1); }
// The same, NULL when out of memory even after waiting for the GPU (the caller gives up on what it was doing).
void *vk_staging_try(VkDeviceSize size, VkBuffer *buf, VmaAllocation *alloc) { return staging(size, buf, alloc, 0); }

// MKW_PRECHECK_MAKE (vk_tex_slots.c): a caller-owned staging buffer, or NULL with nothing trimmed, sent or waited for (released and idle
// entries belong to tex_lock, which that thread does not hold while it stages; from upstream b2aa929c, #899, MIT)
void *vk_staging_try_nowait(VkDeviceSize size, VkBuffer *buf, VmaAllocation *alloc) {
    VkCtx *c = vk_ctx();
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size ? size : 16,
                             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo aci = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                   .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    // the staging pool once staging() made it (the first upload); the default pool before
    if (__atomic_load_n(&stg_pool_tried, __ATOMIC_ACQUIRE) && stg_pool && bi.size <= STG_BLOCK) aci.pool = stg_pool;
    VmaAllocationInfo info;
    VkResult r = create_staging(c, &bi, &aci, buf, alloc, &info);
    if (r != VK_SUCCESS && aci.pool) aci.pool = NULL, r = create_staging(c, &bi, &aci, buf, alloc, &info);
    return r == VK_SUCCESS ? info.pMappedData : NULL;
}

// Out of memory: released and idle textures go (vk_texture_trim), and, with no vk_upload_begin open (this thread's or
// another's: the lock waits for it), the open batch is sent and waited for; then the GPU and the batches in flight are
// waited for and what they held is freed. What was released or evicted while the batch was open waits for it (defer),
// and nothing inside the batch can send it (tt4, 09/11/2026: 978 releases still pending after waiting for the GPU).
#define DMEM_SOFT_BYTES (1536ull << 20)
// 768 MiB (was 1024 MiB): running hard texture eviction whenever free < 1 GiB evicted live track textures with 887 MiB
// free (ko-sw18 L7465), while 640 MiB let VRAM reach 5,249 MiB by t=210 s (ko-sw19); 768 MiB keeps Rally 2 headroom.
#define DMEM_HARD_BYTES (768ull << 20)
#define GOV_REL_SOFT    (64ull << 20)
#define GOV_TRIM_HARD   (512ull << 20)
// MKW_GOV_TOTAL (default 1, "ab" to compare): the levels read all free direct memory (plat_mem_dmem_free_total), not
// only its largest free area, with DMEM_FLOOR_BYTES as a floor for that area so a large allocation still finds room;
// and the hard level's texture trim is the gentler vk_texture_trim_gov. On the largest area alone the governor sat at
// 602 MiB in a race while 1,262-1,503 MiB were free (tls-new4, 19/11/2026): hard every pass, 10 GiB of textures evicted.
#define DMEM_FLOOR_BYTES (48ull << 20)

uint64_t vk_upload_stg_bytes(void) {
    VkCtx *c = vk_ctx();
    VmaPool p = __atomic_load_n(&stg_pool, __ATOMIC_ACQUIRE);
    if (!c || !p) return 0;
    VmaStatistics st = {0};
    vmaGetPoolStatistics(c->vma, p, &st);
    return st.blockBytes;
}

// MKW_PACK=1 (default 0, 1 in the PS5 profile; cfg.c): cold guest memory compressed and its direct memory given
// back (plat_mem_pack, ps5_guest_memory.c), before textures are evicted. Run memgrow2 (16/11/2026): ~1.2 GiB of one pool
// is data the game no longer reads but never returns. Only on the governor's own thread (vk_headroom.c, force 0): the
// others that call it (vk_mem_relieve) are the game's and the replay's, on the frame's critical path. It packs toward
// DMEM_SOFT_BYTES + PACK_MARGIN free, at most PACK_BUDGET_US a tick (~750 units at ~130 us each, below-normal priority,
// one tick per 500 ms). MKW_PACK_COLD_S (default 30; EglantinePS5 used 20-60 s): frozen for at least that long.
// MKW_PACK_STORE_MIB (default 512, 1024 in the PS5 profile): the store's cap, in 1 MiB slabs of direct memory. MKW_PACK_VERIFY=1: each unit's
// bytes kept too and compared when it unpacks (the copies count toward the cap).
#define PACK_MARGIN (256ull << 20)
// 14 ms cap per governor tick (250 ms min interval): keeps every governor pass well under 30 ms (ko-sw17's 100 ms
// caused 324 passes > 30 ms, up to 98.9 ms) while sustaining enough packing throughput to prevent guest growth OOM.
#define PACK_BUDGET_US 14000u

// MKW_PACK_TEXFREE (default 1 in the PS5 profile, with MKW_PACK): the free blocks of agl::TextureDataMgr's texture heap
// are packed first. A Knockout Tour's guest growth is that heap (2,372 MiB), and its free blocks held 300-650 MiB of
// backed memory while racing and 1,349 MiB at a rally's change (heap census, koTEX2 27/11/2026): texture data the heap
// has evicted or moved, still backed. The 2 MiB regions that lie wholly inside a free block are frozen (the cold
// feed's vk_mem_cold_freeze: a write thaws one) and packed without the cold wait, TEXFREE_COLD_MS only; then the usual
// pass. Lossless as all packing: a block the game allocates meanwhile unpacks on its first access with its bytes.
// Only on the governor's own thread (pack_step, force 0).
// MKW_PACK_TEXFREE_DISCARD (default 1 when MKW_PACK_TEXFREE=1; 0 reverts to lossless ZSTD, "ab" for A/B):
// agl::TextureDataMgr's block descriptors live in its control object outside [mbase, mbase+msize), so every byte in
// a 0xd15ab1ed free block is dead freed texture data. Lossless ZSTD skipped 190-310 MiB of incompressible ASTC free
// blocks on SK_RATIO (ko-sw21/sw23) and accumulated 200-323 MiB of fragmented 1 MiB store slabs. Discarding strictly
// interior 64 KiB units that stay continuously free in every tick for >= TEXFREE_COLD_MS (2 s = 120 frames, well past
// 1-frame async replay lag) AND stay hardware read-only under the same freeze generation (pk_check_locked) reclaims
// 100% of dead texture heap memory with zero ZSTD cost and zero store slabs.
#define TEXFREE_MAX 512
#define TEXFREE_COLD_MS 2000u
#define TEXFREE_UNIT (64ull << 10)
#define TEXFREE_REGION (1ull << REG_SHIFT)
static uint64_t texfree_regions, texfree_packed;   // regions that gave memory back, and how much, since the last line
typedef struct {
    const PlatPackParams *base;
    uint64_t t0;
    uint64_t budget_ns;
    int max_freezes;
    int new_freezes;
    uint64_t freed;
    uint64_t regions;
} TexFreeHooksCtx;

static uint64_t texfree_hooks_cb(uint64_t addr, uint64_t size, int is_2m, TexHeapDiscardCtx *dctx,
                                 int *range_done, void *user) {
    TexFreeHooksCtx *cx = (TexFreeHooksCtx *)user;
    if (cx->freed >= cx->base->target_bytes || plat_now_ns() - cx->t0 >= cx->budget_ns) {
        *range_done = 0;
        return 0;
    }
    if (!plat_mem_backed_bytes(addr, size)) {
        *range_done = 1;
        return 0;
    }
    uint64_t reg = addr & ~(TEXFREE_REGION - 1);
    if (!mem_frozen(reg)) {
        if (!is_2m || cx->new_freezes >= cx->max_freezes) {
            *range_done = 0;
            return 0;
        }
        cx->new_freezes++;
        (void)vk_mem_cold_freeze(reg);
        if (!mem_frozen(reg)) {
            *range_done = 0;
            return 0;
        }
    }
    PlatPackParams p = *cx->base;
    p.target_bytes = cx->base->target_bytes - cx->freed;
    p.cold_ms = 0;
    p.backoff = 0;
    p.discard = 1;
    p.discard_ok = texheap_hooks_discard_ok;
    p.discard_ctx = dctx;
    uint64_t f = plat_mem_pack_range(addr, addr + size, &p);
    cx->freed += f;
    if (f) cx->regions++;
    *range_done = (plat_mem_backed_bytes(addr, size) == 0);
    return f;
}

static uint64_t texfree_pack_hooks(const PlatPackParams *base, uint64_t avail) {
    static uint64_t hook_packed, hook_regions, last_log;
    TexFreeHooksCtx cx = {
        .base = base,
        .t0 = plat_now_ns(),
        .budget_ns = (uint64_t)base->budget_us * 700ull,
        .max_freezes = avail < (512ull << 20) ? 4 : 2,
    };
    uint64_t freed = texheap_hooks_consume(vk_sync_fence_done(), base->target_bytes, texfree_hooks_cb, &cx);
    hook_packed += freed;
    hook_regions += cx.regions;
    if (hook_packed && plat_now_ns() - last_log > 30000000000ull) {
        TexHeapHookStats st;
        texheap_hooks_stats(&st);
        rt_log("vk: memory governor: texture heap hooks (MKW_TEXHEAP_HOOKS): %.1f MiB discarded from %llu regions "
               "(2M=%llu gen_skip=%llu ser_defer=%llu partial=%llu alloc=%llu free=%llu)",
               hook_packed / 1048576.0, (unsigned long long)hook_regions, (unsigned long long)st.discard_2m_chunks,
               (unsigned long long)st.gen_skips, (unsigned long long)st.serial_defers,
               (unsigned long long)st.partial_skips, (unsigned long long)st.allocs, (unsigned long long)st.frees);
        hook_packed = hook_regions = 0;
        last_log = plat_now_ns();
    }
    return freed;
}

static uint64_t texfree_pack(const PlatPackParams *base, uint64_t avail) {
    static int on = -1, disc_knob = -1, hooks_on = -1;
    static uint64_t tf_ranges[TEXFREE_MAX][2];
    static uint64_t tf_mbase, tf_msize;
    static uint32_t *tf_since;
    static size_t tf_nunits;
    if (on < 0) on = cfg_bool("MKW_PACK_TEXFREE");
    if (!on) return 0;
    if (hooks_on < 0) {
        const char *he = cfg_get("MKW_TEXHEAP_HOOKS");
        hooks_on = he && strcmp(he, "0") != 0;
    }
    if (hooks_on && texheap_hooks_ready()) return texfree_pack_hooks(base, avail);
    if (disc_knob < 0) disc_knob = rt_knob("PACK_TEXFREE_DISCARD", "1");
    int discard_on = RT_KNOB_ON(disc_knob);
    int n = texheap_free_ranges(tf_ranges, TEXFREE_MAX);
    if (n < 0) return 0;   // heap unready, mutated mid-walk, or >TEXFREE_MAX blocks: keep tf_since intact, retry next tick
    uint64_t freed = 0, t0 = plat_now_ns();
    uint32_t now_ms = (uint32_t)plat_now_ms();
    // Lazily track per-64 KiB-unit continuous-free timestamp over agl::TextureDataMgr's managed storage (~152 KiB).
    if (!tf_since) {
        uint64_t mb = 0, ms = 0;
        if (texheap_bounds(&mb, &ms) && ms <= (4ull << 30)) {
            size_t nu = (size_t)((ms + TEXFREE_UNIT - 1) / TEXFREE_UNIT);
            uint32_t *arr = calloc(nu, sizeof *arr);
            if (arr) tf_mbase = mb, tf_msize = ms, tf_nunits = nu, tf_since = arr;
        }
    }
    if (tf_since) {
        // tf_ranges[] is strictly ascending: one O(tf_nunits) pass clears allocated gaps and stamps newly free units.
        size_t pos = 0;
        uint32_t stamp = now_ms | 1u;
        for (int i = 0; i < n; i++) {
            uint64_t u_lo = (tf_ranges[i][0] + TEXFREE_UNIT - 1) & ~(TEXFREE_UNIT - 1);
            uint64_t u_hi = tf_ranges[i][1] & ~(TEXFREE_UNIT - 1);
            if (u_lo >= u_hi || u_hi <= tf_mbase || u_lo >= tf_mbase + tf_msize) continue;
            if (u_lo < tf_mbase) u_lo = tf_mbase;
            if (u_hi > tf_mbase + tf_msize) u_hi = tf_mbase + tf_msize;
            size_t s = (size_t)((u_lo - tf_mbase) / TEXFREE_UNIT);
            size_t e = (size_t)((u_hi - tf_mbase) / TEXFREE_UNIT);
            if (e > tf_nunits) e = tf_nunits;
            while (pos < s) tf_since[pos++] = 0;
            while (pos < e) {
                if (!tf_since[pos]) tf_since[pos] = stamp;
                pos++;
            }
        }
        while (pos < tf_nunits) tf_since[pos++] = 0;
    }
    // Give known-free texture-heap blocks 70% of the pack budget (was 50%) and up to 4 new freezes when free direct
    // memory is below 512 MiB: in ko-sw21 64 free blocks stayed backed (only 11-51 MiB packed per 30 s) while resident
    // climbed +871 MiB to 5,536 MiB.
    uint64_t budget_ns = (uint64_t)base->budget_us * 700ull;
    int max_freezes = avail < (512ull << 20) ? 4 : 2;
    PlatPackParams p = *base;
    p.cold_ms = TEXFREE_COLD_MS;
    p.backoff = 0;
    p.discard = discard_on && tf_since != NULL;
    // Cap new 2 MiB freezes per governor tick (each sceKernelMprotect shoots down TLBs on all cores for ~1.5-2.4 ms;
    // ko-sw3-cr f38118 hit 50.48 ms prot_change / 36.31 ms gov in one burst). Already-frozen regions cost nothing here.
    int new_freezes = 0;
    for (int i = 0; i < n && freed < base->target_bytes && plat_now_ns() - t0 < budget_ns; i++) {
        uint64_t u_lo = (tf_ranges[i][0] + TEXFREE_UNIT - 1) & ~(TEXFREE_UNIT - 1);
        uint64_t u_hi = tf_ranges[i][1] & ~(TEXFREE_UNIT - 1);
        if (u_lo >= u_hi) continue;
        for (uint64_t reg = u_lo & ~(TEXFREE_REGION - 1);
             reg < u_hi && freed < base->target_bytes && plat_now_ns() - t0 < budget_ns; reg += TEXFREE_REGION) {
            uint64_t seg_lo = reg > u_lo ? reg : u_lo;
            uint64_t seg_hi = reg + TEXFREE_REGION < u_hi ? reg + TEXFREE_REGION : u_hi;
            int whole = reg >= tf_ranges[i][0] && reg + TEXFREE_REGION <= tf_ranges[i][1];
            if (!mem_frozen(reg)) {
                // Only force-freeze wholly-free 2 MiB regions that still hold backed memory; never shoot down TLBs
                // for empty regions or mixed regions that may contain hot live allocations.
                if (!whole || new_freezes >= max_freezes || !plat_mem_backed_bytes(seg_lo, seg_hi - seg_lo)) continue;
                new_freezes++;
                (void)vk_mem_cold_freeze(reg);
                continue;   // freshly frozen: must age >= TEXFREE_COLD_MS before packing/discarding
            }
            if (p.discard) {
                if (seg_lo < tf_mbase || seg_hi > tf_mbase + tf_msize) continue;
                size_t s = (size_t)((seg_lo - tf_mbase) / TEXFREE_UNIT);
                size_t e = (size_t)((seg_hi - tf_mbase) / TEXFREE_UNIT);
                if (e > tf_nunits) e = tf_nunits;
                for (size_t k = s; k < e && freed < base->target_bytes && plat_now_ns() - t0 < budget_ns;) {
                    while (k < e && (!tf_since[k] || (int32_t)(now_ms - tf_since[k]) < (int32_t)TEXFREE_COLD_MS)) k++;
                    size_t run0 = k;
                    while (k < e && tf_since[k] && (int32_t)(now_ms - tf_since[k]) >= (int32_t)TEXFREE_COLD_MS) k++;
                    if (k > run0) {
                        p.target_bytes = base->target_bytes - freed;
                        uint64_t f = plat_mem_pack_range(tf_mbase + (uint64_t)run0 * TEXFREE_UNIT,
                                                         tf_mbase + (uint64_t)k * TEXFREE_UNIT, &p);
                        freed += f, texfree_packed += f, texfree_regions += f != 0;
                    }
                }
            } else if (whole) {
                p.target_bytes = base->target_bytes - freed;
                uint64_t f = plat_mem_pack_range(reg, reg + TEXFREE_REGION, &p);
                freed += f, texfree_packed += f, texfree_regions += f != 0;
            }
        }
    }
    static uint64_t last_log;
    if (texfree_packed && plat_now_ns() - last_log > 30000000000ull) {
        rt_log("vk: memory governor: texture heap free blocks (MKW_PACK_TEXFREE%s): %d blocks now, %.1f MiB %s from %llu "
               "regions since the last line", p.discard ? ", discard" : "", n, texfree_packed / 1048576.0,
               p.discard ? "discarded" : "packed", (unsigned long long)texfree_regions);
        texfree_regions = texfree_packed = 0, last_log = plat_now_ns();
    }
    return freed;
}

static uint64_t pack_step(uint64_t avail) {
    static int on = -1, verify, backoff;
    static uint32_t cold_ms;
    static uint64_t cap;
    if (on < 0) {
        const char *e = cfg_get("MKW_PACK_COLD_S");
        long s = e && *e ? atol(e) : 30;
        cold_ms = (uint32_t)(s > 0 ? s : 0) * 1000u;
        e = cfg_get("MKW_PACK_STORE_MIB");
        long mib = e && *e ? atol(e) : 512;
        cap = (uint64_t)(mib > 0 ? mib : 0) << 20;
        verify = (e = cfg_get("MKW_PACK_VERIFY")) && atoi(e);
        backoff = cfg_int("MKW_PACK_BACKOFF");   // (ps5_guest_memory.c PK_BOUNCE_MAX)
        on = (e = cfg_get("MKW_PACK")) && atoi(e);
        if (on)
            rt_log("vk: memory governor: packing cold guest memory (frozen %u s, store up to %llu MiB%s)", cold_ms / 1000,
                   (unsigned long long)(cap >> 20), verify ? ", verified" : "");
    }
    if (!on || avail >= DMEM_SOFT_BYTES + PACK_MARGIN) return 0;
    // Only re-pack previously read-back units (backoff 3) when free memory drops below 768 MiB; doing it at
    // DMEM_SOFT_BYTES (1.5 GiB) re-packed active course texture arrays when ample memory was free (ko-sw17).
    int eff_backoff = backoff == 2 && avail < (768ull << 20) ? 3 : backoff;
    PlatPackParams p = {.target_bytes = DMEM_SOFT_BYTES + PACK_MARGIN - avail, .store_cap = cap, .cold_ms = cold_ms,
                        .budget_us = PACK_BUDGET_US, .verify = verify, .backoff = eff_backoff};
    uint64_t t0 = plat_now_ns(), freed = texfree_pack(&p, avail);
    if (freed >= p.target_bytes) return freed;
    p.target_bytes -= freed;
    uint64_t used_us = (plat_now_ns() - t0) / 1000;
    p.budget_us = used_us < PACK_BUDGET_US ? PACK_BUDGET_US - (uint32_t)used_us : 1;
    return freed + plat_mem_pack(&p);
}

// MKW_BENCH's memory report (core/diag/bench_mem.c): governor passes by level, what they freed and out-of-memory
// reliefs since start (vk_mem_pressure, with the staging uploads deferred below).
static volatile uint64_t gov_soft_n, gov_hard_n, gov_freed_bytes, relieve_n;
static volatile uint64_t gov_frag_n;   // frag passes (counted in gov_soft_n too)
// At most this often, a frag pass empties mir_pool blocks (the same 2 s as MKW_GOV_COMPACT allows).
#define FRAG_COMPACT_MS 2000u

// MKW_OOM_WAIT (default 1; ps5_guest_memory.c): a guest fault that found no direct memory sets oom_req and waits; the
// next tick (every 200 ms when memory is that low) takes it as an emergency: the hard level whatever the counts say, and
// mir_pool's least-filled blocks emptied (vk_texture_compact_mir), not left to MKW_GOV_COMPACT's switch and 2 s limit,
// since that is what gives direct memory back (texture evictions stay in their VMA blocks).
static volatile uint64_t oom_req, oom_passes;
static void oom_request(uint64_t need) { __atomic_add_fetch(&oom_req, need, __ATOMIC_RELAXED); }   // signal-safe

void vk_mem_governor(int force) {
    static uint32_t idle_logs;
    static volatile int oom_init;   // (set up on the first call; a second thread doing it too does the same)
    if (!__atomic_load_n(&oom_init, __ATOMIC_ACQUIRE)) {
        int on = rt_knob("OOM_WAIT", "1");
        plat_mem_oom_wait_mode(RT_KNOB_ON(on));
        plat_mem_oom_hook(oom_request);
        __atomic_store_n(&oom_init, 1, __ATOMIC_RELEASE);
    }
    uint64_t oom = force ? 0 : __atomic_exchange_n(&oom_req, 0, __ATOMIC_ACQ_REL);
    if (!force) plat_mem_pack_collect();   // the blobs of units unpacked since: freed here, not in the fault handler
    // The cold tracker (ps5_guest_memory.c plat_mem_cold_census_step): runs at 20 ms/tick so cold units are already
    // frozen before dmem hits DMEM_SOFT_BYTES; when MKW_COLD_CENSUS=0 (only MKW_PACK on), line is NULL so cc_unit
    // skips the ZSTD ratio sampling overhead.
    static int census_diag = -1, feed = 0;
    static uint32_t feed_s;
    if (census_diag < 0) {
        const char *e = cfg_get("MKW_PACK");
        feed = e && atoi(e) > 0;
        census_diag = rt_knob("COLD_CENSUS", "0") > 0;
        e = cfg_get("MKW_PACK_FEED_S");
        long v = e && *e ? atol(e) : 60;
        feed_s = (uint32_t)(v > 0 ? v : 60);
    }
    if (!force && (census_diag || feed)) {
        char line[1024];
        if (plat_mem_cold_census_step(20000, feed_s, feed ? vk_mem_cold_freeze : NULL,
                                      census_diag ? line : NULL, census_diag ? sizeof line : 0))
            rt_log("mem: cold census: %s", line);
    }
    // MKW_SHADOW_TRIM_TEST=1 (a test; with MKW_SHADOW_TRIM=1): every tick trims the cold shadows whatever the memory, so
    // Linux, whose dmem never runs low, drops and rebuilds them as the PS5's governor does (task 28's magenta check).
    static int trim_test = -1;
    if (trim_test < 0) trim_test = cfg_get("MKW_SHADOW_TRIM_TEST") != NULL;
    if (trim_test) {
        static uint64_t trimmed;
        static uint32_t n_trims;
        uint64_t f = shadow_trim(512ull << 20);
        trimmed += f;
        if (f && (++n_trims <= 8 || !(n_trims & (n_trims - 1))))
            rt_log("vk: shadow trim test: %.1f MiB dropped (%.1f MiB in %u trims)", f / 1048576.0, trimmed / 1048576.0, n_trims);
    }
    uint64_t avail = plat_mem_dmem_avail();
    static int gov_total = -1;
    if (gov_total < 0) gov_total = rt_knob("GOV_TOTAL", "1");
    int by_total = RT_KNOB_ON(gov_total);
    uint64_t total = avail;
    if (by_total && avail < DMEM_SOFT_BYTES) {
        uint64_t t = plat_mem_dmem_free_total();
        if (t != UINT64_MAX && t > avail) total = t;
    }
    int hard = oom || (by_total ? total < DMEM_HARD_BYTES || avail < DMEM_FLOOR_BYTES : avail < DMEM_HARD_BYTES);
    // MKW_GOV_FRAG (default 0, on in the PS5 profile, cfg.c; "ab" to compare): a pass that is hard only because the
    // largest free area is under DMEM_FLOOR_BYTES, with DMEM_HARD_BYTES or more free in all, is a "frag" pass: the
    // soft level's steps, the guest slabs' empty cache given back and, every FRAG_COMPACT_MS, mir_pool's coldest
    // least-filled blocks emptied (vk_texture_compact_mir), which is what returns whole blocks to direct memory. Not
    // the hard level's texture, sparse and shadow trims: what they free stays in VMA's blocks. T-003 (06/12/2026):
    // 1,835 of its 3,857 logged hard passes were such, trimmed 14.4 GB of textures and moved the largest area +0.11 MiB
    // on average (16 MiB or more in 5 of them). And a small largest area no longer fails an allocation by itself: the
    // title heap grows in pieces that fit (MKW_HEAP_GRAIN), and RADV splits a block over 2 MiB when no area holds it
    // (radv_ps5_memory_alloc_chunked).
    static int gov_frag = -1;
    if (gov_frag < 0) gov_frag = rt_knob("GOV_FRAG", "0");
    int frag = hard && !oom && by_total && total >= DMEM_HARD_BYTES && RT_KNOB_ON(gov_frag);
    if (frag) hard = 0;
    if (!hard && !frag && total >= DMEM_SOFT_BYTES) {
        vk_mem_shadow_shed(0);
        return;
    }
    uint64_t rel_freed = 0, hr_freed = 0, trim_freed = 0, sp_freed = 0, sh_freed = 0, h0_freed = 0, zero_freed = 0,
             zero_scanned = 0, pk_freed = 0;
    const char *level;
    uint32_t frag_emptied = 0;
    uint64_t t0 = plat_now_ns(), zero_ns = 0;
    int ab_side = rt_ab();
    if (hard) {
        level = "hard";
        vk_mem_shadow_shed(1);
        // Sweep only idle recycled render targets here, never drain hot ones: when largest < 128 MiB triggers hard
        // every 250 ms, draining RR freed 0 direct memory from rt_pool's pinned blocks while destroying the kept
        // 55.7 MiB shadow map, causing Leg 4's 2,022-relieve / 1,948-failed-target OOM spiral (ko-sw, 01/12/2026).
        // All of them for an emergency (oom), which is rare and must empty blocks.
        rel_freed = vk_texture_trim_released(0) + (oom ? vk_texture_rt_recycle_drain() : vk_texture_rt_recycle_sweep_idle());
        hr_freed = vk_headroom_shed();
        plat_mem_guest_slab_trim();
        // Pass all free direct memory when GOV_TOTAL is on: when fragmentation alone triggers hard (largest < 128 MiB
        // while all free > 1 GiB), packing 64 KiB units cannot coalesce VMA's holes and only burns 50-64 ms per tick.
        if (!force) pk_freed = pack_step(by_total ? total : avail);
        // Escalate eviction when all-free direct memory drops below 384/256 MiB: in ko-sw22 a 10 s Leg-3 burst drove
        // free memory from 321 to 0 MiB while GOV_EVICT_IDLE=900 (~3 s) refused to evict any of 1,755 MiB of textures.
        // MKW_GOV_ESCALATE=0 (a test, "ab" to compare): no escalation, MKW_GOV_EVICT_IDLE alone. ko-churn1 (02/12/2026):
        // at ~3.7 submits a frame 120 submits is ~0.5 s; 65,459 of 101,606 governor evictions came back, 12,837 within
        // 1 s, and the 45 GiB evicted in ko-gov1 never raised free direct memory (a VMA block goes back only empty).
        static int escalate = -1;
        if (escalate < 0) escalate = rt_knob("GOV_ESCALATE", "1");
        uint32_t gov_idle = !RT_KNOB_ON(escalate)       ? 0u
                            : total < (256ull << 20) ? 120u
                            : total < (384ull << 20) ? 450u
                                                     : 0u;
        trim_freed = by_total ? vk_texture_trim_gov_idle(GOV_TRIM_HARD, gov_idle) : vk_texture_trim(GOV_TRIM_HARD);
        sp_freed = vk_sparse_trim(GOV_TRIM_HARD);
        sh_freed = shadow_trim(GOV_TRIM_HARD);
        h0_freed = vk_usnap_trim(8ull << 20) + (uint64_t)vk_exec_cb_trim_spare(2) * (4ull << 20);
        // MKW_GOV_COMPACT (default 0, a test; vk_tex_evict.c vk_texture_compact_mir): under 128 MiB free in all, empty
        // up to 4 (8 in ko-cmp1/2: one pass's re-creations made a 43 ms frame) of mir_pool's least-filled blocks, at most every 2 s, since what the trims above free stays in VMA's
        // blocks (ko-blk1, 03/12/2026: 6 MiB available while they freed 20-100 MiB a tick, then out of memory). On the
        // headroom thread only (not a relief, which runs on the thread that ran short). Under 256 MiB with 3-4 players:
        // issue 119 went from 280 MiB to none within a race, and its passes only began under 128.
        static int compact = -1;
        static uint64_t compact_at;
        if (compact < 0) compact = rt_knob("GOV_COMPACT", "0");
        if (oom) {   // MKW_OOM_WAIT's emergency: a guest thread is waiting for a unit
            compact_at = t0;
            uint32_t emptied = vk_texture_compact_mir(8);
            uint64_t n = __atomic_add_fetch(&oom_passes, 1, __ATOMIC_RELAXED);
            uint64_t ow[3];
            plat_mem_oom_stats(ow);
            if (n <= 16 || !(n & (n - 1)))
                rt_log("vk: memory governor: emergency pass %llu for a guest fault or a large allocation with no direct memory (%llu KiB "
                       "asked; %u blocks emptied; waits %llu, %.0f ms in all, %llu stopped anyway)",
                       (unsigned long long)n, (unsigned long long)(oom >> 10), emptied, (unsigned long long)ow[0],
                       ow[1] / 1e6, (unsigned long long)ow[2]);
        } else if (RT_KNOB_ON(compact) && !force && by_total &&
                   total < (ov_split_players() >= 3 ? 256ull << 20 : 128ull << 20) &&
                   t0 - compact_at >= 2000000000ull) {
            compact_at = t0;
            (void)vk_texture_compact_mir(4);
        }
        vk_mem_collect();
        // MKW_ZERO_SCAN_CACHE (default 1, "ab" to compare): skip the units found not all zero earlier in the same
        // freeze. Without it a race's hard level, every ~4 frames, read ~1.4 GB of frozen units and freed 0 MiB
        // (wake-20261115-185222: 2,221 passes), memory bandwidth and L3 the game's threads share.
        static int zcache = -1;
        if (zcache < 0) zcache = rt_knob("ZERO_SCAN_CACHE", "1");
        uint64_t z0 = plat_now_ns();
        zero_freed = plat_mem_reclaim_zeros(256ull << 20, &zero_scanned, RT_KNOB_ON(zcache));
        zero_ns = plat_now_ns() - z0;
    } else {
        level = frag ? "frag" : "soft";
        rel_freed = vk_texture_trim_released(GOV_REL_SOFT) + vk_texture_rt_recycle_sweep_idle();
        hr_freed = vk_headroom_shed();
        if (!force) pk_freed = pack_step(by_total ? total : avail);
        sh_freed = shadow_trim(128ull << 20);
        if (frag) {
            static uint64_t frag_compact_at;
            plat_mem_guest_slab_trim();
            if (!force && t0 - frag_compact_at >= FRAG_COMPACT_MS * 1000000ull) {
                frag_compact_at = t0;
                frag_emptied = vk_texture_compact_mir(4);
            }
            __atomic_add_fetch(&gov_frag_n, 1, __ATOMIC_RELAXED);
        }
    }
    uint64_t after = plat_mem_dmem_avail();
    perf_ledger(PERF_LG_GOV, plat_now_ns() - t0);
    __atomic_add_fetch(hard ? &gov_hard_n : &gov_soft_n, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&gov_freed_bytes,
                       rel_freed + hr_freed + trim_freed + sp_freed + sh_freed + h0_freed + zero_freed + pk_freed,
                       __ATOMIC_RELAXED);
    if (frag_emptied) {
        static volatile int32_t frag_logs;
        int32_t n = plat_inc32(&frag_logs);
        if (n <= 16 || !(n & (n - 1)))
            rt_log("vk: memory governor (frag): largest free area %llu MiB with %llu MiB free: %u mir_pool blocks "
                   "emptied, now %llu MiB (%llu frag passes)", (unsigned long long)(avail >> 20),
                   (unsigned long long)(total >> 20), frag_emptied, (unsigned long long)(after >> 20),
                   (unsigned long long)__atomic_load_n(&gov_frag_n, __ATOMIC_RELAXED));
    }
    if (rel_freed || hr_freed || trim_freed || sp_freed || sh_freed || h0_freed || zero_freed || pk_freed ||
        (__atomic_add_fetch(&idle_logs, 1, __ATOMIC_RELAXED) % 60) == 1)
        rt_log("vk: memory governor (%s): dmem=%llu->%llu MiB (all free %llu), freed rel=%.1f headroom=%.1f pack=%.1f trim=%.1f sparse=%.1f shadow=%.1f heap0=%.1f zero=%.1f (scanned=%.1f) MiB; %.2f ms (zero scan %.2f) ab=%c",
               level, (unsigned long long)(avail >> 20), (unsigned long long)(after >> 20), (unsigned long long)(total >> 20),
               rel_freed / 1048576.0, hr_freed / 1048576.0, pk_freed / 1048576.0, trim_freed / 1048576.0,
               sp_freed / 1048576.0, sh_freed / 1048576.0, h0_freed / 1048576.0,
               zero_freed / 1048576.0, zero_scanned / 1048576.0, (plat_now_ns() - t0) / 1e6, zero_ns / 1e6,
               ab_side ? 'B' : 'A');
}

static void binds_before_flush(void);

void vk_mem_relieve(uint64_t bytes, const char *what) {
    static volatile int32_t n_logged;
    VkCtx *c = vk_ctx();
    if (!c) return;
    uint64_t t0 = plat_now_ns();
    __atomic_add_fetch(&relieve_n, 1, __ATOMIC_RELAXED);
    vk_mem_governor(1);
    vk_texture_trim(bytes);
    if (plat_mem_dmem_avail() < bytes) vk_texture_rt_recycle_drain();   // only drain kept rt_pool targets if still short
    plat_once(&cmd_once, cmd_init, NULL);
    binds_before_flush();   // the flush below runs under cmd_lock, where it cannot issue them
    cmd_take();
    int outside = !depth;
    if (outside) vk_upload_flush(1);
    cmd_give();
    wait_and_collect(c);
    if (plat_inc32(&n_logged) <= 32)
        rt_log("vk: out of memory for %s of %llu bytes: textures trimmed, %s, GPU waited for (%.1f ms)", what,
               (unsigned long long)bytes, outside ? "open upload batch sent" : "inside an upload batch",
               (plat_now_ns() - t0) / 1e6);
}

// vk_upload_begin and the caller's staging buffer, before it records anything; out of memory with no other
// vk_upload_begin of this thread open, vk_mem_relieve outside the batch and both are tried again. Still out of memory:
// VK_NULL_HANDLE with *map NULL and no vk_upload_begin held (the caller does not call vk_upload_end), so the caller
// defers its upload to a later frame. It was fatal: run 31 ended on a 22 MB staging buffer with dmem at 292 MiB
// (14/11/2026), where the texture could have streamed in a frame later.
static volatile int32_t n_stg_deferred;
static VkCommandBuffer staging_failed(VkDeviceSize size) {
    vk_upload_end();
    long n = plat_inc32(&n_stg_deferred);
    if (n <= 16 || !(n & (n - 1)))
        rt_log("vk: no staging for %llu bytes even after relieving memory: the upload is deferred (%ld so far)",
               (unsigned long long)size, n);
    return VK_NULL_HANDLE;
}

void vk_mem_pressure(VkMemPressure *p) {
    p->gov_soft = __atomic_load_n(&gov_soft_n, __ATOMIC_RELAXED);
    p->gov_hard = __atomic_load_n(&gov_hard_n, __ATOMIC_RELAXED);
    p->gov_freed = __atomic_load_n(&gov_freed_bytes, __ATOMIC_RELAXED);
    p->relieves = __atomic_load_n(&relieve_n, __ATOMIC_RELAXED);
    p->stg_deferred = (uint64_t)__atomic_load_n(&n_stg_deferred, __ATOMIC_RELAXED);
}

VkCommandBuffer vk_upload_begin_staging(VkDeviceSize size, VkBuffer *buf, void **map) {
    VkCommandBuffer cb = vk_upload_begin();
    if (depth > 1) {   // inside another batch of this thread: nothing can be relieved here
        if ((*map = staging(size, buf, NULL, 0))) return cb;
        return staging_failed(size);
    }
    if ((*map = staging(size, buf, NULL, 0))) return cb;
    vk_upload_end();
    vk_mem_relieve(size * 2 + (8ull << 20), "staging");
    cb = vk_upload_begin();
    if ((*map = staging(size, buf, NULL, 0))) return cb;
    return staging_failed(size);
}

// A caller that adds to the batch without waiting (vk_tex_texel.c writes, vk_tex_upload.c) sends it once it holds
// `limit` bytes of staging, UPLOAD_TEXELS ASTC texels to decode or UPLOAD_CALLS recordings: the batch is only sent with
// the next submission, and the title capture's 8 155 writes in one batch ran the staging out of memory (wt1). The other
// two bound its GPU time under amdgpu's 2 s job timeout, which the race capture's load passed (xb-*, hang1): its
// batches took 170-430 ms per ~67 M texels, and 752-1 112 ms with 642 textures (MKW_UPLOAD_TIME up1, up2; each a full
// barrier, the GPU-only ones a clear of the whole image). Not inside a vk_upload_begin.
#define UPLOAD_TEXELS (64ull << 20)
#define UPLOAD_CALLS 128
// ko-sw3-cr (L66960-66974) and ko-sw3-dz (L46974-46988): 14,500-18,800 ASTC regions (~10-38 M texels across ~10 large
// array uploads) landed in one upload command buffer without hitting UPLOAD_TEXELS or UPLOAD_CALLS, and vkQueueSubmit
// failed with VK_ERROR_DEVICE_LOST (-4) before starting the batch on PS5 RADV.
#define UPLOAD_OPS 1024
void vk_upload_flush_over(VkDeviceSize limit) {
    plat_once(&cmd_once, cmd_init, NULL);
    cmd_take();
    int over = open_active && !depth &&
               (open_b.stg_bytes >= limit || open_b.texels >= UPLOAD_TEXELS || open_b.calls >= UPLOAD_CALLS ||
                open_b.ops >= UPLOAD_OPS);
    cmd_give();
    if (over) vk_upload_flush(0);
}

// The tiles MapVirtual mapped since the last part are bound only at a part's split or submit (vk_sync.c, binds 2), and
// vk_upload_flush orders its batch behind the binds already issued (vk_sparse_order(0, 0)), not the queued ones. A batch
// sent in the middle of a recording (vk_upload_flush_over: 64 MiB of staging, 64 M ASTC texels or 128 calls; a
// readback) carried copies into tiles mapped since the last part to the GPU before those tiles were bound: the writes
// went nowhere and the tiles read zero (MKW fills its sparse terrain arrays a level of a layer at a time, ~300 copies
// at a load, right after mapping their pages). So the queued binds go first, as vk_sync.c does before its flush.
// Only when this thread does not hold the upload lock (the queue lock and sp_lock come before it) and there is a batch
// to send; nothing beyond two atomic loads when no bind is queued. vk_mem_relieve flushes under cmd_lock, so it calls
// this before taking it: a bind queued between the two (another thread mapping) is not for a copy already in the
// batch, since the game maps a submission's tiles before it submits and the replay records it after. A flush with
// this thread inside cmd_lock (vk_mem_relieve from a nested batch, which does not flush) issues none.
// On the PS5 (MKW_SPARSE_CPU_WAIT=1, vk_sparse.c cpu_wait_mode) vk_sparse_order(..., 2) waits on this thread, under the
// queue lock, for the GPU to finish every earlier submission before it binds: a mid-recording flush with binds queued
// costs that wait here instead of at the part's split. fence: what frees the tiles unbound by these binds: the
// submission being recorded, as vk_sync.c passes, or outside a recording two past the newest issued (the one being
// recorded may have taken its wait already, as tail_bind_now).
static void binds_before_flush(void) {
    if (cmd_depth || !vk_sparse_binds_queued()) return;
    cmd_take();
    int open = open_active;
    cmd_give();
    if (!open) return;
    uint64_t fence = vk_exec_recording_fence();
    if (!fence) fence = vk_sync_issued() + 2;
    vk_queue_lock();
    vk_sparse_order(fence, 2);
    vk_queue_unlock();
}

uint64_t vk_upload_flush(int wait) {
    plat_once(&cmd_once, cmd_init, NULL);
    vk_astc_batch_flush();
    binds_before_flush();
    cmd_take();
    VkCtx *c = vk_ctx();
    // The queue lock comes before cmd_lock (see cmd_lock): when another thread holds it, cmd_lock is let go while this
    // one waits for it. Only one batch is ever open and it is sent under both locks, so batches keep their order; a
    // caller already inside cmd_lock (vk_mem_relieve) still holds it through the wait, as before.
    // Fast path (!wait with MKW_SUBMIT_THREAD): end the batch and enqueue into parts[] under pend_mx without taking
    // g_ql (which submit_thread holds across 15-35 ms RADV vkQueueSubmit2 calls). If parts[] is full, fall back to
    // taking g_ql (which drains parts[] first) and submitting synchronously.
    uint64_t seq = next_seq;
    int ql = 0;
    if (c && open_active && !wait && vk_sync_submit_enabled()) {
        for (int i = 0; i < open_b.nstg; i++) vmaFlushAllocation(c->vma, open_b.stg[i].alloc, 0, VK_WHOLE_SIZE);
        vk_uptime_end(open_b.cb, open_b.ut);
        vk_crumb_end(open_b.cb, VK_CRUMB_UPLOAD, open_b.crumb);
        if (vkEndCommandBuffer(open_b.cb) != VK_SUCCESS) {
            static int warned;
            if (!warned++) rt_log("vk: upload command buffer recording failed: batch skipped");
            for (int i = 0; i < open_b.nstg; i++) vmaDestroyBuffer(c->vma, open_b.stg[i].buf, open_b.stg[i].alloc);
            if (open_b.fence) vkDestroyFence(c->device, open_b.fence, NULL);
            free(open_b.stg);
            memset(&open_b, 0, sizeof open_b);
            open_active = 0;
        } else if (vk_sync_upload_defer_try(open_b.cb, open_b.fence)) {
            if (ninflight == cap_inflight) vk_mem_grow((void **)&inflight, &cap_inflight, sizeof *inflight);
            inflight[ninflight++] = open_b;
            open_active = 0;
        } else {
            // parts[] full: submit this already-ended batch synchronously under g_ql
            Batch b = open_b;
            open_active = 0;
            cmd_give();
            vk_queue_lock();
            VkSparseOrder so = vk_sparse_order(0, 0);
            VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &b.cb};
            VkPipelineStageFlags ws = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            VkTimelineSemaphoreSubmitInfo tl = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                                                .waitSemaphoreValueCount = so.wait ? 1u : 0u, .pWaitSemaphoreValues = &so.wait,
                                                .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &so.signal};
            if (so.ssem) si.pNext = &tl, si.signalSemaphoreCount = 1, si.pSignalSemaphores = &so.ssem;
            if (so.ssem && so.wait) si.waitSemaphoreCount = 1, si.pWaitSemaphores = &so.wsem, si.pWaitDstStageMask = &ws;
            const char *prev = hang_mark_val("upload flush: vkQueueSubmit", seq);
            VkResult r = vkQueueSubmit(c->gfx_queue, 1, &si, b.fence);
            hang_mark(prev);
            if (r == VK_SUCCESS && so.ssem) vk_sparse_order_submitted(so.signal);
            if (r == VK_ERROR_DEVICE_LOST) vk_exec_recent_log();
            if (r != VK_SUCCESS) rt_fatal("vk: upload submit failed (%d)", (int)r);
            vk_queue_unlock();
            cmd_take();
            if (ninflight == cap_inflight) vk_mem_grow((void **)&inflight, &cap_inflight, sizeof *inflight);
            inflight[ninflight++] = b;
        }
    }
    if (c && open_active && !(ql = vk_queue_trylock())) {
        cmd_give();
        vk_queue_lock();
        cmd_take();
        ql = 1;
    }
    seq = next_seq;
    if (c && open_active) {
        for (int i = 0; i < open_b.nstg; i++) vmaFlushAllocation(c->vma, open_b.stg[i].alloc, 0, VK_WHOLE_SIZE);
        vk_uptime_end(open_b.cb, open_b.ut);
        vk_crumb_end(open_b.cb, VK_CRUMB_UPLOAD, open_b.crumb);
        if (vkEndCommandBuffer(open_b.cb) != VK_SUCCESS) {
            static int warned;
            if (!warned++) rt_log("vk: upload command buffer recording failed: batch skipped");
            for (int i = 0; i < open_b.nstg; i++) vmaDestroyBuffer(c->vma, open_b.stg[i].buf, open_b.stg[i].alloc);
            if (open_b.fence) vkDestroyFence(c->device, open_b.fence, NULL);
            free(open_b.stg);
            memset(&open_b, 0, sizeof open_b);
            open_active = 0;
        } else {
            VkSparseOrder so = vk_sparse_order(0, 0);   // ordered with the sparse binds like every graphics-queue submission
            VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &open_b.cb};
            VkPipelineStageFlags ws = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            VkTimelineSemaphoreSubmitInfo tl = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                                                .waitSemaphoreValueCount = so.wait ? 1u : 0u, .pWaitSemaphoreValues = &so.wait,
                                                .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &so.signal};
            if (so.ssem) si.pNext = &tl, si.signalSemaphoreCount = 1, si.pSignalSemaphores = &so.ssem;
            if (so.ssem && so.wait) si.waitSemaphoreCount = 1, si.pWaitSemaphores = &so.wsem, si.pWaitDstStageMask = &ws;
            const char *prev = hang_mark_val("upload flush: vkQueueSubmit", seq);
            VkResult r = vkQueueSubmit(c->gfx_queue, 1, &si, open_b.fence);
            hang_mark(prev);
            if (r == VK_SUCCESS && so.ssem) vk_sparse_order_submitted(so.signal);
            if (r == VK_ERROR_DEVICE_LOST) vk_exec_recent_log();
            if (r != VK_SUCCESS) rt_fatal("vk: upload submit failed (%d)", (int)r);
            if (ninflight == cap_inflight) vk_mem_grow((void **)&inflight, &cap_inflight, sizeof *inflight);
            inflight[ninflight++] = open_b;
            open_active = 0;
        }
    }
    if (ql) vk_queue_unlock();   // before the fence waits: they need no order, and the present thread needs the lock
    // The wait leaves cmd_lock (unless this thread holds it further out): the replay sends every submission's uploads
    // under it (vk_sync.c), and the game's thread waiting here for a texture write-back's copies held it through the
    // GPU's time (sim2-lock-ahead: 18 ms a second of holds a thread slept on). The fence waited for is not reused
    // meanwhile (fence_waiters: vk_upload_begin makes a new one instead of resetting a spare's). (upstream 6c9d3e38)
    if (c && wait) {
        if (!ql && ninflight && done_seq < seq) {
            cmd_give();
            vk_queue_lock();   // flush any earlier deferred upload batches in parts[] before waiting on their fences
            vk_queue_unlock();
            cmd_take();
        }
        while (ninflight && done_seq < seq) {
            VkFence f = inflight[0].fence;
            uint64_t fseq = inflight[0].seq;   // read under the lock: another thread may retire the batch meanwhile
            fence_waiters++;
            cmd_give();
            const char *prev = hang_mark_val("upload flush: vkWaitForFences", fseq);
            vkWaitForFences(c->device, 1, &f, VK_TRUE, UINT64_MAX);
            hang_mark(prev);
            cmd_take();
            fence_waiters--;
            retire(c, 0);
        }
    }
    if (c) collect_locked(c);
    cmd_give();
    return seq;
}

static _Thread_local VmaAllocator defer_vma;   // vk_defer_buffer_in: the allocator of the buffer being deferred
// What a recording thread destroys may be named by the part it has not sent yet, or by a chunk not sent yet: it waits
// for the whole submission. A texture released or idle in it (vk_mem_defer_idle) waits only for the parts already sent:
// 07/11/2026, tying those to the submission too left the race's load (ht1) out of memory with 852-5 250 of them pending,
// and tying everything to the parts sent hung the GPU once in a capture replay (c-ser1, a page fault in 0x8001...).
static _Thread_local uint64_t rec_fence;
static _Thread_local int idle_defer;
static _Thread_local uint64_t defer_use;
static _Thread_local uint64_t defer_fence;   // vk_mem_defer_fence: the submission the object waits for, whatever the rest

void vk_mem_recording(uint64_t fence) { rec_fence = fence; }
void vk_mem_defer_idle(int on) { idle_defer += on ? 1 : -1; }
void vk_mem_defer_use(uint64_t use) { defer_use = vk_guard_on() ? use : 0; }
uint64_t vk_mem_defer_fence(uint64_t fence) {
    uint64_t prev = defer_fence;
    defer_fence = fence;
    return prev;
}

static void defer(int kind, uint64_t handle, VmaAllocation alloc) {
    plat_once(&cmd_once, cmd_init, NULL);
    cmd_take();
    // MKW_GPU_GUARD: tied to the submission being recorded, every part of it is covered; otherwise only the parts sent.
    uint64_t fence = defer_fence ? defer_fence : idle_defer ? 0 : rec_fence;
    if (defer_use && !fence)
        vk_guard_tie(kind == DEAD_VIEW ? "image view" : kind == DEAD_BUFFER_VMA ? "buffer" : "image", handle, 0,
                     defer_use, tl_noted);
    if (ndead == cap_dead) vk_mem_grow((void **)&dead, &cap_dead, sizeof *dead);
    // The open batch may record into the object: it counts as the newest user.
    dead[ndead++] = (Dead){kind, handle, alloc, open_active ? open_b.seq : next_seq, tl_noted,
                           fence, defer_vma, defer_use};
    cmd_give();
}

int dead_pending(void) {
    plat_once(&cmd_once, cmd_init, NULL);
    cmd_take();
    int n = ndead;
    cmd_give();
    return n;
}

void vk_defer_image(VkImage img, VmaAllocation alloc) {
    if (img) defer(alloc ? DEAD_IMAGE_VMA : DEAD_IMAGE, (uint64_t)(uintptr_t)img, alloc);
}
void vk_defer_view(VkImageView view) { if (view) defer(DEAD_VIEW, (uint64_t)(uintptr_t)view, NULL); }
void vk_defer_buffer(VkBuffer buf, VmaAllocation alloc) {
    if (buf) defer(DEAD_BUFFER_VMA, (uint64_t)(uintptr_t)buf, alloc);
}
// fn(arg) once the upload batches recorded so far are done (a buffer they use goes back to a pool, vk_astc.c).
void vk_defer_call(void (*fn)(void *), void *arg) { defer(DEAD_CALL, (uint64_t)(uintptr_t)fn, (VmaAllocation)arg); }

void vk_defer_buffer_in(VmaAllocator vma, VkBuffer buf, VmaAllocation alloc) {
    defer_vma = vma;
    vk_defer_buffer(buf, alloc);
    defer_vma = NULL;
}

void vk_mem_note_submit(uint64_t part_value) {
    plat_once(&cmd_once, cmd_init, NULL);
    cmd_take();
    if (part_value > tl_noted) tl_noted = part_value;
    cmd_give();
}

void vk_mem_collect(void) {
    VkCtx *c = vk_ctx();
    if (!c) return;
    plat_once(&cmd_once, cmd_init, NULL);
    cmd_take();
    collect_locked(c);
    cmd_give();
}

uint64_t upload_batches(void) { return next_seq; }

// vk_mem_shutdown, the device idle: every batch and dead object goes, and the staging pool.
void upload_shutdown(VkCtx *c) {
    vk_queue_lock();
    vk_queue_unlock();
    cmd_take();
    retire(c, 1);
    uint64_t keep = tl_noted;
    tl_noted = 0;
    for (int i = 0; i < ndead; i++) dead[i].seq = dead[i].tl = dead[i].fence = 0;   // the device is idle
    collect_locked(c);
    tl_noted = keep;
    for (int i = 0; i < nspare; i++) {
        vkDestroyFence(c->device, spare[i].fence, NULL);
        free(spare[i].stg);
    }
    nspare = 0;
    if (cmd_pool) vkDestroyCommandPool(c->device, cmd_pool, NULL);
    cmd_pool = VK_NULL_HANDLE;
    if (stg_pool) vmaDestroyPool(c->vma, stg_pool);   // after retire: no staging buffer is left in it
    stg_pool = NULL;
    stg_pool_tried = 0;
    cmd_give();
}
