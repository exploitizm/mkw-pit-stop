// NVN front end, command-buffer slice: command buffers, their memory, recording
// as op records (nvn_obj.h), recording copies behind command handles, and the submit-time resolution of deferred binds
// (nvn_submit_prepare, called by nvnQueueSubmitCommands in nvn_api_core.c). Ported from MacNativeGames
// games/totk/third_party/d2r_gfx/gfx/nvn/hle_nvn.c @ b75be8cf (MIT, Copyright (c) 2026 jhaizhou; origin d2r-mobile),
// lines 647-1062, 1261-1286, 1486-1760 and 1975-1990, and the *Deferred and memory-callback entry points of
// mkw_nvn_ext.c in the same directory. Metal, mach, the translation thread, Apple diagnostics, the per-frame
// statistics and the long-session sweeps (copy marks in control memory, texture pin sweep) dropped.
//
// Records are written into a growable host buffer per command buffer, never into the game's command memory: games hand
// the same command memory to several command buffers recording at once (budgeted for real NVN encodings), and our
// records are larger. The game's command and control memory is accounted only. EndRecording copies the finished
// recording into host memory; the handle is that copy (a flat OP_BEGIN ... OP_END sequence) and lives until the game
// adds the same control memory again. CallCommands and CopyCommands inline the called recording, so copies hold no
// The render-state entry points (payloads of nvn_obj.h) are in nvn_api_state.c; nvn_cmd_internal.h is what they
// share.
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "gfx.h"
#include "cfg.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_hmap.h"
#include "nvn_cmd_internal.h"
#include "platform/platform.h"

#define CMD_MAGIC MAGIC('C', 'M', 'D', 'B')
#define COPY_MAGIC 0x59504f43444d43ull     // "CMDCOPY": prefix of a live recording copy
#define OP_RESERVE 24                       // room always kept at the end of the recording buffer
#define MIN_COMMAND_SIZE 512                // NVN_DEVICE_INFO_COMMAND_BUFFER_MIN_COMMAND_SIZE (nvn_api_core.c devinfo)
#define MIN_CONTROL_SIZE 256                // NVN_DEVICE_INFO_COMMAND_BUFFER_MIN_CONTROL_SIZE
#define CTL_PER_RECORDING 64                // control memory one recording is reported to use
#define COPY_PAGE_SHIFT 16                  // recording copy index granularity (release_copies)

// ---------- memory callbacks
// NVN calls the game's memory callback when a recording needs command or control memory and none is left. Records
// live in host memory here, so the callback is called only where the hardware certainly would: a recording starts
// without any command memory, or ends without any control memory. It runs on the calling guest thread through
// rt_call; whatever memory it adds is accounted. Set{Command,Control}MemoryCallbackEnabled(false) suppress it.
enum { CB_NO_COMMAND = 1, CB_NO_CONTROL = 2 };
static PlatMutex cb_lock = PLAT_MUTEX_INIT;
static nvn_hmap cb_off = {.klen = 8};       // command buffer -> disabled callback kinds | 0x100

static unsigned cb_disabled(const cmd_t *o) {
    plat_mutex_lock_shared(&cb_lock);
    uintptr_t v = (uintptr_t)nvn_hm_get(&cb_off, &o);
    plat_mutex_unlock_shared(&cb_lock);
    return (unsigned)v & 0xff;
}

static void cb_set_disabled(const cmd_t *o, unsigned kind, int disabled) {
    plat_mutex_lock(&cb_lock);
    unsigned v = (unsigned)(uintptr_t)nvn_hm_get(&cb_off, &o) & 0xff;
    v = disabled ? v | kind : v & ~kind;
    if (v) nvn_hm_put(&cb_off, &o, (void *)(uintptr_t)(v | 0x100));
    else nvn_hm_del(&cb_off, &o);
    plat_mutex_unlock(&cb_lock);
}

static void memory_event(Cpu *c, cmd_t *o, int event, uint64_t min) {
    if (!o->cb || (cb_disabled(o) & (event == NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_COMMAND_MEMORY ? CB_NO_COMMAND
                                                                                                     : CB_NO_CONTROL)))
        return;
    NVN_LOG("command buffer %p: memory callback %p (%s memory, %llu bytes)", (void *)o, (void *)o->cb,
            event == NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_COMMAND_MEMORY ? "command" : "control",
            (unsigned long long)min);
    rt_call(c, (uint64_t)(uintptr_t)o->cb, 4, (uint64_t)(uintptr_t)o, (uint64_t)event, min,
            (uint64_t)(uintptr_t)o->cb_data);
}

// ---------- the 150-frame burst (T-013, decomp trial 10): switches and the MKW_TRACE=perf ledger of this path
// Every 600 submits (~150 race frames at ~4 submits a frame) the copy-mark sweep walked all ~50,000 live copies with
// copy_lock held exclusively (6-7.6 ms, on the submitting thread), and the pin sweep thread, below normal priority on
// the slow cores, walked every copy's records with copy_lock held shared (12-13.5 ms; wave3cr-base, 07/12/2026). Each
// gfx worker that ended a recording meanwhile (copy_add, exclusive) waited, holding its virtual core.
//  MKW_NVN_SWEEP_SLICE (1, the default; 0 and ab for diagnosis): the mark sweep walks a slice at each submit, a whole
//    pass per 600 submits as before; the pin sweep copies the live copies' addresses under the lock and reads their
//    records without it, while copies released meanwhile wait on the zombie list instead of being freed (pin_hold).
//    Console A/B, KO rally 1 (07/12/2026, T-017): 1 % low 41.0 -> 46.5 fps, beat frames of 25 ms or more 145 -> 6.
//    Reusing recording buffers (a pool) and giving the virtual core up while waiting for copy_lock measured no gain
//    (45.2 fps both blocks) and were left out.
static int k_slice = -1;   // read once (the tests reset it)
static int sweep_slice_on(void) {
    if (k_slice < 0) {
        int k = rt_knob("NVN_SWEEP_SLICE", "1");
        rt_log("nvn: MKW_NVN_SWEEP_SLICE %s", k == 2 ? "ab: in the B blocks only"
                                              : k ? "on: copy-mark sweep in slices, pin sweep reads copies without copy_lock"
                                                  : "off: whole sweeps every 600 submits under copy_lock");
        __atomic_store_n(&k_slice, k, __ATOMIC_RELEASE);
    }
    return RT_KNOB_ON(k_slice);
}
// MKW_NVN_COPY_FAST (default 0; 0/1/ab): at rally ends the game records 1,500-2,700 command buffers in one frame across
// worker threads, hammering copy_lock exclusively in AddCommandMemory / AddControlMemory / EndRecording (110-135 ms
// nvn_lockw in T-018/T-019). With this on:
//  1. AddCommandMemory skips all locks when cmd_pages is empty (atomic cmd_pages_n).
//  2. copy_pages/cmd_pages and copy_live/zombies use 16 independent per-shard locks (page_shards[16], live_shards[16])
//     with no global copy_lock and no nested locks, letting worker threads record and retire copies in parallel.
//  3. Released copies, empty buckets and swept zombies are freed outside all locks (free_batch).
static int k_copy_fast = -1;   // read once (the tests reset it)
static int copy_fast_on(void) {
    if (k_copy_fast < 0) {
        int k = rt_knob("NVN_COPY_FAST", "0");
        rt_log("nvn: MKW_NVN_COPY_FAST %s", k == 2 ? "ab: in the B blocks only"
                                            : k ? "on: 16-shard page/live locks, lockless empty cmd_pages, unlocked frees"
                                                : "off: global copy_lock and in-lock frees");
        __atomic_store_n(&k_copy_fast, k, __ATOMIC_RELEASE);
    }
    return RT_KNOB_ON(k_copy_fast);
}
static inline uint64_t lg_t0(void) { return (rt_trace & RT_TRACE_PERF) ? plat_now_ns() : 0; }
static inline void lg_end(int kind, uint64_t t0) { if (t0) perf_ledger(kind, plat_now_ns() - t0); }

// ---------- recording buffer
static void put_hdr(uint8_t *p, uint32_t op, uint32_t size) {
    op_hdr h = {op, size};
    memcpy(p, &h, sizeof h);
}

static void cmd_reserve(cmd_t *o, size_t need) {
    if (o->seg && o->cur + need + OP_RESERVE <= o->end) return;
    size_t used = o->seg ? (size_t)(o->cur - o->seg) : 0;
    size_t cap = o->seg ? (size_t)(o->end - o->seg) : 0;
    if (!cap) cap = 64 << 10;
    while (used + need + OP_RESERVE > cap) cap *= 2;
    uint64_t t0 = lg_t0();
    uint8_t *b = plat_realloc_wait(o->seg, cap);
    lg_end(PERF_LG_NVN_ALLOC, t0);
    if (!b)  // a few MiB at most: only a process out of memory refuses it (#749, #773: Windows, RAM and page file used up)
        rt_fatal("nvn: command recording buffer of %zu bytes: the system is out of memory (turn on the Windows page file "
                 "or close other programs)", cap);
    o->seg = b;
    o->cur = b + used;
    o->end = b + cap;
}

// Space for one record (header included); the header's op is filled by the caller.
static uint8_t *cmd_alloc(cmd_t *o, uint32_t size) {
    size = (size + 7) & ~7u;
    cmd_reserve(o, size);
    uint8_t *p = o->cur;
    o->cur += size;
    o->cmd_used += size;
    o->hw_used += size;
    o->last_rec = size;
    put_hdr(p, 0, size);
    return p;
}

// The game sums nvnCommandBufferGetCommandMemoryUsed over recordings to size resource heaps, so usage must be what the
// real NVN push-buffer encoding takes, not our record size. Known encodings (Maxwell methods, from a real recording):
// DrawElements 12 words, DrawElementsBaseVertex 11, BindVertexAttribState 1+16, BindVertexStreamState 16+n,
// BindVertexBuffer 6 words each.
void cmd_hw_fix(cmd_t *o, size_t bytes) {
    o->hw_used += bytes;
    o->hw_used -= o->last_rec;
    o->last_rec = bytes;
}

// A zeroed payload of one record.
void *cmd_rec(cmd_t *o, uint32_t op, size_t payload) {
    uint32_t sz = (uint32_t)((8 + payload + 7) & ~(size_t)7);
    uint8_t *p = cmd_alloc(o, sz);
    put_hdr(p, op, sz);
    memset(p + 8, 0, sz - 8);
    return p + 8;
}

// Only what the view sets: the game builds views on its stack, and the fields of a part it does not set (and the
// padding) hold whatever was there, different every frame. Every reader checks the set_ flags; caches that compare
// views by their bytes (MKW_REUSE's key: 1.5 % of render-target states repeated two frames later, ru10) need the rest
// zero.
void cmd_copy_view(view_t *dst, uint8_t *has, const NVNtextureView *v) {
    *has = v != NULL;
    if (!v) return;
    const view_t *s = (const view_t *)v;
    memset(dst, 0, sizeof *dst);
    dst->set_levels = s->set_levels, dst->set_layers = s->set_layers, dst->set_format = s->set_format;
    dst->set_target = s->set_target, dst->set_swizzle = s->set_swizzle, dst->set_dsmode = s->set_dsmode;
    if (s->set_levels) dst->base_level = s->base_level, dst->nlevels = s->nlevels;
    if (s->set_layers) dst->min_layer = s->min_layer, dst->nlayers = s->nlayers;
    if (s->set_format) dst->format = s->format;
    if (s->set_target) dst->target = s->target;
    if (s->set_swizzle) memcpy(dst->swz, s->swz, sizeof dst->swz);
    if (s->set_dsmode) dst->dsmode = s->dsmode;
}

