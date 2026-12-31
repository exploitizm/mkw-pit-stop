// VRAM headroom: the next VMA block of a memory type is allocated on a background thread, not on the render thread.
//
// VMA places an allocation in an existing block of its memory type and allocates a new block (vkAllocateMemory, 32 to
// 256 MiB) only when none has room. On the render thread that took 8-19 ms per block, several times in the first
// minute of play while VRAM grows (textures from create_tex, mirrors). A new VkDeviceMemory made by any other thread
// (VMA's pfnAllocate callback) wakes this thread for its memory type, which it then checks every 500 ms. A check
// allocates half a default block of that type (the largest size VMA still places in blocks, not in dedicated memory).
// When a block has that much room the allocation lands there and is freed at once. When none has, VMA allocates a new
// block here, and the allocation stays as that block's anchor: VMA deletes an empty block at the next free of its
// type (VmaBlockVector::Free, "we have another empty block"), so a spare block left empty lasted until the next
// texture went. The previous anchor is freed then, which gives its half block to the render thread, so at most half
// a block per memory type is held back.
// Under VRAM pressure no headroom is kept: the spare block counts against the budget that decides whether a pool gets
// its VRAM mirror (vk_memory.c), so while use plus two blocks passes 85% of the budget the anchor goes and nothing new
// is allocated.
// MKW_VRAM_HEADROOM=0 turns it off.
// MKW_GOV_RATE_LIMIT ("ab" to compare): the memory governor runs at most every GOV_MIN_MS here. Every new VkDeviceMemory
// wakes this thread, and each pass may hold the pool lock exclusively while the replay resolves: 18-38 passes per 60
// race frames (19/11/2026). An allocation that fails still calls the governor at once (vk_mem_relieve). Default on:
// an in-race A/B on the PS5 (19/11/2026, two races) cut the passes ~5x, frame -0.43 ms mean (-0.92 / +0.07 by race).

#include "cfg.h"
#include "host.h"
#include "vk.h"
#include "platform/platform.h"

#define HR_PERIOD_MS 500
#define GOV_MIN_MS 250
#define HR_SMALL_HEAP (1ull << 30)   // VMA_SMALL_HEAP_MAX_SIZE: smaller heaps use blocks of a heap eighth

static struct {
    int on, stop;
    volatile int32_t drop;      // vk_headroom_drop: the anchors go at the next wake-up
    PlatMutex lock;             // held around each top-up; vk_headroom_stop takes it before the allocator goes
    int started;
    PlatEvent ev;               // auto-reset: another thread allocated, or stop
    volatile uint32_t tid;      // the headroom thread's id
    volatile int64_t types;    // memory types a thread other than this one allocated device memory of
    volatile int64_t made;     // blocks this thread brought in
    volatile int64_t other;    // device memory of 32 MiB or more other threads allocated (VMA blocks, large dedicated)
    VmaAllocation anchor[64]; // per memory type: the half block that keeps the newest spare block from being deleted
} H;

static void VKAPI_PTR on_allocate(VmaAllocator a, uint32_t type, VkDeviceMemory m, VkDeviceSize size, void *user) {
    (void)a, (void)m, (void)size, (void)user;
    if (!H.on || type >= 64) return;
    if (plat_thread_id() == H.tid) {
        plat_inc64(&H.made);
        return;
    }
    if (size >= 32ull << 20) plat_inc64(&H.other);
    plat_or64(&H.types, (int64_t)(1ull << type));
    plat_event_set(&H.ev);
}

const VmaDeviceMemoryCallbacks *vk_headroom_callbacks(void) {
    static const VmaDeviceMemoryCallbacks cb = {.pfnAllocate = on_allocate};
    H.on = !cfg_get("MKW_VRAM_HEADROOM") || cfg_bool("MKW_VRAM_HEADROOM");
    return H.on ? &cb : NULL;
}

static VkDeviceSize block_size(const VkCtx *c, uint32_t type) {
    VkDeviceSize heap = c->mem_props.memoryHeaps[c->mem_props.memoryTypes[type].heapIndex].size;
#ifdef MKW_PS5_NATIVE
    return heap <= HR_SMALL_HEAP ? heap / 8 : 16ull << 20;
#else
    return heap <= HR_SMALL_HEAP ? heap / 8 : 256ull << 20;   // VMA's default preferredLargeHeapBlockSize
#endif
}