// ---------- texture pins
// Recordings refer to textures by pointer, but the game may finalize or reuse an NVNtexture after recording and before
// the submit (NVN itself captured only GPU state). Records therefore point at an immutable host copy per texture
// initialization (tex_t.serial). Kept for the whole run in the upstream port; on the PS5 they grew ~1.8 MiB a minute in
// races (run 67's allocation trace: cmd_tex_pin, +9 MiB in 5 min), so they are swept as MacNativeGames does
// (nvn_pin_sweep_point below).
static uint64_t nsubmits;   // defined with the recording copies below
typedef struct { tex_t t; uint64_t last_pin, alive; } pin_t;   // t first: records hold (const tex_t *) pins
static PlatMutex pin_lock = PLAT_MUTEX_INIT;
static nvn_hmap pins = {.klen = 8};         // serial -> pin_t
static nvn_hmap pin_ptrs = {.klen = 8};     // pin_t address -> pin_t: marking by pointer without dereferencing one

const tex_t *cmd_tex_pin(const NVNtexture *nt) {
    const tex_t *t = (const tex_t *)nt;
    if (!t) return NULL;
    uint64_t serial = t->serial;
    if (!serial) rt_fatal("nvn: a recording references the uninitialized texture object %p", (const void *)t);
    uint64_t now = __atomic_load_n(&nsubmits, __ATOMIC_RELAXED);
    plat_mutex_lock_shared(&pin_lock);
    pin_t *r = nvn_hm_get(&pins, &serial);
    if (r) __atomic_store_n(&r->last_pin, now, __ATOMIC_RELAXED);   // a recording in progress holds it
    plat_mutex_unlock_shared(&pin_lock);
    if (r) return &r->t;
    plat_mutex_lock(&pin_lock);
    r = nvn_hm_get(&pins, &serial);
    if (!r) {
        r = malloc(sizeof *r);
        if (!r) rt_fatal("nvn: texture pin copy");
        r->t = *t, r->last_pin = now, r->alive = 0;
        nvn_hm_put(&pins, &serial, r);
        uint64_t key = (uintptr_t)r;
        nvn_hm_put(&pin_ptrs, &key, r);
    }
    plat_mutex_unlock(&pin_lock);
    return &r->t;
}

// ---------- recording copies
// A handle points just past a copy_prefix. Copies are indexed by the 64 KiB block of their control-memory position, so
// adding control memory again releases the copies recorded there without walking every live copy. 4 KiB pages cost
// about 500 lookups per AddControlMemory under the exclusive lock (1.4.3 field: 53 calls a frame, 2 MiB ranges, 3.7
// copies per page), and the recording threads waited on it.
// deferred: 0 unknown, 1 none, 2 some. held: nvn_handle_hold calls open (atomic, no lock). After the records of a recording's copy, two lists of offsets from the handle
// (indexed 1; copy_index): nsub ops the submit reads (resolve_op), then nev event waits and signals.
typedef struct { uint64_t magic, bytes, made_at, used_at; uint32_t deferred, held; uint32_t indexed, nsub, nev, pad; } copy_prefix;
static size_t copy_size(const copy_prefix *pf) {
    return sizeof *pf + pf->bytes + 4 * ((size_t)pf->nsub + pf->nev);
}
static int copy_held(const copy_prefix *pf) { return __atomic_load_n(&pf->held, __ATOMIC_ACQUIRE) != 0; }
static const uint32_t *copy_index(const copy_prefix *pf) {
    return (const uint32_t *)(const void *)((const uint8_t *)(pf + 1) + pf->bytes);
}
_Static_assert(sizeof(copy_prefix) % 8 == 0, "records stay 8-byte aligned");
typedef struct { uintptr_t lo, hi; uint8_t *copy; uint32_t token; } cmd_copy;   // token: its mark is in control memory
typedef struct { cmd_copy *v; uint32_t n, cap; } copy_bucket;
#define COPY_SHARDS 16
typedef struct {
    PlatMutex lock;
    nvn_hmap copy_pages;
    nvn_hmap cmd_pages;
} page_shard_t;

typedef struct {
    PlatMutex lock;
    nvn_hmap copy_live;
    copy_prefix **zombies;
    uint32_t nzombies, cap_zombies;
} live_shard_t;

static PlatMutex copy_lock = PLAT_MUTEX_INIT;   // global lock used when MKW_NVN_COPY_FAST is off (lock order: copy_lock -> shard)
static page_shard_t page_shards[COPY_SHARDS] = {
    [0 ... COPY_SHARDS - 1] = {.lock = PLAT_MUTEX_INIT, .copy_pages = {.klen = 8}, .cmd_pages = {.klen = 8}},
};
static live_shard_t live_shards[COPY_SHARDS] = {
    [0 ... COPY_SHARDS - 1] = {.lock = PLAT_MUTEX_INIT, .copy_live = {.klen = 8}},
};
static uint32_t cmd_pages_n;   // total live buckets across page_shards[*].cmd_pages (atomic)
static uint64_t ncopies, copy_bytes, copies_made, nsubmits;
static uint32_t nzombies;      // total zombies across live_shards[*] (atomic)

static inline uint32_t pg_shard_idx(uintptr_t pg) { return (uint32_t)((pg ^ (pg >> 4)) & (COPY_SHARDS - 1)); }
static inline uint32_t live_shard_idx(uint64_t handle) {
    return (uint32_t)(((handle >> 4) * 0x9E3779B97F4A7C15ull >> 60) & (COPY_SHARDS - 1));
}

// Mutex take/release with contention charged to nvn_lockw.
static void mu_lock(PlatMutex *m, int shared) {
    if (shared ? plat_mutex_trylock_shared(m) : plat_mutex_trylock(m)) return;
    uint64_t t0 = lg_t0();
    if (shared) plat_mutex_lock_shared(m);
    else plat_mutex_lock(m);
    lg_end(PERF_LG_NVN_LOCKW, t0);
}
static void mu_unlock(PlatMutex *m, int shared) {
    if (shared) plat_mutex_unlock_shared(m);
    else plat_mutex_unlock(m);
}
static void cl_lock(int shared) { mu_lock(&copy_lock, shared); }
static void cl_unlock(int shared) { mu_unlock(&copy_lock, shared); }
// MKW_NVN_SWEEP_SLICE: set while the pin sweep reads copies it listed without locks: nothing is freed meanwhile,
// released copies wait on their shard's zombie list.
static int pin_hold;

static void zombie_add_shard(live_shard_t *ls, copy_prefix *pf) {   // ls->lock held exclusively
    if (ls->nzombies == ls->cap_zombies) {
        ls->cap_zombies = ls->cap_zombies ? ls->cap_zombies * 2 : 32;
        ls->zombies = realloc(ls->zombies, sizeof *ls->zombies * ls->cap_zombies);
        if (!ls->zombies) rt_fatal("nvn: out of memory (released recording copies)");
    }
    ls->zombies[ls->nzombies++] = pf;
    __atomic_fetch_add(&nzombies, 1, __ATOMIC_RELAXED);
}

typedef struct {
    void *buf[64];
    void **more;
    uint32_t n, cap;
} free_batch;

static void fb_push(free_batch *fb, void *p) {
    if (!p) return;
    if (!fb) { free(p); return; }
    if (fb->n < 64) { fb->buf[fb->n++] = p; return; }
    uint32_t mn = fb->n - 64;
    if (mn == fb->cap) {
        fb->cap = fb->cap ? fb->cap * 2 : 64;
        fb->more = realloc(fb->more, fb->cap * sizeof *fb->more);
        if (!fb->more) rt_fatal("nvn: out of memory (copy free batch)");
    }
    fb->more[mn] = p;
    fb->n++;
}

static void fb_drain(free_batch *fb) {
    uint32_t n0 = fb->n < 64 ? fb->n : 64;
    for (uint32_t i = 0; i < n0; i++) free(fb->buf[i]);
    for (uint32_t i = 64; i < fb->n; i++) free(fb->more[i - 64]);
    free(fb->more);
    fb->more = NULL;
    fb->n = fb->cap = 0;
}

static void zombie_sweep_shard(live_shard_t *ls, uint64_t replayed, free_batch *fb) {   // ls->lock held exclusively
    if (__atomic_load_n(&pin_hold, __ATOMIC_ACQUIRE)) return;   // the pin sweep may be reading them
    uint32_t swept = 0;
    for (uint32_t i = 0; i < ls->nzombies;) {
        if (ls->zombies[i]->used_at <= replayed && !copy_held(ls->zombies[i])) {
            fb_push(fb, ls->zombies[i]);
            ls->zombies[i] = ls->zombies[--ls->nzombies];
            swept++;
        } else {
            i++;
        }
    }
    if (swept) __atomic_fetch_sub(&nzombies, swept, __ATOMIC_RELAXED);
}

static void zombie_sweep_all(uint64_t replayed, int fast) {
    if (!__atomic_load_n(&nzombies, __ATOMIC_RELAXED) || __atomic_load_n(&pin_hold, __ATOMIC_ACQUIRE)) return;
    free_batch fb = {0};
    for (int h = 0; h < COPY_SHARDS; h++) {
        live_shard_t *ls = &live_shards[h];
        if (!fast) cl_lock(0);
        mu_lock(&ls->lock, 0);
        if (ls->nzombies) zombie_sweep_shard(ls, replayed, fast ? &fb : NULL);
        mu_unlock(&ls->lock, 0);
        if (!fast) cl_unlock(0);
    }
    if (fast) fb_drain(&fb);
}

// A copy the game released: freed, or kept on the shard's zombie list while a queued submission or the pin sweep reads it.
static void copy_retire_shard(live_shard_t *ls, copy_prefix *pf, uint64_t replayed, free_batch *fb) {   // ls->lock held exclusively
    pf->magic = 0;
    if (pf->used_at > replayed || copy_held(pf) || __atomic_load_n(&pin_hold, __ATOMIC_ACQUIRE)) zombie_add_shard(ls, pf);
    else fb_push(fb, pf);
}

static copy_prefix *copy_find_shard(live_shard_t *ls, uint64_t handle) {   // ls->lock held
    return nvn_hm_get(&ls->copy_live, &handle);
}

int nvn_handle_live(uint64_t handle) {
    int fast = copy_fast_on();
    live_shard_t *ls = &live_shards[live_shard_idx(handle)];
    if (!fast) cl_lock(1);
    mu_lock(&ls->lock, 1);
    int live = copy_find_shard(ls, handle) != NULL;
    mu_unlock(&ls->lock, 1);
    if (!fast) cl_unlock(1);
    return live;
}

uint64_t nvn_handle_bytes(uint64_t handle) {
    int fast = copy_fast_on();
    live_shard_t *ls = &live_shards[live_shard_idx(handle)];
    if (!fast) cl_lock(1);
    mu_lock(&ls->lock, 1);
    const copy_prefix *pf = copy_find_shard(ls, handle);
    uint64_t n = pf ? pf->bytes : 0;
    mu_unlock(&ls->lock, 1);
    if (!fast) cl_unlock(1);
    return n;
}

// Marks a live copy used by submission now; its size from OP_BEGIN to OP_END inclusive.
static uint64_t copy_touch(uint64_t handle, uint64_t now, const char *what) {
    int fast = copy_fast_on();
    live_shard_t *ls = &live_shards[live_shard_idx(handle)];
    if (!fast) cl_lock(1);
    mu_lock(&ls->lock, 1);
    copy_prefix *pf = copy_find_shard(ls, handle);
    uint64_t bytes = 0;
    if (pf) __atomic_store_n(&pf->used_at, now, __ATOMIC_RELAXED), bytes = pf->bytes;
    mu_unlock(&ls->lock, 1);
    if (!fast) cl_unlock(1);
    if (!pf) rt_fatal("nvn: %s: command handle %#llx is not a live recording (released or never recorded)", what,
                      (unsigned long long)handle);
    return bytes;
}

// The lists of a recording's copy. The submit reads what the console reads at that call (resolve_op): it walked every
// record for that, ~10 MiB a frame in 3-4 players, on the thread and at the time the frame waits for (27/12/2026).
typedef struct { uint32_t *v, n, cap; } offs;

static void offs_add(offs *l, size_t at) {
    if (l->n == l->cap && !(l->v = realloc(l->v, sizeof *l->v * (l->cap = l->cap ? l->cap * 2 : 1024))))
        rt_fatal("nvn: out of memory (command copy index)");
    l->v[l->n++] = (uint32_t)at;
}

// The ops submit_reads may list; the others, most of a recording, cost one test.
#define OPBIT(op) (1ull << (op))
#define SUBMIT_OPS (OPBIT(OP_BIND_SSBO) | OPBIT(OP_WAIT_EVENT) | OPBIT(OP_REPORT_COUNTER) | OPBIT(OP_SIGNAL_EVENT) | \
                    OPBIT(OP_COPY_B2B) | OPBIT(OP_COPY_T2B) | OPBIT(OP_CLEAR_BUF) | OPBIT(OP_UPDATE_UB) | \
                    OPBIT(OP_DRAW_IDX_IND) | OPBIT(OP_BIND_TEX) | OPBIT(OP_BIND_IMG) | OPBIT(OP_BIND_SAMP))
#define DRAW_OPS (OPBIT(OP_DRAW) | OPBIT(OP_DRAW_IDX) | OPBIT(OP_DRAW_MESH) | OPBIT(OP_DISPATCH) | OPBIT(OP_DISPATCH_IND))
_Static_assert(OP_COUNT_ <= 64, "a bit per op");

// 1: resolve_op has work at this record. *drawn: a draw or dispatch is listed since the last event wait or storage
// buffer bind; another one there would write the same waits again (early_op).
static int submit_reads(const op_hdr *h, const uint8_t *a, int *drawn) {
    switch (h->op) {
    case OP_BIND_SSBO: case OP_WAIT_EVENT: *drawn = 0; return 1;
    case OP_REPORT_COUNTER: case OP_SIGNAL_EVENT: case OP_COPY_B2B: case OP_COPY_T2B: case OP_CLEAR_BUF: case OP_UPDATE_UB:
        return 1;
    case OP_DRAW_IDX_IND: {
        const p_draw_idx_ind *d = (const p_draw_idx_ind *)(const void *)a;
        int args = !d->count && d->ind, first = !*drawn;
        *drawn = 1;
        return args || first;
    }
    case OP_DRAW: case OP_DRAW_IDX: case OP_DRAW_MESH: case OP_DISPATCH: case OP_DISPATCH_IND: {
        int first = !*drawn;
        *drawn = 1;
        return first;
    }
    case OP_BIND_TEX: case OP_BIND_IMG: case OP_BIND_SAMP: {
        const p_bind_handles *b = (const p_bind_handles *)(const void *)a;
        return b->src && b->n > 0 && b->n <= 32;
    }
    default: return 0;
    }
}

// The recording [p, p + n), OP_BEGIN to OP_END (the recording buffer is one block: recording emits no OP_JUMP), copied
// into one host block of its exact size, its lists behind it. One allocation and one copy: growing the copy record by
// record cost the game's main thread about 1 ms a frame in reallocations and small copies (1.4.3, field).
static uint8_t *flatten_recording(const uint8_t *p, size_t n) {
    static _Thread_local offs sub, ev;   // (kept between recordings; a few KiB a recording thread)
    int drawn = 0;
    sub.n = ev.n = 0;
    if (n > UINT32_MAX) rt_fatal("nvn: a recording of %zu bytes", n);
    for (size_t at = 0;;) {   // the records stay checked: a corrupt one stops here, not in the replay
        op_hdr h;
        memcpy(&h, p + at, sizeof h);
        if (h.size < 8 || (h.size & 7) || h.op >= OP_COUNT_ || h.op == OP_JUMP || h.op == OP_CALL || at + h.size > n ||
            (!at && h.op != OP_BEGIN))
            rt_fatal("nvn: corrupt recording at %p (op %u size %u)", (const void *)(p + at), h.op, h.size);
        if ((OPBIT(h.op) & (drawn ? SUBMIT_OPS : SUBMIT_OPS | DRAW_OPS)) && submit_reads(&h, p + at + 8, &drawn)) {
            offs_add(&sub, at);
            if (h.op == OP_SIGNAL_EVENT || h.op == OP_WAIT_EVENT) offs_add(&ev, at);
        }
        at += h.size;
        if (h.op == OP_END) {
            if (at != n) rt_fatal("nvn: recording at %p ends at %zu of %zu bytes", (const void *)p, at, n);
            break;
        }
    }
    copy_prefix pf = {.magic = COPY_MAGIC, .bytes = n, .indexed = 1, .nsub = sub.n, .nev = ev.n};
    uint64_t t0 = lg_t0();
    uint8_t *out = malloc(copy_size(&pf));
    lg_end(PERF_LG_NVN_ALLOC, t0);
    if (!out) rt_fatal("nvn: command copy allocation");
    *(copy_prefix *)out = pf;
    out += sizeof pf;
    memcpy(out, p, n);
    if (sub.n) memcpy(out + n, sub.v, 4 * (size_t)sub.n);
    if (ev.n) memcpy(out + n + 4 * (size_t)sub.n, ev.v, 4 * (size_t)ev.n);
    return out;
}

// The queue order's held submissions (nvn_qorder.c). The caller holds a recording it is submitting (its used_at not yet
// replayed), so none is freed before the count shows; it is freed by a later sweep once let go. A held submission's
// replay number alone does not do: an earlier one filled by a later submit counts as that submit.
void nvn_handle_hold(uint64_t handle, int on) {
    copy_prefix *pf = (copy_prefix *)(uintptr_t)handle - 1;
    if (on) __atomic_add_fetch(&pf->held, 1, __ATOMIC_ACQ_REL);
    else __atomic_sub_fetch(&pf->held, 1, __ATOMIC_RELEASE);
}

const uint32_t *nvn_handle_events(uint64_t handle, uint32_t *n) {
    const copy_prefix *pf = (const copy_prefix *)(uintptr_t)handle - 1;
    *n = pf->nev;
    return pf->indexed ? copy_index(pf) + pf->nsub : NULL;
}

// MKW_TRACE=perf (nvn_cmd_census): copies with neither control nor command memory to key them, never released
static uint64_t n_noctl, noctl_bytes;

static void copy_add(int is_cmd, uintptr_t lo, uintptr_t hi, uint8_t *copy, int token) {
    copy_prefix *pf = (copy_prefix *)copy - 1;
    uint64_t handle = (uintptr_t)copy;
    uintptr_t page = lo >> COPY_PAGE_SHIFT;
    int fast = copy_fast_on();
    if (hi <= lo) {
        __atomic_fetch_add(&n_noctl, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&noctl_bytes, pf->bytes, __ATOMIC_RELAXED);
    }
    pf->made_at = __atomic_load_n(&nsubmits, __ATOMIC_RELAXED);
    // Register in live_shard first (no nested locks) so handle is live before it appears in page_shard.
    live_shard_t *ls = &live_shards[live_shard_idx(handle)];
    if (!fast) cl_lock(0);
    mu_lock(&ls->lock, 0);
    nvn_hm_put(&ls->copy_live, &handle, pf);
    mu_unlock(&ls->lock, 0);
    if (!fast) cl_unlock(0);

    page_shard_t *ps = &page_shards[pg_shard_idx(page)];
    nvn_hmap *pages = is_cmd ? &ps->cmd_pages : &ps->copy_pages;
    if (!fast) cl_lock(0);
    mu_lock(&ps->lock, 0);
    copy_bucket *b = nvn_hm_get(pages, &page);
    if (!b) {
        b = calloc(1, sizeof *b);
        if (!b) rt_fatal("nvn: command copy index");
        nvn_hm_put(pages, &page, b);
        if (is_cmd) __atomic_fetch_add(&cmd_pages_n, 1, __ATOMIC_RELEASE);
    }
    if (b->n == b->cap) {
        b->cap = b->cap ? b->cap * 2 : 8;
        b->v = realloc(b->v, b->cap * sizeof *b->v);
        if (!b->v) rt_fatal("nvn: command copy index");
    }
    b->v[b->n++] = (cmd_copy){lo, hi, copy, (uint32_t)token};
    mu_unlock(&ps->lock, 0);
    if (!fast) cl_unlock(0);

    uint64_t nc = __atomic_add_fetch(&ncopies, 1, __ATOMIC_RELAXED);
    uint64_t cb = __atomic_add_fetch(&copy_bytes, pf->bytes, __ATOMIC_RELAXED);
    uint64_t made = __atomic_add_fetch(&copies_made, 1, __ATOMIC_RELAXED);
    if (made % 20000 == 0)
        NVN_LOG("recording copies: %llu made, %llu live, %.1f MiB, submit %llu", (unsigned long long)made,
                (unsigned long long)nc, cb / 1048576.0,
                (unsigned long long)__atomic_load_n(&nsubmits, __ATOMIC_RELAXED));
}

// MKW_TRACE=perf (perf.c, every 1800 presents): what the recordings hold in the C heap, live copies and those made with
// no memory to release them by (upstream 57151073's census, its Windows private-memory part left out)
size_t nvn_cmd_census(char *out, size_t cap) {
    uint64_t n = __atomic_load_n(&ncopies, __ATOMIC_RELAXED);
    uint64_t b = __atomic_load_n(&copy_bytes, __ATOMIC_RELAXED);
    uint64_t made = __atomic_load_n(&copies_made, __ATOMIC_RELAXED);
    uint64_t nn = __atomic_load_n(&n_noctl, __ATOMIC_RELAXED);
    uint64_t nb = __atomic_load_n(&noctl_bytes, __ATOMIC_RELAXED);
    uint32_t nz = __atomic_load_n(&nzombies, __ATOMIC_RELAXED);
    int k = snprintf(out, cap, "recording copies %llu live %.1f MiB (%llu made), released and still read %u, made with no "
                     "memory to release them by %llu %.1f MiB", (unsigned long long)n, b / 1048576.0,
                     (unsigned long long)made, nz, (unsigned long long)nn, nb / 1048576.0);
    return k > 0 ? (size_t)k : 0;
}

static void retire_pf_list(copy_prefix *const *ret, uint32_t nret, uint64_t replayed, int fast, free_batch *fb) {
    for (uint32_t i = 0; i < nret; i++) {
        copy_prefix *pf = ret[i];
        uint64_t handle = (uintptr_t)(pf + 1);
        live_shard_t *ls = &live_shards[live_shard_idx(handle)];
        if (!fast) cl_lock(0);
        mu_lock(&ls->lock, 0);
        nvn_hm_del(&ls->copy_live, &handle);
        __atomic_fetch_sub(&ncopies, 1, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&copy_bytes, pf->bytes, __ATOMIC_RELAXED);
        copy_retire_shard(ls, pf, replayed, fast ? fb : NULL);
        if (ls->nzombies && (!fast || ls->nzombies >= 64)) zombie_sweep_shard(ls, replayed, fast ? fb : NULL);
        mu_unlock(&ls->lock, 0);
        if (!fast) cl_unlock(0);
    }
}