static int room(const VkCtx *c, uint32_t type, VkDeviceSize block) {
    if (plat_mem_dmem_avail() < (1536ull << 20)) return 0;
    VmaBudget b[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(c->vma, b);
    const VmaBudget *h = &b[c->mem_props.memoryTypes[type].heapIndex];
    return h->budget && h->usage + 2 * block <= h->budget / 100 * 85;
}

static void drop_anchor(const VkCtx *c, uint32_t type) {
    if (H.anchor[type]) vmaFreeMemory(c->vma, H.anchor[type]);
    H.anchor[type] = NULL;
}

static void top_up(const VkCtx *c, uint32_t type) {
    VkDeviceSize block = block_size(c, type);
    if (!room(c, type, block)) {
        drop_anchor(c, type);
        return;
    }
    VkMemoryRequirements req = {.size = block / 2, .alignment = 256, .memoryTypeBits = 1u << type};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_UNKNOWN};
    VmaAllocation a;
    int64_t before = H.made;
    if (vmaAllocateMemory(c->vma, &req, &ai, &a, NULL) != VK_SUCCESS) return;
    if (H.made == before) {   // there was room
        vmaFreeMemory(c->vma, a);
        return;
    }
    drop_anchor(c, type);
    H.anchor[type] = a;
    static volatile int32_t logged;
    int32_t n = plat_inc32(&logged);
    if (n <= 32)
        rt_log("vk: headroom: a %.0f MiB block of memory type %u allocated ahead (%lld so far; %lld allocations of 32 MiB "
               "or more on other threads)", (double)block / 1048576.0, type, (long long)H.made, (long long)H.other);
    if (n <= 8) plat_mem_census_log("vma-headroom-block");
}

#define HEAP_TRIM_MS 10000u   // the SDK header's "every 10 s, say"

static void headroom_main(void *arg) {
    plat_thread_background();   // off the frame's fast cores (MKW_FAST_CORES)
    (void)arg;
    __atomic_store_n(&H.tid, plat_thread_id(), __ATOMIC_RELEASE);
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    uint64_t watch = 0;   // memory types seen so far
    uint64_t gov_last = 0;
    int gov_limit = rt_knob("GOV_RATE_LIMIT", "1");
    for (;;) {
        // When largest free direct memory drops below 128 MiB, tick every 200 ms (still 14 ms/tick packing budget) so
        // texfree_pack keeps pace with Knockout Tour Leg 3-4 guest growth without raising per-tick pause time.
        uint64_t period_ms = plat_mem_dmem_avail() < (128ull << 20) ? 200u : HR_PERIOD_MS;
        if (watch) plat_event_wait_ns(&H.ev, period_ms * 1000000u);
        else plat_event_wait(&H.ev);
        watch |= (uint64_t)plat_xchg64(&H.types, 0);
        plat_mutex_lock(&H.lock);
        const VkCtx *c = H.stop ? NULL : vk_ctx();
        for (uint32_t t = 0; c && t < c->mem_props.memoryTypeCount && t < 64; t++)
            if (watch >> t & 1) top_up(c, t);
        if (plat_xchg32(&H.drop, 0) && c)   // after the top-ups: a block they made goes too
            for (uint32_t t = 0; t < 64; t++) drop_anchor(c, t);
        int stop = H.stop;
        if (stop && (c = vk_ctx()))
            for (uint32_t t = 0; t < 64; t++) drop_anchor(c, t);
        plat_mutex_unlock(&H.lock);
        if (stop) return;
        uint64_t now = plat_now_ns();
#ifdef MKW_PS5_NATIVE
        // The title heap is direct memory (ps5_sys.c plat_heap_trim): what a burst of allocations left free goes back
        // every HEAP_TRIM_MS, here off the frame's threads (extoverflow/mkw-recomp ac72ec5, MIT: its memory thread,
        // every 10 s). Their race: heap mapped 750 MiB at 14.5 min and 958 at 36 without it, 650 and 692 with it.
        static uint64_t trim_last;
        if (!trim_last) {
            trim_last = now;
        } else if (now - trim_last >= HEAP_TRIM_MS * 1000000ull) {
            trim_last = now;
            uint64_t was = 0, is = 0;
            plat_heap_stats(NULL, NULL, &was);
            plat_heap_trim();
            plat_heap_stats(NULL, NULL, &is);
            if (was >= is + (8ull << 20))
                rt_log("vk: title heap trimmed: %llu -> %llu MiB in %.1f ms", (unsigned long long)(was >> 20),
                       (unsigned long long)(is >> 20), (plat_now_ns() - now) / 1e6);
        }
        // MKW_HEAP_GRAIN (default 1; platform/heap_grain.h): the title heap grows by a quarter of the largest free
        // area of direct memory at most, not always 16 MiB. Each tick (200 ms while that area is under 128 MiB): in
        // wave1-ctl the area fell 30 -> 18 -> 12 -> 6 MiB over two minutes before the heap's 16 MiB grow failed
        // (T-008).
        static int grain = -1;
        if (grain < 0) grain = rt_knob("HEAP_GRAIN", "1");
        if (RT_KNOB_ON(grain)) {
            uint64_t largest = plat_mem_dmem_avail();
            char note[192];
            if (largest != UINT64_MAX && plat_heap_guard(largest, note, sizeof note))
                rt_log("vk: title heap granularity %s", note);
        }
        // MKW_HEAP_PIECES (default 0, 1 in the PS5 profile; ps5_heap_pieces.c): each new block built so is noted.
        static int hpieces = -1;
        static uint64_t hp_seen[2];
        if (hpieces < 0) plat_heap_pieces_mode(hpieces = rt_knob("HEAP_PIECES", "0") > 0);
        uint64_t hp[4];
        plat_heap_pieces_stats(hp);
        if (hp[2] != hp_seen[0] || hp[3] != hp_seen[1]) {
            rt_log("vk: title heap: %llu blocks built from pieces so far, %llu refused; now %llu MiB in %llu pieces "
                   "(largest free area %llu MiB; MKW_HEAP_PIECES)", (unsigned long long)hp[2], (unsigned long long)hp[3],
                   (unsigned long long)(hp[0] >> 20), (unsigned long long)hp[1],
                   (unsigned long long)(plat_mem_dmem_avail() >> 20));
            hp_seen[0] = hp[2], hp_seen[1] = hp[3];
        }
        plat_mem_dmem_watch_tick();   // the compact overlay's free memory (MKW_PERF_OVERLAY=compact), off the present thread
#endif
        uint64_t min_ms = plat_mem_dmem_avail() < (128ull << 20) ? 150u : GOV_MIN_MS;
        if (RT_KNOB_ON(gov_limit) && gov_last && now - gov_last < min_ms * 1000000ull) continue;
        gov_last = now;
        vk_mem_governor(0);
    }
}