// Adding control memory again retires every recording copy made in it (the driver's handle lived there); adding command
// memory again, the copies of cmd_pages recorded in it.
static void release_copies(int is_cmd, uintptr_t lo, uintptr_t hi) {
    if (hi <= lo) return;
    int fast = copy_fast_on();
    if (is_cmd && fast && !__atomic_load_n(&cmd_pages_n, __ATOMIC_ACQUIRE)) return;
    uint64_t replayed = gfx_replayed_submits();
    free_batch fb = {0};
    free_batch *fbp = fast ? &fb : NULL;
    copy_prefix *ret_buf[64];
    copy_prefix **ret = ret_buf;
    uint32_t nret = 0, cret = 64;
    for (uintptr_t pg = lo >> COPY_PAGE_SHIFT; pg <= (hi - 1) >> COPY_PAGE_SHIFT; pg++) {
        page_shard_t *ps = &page_shards[pg_shard_idx(pg)];
        nvn_hmap *pages = is_cmd ? &ps->cmd_pages : &ps->copy_pages;
        if (!fast) cl_lock(0);
        mu_lock(&ps->lock, 0);
        copy_bucket *b = nvn_hm_get(pages, &pg);
        if (b) {
            for (uint32_t i = 0; i < b->n;) {
                cmd_copy *k = &b->v[i];
                if (!(k->lo < hi && lo < k->hi)) { i++; continue; }
                copy_prefix *pf = (copy_prefix *)k->copy - 1;
                if (nret == cret) {
                    cret *= 2;
                    copy_prefix **nr = (ret == ret_buf) ? malloc(cret * sizeof *nr) : realloc(ret, cret * sizeof *nr);
                    if (!nr) rt_fatal("nvn: out of memory (copy retire list)");
                    if (ret == ret_buf) memcpy(nr, ret_buf, nret * sizeof *nr);
                    ret = nr;
                }
                ret[nret++] = pf;
                b->v[i] = b->v[--b->n];
            }
            if (!b->n) {
                nvn_hm_del(pages, &pg);
                if (is_cmd) __atomic_fetch_sub(&cmd_pages_n, 1, __ATOMIC_RELEASE);
                fb_push(fbp, b->v);
                fb_push(fbp, b);
            }
        }
        mu_unlock(&ps->lock, 0);
        if (!fast) cl_unlock(0);
    }
    retire_pf_list(ret, nret, replayed, fast, &fb);
    if (ret != ret_buf) free(ret);
    if (fast) fb_drain(&fb);
}

// Ported to this runtime by extoverflow/mkw-recomp 4f3dda83 (MIT), cherry-picked onto the fork's main 27/11/2026.
// Copy marks (MacNativeGames games/totk/third_party/d2r_gfx/gfx/nvn/hle_nvn.c @ b75be8cf, lines 850-882 and 1150-1170,
// MIT, Copyright (c) 2026 jhaizhou): a recording copy also goes when the game reuses its control memory for something
// else. The driver's handle lives in the recorder's control memory (sdk+0x444530), so a game that overwrites or frees
// that memory has no valid handle left. EndRecording writes a mark (this magic and the copy's address) into the 64 bytes
// of control memory it reports as used; the sweep releases a copy whose mark is gone. Without it a copy went only when
// the same control memory was added again: on the PS5 the live copies grew ~3.5 MiB a minute in races (run 67's
// allocation trace: flatten_recording, +17.5 MiB in 5 min), the largest share of the title heap's growth.
// Divergences: the mark is read only where the page is committed and readable (plat_mem_state under mem_hold_layout)
// instead of under a fault guard, and a page no longer committed counts as gone; one whole walk every
// COPY_SWEEP_SUBMITS on the submitting thread instead of windows on the replay thread; a released copy that a queued
// submission still reads goes to the zombies (asynchronous replay), so marks stay on with it. MKW_COPY_MARKS=0: off.
#define COPY_MARK_MAGIC 0x4e454b4f54594d43ull
#define COPY_SWEEP_SUBMITS 600
static uint64_t copies_marked, copy_drop_mark, copy_drop_gone, copy_sweeps;

// "ab": marks written and swept in the B blocks only (MKW_AB), to measure the sweeps' cost in one run.
static int copy_marks_on(void) {
    static int v = -1;
    if (v < 0) {
        v = rt_knob("COPY_MARKS", "1");
        rt_log("nvn: recording copy marks %s (MKW_COPY_MARKS)", v == 2 ? "ab: in the B blocks only"
                                                              : v ? "on: a copy goes when the game overwrites its control memory"
                                                                  : "off: copies go only when their control memory is added again");
    }
    return RT_KNOB_ON(v);
}

static void copy_mark_write(uintptr_t at, const uint8_t *copy) {
    uint64_t v[2] = {COPY_MARK_MAGIC, (uint64_t)(uintptr_t)copy};
    memcpy((void *)at, v, sizeof v);
}

// 1: the mark is there; 0: overwritten or the memory is gone. mem_hold_layout held.
static int copy_mark_intact(const cmd_copy *k) {
    uint64_t end, a = k->lo & ~0xfffull;
    int st = plat_mem_state(a, a + 0x1000, &end);
    if (st != PLAT_PROT_READ && st != PLAT_PROT_RW) return st == PLAT_PROT_NONE;   // no access: unknown, kept
    if ((k->lo & 0xfff) + 16 > 0x1000) {   // the mark crosses into the next page
        st = plat_mem_state(a + 0x1000, a + 0x2000, &end);
        if (st != PLAT_PROT_READ && st != PLAT_PROT_RW) return st == PLAT_PROT_NONE;
    }
    uint64_t v[2];
    memcpy(v, (const void *)k->lo, sizeof v);
    return v[0] == COPY_MARK_MAGIC && v[1] == (uint64_t)(uintptr_t)k->copy;
}

// Walks page_shards[*shard] from slot *at, examining up to budget copies (UINT64_MAX: all shards to the end);
// copies whose mark is gone are released. Advances (*shard, *at); sets *shard = 0, *at = 0 once all shards finish.
static uint64_t mark_walk(uint32_t *shard, uint32_t *at, uint64_t budget, uint64_t replayed, int fast,
                          uint64_t *dropped, uint64_t *gone) {
    uint64_t seen = 0;
    free_batch fb = {0};
    free_batch *fbp = fast ? &fb : NULL;
    copy_prefix *ret_buf[64];
    copy_prefix **ret = ret_buf;
    uint32_t nret = 0, cret = 64;
    while (*shard < COPY_SHARDS && seen < budget) {
        page_shard_t *ps = &page_shards[*shard];
        nvn_hmap *cp = &ps->copy_pages;
        if (!fast) cl_lock(0);
        mu_lock(&ps->lock, 0);
        uint32_t s = *at < cp->cap ? *at : 0;
        mem_hold_layout();
        uint64_t *empty = NULL;
        uint32_t nempty = 0, cempty = 0;
        for (; s < cp->cap && seen < budget; s++) {
            copy_bucket *b = cp->vals[s];
            if (!b) continue;
            for (uint32_t i = 0; i < b->n;) {
                cmd_copy *k = &b->v[i];
                seen++;
                if (!k->token || copy_mark_intact(k)) { i++; continue; }
                uint64_t end;
                if (plat_mem_state(k->lo & ~0xfffull, (k->lo & ~0xfffull) + 0x1000, &end) < PLAT_PROT_NONE) (*gone)++;
                copy_prefix *pf = (copy_prefix *)k->copy - 1;
                if (nret == cret) {
                    cret *= 2;
                    copy_prefix **nr = (ret == ret_buf) ? malloc(cret * sizeof *nr) : realloc(ret, cret * sizeof *nr);
                    if (!nr) rt_fatal("nvn: out of memory (copy sweep retire)");
                    if (ret == ret_buf) memcpy(nr, ret_buf, nret * sizeof *nr);
                    ret = nr;
                }
                ret[nret++] = pf;
                b->v[i] = b->v[--b->n];
                (*dropped)++;
            }
            if (!b->n) {   // deleted after the walk: deleting moves other entries
                if (nempty == cempty) {
                    cempty = cempty ? cempty * 2 : 64;
                    empty = realloc(empty, cempty * sizeof *empty);
                    if (!empty) rt_fatal("nvn: out of memory (copy sweep)");
                }
                memcpy(&empty[nempty++], cp->keys + (size_t)s * cp->klen, sizeof *empty);
            }
        }
        mem_release_layout();
        for (uint32_t i = 0; i < nempty; i++) {
            copy_bucket *b = nvn_hm_del(cp, &empty[i]);
            if (b) fb_push(fbp, b->v), fb_push(fbp, b);
        }
        free(empty);
        if (s < cp->cap) *at = s;
        else *at = 0, (*shard)++;
        mu_unlock(&ps->lock, 0);
        if (!fast) cl_unlock(0);
    }
    if (*shard >= COPY_SHARDS) *shard = 0, *at = 0;
    retire_pf_list(ret, nret, replayed, fast, &fb);
    if (ret != ret_buf) free(ret);
    if (fast) fb_drain(&fb);
    return seen;
}

static void mark_log(uint64_t dropped, uint64_t gone, double ms, const char *how) {
    copy_drop_mark += dropped, copy_drop_gone += gone;
    if (++copy_sweeps <= 8 || !(copy_sweeps & (copy_sweeps - 1)))
        rt_log("nvn: recording copy sweep %llu: %llu released (%llu in memory no longer committed), %llu live, %.1f MiB; "
               "%llu released by marks so far, %.2f ms%s", (unsigned long long)copy_sweeps, (unsigned long long)dropped,
               (unsigned long long)gone, (unsigned long long)__atomic_load_n(&ncopies, __ATOMIC_RELAXED),
               __atomic_load_n(&copy_bytes, __ATOMIC_RELAXED) / 1048576.0,
               (unsigned long long)copy_drop_mark, ms, how);
}

static void copy_mark_sweep(void) {   // a whole pass, every COPY_SWEEP_SUBMITS (MKW_NVN_SWEEP_SLICE off)
    if (!copy_marks_on()) return;
    int fast = copy_fast_on();
    uint64_t t0 = plat_now_ns(), replayed = gfx_replayed_submits(), dropped = 0, gone = 0;
    uint32_t shard = 0, at = 0;
    zombie_sweep_all(replayed, fast);
    mark_walk(&shard, &at, UINT64_MAX, replayed, fast, &dropped, &gone);
    uint64_t t1 = plat_now_ns();
    mark_log(dropped, gone, (t1 - t0) / 1e6, "");
    if (rt_trace & RT_TRACE_PERF) perf_ledger(PERF_LG_NVN_MSWEEP, t1 - t0);
}

// MKW_NVN_SWEEP_SLICE: one slice per submit, sized so a pass takes about COPY_SWEEP_SUBMITS submits (the whole sweep's
// rate), locking only the slice's shard (~1/600 of the 6-7.6 ms).
static void copy_mark_slice(void) {
    if (!copy_marks_on()) return;
    static uint32_t shard, at;
    static uint64_t pass_dropped, pass_gone, pass_ns;
    int fast = copy_fast_on();
    uint64_t t0 = plat_now_ns(), replayed = gfx_replayed_submits(), dropped = 0, gone = 0;
    if (!shard && !at) zombie_sweep_all(replayed, fast);   // once a pass, as the whole sweep did
    mark_walk(&shard, &at, __atomic_load_n(&ncopies, __ATOMIC_RELAXED) / COPY_SWEEP_SUBMITS + 16, replayed, fast,
              &dropped, &gone);
    uint64_t t1 = plat_now_ns();
    pass_dropped += dropped, pass_gone += gone, pass_ns += t1 - t0;
    if (!shard && !at) {
        mark_log(pass_dropped, pass_gone, pass_ns / 1e6, " (in slices, MKW_NVN_SWEEP_SLICE)");
        pass_dropped = pass_gone = pass_ns = 0;
    }
    if (rt_trace & RT_TRACE_PERF) perf_ledger(PERF_LG_NVN_MSWEEP, t1 - t0);
}

// At each submit (nvn_submit_prepare, both replay modes).
static void copy_sweep_point(uint64_t now) {
    if (sweep_slice_on()) copy_mark_slice();
    else if (now % COPY_SWEEP_SUBMITS == 0) copy_mark_sweep();
}

// Pin sweep (MacNativeGames hle_nvn.c @ b75be8cf, lines 1066-1215, MIT, Copyright (c) 2026 jhaizhou): a mark-and-sweep
// every PIN_SWEEP_SUBMITS. A pin is alive when a live recording copy, a copy or clone a queued submission still reads
// (the zombies), or the replay's render targets refer to it, or it was pinned in the last two windows (a recording in
// progress); it goes after two sweeps in a row without a mark. Divergences: one whole walk per window instead of
// slices; pointers are marked through pin_ptrs only (a record's texture pointer that is not a pin is ignored);
// MKW_PIN_SWEEP=0 turns it off.
//
// Off the replay thread, and pin_lock held only briefly. As ported (extoverflow 4f3dda83) the sweep ran where the
// replay finished a submission, holding pin_lock exclusively through the walk of every live copy: 4.9 ms median, 14.75
// ms worst, on the replay thread (koA, 27/11/2026), while the game's recording threads, which take pin_lock shared on
// every texture they reference (cmd_tex_pin), waited. Now the replay thread only copies its render targets
// (vk_exec_pin_refs, a few dozen pointers) and wakes the "pin sweep" thread, which collects the pointers the copies
// and zombies refer to into a set of its own under copy_lock shared, as before, then takes pin_lock exclusively for
// one pass over the pins against that set. A recording made after the collection refreshes its pins' last_pin
// (cmd_tex_pin), so the two-window rule keeps them: nothing it refers to can be swept.
#define PIN_SWEEP_SUBMITS 600
#define PIN_REFS_MAX 1024
static uint64_t pin_sweep_id = 1, pins_freed, pin_sweeps;
void vk_exec_pin_refs(void (*mark)(const void *)) __attribute__((weak));   // vk_exec.c: the targets the replay keeps

typedef struct { uint64_t *v; uint32_t cap, n; } ptr_set;   // open addressing; 0 is empty
static void set_add(ptr_set *s, uint64_t k) {
    if (!k) return;
    if ((s->n + 1) * 2 > s->cap) {   // grow, keeping it under half full
        uint32_t cap = s->cap ? s->cap * 2 : 4096;
        uint64_t *v = calloc(cap, sizeof *v);
        if (!v) rt_fatal("nvn: out of memory (pin sweep)");
        for (uint32_t i = 0; i < s->cap; i++)
            if (s->v[i])
                for (uint32_t h = (uint32_t)((s->v[i] >> 4) * 0x9E3779B97F4A7C15ull >> 32) & (cap - 1);; h = (h + 1) & (cap - 1))
                    if (!v[h]) { v[h] = s->v[i]; break; }
        free(s->v);
        s->v = v, s->cap = cap;
    }
    for (uint32_t h = (uint32_t)((k >> 4) * 0x9E3779B97F4A7C15ull >> 32) & (s->cap - 1);; h = (h + 1) & (s->cap - 1)) {
        if (s->v[h] == k) return;
        if (!s->v[h]) { s->v[h] = k, s->n++; return; }
    }
}
static int set_has(const ptr_set *s, uint64_t k) {
    if (!s->cap || !k) return 0;
    for (uint32_t h = (uint32_t)((k >> 4) * 0x9E3779B97F4A7C15ull >> 32) & (s->cap - 1);; h = (h + 1) & (s->cap - 1)) {
        if (s->v[h] == k) return 1;
        if (!s->v[h]) return 0;
    }
}

static ptr_set *collect_to;   // the sweeper thread's, while it collects (one sweep at a time)
static void pin_collect(const void *p) { set_add(collect_to, (uintptr_t)p); }

static void pin_collect_ops(ptr_set *s, const uint8_t *p, uint64_t bytes) {   // one recording, OP_BEGIN ... OP_END
    for (uint64_t at = 0; at + sizeof(op_hdr) <= bytes;) {
        op_hdr h;
        memcpy(&h, p + at, sizeof h);
        if (h.size < 8 || at + h.size > bytes) break;
        const uint8_t *a = p + at + sizeof h;
        switch (h.op) {
        case OP_SET_RT: {
            const p_set_rt *r = (const void *)a;
            for (int i = 0; i < 8; i++) set_add(s, (uintptr_t)r->color[i]);
            set_add(s, (uintptr_t)r->depth);
            break;
        }
        case OP_COPY_B2T: case OP_COPY_T2B: set_add(s, (uintptr_t)((const p_copy_b2t *)(const void *)a)->tex); break;
        case OP_CLEAR_TEX: set_add(s, (uintptr_t)((const p_clear_tex *)(const void *)a)->tex); break;
        case OP_COPY_T2T: {
            const p_copy_t2t *c = (const void *)a;
            set_add(s, (uintptr_t)c->src), set_add(s, (uintptr_t)c->dst);
            break;
        }
        default: break;
        }
        if (h.op == OP_END) break;
        at += h.size;
    }
}

// "ab": sweeps in the B blocks only (MKW_AB).
static int pin_sweep_on(void) {
    static int v = -1;
    if (v < 0) {
        v = rt_knob("PIN_SWEEP", "1");
        rt_log("nvn: texture pin sweep %s (MKW_PIN_SWEEP)", v == 2 ? "ab: in the B blocks only" : v ? "on" : "off: pins kept for the run");
    }
    return RT_KNOB_ON(v);
}

// Handed from the replay thread to the sweeper: the replay's render targets at the sweep point.
static PlatMutex sweep_lock = PLAT_MUTEX_INIT;
static PlatEvent sweep_ev;
static uint64_t sweep_refs[PIN_REFS_MAX];
static uint32_t nsweep_refs, sweep_refs_lost;
static int sweep_pending;
static void ref_take(const void *p) {   // sweep_lock held
    if (nsweep_refs < PIN_REFS_MAX) sweep_refs[nsweep_refs++] = (uintptr_t)p;
    else sweep_refs_lost = 1;
}

static void pin_sweep(void) {
    uint64_t t0 = plat_now_ns(), freed = 0, recent = 0;
    ptr_set refs = {0};
    plat_mutex_lock(&sweep_lock);
    collect_to = &refs;
    for (uint32_t i = 0; i < nsweep_refs; i++) pin_collect((const void *)(uintptr_t)sweep_refs[i]);
    int lost = sweep_refs_lost;   // the replay held more targets than were copied: keep every pin this time
    nsweep_refs = 0, sweep_refs_lost = 0, sweep_pending = 0;
    plat_mutex_unlock(&sweep_lock);
    uint64_t th = plat_now_ns();
    if (sweep_slice_on()) {
        // MKW_NVN_SWEEP_SLICE: pin_hold is set before snapshotting each live_shard exclusively, so any concurrent
        // retire on shard h either finishes before the snapshot or sees pin_hold == 1 and defers to zombies.
        __atomic_store_n(&pin_hold, 1, __ATOMIC_RELEASE);
        uint32_t nl = 0, cap = 0;
        copy_prefix **list = NULL;
        for (int h = 0; h < COPY_SHARDS; h++) {
            live_shard_t *ls = &live_shards[h];
            mu_lock(&ls->lock, 0);
            uint32_t need = nl + ls->copy_live.n + ls->nzombies;
            if (need > cap) {
                cap = need + 64;
                list = realloc(list, cap * sizeof *list);
                if (!list) rt_fatal("nvn: out of memory (pin sweep list)");
            }
            for (uint32_t i = 0; i < ls->copy_live.cap; i++)
                if (ls->copy_live.vals[i]) list[nl++] = ls->copy_live.vals[i];
            for (uint32_t i = 0; i < ls->nzombies; i++) list[nl++] = ls->zombies[i];
            mu_unlock(&ls->lock, 0);
        }
        if (rt_trace & RT_TRACE_PERF) perf_ledger(PERF_LG_NVN_PINHOLD, plat_now_ns() - th);
        for (uint32_t i = 0; i < nl; i++) pin_collect_ops(&refs, (const uint8_t *)(list[i] + 1), list[i]->bytes);
        free(list);
        __atomic_store_n(&pin_hold, 0, __ATOMIC_RELEASE);
    } else {
        for (int h = 0; h < COPY_SHARDS; h++) {
            live_shard_t *ls = &live_shards[h];
            mu_lock(&ls->lock, 1);
            for (uint32_t i = 0; i < ls->copy_live.cap; i++) {
                copy_prefix *pf = ls->copy_live.vals[i];
                if (pf) pin_collect_ops(&refs, (const uint8_t *)(pf + 1), pf->bytes);
            }
            for (uint32_t i = 0; i < ls->nzombies; i++)
                pin_collect_ops(&refs, (const uint8_t *)(ls->zombies[i] + 1), ls->zombies[i]->bytes);
            mu_unlock(&ls->lock, 1);
        }
        if (rt_trace & RT_TRACE_PERF) perf_ledger(PERF_LG_NVN_PINHOLD, plat_now_ns() - th);
    }
    uint64_t t1 = plat_now_ns();
    uint64_t *gone = NULL;
    uint32_t ngone = 0, cgone = 0;
    plat_mutex_lock(&pin_lock);
    uint64_t now = __atomic_load_n(&nsubmits, __ATOMIC_RELAXED);   // after the collection: pins used since are recent
    pin_sweep_id++;
    for (uint32_t i = 0; i < pin_ptrs.cap; i++) {
        pin_t *r = pin_ptrs.vals[i];
        if (!r) continue;
        if (lost || set_has(&refs, (uintptr_t)r)) r->alive = pin_sweep_id;
        if (__atomic_load_n(&r->last_pin, __ATOMIC_RELAXED) + 2 * PIN_SWEEP_SUBMITS > now) { r->alive = pin_sweep_id; recent++; }
        if (r->alive + 1 >= pin_sweep_id) continue;   // marked in this sweep or the last one
        if (ngone == cgone) {
            cgone = cgone ? cgone * 2 : 256;
            gone = realloc(gone, cgone * sizeof *gone);
            if (!gone) rt_fatal("nvn: out of memory (pin sweep)");
        }
        gone[ngone++] = (uintptr_t)r;
    }
    for (uint32_t i = 0; i < ngone; i++) {   // deleted after the walk: deleting moves other entries
        pin_t *r = nvn_hm_del(&pin_ptrs, &gone[i]);
        if (!r) continue;
        uint64_t serial = r->t.serial;
        if (nvn_hm_get(&pins, &serial) == r) nvn_hm_del(&pins, &serial);
        free(r);
        freed++;
    }
    uint32_t live = pin_ptrs.n;
    plat_mutex_unlock(&pin_lock);
    uint64_t t2 = plat_now_ns();
    free(gone);
    free(refs.v);
    pins_freed += freed;
    if (++pin_sweeps <= 8 || !(pin_sweeps & (pin_sweeps - 1)))
        rt_log("nvn: texture pin sweep %llu at submit %llu: %llu freed (%llu so far), %u live (%llu recent), %u pointers "
               "referenced; %.2f ms collecting, pin_lock held %.2f ms (pin sweep thread)",
               (unsigned long long)pin_sweeps, (unsigned long long)now, (unsigned long long)freed,
               (unsigned long long)pins_freed, live, (unsigned long long)recent, refs.n, (t1 - t0) / 1e6,
               (t2 - t1) / 1e6);
}

static void pin_sweeper(void *arg) {
    (void)arg;
    plat_thread_background();   // off the frame's fast cores (MKW_FAST_CORES)
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    for (;;) {
        plat_event_wait(&sweep_ev);
        pin_sweep();
    }
}