uint64_t vk_headroom_shed(void) {
    if (!H.started) return 0;
    if (!plat_mutex_trylock(&H.lock)) return 0;
    const VkCtx *c = vk_ctx();
    uint64_t freed = 0;
    for (uint32_t t = 0; c && t < 64; t++) {
        if (H.anchor[t]) {
            VmaAllocationInfo vi = {0};
            vmaGetAllocationInfo(c->vma, H.anchor[t], &vi);
            freed += vi.size;
        }
        drop_anchor(c, t);
    }
    plat_mutex_unlock(&H.lock);
    return freed;
}

// The spare blocks held ahead go (MKW_TEX_RACE_PURGE: after its textures, so their blocks can empty and leave). On the
// headroom thread, so the replay thread that asks does not wait for its lock; new ones come only with room again.
void vk_headroom_drop(void) {
    if (!H.started) return;
    plat_xchg32(&H.drop, 1);
    plat_event_set(&H.ev);
}

// Before the allocator is destroyed: waits for a running top-up, frees the anchors, and the thread allocates no more.
void vk_headroom_stop(void) {
    if (!H.started) return;
    plat_mutex_lock(&H.lock);
    H.stop = 1;
    const VkCtx *c = vk_ctx();
    for (uint32_t t = 0; c && t < 64; t++) drop_anchor(c, t);
    plat_mutex_unlock(&H.lock);
    plat_event_set(&H.ev);
}

void vk_headroom_start(void) {
    if (!H.on || H.started) return;
    plat_mutex_init(&H.lock);
    plat_event_init(&H.ev, 0, 0);
    if (!plat_thread_spawn(headroom_main, NULL, "vk headroom", 0)) {
        H.on = 0;
        rt_log("vk: headroom: no thread, new VMA blocks stay on the allocating thread");
        return;
    }
    H.started = 1;
    rt_log("vk: headroom: the next VMA block of each memory type in use is allocated on a background thread "
           "(MKW_VRAM_HEADROOM=0 turns it off)");
}