static void sweeper_start(void *arg) {
    (void)arg;
    plat_event_init(&sweep_ev, 0, 0);
    if (!plat_thread_new(pin_sweeper, NULL, "pin sweep")) rt_log("nvn: no pin sweep thread: pins kept for the run");
}

// Where the replay finished a submission (vk_backend.c): every PIN_SWEEP_SUBMITS, its render targets are copied for the
// sweeper thread, which is woken. A few dozen pointers: nothing else is done here.
void nvn_pin_sweep_point(void) {
    static uint64_t next = PIN_SWEEP_SUBMITS;
    static PlatOnce once = PLAT_ONCE_INIT;
    uint64_t now = __atomic_load_n(&nsubmits, __ATOMIC_RELAXED);
    if (now < next || !pin_sweep_on()) return;
    next = now + PIN_SWEEP_SUBMITS;
    plat_once(&once, sweeper_start, NULL);
    plat_mutex_lock(&sweep_lock);
    if (!sweep_pending) {   // the last one is still running: this window is skipped
        nsweep_refs = 0, sweep_refs_lost = 0;
        if (vk_exec_pin_refs) vk_exec_pin_refs(ref_take);
        sweep_pending = 1;
        plat_event_set(&sweep_ev);
    }
    plat_mutex_unlock(&sweep_lock);
}

// ---------- CommandBuffer: object and memory
// NVNboolean nvnCommandBufferInitialize(NVNcommandBuffer *cmd, NVNdevice *device): the inline fast-path fields are kept
// at ~0 / 0 so NVN 55 inline code never finds room and calls the API (nvn_obj.h cmd_t)
NVN_API(nvnCommandBufferInitialize) {
    cmd_t *o = cmd_of(c);
    memset(o, 0, sizeof *o);
    o->magic = CMD_MAGIC;
    o->dev = arg_p(c, 1);
    o->inline_cur = ~0ull;
    o->inline_end = 0;
    cb_set_disabled(o, CB_NO_COMMAND | CB_NO_CONTROL, 0);
    ret_x(c, 1);
}
// void nvnCommandBufferFinalize(NVNcommandBuffer *cmd): handles outlive their recorder
NVN_API(nvnCommandBufferFinalize) {
    cmd_t *o = cmd_of(c);
    uint64_t t0 = lg_t0();
    free(o->seg);
    lg_end(PERF_LG_NVN_ALLOC, t0);
    o->seg = o->cur = o->end = NULL;
    o->magic = 0;
    cb_set_disabled(o, CB_NO_COMMAND | CB_NO_CONTROL, 0);
    lg_end(PERF_LG_NVN_FIN, t0);
}
// void nvnCommandBufferSetMemoryCallback(NVNcommandBuffer *cmd, PFNNVNCOMMANDBUFFERMEMORYCALLBACKPROC callback)
NVN_API(nvnCommandBufferSetMemoryCallback) { cmd_of(c)->cb = arg_p(c, 1); }
// void nvnCommandBufferSetMemoryCallbackData(NVNcommandBuffer *cmd, void *data)
NVN_API(nvnCommandBufferSetMemoryCallbackData) { cmd_of(c)->cb_data = arg_p(c, 1); }
// PFNNVNCOMMANDBUFFERMEMORYCALLBACKPROC nvnCommandBufferGetMemoryCallback(const NVNcommandBuffer *cmd)
NVN_API(nvnCommandBufferGetMemoryCallback) { ret_x(c, (uintptr_t)cmd_of(c)->cb); }
// void *nvnCommandBufferGetMemoryCallbackData(const NVNcommandBuffer *cmd) (nvn.h declares it void)
NVN_API(nvnCommandBufferGetMemoryCallbackData) { ret_x(c, (uintptr_t)cmd_of(c)->cb_data); }
// void nvnCommandBufferSetCommandMemoryCallbackEnabled / SetControlMemoryCallbackEnabled(NVNcommandBuffer *cmd,
// NVNboolean enabled) (NVN 55, no prototype in nvn.h)
NVN_API(nvnCommandBufferSetCommandMemoryCallbackEnabled) { cb_set_disabled(cmd_of(c), CB_NO_COMMAND, !nvn_arg_bool(c, 1)); }
NVN_API(nvnCommandBufferSetControlMemoryCallbackEnabled) { cb_set_disabled(cmd_of(c), CB_NO_CONTROL, !nvn_arg_bool(c, 1)); }
// void nvnCommandBufferAddCommandMemory(NVNcommandBuffer *cmd, const NVNmemoryPool *pool, ptrdiff_t offset, size_t size):
// accounting only; command memory can be shared by independent recordings with distinct control memory
NVN_API(nvnCommandBufferAddCommandMemory) {
    cmd_t *o = cmd_of(c);
    const pool_t *p = arg_p(c, 1);
    o->cmd_base = p && p->mem ? (uintptr_t)p->mem + (uintptr_t)arg_x(c, 2) : 0;   // 0: no address to key copies by
    o->game_size = arg_x(c, 3);
    uint64_t t0 = lg_t0();
    if (o->cmd_base) release_copies(1, o->cmd_base, o->cmd_base + o->game_size);
    lg_end(PERF_LG_NVN_MEM, t0);
    o->cmd_used = 0;
    o->hw_used = 0;
}
// void nvnCommandBufferAddControlMemory(NVNcommandBuffer *cmd, void *memory, size_t size): the SDK encodes handles in
// control memory (sdk+0x444530), so reusing that storage retires the copies recorded there
NVN_API(nvnCommandBufferAddControlMemory) {
    cmd_t *o = cmd_of(c);
    void *m = arg_p(c, 1);
    size_t n = arg_x(c, 2);
    uint64_t t0 = lg_t0();
    release_copies(0, (uintptr_t)m, (uintptr_t)m + n);
    lg_end(PERF_LG_NVN_MEM, t0);
    o->ctl = m;
    o->ctl_size = n;
    o->ctl_used = 0;
}
// size_t nvnCommandBufferGet{Control,Command}Memory{Size,Used,Free}(const NVNcommandBuffer *cmd): usage is bounded by
// the memory the game gave, so the game never sees more used than it provided
static size_t min_size(size_t a, size_t b) { return a < b ? a : b; }
NVN_API(nvnCommandBufferGetControlMemorySize) { ret_x(c, cmd_of(c)->ctl_size); }
NVN_API(nvnCommandBufferGetControlMemoryUsed) { const cmd_t *o = cmd_of(c); ret_x(c, min_size(o->ctl_used, o->ctl_size)); }
NVN_API(nvnCommandBufferGetControlMemoryFree) { const cmd_t *o = cmd_of(c); ret_x(c, o->ctl_size - min_size(o->ctl_used, o->ctl_size)); }
NVN_API(nvnCommandBufferGetCommandMemorySize) { ret_x(c, cmd_of(c)->game_size); }
NVN_API(nvnCommandBufferGetCommandMemoryUsed) { const cmd_t *o = cmd_of(c); ret_x(c, min_size(o->hw_used, o->game_size)); }
NVN_API(nvnCommandBufferGetCommandMemoryFree) { const cmd_t *o = cmd_of(c); ret_x(c, o->game_size - min_size(o->hw_used, o->game_size)); }

// ---------- CommandBuffer: recording
// void nvnCommandBufferBeginRecording(NVNcommandBuffer *cmd)
NVN_API(nvnCommandBufferBeginRecording) {
    cmd_t *o = cmd_of(c);
    if (o->recording) rt_log("nvn: BeginRecording on command buffer %p while it records", (void *)o);
    o->recording = 1;
    o->cur = o->seg;   // the previous recording was copied at EndRecording
    o->rec_start = o->cmd_used;
    put_hdr(cmd_alloc(o, 8), OP_BEGIN, 8);
    o->hw_used -= 8;   // BEGIN and END have no hardware equivalent
    o->hw_start = o->hw_used;
    if (!o->game_size) memory_event(c, o, NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_COMMAND_MEMORY, MIN_COMMAND_SIZE);
}
// NVNcommandHandle nvnCommandBufferEndRecording(NVNcommandBuffer *cmd)
NVN_API(nvnCommandBufferEndRecording) {
    cmd_t *o = cmd_of(c);
    if (!o->recording || !o->seg) rt_fatal("nvn: EndRecording on command buffer %p, which does not record", (void *)o);
    uint64_t t0 = lg_t0();
    if (!o->ctl_size) memory_event(c, o, NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_CONTROL_MEMORY, MIN_CONTROL_SIZE);
    put_hdr(cmd_alloc(o, 8), OP_END, 8);
    o->hw_used -= 8;
    o->recording = 0;
    uint8_t *copy = flatten_recording(o->seg, (size_t)(o->cur - o->seg));
    // Finalizing the recorder does not retire its handle; only reusing the control memory it was recorded in does.
    uintptr_t lo = (uintptr_t)o->ctl + (o->ctl_used < o->ctl_size ? o->ctl_used : 0);
    uintptr_t hi = o->ctl ? lo + 1 : 0;
    int token = o->ctl && o->ctl_used + CTL_PER_RECORDING <= o->ctl_size && copy_marks_on();   // inside the game's memory only
    o->ctl_used += CTL_PER_RECORDING;
    if (token) copy_mark_write(lo, copy), copies_marked++;
    int is_cmd = 0;
    if (!o->ctl && o->cmd_base) {   // no control memory: keyed where the recording began in the command memory
        lo = o->cmd_base + (o->hw_start < o->game_size ? o->hw_start : 0), hi = lo + 1, is_cmd = 1;
    }
    copy_add(is_cmd, lo, hi, copy, token);
    if (t0) {
        perf_ledger(PERF_LG_NVN_RECS, 1);
        perf_ledger(PERF_LG_NVN_KIB, ((copy_prefix *)copy - 1)->bytes);   // bytes, shown in KiB
        lg_end(PERF_LG_NVN_END, t0);
    }
    ret_x(c, (uintptr_t)copy);
}
// NVNboolean nvnCommandBufferIsRecording(const NVNcommandBuffer *cmd)
NVN_API(nvnCommandBufferIsRecording) { ret_x(c, cmd_of(c)->recording != 0); }

// The called recording is copied into the caller at the call position: the game recycles command memory in small steps,
// so a handle may be gone by the time the caller is submitted. Deferred binds stay deferred. A copy is OP_BEGIN, its
// records and OP_END (flatten_recording checked them), so the records go over as one block; usage grows by the same
// bytes as record by record.
static void inline_recording(cmd_t *o, uint64_t handle, const char *what) {
    if (!handle) rt_fatal("nvn: %s with a null handle", what);
    uint64_t bytes = copy_touch(handle, __atomic_load_n(&nsubmits, __ATOMIC_RELAXED), what);
    if (bytes <= 16) return;
    size_t body = (size_t)bytes - 16;
    cmd_reserve(o, body);
    memcpy(o->cur, (const uint8_t *)(uintptr_t)handle + 8, body);
    o->cur += body;
    o->cmd_used += body;
    o->hw_used += body;
    o->last_rec = 0;
}
// void nvnCommandBuffer{Call,Copy}Commands(NVNcommandBuffer *cmd, int n, const NVNcommandHandle *handles)
NVN_API(nvnCommandBufferCallCommands) {
    cmd_t *o = cmd_of(c);
    int n = (int)arg_x(c, 1);
    const uint64_t *h = arg_p(c, 2);
    for (int i = 0; i < n; i++) inline_recording(o, h[i], "CallCommands");
}
NVN_API(nvnCommandBufferCopyCommands) {
    cmd_t *o = cmd_of(c);
    int n = (int)arg_x(c, 1);
    const uint64_t *h = arg_p(c, 2);
    for (int i = 0; i < n; i++) inline_recording(o, h[i], "CopyCommands");
}

// ---------- CommandBuffer: commands with CPU-visible results (performed by the back end in GPU order)
// void nvnCommandBufferSignalEvent(NVNcommandBuffer *cmd, const NVNevent *event, NVNeventSignalMode mode,
// NVNeventSignalLocation location, int flags, uint32_t value)
NVN_API(nvnCommandBufferSignalEvent) {
    const ev_t *e = arg_p(c, 1);
    *REC(cmd_of(c), OP_SIGNAL_EVENT, p_signal_event) = (p_signal_event){e->val, (uint32_t)arg_x(c, 2), (uint32_t)arg_x(c, 5)};
}
// void nvnCommandBufferResetCounter(NVNcommandBuffer *cmd, NVNcounterType type)
NVN_API(nvnCommandBufferResetCounter) { REC(cmd_of(c), OP_RESET_COUNTER, p_reset_counter)->type = (uint32_t)arg_x(c, 1); }
// void nvnCommandBufferReportCounter(NVNcommandBuffer *cmd, NVNcounterType type, NVNbufferAddress address)
NVN_API(nvnCommandBufferReportCounter) {
    *REC(cmd_of(c), OP_REPORT_COUNTER, p_report_counter) = (p_report_counter){(uint32_t)arg_x(c, 1), arg_x(c, 2)};
}
// void nvnCommandBufferCopyBufferToBuffer(NVNcommandBuffer *cmd, NVNbufferAddress src, NVNbufferAddress dst,
// size_t size, int flags)
NVN_API(nvnCommandBufferCopyBufferToBuffer) {
    *REC(cmd_of(c), OP_COPY_B2B, p_copy_b2b) = (p_copy_b2b){arg_x(c, 1), arg_x(c, 2), arg_x(c, 3)};
}
// void nvnCommandBufferUpdateUniformBuffer(NVNcommandBuffer *cmd, NVNbufferAddress buffer, size_t buffer_size,
// ptrdiff_t offset, size_t size, const void *data): the data is copied at record time (the caller may change it
// afterwards) and written into the buffer at replay
NVN_API(nvnCommandBufferUpdateUniformBuffer) {
    uint64_t dst = arg_x(c, 1) + arg_x(c, 3), n = arg_x(c, 4);
    const void *data = arg_p(c, 5);
    if (n > (16u << 20)) rt_fatal("nvn: UpdateUniformBuffer of %#llx bytes", (unsigned long long)n);
    p_update_ub *r = cmd_rec(cmd_of(c), OP_UPDATE_UB, offsetof(p_update_ub, data) + n);
    r->dst = dst;
    r->size = n;
    memcpy(r->data, data, n);
}

// void nvnCommandBufferPush{Graphics,Compute}Constants[Deferred](NVNcommandBuffer *cmd, int stage, ptrdiff_t offset,
// size_t size, const void *data): the driver writes the data into its own constant bank, which GLSLC-compiled shaders
// read as c24 (5 of the 11 565 programs of 1.8.0; they read zeros before this op). Stage and size are clamped as the
// driver clamps them (sdk+0x5d34b0: stage & 7, size to 256 bytes). The data is copied at record time, for the
// Deferred forms too; MKW only calls the plain graphics form (stage 0 offset 0 size 16, title and race runs of
// 15/11/2026), so a Deferred caller changing the data after the call would need a submit-time read like the
// deferred binds above.
// Compute's constants are kept as stage 5 (NVN_STAGE_CS, vk_draw_internal.h) whatever stage the game passes: MKW's
// photo mode pushes them with stage 0 (ph8, 16/11/2026: "PushComputeConstants stage 0 offset 0 size 32"), which as
// the vertex stage reached no compute program. The replay puts them in the dispatch's c0 (vk_exec_bind.c c0_info).
// A graphics push reaches every graphics stage in the replay (vk_exec_ops.c OP_PUSH_CONST): MKW's SMAA passes push with
// stage 0 and read the bank in their fragment shaders too.
#define PUSH_STAGE_CS 5
static void push_const(Cpu *c, int compute) {
    uint64_t off = arg_x(c, 2), n = arg_x(c, 3);
    if (off >= NVN_C24_BYTES) return;
    if (n > NVN_C24_BYTES - off) n = NVN_C24_BYTES - off;
    p_push_const *r = cmd_rec(cmd_of(c), OP_PUSH_CONST, offsetof(p_push_const, data) + n);
    r->stage = compute ? PUSH_STAGE_CS : (int32_t)(arg_x(c, 1) & 7);
    r->offset = (int32_t)off;
    r->size = (int32_t)n;
    r->pad_ = 0;
    memcpy(r->data, arg_p(c, 4), n);
}
NVN_API(nvnCommandBufferPushGraphicsConstants) { push_const(c, 0); }
NVN_API(nvnCommandBufferPushGraphicsConstantsDeferred) { push_const(c, 0); }
NVN_API(nvnCommandBufferPushComputeConstants) { push_const(c, 1); }
NVN_API(nvnCommandBufferPushComputeConstantsDeferred) { push_const(c, 1); }

// ---------- submit
// What the console reads at the submit call is read here, on the game thread: every handle must be a live recording,
// and deferred binds take the handles the game's arrays hold now (the game fills its tables for the next frame as soon
// as the submit returns). The result is written into the recording copy. Indirect draws without a count take a copy of
// their arguments too (p_draw_idx_ind.snap): the console's GPU reads them right after the submit, the replay later.
static uint64_t def_reads, def_changed, n_clones;
// What the submission being prepared holds (game thread, under the front end's submit lock): samples-passed counter
// reports, other reports and event signals, for MKW_SUBMIT_CATCHUP=report and its census (nvn_api_core.c).
uint32_t nvn_sub_sp_reports, nvn_sub_reports, nvn_sub_events, nvn_sub_waits;

// MKW_REPORT_AT_SUBMIT (default 1; "ab"): counter reports other than samples passed (timestamps) are written
// at the submit, on the game thread, and not again at the fence. Ours went in at the fence with the host time, about a
// frame late and with every report of a submission at nearly the same time; a game that times the GPU with them reads
// old or equal ones (hypothesis for the dark trees, 06/11/2026: the CPU picks another instance set for one frame).
// ts1: two thirds fewer dark trees (17 in the first 1,000 race frames, 43-58 without). =2 (a measurement): the reports
// of a burst 1 us apart, a GPU never over budget: 57 (ts2), so the game decides what it draws from these values.
// 0: written at the fence with the host time, as before.
int nvn_report_at_submit(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("MKW_REPORT_AT_SUBMIT");
        on = e && !strcmp(e, "2") ? 2 : rt_knob("REPORT_AT_SUBMIT", "1");
        rt_log("nvn: timestamp reports written %s (MKW_REPORT_AT_SUBMIT=%d)", on ? "at the submit" : "at the fence", on);
    }
    return on;
}
volatile uint32_t *nvn_sub_event_val[64];   // the first 64 events the submission signals

// MKW_EARLY_READ (core/memory/memory_early.c): what this submit's GPU work writes in CPU-visible memory, listed by the walk
// below and watched from the submit (nvnQueueSubmitCommands) with its fence. Under the submit lock.
NvnEarlyDst nvn_sub_dst[NVN_EARLY_MAX];
int nvn_sub_ndst;
static int early_watch;

// The storage buffers bound in this submission per stage and index (their nvn_sub_dst entry + 1; 0 none): a shader
// writes one at a draw or dispatch, so its waits are those before its last use (MKW_QORDER_PRE: a buffer bound before
// a wait and used after it is written after it).
static int ssbo_dst[8][16];
static uint8_t ssbo_set[128], nssbo_set;   // the stage * 16 + index set so far (the draws walk only those)

static int early_note(uint64_t a, uint64_t n, int kind) {   // its entry + 1, 0 none
    if (!a || !n || nvn_sub_ndst == NVN_EARLY_MAX || nvn_gpu_only(a)) return 0;
    nvn_sub_dst[nvn_sub_ndst++] = (NvnEarlyDst){a, n, kind, (int)nvn_sub_waits};
    return nvn_sub_ndst;
}

static void early_op(uint32_t op, const uint8_t *a) {
    switch (op) {
    case OP_REPORT_COUNTER: {
        const p_report_counter *r = (const p_report_counter *)a;
        if (r->type == NVN_COUNTER_TYPE_SAMPLES_PASSED || !nvn_report_at_submit()) early_note(r->addr, 16, 0);
        break;
    }
    case OP_COPY_B2B: early_note(((const p_copy_b2b *)a)->dst, ((const p_copy_b2b *)a)->size, 1); break;
    case OP_COPY_T2B: {   // src holds the destination buffer; 16 bytes a texel at most
        const p_copy_b2t *t = (const p_copy_b2t *)a;
        uint64_t n = (uint64_t)t->r.width * (uint64_t)t->r.height * (uint64_t)(t->r.depth > 0 ? t->r.depth : 1) * 16;
        early_note(t->src, n < (4u << 20) ? n : (4u << 20), 2);
        break;
    }
    case OP_CLEAR_BUF: early_note(((const p_clear_buf *)a)->addr, ((const p_clear_buf *)a)->size, 3); break;
    case OP_BIND_SSBO: {   // the shader may only read it: told apart by what the game touches
        const p_bind_buf *b = (const p_bind_buf *)a;
        int d = early_note(b->addr, b->size < (64u << 10) ? b->size : (64u << 10), 4);
        if ((unsigned)b->stage < 8 && (unsigned)b->index < 16) {
            int *k = &ssbo_dst[b->stage][b->index];
            if (!*k && d) ssbo_set[nssbo_set++] = (uint8_t)(b->stage * 16 + b->index);
            if (d || *k) *k = d ? d : -1;   // (-1: set before, now a buffer not watched)
        }
        break;
    }
    case OP_DRAW: case OP_DRAW_IDX: case OP_DRAW_IDX_IND: case OP_DRAW_MESH: case OP_DISPATCH: case OP_DISPATCH_IND:
        for (int i = 0; i < nssbo_set; i++) {
            int k = ssbo_dst[ssbo_set[i] / 16][ssbo_set[i] % 16];
            if (k > 0) nvn_sub_dst[k - 1].waits = (int)nvn_sub_waits;
        }
        break;
    case OP_UPDATE_UB: early_note(((const p_update_ub *)a)->dst, ((const p_update_ub *)a)->size, 5); break;
    default: break;
    }
}

// What the submit reads or notes of one record (submit_reads lists those with work here): 1 for a deferred bind or a
// snapped draw.
static int resolve_op(op_hdr h, const uint8_t *p) {
    int nd = 0;
    if (early_watch) early_op(h.op, p + 8);
    if (h.op == OP_REPORT_COUNTER) {
        const p_report_counter *r = (const p_report_counter *)(uintptr_t)(p + 8);
        if (r->type == NVN_COUNTER_TYPE_SAMPLES_PASSED) nvn_sub_sp_reports++;
        else {
            nvn_sub_reports++;
            if (nvn_report_at_submit() && !nvn_gpu_only(r->addr)) {   // {counter 0, timestamp}
                // =2: 1 us after the previous report, back to the real time after 8 ms without one (a new frame)
                static uint64_t fast, last;   // game thread, the front end's submit lock
                uint64_t now = rt_ticks();   // the game's clock (GetSystemTick, turbo included)
                fast = last && now - last < 8000000 / RT_TICK_NS ? fast + 1000 / RT_TICK_NS : now;
                last = now;
                uint64_t rec[2] = {0, nvn_report_at_submit() == 2 ? fast : now};
                memcpy((void *)(uintptr_t)r->addr, rec, sizeof rec);
                nvn_guest_written(r->addr, sizeof rec);
            }
        }
    } else if (h.op == OP_SIGNAL_EVENT) {
        if (nvn_sub_events < 64) nvn_sub_event_val[nvn_sub_events] = ((const p_signal_event *)(uintptr_t)(p + 8))->val;
        nvn_sub_events++;
    } else if (h.op == OP_WAIT_EVENT) {
        nvn_sub_waits++;
    } else if (h.op == OP_DRAW_IDX_IND) {   // the arguments, read when the console's GPU would
        p_draw_idx_ind *d = (p_draw_idx_ind *)(uintptr_t)(p + 8);
        if (!d->count && d->ind && !(d->ind & 3) && !nvn_gpu_only(d->ind)) {
            nd++;
            memcpy(d->snap, (const void *)(uintptr_t)d->ind, d->itype >= 0 ? 20 : 16);
            d->snapped = 1;
        }
    } else if (h.op == OP_BIND_TEX || h.op == OP_BIND_IMG || h.op == OP_BIND_SAMP) {
        p_bind_handles *b = (p_bind_handles *)(uintptr_t)(p + 8);
        if (b->src && b->n > 0 && b->n <= 32) {
            nd++;
            uint64_t cur[32];
            memcpy(cur, (const void *)(uintptr_t)b->src, 8 * (size_t)b->n);
            __atomic_fetch_add(&def_reads, 1, __ATOMIC_RELAXED);
            if (memcmp(cur, b->h, 8 * (size_t)b->n)) {
                if (__atomic_fetch_add(&def_changed, 1, __ATOMIC_RELAXED) < 6)
                    NVN_LOG("deferred bind read new handles at submit: stage %d slot %d, %#llx at record -> %#llx",
                            b->stage, b->first, (unsigned long long)b->h[0], (unsigned long long)cur[0]);
                memcpy(b->h, cur, 8 * (size_t)b->n);
            }
        }
    }
    return nd;
}

static int resolve_deferred(const uint8_t *p, int depth) {   // returns the deferred binds and snapped draws
    int nd = 0;
    for (;;) {
        op_hdr h;
        memcpy(&h, p, sizeof h);
        if (h.size < 8 || (h.size & 7) || h.op >= OP_COUNT_)
            rt_fatal("nvn: corrupt recording at %p while resolving deferred binds (op %u size %u)", (const void *)p,
                     h.op, h.size);
        if (h.op == OP_END) return nd;
        if (h.op == OP_JUMP) {
            memcpy(&p, p + 8, 8);
            continue;
        }
        if (h.op == OP_CALL) {
            uint64_t t;
            memcpy(&t, p + 8, 8);
            if (depth >= 16) rt_fatal("nvn: deferred bind resolution: call depth over 16");
            nd += resolve_deferred((const uint8_t *)(uintptr_t)t, depth + 1);
        } else nd += resolve_op(h, p);
        p += h.size;
    }
}

// MKW_SUBMIT_INDEX (default 1; 0: every record walked, as before; "ab"): only the records the copy's list names.
static int resolve_handle(uint64_t handle) {
    static int on = -1;
    if (on < 0) on = rt_knob("SUBMIT_INDEX", "1");
    const uint8_t *p = (const uint8_t *)(uintptr_t)handle;
    const copy_prefix *pf = (const copy_prefix *)(uintptr_t)handle - 1;
    if (!pf->indexed || !RT_KNOB_ON(on)) return resolve_deferred(p, 0);
    const uint32_t *at = copy_index(pf);
    int nd = 0;
    for (uint32_t i = 0; i < pf->nsub; i++) {
        op_hdr h;
        memcpy(&h, p + at[i], sizeof h);
        nd += resolve_op(h, p + at[i]);
    }
    return nd;
}

void nvn_submit_prepare(const uint64_t *handles, int n) {
    nvn_sub_sp_reports = nvn_sub_reports = nvn_sub_events = nvn_sub_waits = 0;
    nvn_sub_ndst = 0, early_watch = mem_early_on();
    memset(ssbo_dst, 0, sizeof ssbo_dst), nssbo_set = 0;
    uint64_t now = __atomic_add_fetch(&nsubmits, 1, __ATOMIC_RELAXED);
    copy_sweep_point(now);
    for (int i = 0; i < n; i++) copy_touch(handles[i], now, "QueueSubmitCommands");
    for (int i = 0; i < n; i++) resolve_handle(handles[i]);
}

// Asynchronous replay. A copy a queued submission still reads keeps that submission's deferred binds: when it holds
// deferred binds (or is not known to hold none), this submission gets a clone, resolved here and freed after its replay.
// The copies the prepared submit found released and replayed, freed once it is queued (nvn_submit_queued): a frame's are
// several MiB, and the replay waits for the submit. Under the front end's submit lock.
static free_batch sub_freed;
void nvn_submit_queued(void) { fb_drain(&sub_freed); }

void nvn_submit_prepare_async(const uint64_t *handles, uint64_t *out, int n) {
    nvn_sub_sp_reports = nvn_sub_reports = nvn_sub_events = nvn_sub_waits = 0;
    nvn_sub_ndst = 0, early_watch = mem_early_on();
    memset(ssbo_dst, 0, sizeof ssbo_dst), nssbo_set = 0;
    uint64_t now = __atomic_add_fetch(&nsubmits, 1, __ATOMIC_RELAXED);
    copy_sweep_point(now);
    uint64_t replayed = gfx_replayed_submits();
    int fast = copy_fast_on();
    for (int i = 0; i < n; i++) {
        live_shard_t *ls = &live_shards[live_shard_idx(handles[i])];
        if (!fast) cl_lock(0);
        mu_lock(&ls->lock, 0);
        if (ls->nzombies) zombie_sweep_shard(ls, replayed, fast ? &sub_freed : NULL);
        copy_prefix *pf = copy_find_shard(ls, handles[i]);
        if (!pf) {
            mu_unlock(&ls->lock, 0);
            if (!fast) cl_unlock(0);
            rt_fatal("nvn: QueueSubmitCommands: command handle %#llx is not a live recording (released or never recorded)",
                     (unsigned long long)handles[i]);
        }
        out[i] = handles[i];
        if (((pf->used_at > replayed && pf->used_at != now) || copy_held(pf)) && pf->deferred != 1) {
            size_t sz = copy_size(pf);
            copy_prefix *cl = plat_realloc_wait(NULL, sz);
            if (!cl) rt_fatal("nvn: out of memory (recording clone, %zu bytes)", sz);
            memcpy(cl, pf, sz);
            cl->magic = 0;   // not a live handle: the game never sees it
            cl->used_at = now, cl->held = 0;
            zombie_add_shard(ls, cl);
            out[i] = (uintptr_t)(cl + 1);
            __atomic_fetch_add(&n_clones, 1, __ATOMIC_RELAXED);
        } else {
            pf->used_at = now;
        }
        mu_unlock(&ls->lock, 0);
        if (!fast) cl_unlock(0);
    }
    for (int i = 0; i < n; i++) {
        int nd = resolve_handle(out[i]);
        if (out[i] == handles[i]) ((copy_prefix *)(uintptr_t)out[i] - 1)->deferred = nd ? 2 : 1;
    }
    if (now % 7200 == 0)
        rt_log("nvn: asynchronous replay at submit %llu: %llu recording clones so far, %u copies waiting for the replay",
               (unsigned long long)now, (unsigned long long)__atomic_load_n(&n_clones, __ATOMIC_RELAXED),
               __atomic_load_n(&nzombies, __ATOMIC_RELAXED));
}

uint64_t nvn_submit_count(void) { return __atomic_load_n(&nsubmits, __ATOMIC_RELAXED); }

// A recording made of n bytes of ops (no OP_BEGIN or OP_END among them) for the replay alone (nvn_qorder.c's
// streams): freed once the replay passed the newest submission. Not at it: a held submission's replay counts as the
// submission that filled it (vk_backend.c held submit_no), so with MKW_QORDER_PARTS two parts made in one submit,
// the first for an earlier held submission, carry the same number, and that earlier one's replay freed the second
// before its own replay read it (PS5 qp-ab-20261117-135512: "corrupt command record ... op 24 size 0" at the first B
// block). One submission later, the replay of whatever comes after them frees them.
uint64_t nvn_stream_handle_open(size_t n, uint8_t **ops) {
    copy_prefix *pf = plat_realloc_wait(NULL, sizeof *pf + n + 16);   // (several MiB with 3-4 players: issue 119)
    if (!pf) rt_fatal("nvn: out of memory (queue order stream, %zu bytes)", n);
    *pf = (copy_prefix){.bytes = n + 16, .deferred = 1};
    uint8_t *p = (uint8_t *)(pf + 1);
    put_hdr(p, OP_BEGIN, 8);
    put_hdr(p + 8 + n, OP_END, 8);
    *ops = p + 8;
    return (uintptr_t)p;
}

void nvn_stream_handle_close(uint64_t handle) {
    copy_prefix *pf = (copy_prefix *)(uintptr_t)handle - 1;
    int fast = copy_fast_on();
    live_shard_t *ls = &live_shards[live_shard_idx(handle)];
    if (!fast) cl_lock(0);
    mu_lock(&ls->lock, 0);
    pf->made_at = __atomic_load_n(&nsubmits, __ATOMIC_RELAXED);
    pf->used_at = pf->made_at + 1;
    zombie_add_shard(ls, pf);
    mu_unlock(&ls->lock, 0);
    if (!fast) cl_unlock(0);
}

// The bytes of a handle's copy, OP_BEGIN to OP_END, from its prefix without a lock (nvn_qorder.c MKW_QORDER_FAST): a
// recording's copy (flatten_recording), its clone (nvn_submit_prepare_async) and a stream handle all sit just past a
// copy_prefix whose bytes says so, and the caller submits the handle, so it is live.
uint64_t nvn_handle_span_bytes(uint64_t handle) { return ((const copy_prefix *)(uintptr_t)handle - 1)->bytes; }

uint64_t nvn_stream_kept_until(uint64_t handle) {   // (--probe-nvn)
    int fast = copy_fast_on();
    live_shard_t *ls = &live_shards[live_shard_idx(handle)];
    if (!fast) cl_lock(1);
    mu_lock(&ls->lock, 1);
    uint64_t v = ((const copy_prefix *)(uintptr_t)handle - 1)->used_at;
    mu_unlock(&ls->lock, 1);
    if (!fast) cl_unlock(1);
    return v;
}

const char *nvn_op_name(uint32_t op) {
    static const char *const names[] = {
        "END", "JUMP", "BEGIN", "CALL", "SIGNAL_EVENT", "REPORT_COUNTER", "COPY_B2B", "UPDATE_UB", "SET_RT",
        "CLEAR_COLOR", "CLEAR_DS", "VIEWPORTS", "SCISSOR", "DEPTH_RANGE", "BIND_PROGRAM", "BIND_STATE", "BIND_VATTR",
        "BIND_VSTREAM", "BIND_VBUF", "BIND_UBO", "BIND_SSBO", "BIND_TEX", "BIND_SAMP", "STENCIL", "POLY_OFFSET", "DRAW",
        "DRAW_IDX", "DISPATCH", "BARRIER", "SET_TEX_POOL", "SET_SAMP_POOL", "COPY_B2T", "COPY_STRIDE", "BLEND_COLOR",
        "COPY_T2B", "BIND_IMG", "COPY_T2T", "RESET_COUNTER", "CLEAR_TEX", "DEPTH_CLAMP", "RENDER_ENABLE",
        "RASTER_DISCARD", "RENDER_COND", "PRIM_RESTART", "DRAW_IDX_IND", "DISPATCH_IND", "CLEAR_BUF", "DRAW_MESH", "ALPHA_REF",
        "WAIT_EVENT", "QUEUE", "PUSH_CONST",
    };
    _Static_assert(sizeof names / sizeof *names == OP_COUNT_, "one name per op");
    return op < OP_COUNT_ ? names[op] : "?";
}
