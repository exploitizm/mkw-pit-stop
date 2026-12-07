#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_hmap.h"
#include "nvn_tex.h"
#include "tex.h"
#include "vk.h"
#include "vk_exec.h"
#include "vk_tex_internal.h"
#include "platform/platform.h"

// ---------------------------------------------------------------- descriptor slots
static void pf_enqueue(const tex_t *t);   // MKW_TEX_PREFETCH (below; caller holds tex_lock)
void vk_texture_register(int id, const tex_t *t, const view_t *v) {
    if (id < 0 || id >= (1 << 20)) rt_fatal("vk: texture slot %d out of range", id);
    lock();
    int top0 = tslots.top, made = 0;
    TexSlot *s = slot_page_make(&tslots, id, sizeof *s, &made);
    if (!s)
        rt_fatal("vk: out of memory for texture slots: slot %d needs a page of %zu KiB (%u pages, %.1f MiB, so far)", id,
                 sizeof *s * SLOT_PAGE >> 10, tslots.npages, tslots.npages * (double)(sizeof *s * SLOT_PAGE) / 1048576.0);
    // Each power of two the highest id passes from 2^16 on: the one contiguous block the doubling table it replaced
    // would have asked for here (the PS5's direct-memory heap failed it at 48 or 96 MiB)
    if (made && id >= 65536 && 32 - __builtin_clz((uint32_t)id) > 32 - __builtin_clz((uint32_t)top0 | 1u)) {
        uint32_t n = 1024;
        while (n <= (uint32_t)id) n *= 2;
        rt_log("vk: texture slots: id %d registered; %u pages of %u (%.1f MiB) in use; one array would be %u slots, "
               "%.1f MiB in one piece", id, tslots.npages, SLOT_PAGE,
               tslots.npages * (double)(sizeof *s * SLOT_PAGE) / 1048576.0, n, n * (double)sizeof *s / 1048576.0);
    }
    if (!sinfo) {
        uint64_t *p = calloc(1 << 20, sizeof *p);
        if (!p) rt_fatal("vk: out of memory for texture slot tokens");
        __atomic_store_n(&sinfo, p, __ATOMIC_RELEASE);
        uint64_t *c = calloc(1 << 20, sizeof *c);
        if (!c) rt_fatal("vk: out of memory for texture slot checks");
        __atomic_store_n(&schk, c, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&schk[id], 0, __ATOMIC_RELEASE);
    s->t = *t;
    s->used = 1;
    s->ce = NULL;
    slots_gen++;
    if (!++reg_serial) reg_serial = 1;
    __atomic_store_n(&sinfo[id], (uint64_t)reg_serial << 16 | agen_idx((uintptr_t)t->mem), __ATOMIC_RELEASE);
    s->has_view = v != NULL;
    if (v) s->v = *v;
    else memset(&s->v, 0, sizeof s->v);
    pf_enqueue(t);
    unlock();
}

// The entry slot s resolves to, and the view and has_view a caller gets with it (the slot's, with the descriptor's
// swizzle when the entry is another descriptor at the same storage). NULL when the slot names no texture.
static Tex *slot_resolve(TexSlot *s, view_t *view, int *has_view) {
    *view = s->v;
    *has_view = s->has_view;
    TexKey k;
    make_key(&s->t, &k);
    Tex *e = nvn_hm_get(&by_key, &k);
    if (!e || e->released) {   // MNG hle_nvn.c: a finalized slot follows the live texture at its storage
        // Prefer the live entry that differs from the slot descriptor only in its swizzle: transient render targets
        // share storage, and the newest one at the address is usually another size. The map screen samples its
        // 2250x1080 map target through an (R,G,B,1) descriptor and followed a 960x60 target at the same address.
        Tex *own = e, *any = NULL;
        e = NULL;
        for (Tex *p = nvn_hm_get(&by_addr, &k.addr); p; p = p->next_at) {
            if (p->released) continue;
            if (!any) any = p;
            if (same_but_swizzle(&p->key, &k)) { e = p; break; }
        }
        if (!e) e = any ? any : own;
    }
    if (!e) e = s->t.mem ? entry_of(&s->t) : NULL;
    // A followed texture is another descriptor at the same storage: its image holds the content, but sampling takes the
    // slot descriptor's swizzle. The UI renders text into RGBA8 and samples it through a (A,A,A,A) descriptor; with the
    // render target's RGBA swizzle the text blur saw R = 1 everywhere and drew solid boxes behind tips and labels.
    if (e && !(s->has_view && s->v.set_swizzle)) {
        const nvn_texdesc *d = &s->t.d;
        uint8_t sw[4] = {(uint8_t)d->swizzle_r, (uint8_t)d->swizzle_g, (uint8_t)d->swizzle_b, (uint8_t)d->swizzle_a};
        if (!(sw[0] | sw[1] | sw[2] | sw[3]))   // descriptors built without nvnTextureBuilderSetDefaults
            sw[0] = NVN_TEXTURE_SWIZZLE_R, sw[1] = NVN_TEXTURE_SWIZZLE_G, sw[2] = NVN_TEXTURE_SWIZZLE_B,
            sw[3] = NVN_TEXTURE_SWIZZLE_A;
        if (memcmp(sw, e->pub.swz, 4)) {
            if (!s->has_view) memset(view, 0, sizeof *view);
            memcpy(view->swz, sw, 4);
            view->set_swizzle = 1;
            *has_view = 1;
        }
    }
    // ...and the slot descriptor's sRGB-ness: the cup movies are converted into an RGBA8 target and composited through
    // an RGBA8_SRGB descriptor of that storage, whose sampling decodes to linear; through the target's UNORM format the
    // movie came out with the sRGB curve applied twice (grey, live23 01/11/2026). Only the twin, which the image lists.
    if (e && !(*has_view && view->set_format)) {
        TexVkFormat f;
        if (tex_vk_format(s->t.d.format, &f) && f.vk != e->pub.format && f.vk == vk_srgb_twin(e->pub.format)) {
            if (!*has_view) memset(view, 0, sizeof *view);
            view->format = (uint16_t)s->t.d.format;
            view->set_format = 1;
            *has_view = 1;
        }
    }
    return e;
}

void vk_texture_lock(void) {
    lock();
    if (rt_trace & RT_TRACE_PERF) tl_site((uint64_t)(uintptr_t)__builtin_return_address(0));
}
void vk_texture_unlock(void) { unlock(); }
// A long holder's pause (vk_exec_par.c precheck, MKW_PRECHECK_YIELD_TIME): the lock goes to a waiter, if there is one,
// before this thread takes it again. A plain unlock and lock keeps it: a sleeping waiter wakes in ~15-20 us (PS5,
// 20/11/2026) and the lock is not fair, so the holder takes it back first. Here the holder waits up to 200 us for the
// count of waiters to drop (a waiter leaves the count once it holds the lock), then queues for it like any thread.
// Returns 1 when a waiter took it meanwhile. The caller holds the lock once (it is recursive).
int vk_texture_yield(void) {
    int w = __atomic_load_n(&tex_waiters, __ATOMIC_ACQUIRE);
    unlock();
    int handed = 0;
    if (w > 0) {
        uint64_t t0 = plat_now_ns();
        do {
            for (int i = 0; i < 16; i++) plat_pause();
            if (__atomic_load_n(&tex_waiters, __ATOMIC_ACQUIRE) < w) { handed = 1; break; }
        } while (plat_now_ns() - t0 < 200000ull);
    }
    vk_texture_lock();
    return handed;
}
uint32_t vk_texture_slots_gen(void) { return slots_gen; }

uint64_t vk_texture_slot_token(int id) {
    const uint64_t *si = __atomic_load_n(&sinfo, __ATOMIC_ACQUIRE);
    if (!si || id < 0 || id >= (1 << 20)) return 0;
    uint64_t v = __atomic_load_n(&si[id], __ATOMIC_ACQUIRE);
    return v ? (v >> 16) << 32 | __atomic_load_n(&agen[v & 0xffff], __ATOMIC_ACQUIRE) : 0;
}
uint32_t vk_sampler_gen(void) { return __atomic_load_n(&samp_gen, __ATOMIC_RELAXED); }

const VkTexImage *vk_texture_by_id(int id, view_t *view, int *has_view) {
    lock();
    const VkTexImage *r = vk_texture_by_id_locked(id, view, has_view);
    unlock();
    return r;
}

// The NVN format and address the game registered in slot id (the dump compares them with the image the slot resolves
// to: a slot may resolve to an image another texture at that address made, in its own format). 0 if not registered.
uint32_t vk_texture_slot_format(int id, uint64_t *addr) {
    lock();
    const TexSlot *s = tslot_used(id);
    uint32_t f = s ? s->t.d.format : 0;
    if (addr) *addr = f ? (uint64_t)(uintptr_t)s->t.mem : 0;
    unlock();
    return f;
}

// A sampled slot that resolves to no image (the draw binds a zero stand-in): the first 32 slot ids, with why. run106's
// final composite read four such slots and came out black.
static void unresolved_note(int id, const TexSlot *s) {
    static int seen[32], n;
    for (int i = 0; i < n; i++) if (seen[i] == id) return;
    if (n == 32) return;
    seen[n++] = id;
    if (!s) { rt_log("vk: texture slot %d sampled but never registered: zero stand-in", id); return; }
    const nvn_texdesc *d = &s->t.d;
    rt_log("vk: texture slot %d (addr %#llx fmt %#x target %d %ux%ux%u levels %d flags %#x) has no image: zero stand-in",
           id, (unsigned long long)(uintptr_t)s->t.mem, d->format, d->target, d->width, d->height, d->depth, d->levels, d->flags);
}

// MKW_REG_LATE=1 (a measurement, with MKW_REG_QUEUED off): the replay resolving a slot that the game registered again
// after the submission being recorded was made. Registrations apply at once on the game's thread while the replay
// records a few submits behind: such a lookup gets what the game put there for a later frame (vk_backend.c reg_queued;
// Hookshot's "MKW shadows in bands for a frame"; candados-lectura, the kart's shadow). One line a frame with the count
// and the first slots.
uint32_t vk_tex_reg_limit;   // replay thread: the last registration made before the submission being recorded; 0 none

uint32_t vk_texture_reg_serial(void) { return __atomic_load_n(&reg_serial, __ATOMIC_RELAXED); }

static void late_note(int id, const TexSlot *s) {
    static struct { uint64_t frame; uint32_t n; int k; char first[160]; } L;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (f != L.frame) {
        if (L.n) rt_log("tex: f%llu %u slot lookups saw a registration made after their submission:%s",
                        (unsigned long long)L.frame, L.n, L.first);
        L.frame = f, L.n = 0, L.k = 0, L.first[0] = 0;
    }
    if (++L.n <= 4 && L.k < (int)sizeof L.first - 40)
        L.k += snprintf(L.first + L.k, sizeof L.first - (size_t)L.k, " %d=%ux%ux%u/%#x", id, s->t.d.width, s->t.d.height,
                        s->t.d.depth, s->t.d.format);
}

static const VkTexImage *by_id(int id, view_t *view, int *has_view, int sampled);

// Per-frame budget for creating/decoding new mirrored ASTC textures (MKW_ASTC_FRAME_TEXELS, millions of L0 texels;
// default 0 unlimited, 8 in PS5 profile). Large textures (>256 or multi-layer) share ASTC_BUD_MAX_COUNT + texel cap;
// small <=256x256 single-layer ASTC textures get their own ASTC_BUD_SMALL_MAX cap so post-purge/zone-entry bursts of
// 245-707 small textures do not stall precheck_make for 20-62 ms + 217-unit unpack storms (ko-sw21 f41265/f81814).
// Protected by tex_lock (held by both precheck_make and by_id).
#define ASTC_BUD_MAX_COUNT 16u
#define ASTC_BUD_SMALL_MAX 32u
static int64_t astc_bud_max_tx = -1;
static uint64_t astc_bud_frame, astc_bud_tx;
static uint32_t astc_bud_cnt, astc_bud_scnt, astc_bud_def, astc_bud_byid_def;
static uint32_t astc_bud_lod_n;   // MKW_ASTC_LOD_FIRST: low-detail textures made this frame, their texels
static uint64_t astc_bud_lod_tx;
#define ASTC_BUD_LOD_MAX 128u
static volatile uint64_t astc_bud_byid_total, astc_bud_byid_frames;

// Total by_id() lookups (and distinct frames) that bound the zero stand-in due to MKW_ASTC_FRAME_TEXELS.
void vk_tex_astc_deferred(uint64_t *lookups, uint64_t *frames) {
    if (lookups) *lookups = __atomic_load_n(&astc_bud_byid_total, __ATOMIC_RELAXED);
    if (frames) *frames = __atomic_load_n(&astc_bud_byid_frames, __ATOMIC_RELAXED);
}

static uint64_t astc_budget_limit(void) {
    if (astc_bud_max_tx < 0) {
        const char *e = cfg_get("MKW_ASTC_FRAME_TEXELS");
        long m = e && *e ? atol(e) : 0;
        astc_bud_max_tx = m > 0 ? (int64_t)m * 1000000ll : 0;
        if (astc_bud_max_tx > 0)
            rt_log("vk: ASTC frame decode budget %lld M texels / %u large + %u small per frame (MKW_ASTC_FRAME_TEXELS)",
                   (long long)(astc_bud_max_tx / 1000000ll), ASTC_BUD_MAX_COUNT, ASTC_BUD_SMALL_MAX);
    }
    return (uint64_t)astc_bud_max_tx;
}

static void astc_budget_sync_frame(void) {
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (f != astc_bud_frame) {
        if ((rt_trace & RT_TRACE_PERF) && astc_bud_def) {
            static uint32_t logged;
            if (logged++ < 64)
                rt_log("perf: astc_budget frame %llu: made %u large (%.1f M texels) + %u small, deferred %u lookups",
                       (unsigned long long)astc_bud_frame, astc_bud_cnt, astc_bud_tx / 1e6, astc_bud_scnt, astc_bud_def);
        }
        astc_bud_frame = f;
        astc_bud_tx = 0;
        astc_bud_cnt = 0;
        astc_bud_scnt = 0;
        astc_bud_def = 0;
        astc_bud_byid_def = 0;
        astc_bud_lod_n = 0;
        astc_bud_lod_tx = 0;
    }
}

// L0 texels counted against the ASTC per-frame budget, or 0 if this texture is never throttled (non-ASTC, native ASTC,
// render target / GPU-owned / sparse). Sets *is_small=1 for <=256x256 single-layer ASTC textures (own count cap).
static uint64_t astc_budget_texels(const tex_t *t, int *is_small) {
    *is_small = 0;
    if (!astc_budget_limit() || !t || !t->mem) return 0;
    const nvn_texdesc *d = &t->d;
    if (d->target == NVN_TEXTURE_TARGET_BUFFER || (d->flags & NVN_TEXTURE_FLAGS_SPARSE) || d->samples > 1 ||
        nvn_tex_is_linear(d) || !t->L.size || nvn_gpu_only((uintptr_t)t->mem) || !tex_mirrored(t))
        return 0;
    TexVkFormat fi;
    if (!tex_vk_format(d->format, &fi) || !fi.astc_bw) return 0;
    uint32_t layers = d->target == NVN_TEXTURE_TARGET_CUBEMAP ? 6u : (d->depth > 1 ? d->depth : 1u);
    if (d->width <= 256 && d->height <= 256 && layers <= 1) *is_small = 1;
    uint64_t tx = (uint64_t)d->width * (uint64_t)d->height * (uint64_t)layers;
    return tx ? tx : 1;
}

// MKW_ASTC_BUD_SEEN (default 1; 0 as before, "ab"): a texture whose entry was destroyed in the last 30 s (evicted,
// trimmed, compacted, released) is made at once, outside the budget. It was on screen a moment ago, and deferring it
// drew the zero stand-in where it had been: the black and white scenery flashes the user saw in ko-watch1
// (03/12/2026), where the budget deferred 358k lookups in 3,699 frames and the governor's evictions came back 12,291
// times within 1 s. The budget keeps pacing what nobody has seen yet (zone entries, a new course's first frames).
static int astc_budget_seen_exempt(const TexKey *k) {
    static int on = -1;
    if (on < 0) on = rt_knob("ASTC_BUD_SEEN", "1");
    return RT_KNOB_ON(on) && tex_churn_recent(k, 30000);
}

static int astc_budget_try(uint64_t tx, int is_small, uint32_t *cnt, uint32_t *scnt, uint64_t *used);

// MKW_ASTC_LOD_FIRST (default 0, test; "ab"): a texture over the frame's budget is made without its two largest levels
// (VkTexImage.drop, as MKW_TEX_MAX does) instead of drawing the zero stand-in, and made full on a later frame with
// budget left (astc_lod_refine). ko-defer1 (03/12/2026, two Knockout rallies): the budget drew 57,675 texture-frames
// blank in 17,255 runs of ~3 frames; 82 % of them textures never made before, 99.8 % with three or more levels, ~1 M
// texels each, so two levels lower is 1/16 the decode: 3.7 G texel-frames instead of 59.5 G. The user saw white and
// black scenery flashes with the budget on (ko-watch1) and none with it off (ko-nobud1). These textures have their own
// cap, the same texel limit and ASTC_BUD_LOD_MAX a frame, past which the stand-in is drawn as before. Size queries and
// texelFetch of a level left out read a smaller image for those frames; the stand-in they read without this is 1x1
// (vk_exec_view.c). Returns the levels to leave out, 0 to defer.
static int astc_lod_on(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("ASTC_LOD_FIRST", "0");
    return RT_KNOB_ON(on);
}
static int astc_lod_try(const tex_t *t, uint64_t tx) {
    uint32_t lv = t->d.levels;
    if (!astc_lod_on() || lv < 2) return 0;
    int drop = lv - 1 < 2 ? (int)lv - 1 : 2;
    uint64_t dtx = tx >> (2 * drop), lim = astc_budget_limit();
    if (astc_bud_lod_n >= ASTC_BUD_LOD_MAX || astc_bud_lod_tx + dtx > lim) return 0;
    astc_bud_lod_n++, astc_bud_lod_tx += dtx;
    return drop;
}

// A low-detail entry made full: at its slot's first check of a submission (the replay's precheck, before the chunks
// record), when the frame's budget has room for the full image. The entry goes as an eviction does (its image waits
// for the submission if this one looked it up already, destroy_idle) and the slot resolves again, making the full one.
// One the GPU wrote meanwhile stays: its storage is not its content. Returns 1 when e went.
static int astc_lod_refine(Tex *e) {
    if (e->pub.gpu_owned) {
        e->lod_pending = 0;
        tex_churn_lod(2);
        return 0;
    }
    if (e->pin || e->alias_src || e->released) return 0;
    int small = 0;
    uint64_t tx = astc_budget_texels(&e->t, &small);
    astc_budget_sync_frame();
    if (tx && !astc_budget_try(tx, small, &astc_bud_cnt, &astc_bud_scnt, &astc_bud_tx)) return 0;
    int prev = tex_churn_cause;
    tex_churn_cause = VK_TC_LOD;
    destroy_idle(e);
    tex_churn_cause = prev;
    tex_churn_lod(1);
    return 1;
}

static int astc_budget_try(uint64_t tx, int is_small, uint32_t *cnt, uint32_t *scnt, uint64_t *used) {
    uint64_t lim = astc_budget_limit();
    if (!lim || !tx) return 1;
    if (is_small) {
        if (*scnt < ASTC_BUD_SMALL_MAX) {
            (*scnt)++;
            return 1;
        }
        return 0;
    }
    // Always allow at least 1 large ASTC texture per frame so a single huge array (> lim) never starves.
    if (*cnt == 0 || (*cnt < ASTC_BUD_MAX_COUNT && *used + tx <= lim)) {
        (*cnt)++;
        *used += tx;
        return 1;
    }
    return 0;
}

// MKW_TRACE=perf: slots resolved again under tex_lock, and of them those that made a new entry (entry_of), read and
// reset by vk_texture_resolve_stats (vk_exec_par.c precheck's slow-pass line)
static uint64_t rs_n, rs_ns, rs_new, rs_new_ns;
void vk_texture_resolve_stats(uint64_t *n, uint64_t *ns, uint64_t *made, uint64_t *made_ns) {
    *n = rs_n, *ns = rs_ns, *made = rs_new, *made_ns = rs_new_ns;
    rs_n = rs_ns = rs_new = rs_new_ns = 0;
}

const VkTexImage *vk_texture_by_id_locked(int id, view_t *view, int *has_view) { return by_id(id, view, has_view, 1); }
const VkTexImage *vk_texture_storage_by_id_locked(int id, view_t *view, int *has_view) {
    return by_id(id, view, has_view, 0);
}

static const VkTexImage *by_id(int id, view_t *view, int *has_view, int sampled) {
    TexSlot *s = tslot_used(id);
    if (!s) { unresolved_note(id, NULL); return NULL; }
    if (vk_tex_reg_limit && (int32_t)((uint32_t)(sinfo[id] >> 16) - vk_tex_reg_limit) > 0) late_note(id, s);
    uint32_t g = agen[sinfo[id] & 0xffff];
    int full = 0;   // a low-detail entry just went (astc_lod_refine): its full image is charged to the budget already
again:
    if (!s->ce || s->cgen != g) {   // resolved again: an entry at its address was created, dropped or released, or the
        if (sampled && !full && astc_budget_limit()) {
            int bsmall = 0;
            uint64_t btx = astc_budget_texels(&s->t, &bsmall);
            if (btx) {
                TexKey bk;
                make_key(&s->t, &bk);
                if (!nvn_hm_get(&by_key, &bk) && !nvn_hm_get(&by_addr, &bk.addr) && !astc_budget_seen_exempt(&bk)) {
                    astc_budget_sync_frame();
                    if (!astc_budget_try(btx, bsmall, &astc_bud_cnt, &astc_bud_scnt, &astc_bud_tx) &&
                        !(tex_lod_drop = astc_lod_try(&s->t, btx))) {
                        astc_bud_def++;
                        __atomic_add_fetch(&astc_bud_byid_total, 1, __ATOMIC_RELAXED);
                        if (!astc_bud_byid_def++) __atomic_add_fetch(&astc_bud_byid_frames, 1, __ATOMIC_RELAXED);
                        tex_churn_deferred(&bk, &s->t.d, btx, bsmall ? VK_TD_SMALL : astc_bud_cnt >= ASTC_BUD_MAX_COUNT
                                           ? VK_TD_LARGE : VK_TD_TEXELS, astc_bud_frame);
                        if (view) *view = s->v;
                        if (has_view) *has_view = s->has_view;
                        return NULL;   // zero stand-in this frame; precheck_make/by_id creates it on a following frame
                    }
                }
            }
        }
        view_t v;                   // slot registered (s->ce cleared); an empty result is not kept: image creation may
        int hv;                     // succeed later
        uint64_t r0 = (rt_trace & RT_TRACE_PERF) ? kern_now_ns() : 0, nb = r0 ? n_entries_made : 0;
        s->ce = slot_resolve(s, &v, &hv);   // entry_of may create an entry and bump g: g read before it
        if (tex_lod_drop) {
            if (s->ce && s->ce->lod_pending) tex_churn_lod(0);
            tex_lod_drop = 0;
        }
        if (r0) {
            uint64_t d = kern_now_ns() - r0;
            rs_n++, rs_ns += d;
            if (n_entries_made != nb) rs_new += n_entries_made - nb, rs_new_ns += d;
        }
        s->cview = v, s->chas_view = (uint8_t)hv;
        s->cgen = g;
        s->cepoch = 0;
    }
    Tex *e = s->ce;
    if (e && e->lod_pending && sampled && !full && s->cepoch != submit_epoch && astc_lod_refine(e)) {
        s->ce = NULL;
        g = agen[sinfo[id] & 0xffff];
        full = 1;
        goto again;
    }
    if (e) {   // seen before the check below, which may upload: staging that runs short trims what looks idle
        if (e->sparse && e->seen != submit_epoch) vk_sparse_touch(e->pub.image);
        e->seen = submit_epoch;
    }
    // Bindings of one submit share one check, answered from the submit's write-watch snapshot (guest writes during a
    // replay race the GPU read on hardware too). After one check an entry is either uploaded or never uploads (not
    // mirrored, GPU-owned or no CPU layout), so a slot that checked its entry in this submit has nothing left to do.
    if (e && s->cepoch != submit_epoch) {
        if (!e->uploaded || e->checked != submit_epoch) {
            make_fresh_snap(e);
            e->checked = submit_epoch;
        }
        s->cepoch = submit_epoch;
        __atomic_store_n(&schk[id], (uint64_t)submit_epoch << 32 | s->cgen, __ATOMIC_RELEASE);
    }
    if (view) *view = has_view ? s->cview : s->v;
    if (has_view) *has_view = view ? s->chas_view : s->has_view;
    // Never written (first upload deferred): a sampled binding reads the zero stand-in, not recycled memory. A storage
    // binding takes the image: what a shader writes there would go into the stand-in and be lost.
    if (e && sampled && tex_unready(e)) {
        static volatile int32_t n_unready;
        log_limited(&n_unready, "texture %#llx (%ux%u fmt %#x): first upload deferred for want of staging; zero "
                    "stand-in until it is made", (unsigned long long)e->pub.addr, e->t.d.width, e->t.d.height,
                    e->t.d.format);
        return NULL;
    }
    if (!e) unresolved_note(id, s);
    else if (vk_guard_on()) {
        vk_guard_note(&e->use);
        if (vk_guard_test() == GUARD_TEST_FREE) vk_guard_test_free(e->use);
    }
    return e ? &e->pub : NULL;
}

// Whether slot id had its freshness check in submit epoch ep (vk_texture_epoch) on an entry still current, so that
// vk_texture_by_id_locked would only repeat it: the chunks of MKW_REPLAY_PAR skip the texture lock for the first binding
// of a slot another chunk already checked (each thread's descriptor memo is its own). Unlocked; a registration since
// clears it, and an entry created, dropped or released at the slot's address moves its agen.
int vk_texture_checked(int id, uint32_t ep) {
    uint64_t *c = __atomic_load_n(&schk, __ATOMIC_ACQUIRE);
    if (!c || id < 0 || id >= (1 << 20)) return 0;
    uint64_t v = __atomic_load_n(&c[id], __ATOMIC_ACQUIRE);
    if (!v || (uint32_t)(v >> 32) != ep) return 0;
    uint64_t si = __atomic_load_n(&sinfo[id], __ATOMIC_ACQUIRE);
    return (uint32_t)v == __atomic_load_n(&agen[si & 0xffff], __ATOMIC_ACQUIRE);
}

// MKW_PRECHECK_PAR (vk_exec_par.c precheck): the clean checks of a submission's slots in parallel. The slots whose entry
// by_id would take as it is (resolved, same agen, not registered late) and check with make_fresh_snap's clean path
// (uploaded, mirrored, not GPU-owned, nothing pending, MKW_SNAP_SCOPED) have their write-watch peek on the ASTC pool
// and the caller (vk_mem_changed_peek, read-only); those that peeked clean are then marked checked here as by_id would
// (seen, wgen, checked, cepoch, schk). Every other slot, and a peek that saw a write or would re-arm the watch, is left
// to the caller's serial vk_texture_by_id_locked. The caller holds tex_lock throughout: nothing else changes the
// entries meanwhile. Rsplit bench (28/11/2026): the precheck was 1.5 ms of a normal frame's replay and 4-6.7 ms in the
// frames over 20 ms, done on the replay thread while the chunk threads waited for the walk.
typedef struct { TexSlot *s; Tex *e; int id; uint32_t prev, now; int res, pending; } PeekItem;
static PeekItem *pk_items;
static uint32_t pk_cap;

static void peek_range(void *arg, uint32_t i0, uint32_t i1) {
    PeekItem *it = arg;
    for (uint32_t i = i0; i < i1; i++) {
        if (it[i].pending) {   // MKW_ARM_DEFER: pages not armed yet; the check is the bytes against the upload's hash
            const Tex *e = it[i].e;
            it[i].res = vk_texpre_hash(e->t.mem, e->t.L.size) == e->rhash ? 0 : 1, it[i].now = e->wgen;
            continue;
        }
        it[i].res = vk_mem_changed_peek(it[i].e->pub.addr, it[i].e->t.L.size, it[i].prev, &it[i].now);
    }
}

typedef struct { uint64_t lo, hi; } RearmSpan;
static RearmSpan *rm_spans;
static uint32_t rm_cap;

static int rearm_span_cmp(const void *a, const void *b) {
    const RearmSpan *x = a, *y = b;
    if (x->lo != y->lo) return x->lo < y->lo ? -1 : 1;
    return x->hi < y->hi ? -1 : x->hi > y->hi ? 1 : 0;
}

int vk_texture_precheck_par(const uint32_t *ids, int n, uint32_t ep, int rearm_unlock, uint64_t *rearm_ns) {
    if (rearm_ns) *rearm_ns = 0;
    if ((!rearm_unlock && n < 64) || n <= 0 || !tex_snap_scoped() || vk_tex_reg_limit) return 0;
    if ((uint32_t)n > pk_cap) {
        uint32_t c = pk_cap ? pk_cap : 4096;
        while (c < (uint32_t)n) c *= 2;
        PeekItem *p = realloc(pk_items, sizeof *p * c);
        if (!p) return 0;
        pk_items = p, pk_cap = c;
    }
    uint32_t m = 0;
    for (int i = 0; i < n; i++) {
        int id = (int)ids[i];
        TexSlot *s = tslot_used(id);
        if (!s) continue;
        Tex *e = s->ce;
        if (!e || s->cgen != agen[sinfo[id] & 0xffff] || s->cepoch == ep || e->checked == ep || !e->uploaded ||
            !e->pub.mirrored || e->pub.gpu_owned || e->up_pending || e->lod_pending)
            continue;   // (a low-detail entry: by_id's check makes it full when the budget has room)
        // MKW_ARM_DEFER's waiting entries: their hash check in parallel too (the serial make_fresh_snap did it one by
        // one); a written one is left to the serial check, which uploads it again
        int pending = e->arm_pending && e->rhash_nup == e->n_up && e->n_up && e->t.mem;
        if (e->arm_pending && !pending) continue;
        pk_items[m++] = (PeekItem){.s = s, .e = e, .id = id, .prev = e->wgen, .pending = pending};
    }
    if (!m) return 0;
    if (m >= 64) {
        if (!astc_mt_for(peek_range, pk_items, m, 64)) {
            if (!rearm_unlock) return 0;
            peek_range(pk_items, 0, m);
        }
    } else if (rearm_unlock) {
        peek_range(pk_items, 0, m);
    } else {
        return 0;
    }
    int done = 0;
    uint32_t nr = 0;
    for (uint32_t i = 0; i < m; i++) {
        PeekItem *it = &pk_items[i];
        Tex *e = it->e;
        if (it->res == -2 && rearm_unlock && !it->pending && e->t.L.size) {
            if (nr == rm_cap) {
                uint32_t c = rm_cap ? rm_cap * 2 : 256;
                RearmSpan *p = realloc(rm_spans, sizeof *p * c);
                if (p) rm_spans = p, rm_cap = c;
            }
            if (nr < rm_cap) rm_spans[nr++] = (RearmSpan){e->pub.addr, e->pub.addr + e->t.L.size};
            continue;
        }
        if (it->res != 0 || it->s->cepoch == ep) continue;
        if (e->checked != ep) {   // (two slots of one entry: the first marks it)
            if (e->sparse && e->seen != ep) vk_sparse_touch(e->pub.image);
            e->seen = ep, e->wgen = it->now, e->last_ch = 0, e->checked = ep;
            n_checks++;
        } else {
            e->seen = ep;
        }
        it->s->cepoch = ep;
        __atomic_store_n(&schk[it->id], (uint64_t)ep << 32 | it->s->cgen, __ATOMIC_RELEASE);
        done++;
    }
    // MKW_PRECHECK_REARM_UNLOCK (default 0, on in the PS5 profile, cfg.c; "ab"): query and re-arm the dirty spans (res == -2) outside tex_lock so
    // chunk workers and game threads never wait on tex_lock behind 1-8 MiB sceKernelMprotect calls. Only copied
    // (lo, hi) guest address spans are touched while unlocked; no Tex* pointer is dereferenced. Only spans that this
    // exact submit's serial make_fresh_snap is about to query microseconds later are armed (zero speculative arming).
    if (nr > 0) {
        if (nr > 1) {
            qsort(rm_spans, nr, sizeof *rm_spans, rearm_span_cmp);
            uint32_t out = 0;
            for (uint32_t i = 1; i < nr; i++) {
                if (rm_spans[i].lo <= rm_spans[out].hi) {
                    if (rm_spans[i].hi > rm_spans[out].hi) rm_spans[out].hi = rm_spans[i].hi;
                } else {
                    rm_spans[++out] = rm_spans[i];
                }
            }
            nr = out + 1;
        }
        uint64_t rt0 = plat_now_ns();
        unlock();
        for (uint32_t i = 0; i < nr; i++) {
            uint32_t dummy = 0;
            vk_mem_changed_scoped(rm_spans[i].lo, rm_spans[i].hi - rm_spans[i].lo, 0, &dummy);
        }
        lock();
        if (rearm_ns) *rearm_ns = plat_now_ns() - rt0;
    }
    return done;
}

// MKW_PRECHECK_MAKE (default 0; "ab"; vk_exec_par.c precheck): the new textures the serial checks of slots ids[0..n)
// would make one after another under tex_lock (entry_of: the image, its ASTC alpha check; make_fresh_snap: the first
// upload) are made and uploaded on the decode pool in parallel, tex_lock let go meanwhile, then put in the cache as
// entry_of would put them. With MKW_ARM_DEFER and MKW_ALPHA_CACHE on, the replay's slow precheck passes were still
// 9-24 ms of new textures (~80 us to make, ~90 us to upload each, 68-138 a pass), and the chunk threads and the game's
// threads waited 20-57 ms a frame on tex_lock behind them (acache1-1..3, 01/12/2026). Only textures nothing at their
// address names yet, that the CPU's storage fills (tex_mirrored, not linear, sparse or a buffer, up to MAKE_MAX), on a
// thread marked tex_pf_thread: create_tex gives up there when out of memory and upload stages on its own (from
// upstream b2aa929c's prefetch, #899, MIT). Their upload goes into the open upload batch, sent ahead of the replay's
// next part, as the serial one's does. Something put at the address meanwhile wins (the made one is dropped). Each
// made entry is marked checked in epoch ep: its upload read the storage in this submission. tex_lock held on entry and
// return. Returns the entries put in the cache; *ns the time without tex_lock.
_Thread_local int tex_pf_thread, tex_pf_failed;
#define MAKE_MAX (32ull << 20)
#define MAKE_MIN 4   // fewer: the pool's wake-up costs more than it saves
// mvh: MKW_TEX_MOVE's candidates' hashes for its descriptor, taken under tex_lock (mvn of them; mv_adopt: adopt on a
// match); mv_hit: its storage hashed as one, so it is not made here and the publish takes that entry instead
enum { MV_SNAP = 4 };
typedef struct {
    tex_t t; TexKey k; Tex *e; uint64_t h; uint32_t g0; MakeStaged st;
    uint64_t mvh[MV_SNAP]; uint8_t mvn, mv_adopt, mv_hit;
} MakeItem;
typedef struct { MakeItem *it; MakeArena *arena; } MakeCtx;
static MakeItem *mk_items;
static uint32_t mk_cap;

static volatile uint64_t mk_ns_hash, mk_ns_create, mk_ns_up;

static void make_range(void *arg, uint32_t i0, uint32_t i1) {
    MakeCtx *ctx = arg;
    MakeItem *it = ctx->it;
    int prev = tex_pf_thread, perf = (rt_trace & RT_TRACE_PERF) != 0;
    tex_pf_thread = 1;
    uint64_t lh = 0, lc = 0, lu = 0;
    for (uint32_t i = i0; i < i1; i++) {
        MakeItem *m = &it[i];
        tex_pf_failed = 0;
        m->g0 = vk_mem_gen_peek();
        uint64_t t0 = perf ? plat_now_ns() : 0;
        m->h = vk_texpre_hash(m->t.mem, m->t.L.size);   // before the upload reads it (tex_made_publish)
        tex_hash_note(m->t.mem, m->t.L.size, m->h);     // astc_alpha_one reuses it instead of hashing a second time
        uint64_t t1 = perf ? plat_now_ns() : 0;
        for (int j = 0; m->mv_adopt && j < m->mvn && !m->mv_hit; j++) m->mv_hit = m->h == m->mvh[j];
        if (m->mv_hit) {   // moved bytes (MKW_TEX_MOVE): adopted at the publish, nothing made
            if (perf) lh += t1 - t0;
            continue;
        }
        Tex *e = create_tex(&m->t, &m->k, 1);           // init_image recorded in Phase 2 inside vk_astc_batch
        uint64_t t2 = perf ? plat_now_ns() : 0;
        if (perf) lh += t1 - t0, lc += t2 - t1;
        if (!e) continue;
        e->t = m->t;
        e->init_deferred = 1;
        int ok = e->pub.mirrored && !e->pub.gpu_owned ? upload_stage_make(e, ctx->arena, &m->st) : 0;
        if (perf) lu += plat_now_ns() - t2;
        if (!ok || tex_pf_failed) {
            upload_free_staged(&m->st);
            vk_defer_image(e->pub.image, e->alloc);
            free(e->gpu_base);
            free(e);
            continue;
        }
        m->e = e;
    }
    if (perf) {
        __atomic_add_fetch(&mk_ns_hash, lh, __ATOMIC_RELAXED);
        __atomic_add_fetch(&mk_ns_create, lc, __ATOMIC_RELAXED);
        __atomic_add_fetch(&mk_ns_up, lu, __ATOMIC_RELAXED);
    }
    tex_pf_thread = prev;
}

static int make_wanted(const tex_t *t) {
    const nvn_texdesc *d = &t->d;
    int bw, bh;
    return t->mem && d->target != NVN_TEXTURE_TARGET_BUFFER && !(d->flags & NVN_TEXTURE_FLAGS_SPARSE) &&
           d->samples <= 1 && !nvn_tex_is_linear(d) && t->L.size && t->L.size <= MAKE_MAX &&
           nvn_fmt_bpb(d->format, &bw, &bh) && !nvn_gpu_only((uintptr_t)t->mem) && tex_mirrored(t);
}

int vk_texture_precheck_make(const uint32_t *ids, int n, uint32_t ep, uint64_t *ns) {
    *ns = 0;
    if (n < MAKE_MIN || vk_astc_mode() == VK_ASTC_CHECK || vk_texpre_on()) return 0;
    int bud_on = astc_budget_limit() != 0;
    if (bud_on) astc_budget_sync_frame();
    uint32_t tmp_cnt = astc_bud_cnt, tmp_scnt = astc_bud_scnt, def_here = 0;
    uint64_t tmp_tx = astc_bud_tx;
    uint32_t m = 0;
    for (int i = 0; i < n; i++) {
        int id = (int)ids[i];
        TexSlot *s = tslot_used(id);
        if (!s || vk_texture_checked(id, ep)) continue;
        if (s->ce && s->cgen == agen[sinfo[id] & 0xffff]) continue;   // resolved: no entry to make
        if (!make_wanted(&s->t)) continue;
        TexKey k;
        make_key(&s->t, &k);
        if (nvn_hm_get(&by_key, &k) || nvn_hm_get(&by_addr, &k.addr)) continue;   // something there: as before
        uint32_t j = 0;
        while (j < m && memcmp(&mk_items[j].k, &k, sizeof k)) j++;
        if (j < m) continue;   // (another slot of the same texture)
        if (bud_on) {
            int bsmall = 0;
            uint64_t btx = astc_budget_texels(&s->t, &bsmall);
            if (btx && !astc_budget_seen_exempt(&k) && !astc_budget_try(btx, bsmall, &tmp_cnt, &tmp_scnt, &tmp_tx)) {
                def_here++;
                continue;
            }
        }
        if (m == mk_cap) {
            uint32_t c = mk_cap ? mk_cap * 2 : 256;
            MakeItem *p = realloc(mk_items, sizeof *p * c);
            if (!p) break;
            mk_items = p, mk_cap = c;
        }
        MakeItem *it = &mk_items[m++];
        *it = (MakeItem){.t = s->t, .k = k};
        if (tex_move_index_on()) {
            it->mvn = (uint8_t)tex_move_hashes(&k, it->mvh, MV_SNAP);
            it->mv_adopt = it->mvn && tex_move_adopting();
        }
    }
    if (m < MAKE_MIN) return 0;
    if (bud_on) astc_bud_cnt = tmp_cnt, astc_bud_scnt = tmp_scnt, astc_bud_tx = tmp_tx, astc_bud_def += def_here;
    int perf = (rt_trace & RT_TRACE_PERF) != 0;
    if (perf) {
        __atomic_store_n(&mk_ns_hash, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&mk_ns_create, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&mk_ns_up, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&mk_pf_stg_ns, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&mk_pf_copy_ns, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&mk_pf_rec_ns, 0, __ATOMIC_RELAXED);
    }
    MakeArena arena = {.lock = PLAT_MUTEX_INIT};
    MakeCtx mctx = {.it = mk_items, .arena = &arena};
    uint64_t t0 = plat_now_ns();
    unlock();
    int ran = astc_mt_for(make_range, &mctx, m, 1);   // (the pool busy: the serial checks make them)
    uint64_t t1 = plat_now_ns();
    int arena_n = arena.n, any_rec = 0;
    if (ran) {
        make_arena_flush(&arena);
        vk_astc_batch_begin();
        for (uint32_t i = 0; i < m; i++) {
            Tex *e = mk_items[i].e;
            if (!e) continue;
            upload_record_make(e, &mk_items[i].st);
            if (!e->uploaded) {
                vk_defer_image(e->pub.image, e->alloc);
                free(e->gpu_base);
                free(e);
                mk_items[i].e = NULL;
            } else {
                any_rec = 1;
            }
        }
        vk_astc_batch_end();
        make_arena_finish(&arena, any_rec);
    }
    uint64_t t2 = plat_now_ns();
    lock();
    *ns = plat_now_ns() - t0;
    if (perf && ran && *ns >= 5000000ull) {
        static volatile int32_t mk_logged;
        if (__atomic_add_fetch(&mk_logged, 1, __ATOMIC_RELAXED) <= 128)
            rt_log("perf: precheck_make %u tex in %.1f ms wall (p1 %.1f [sum: hash %.1f create %.1f stg %.1f copy %.1f] + p2_rec %.1f, %d arena bufs)",
                   m, *ns / 1e6, (t1 - t0) / 1e6,
                   __atomic_load_n(&mk_ns_hash, __ATOMIC_RELAXED) / 1e6,
                   __atomic_load_n(&mk_ns_create, __ATOMIC_RELAXED) / 1e6,
                   __atomic_load_n(&mk_pf_stg_ns, __ATOMIC_RELAXED) / 1e6,
                   __atomic_load_n(&mk_pf_copy_ns, __ATOMIC_RELAXED) / 1e6,
                   (t2 - t1) / 1e6, arena_n);
    }
    if (!ran) return 0;
    int made = 0;
    for (uint32_t i = 0; i < m; i++) {
        MakeItem *it = &mk_items[i];
        Tex *e = it->e;
        const TexKey *k = &it->k;
        if (it->mvn && (!e || !it->mv_adopt) && !nvn_hm_get(&by_key, k) && !nvn_hm_get(&by_addr, &k->addr)) {
            // MKW_TEX_MOVE: a hit takes the candidate (still there and still the same bytes: checked again under
            // tex_lock); in "count" or the A blocks the call only counts, and the made entry goes in as usual
            uint32_t g0 = it->g0;
            uint64_t h = it->h;
            Tex *mv = tex_move_take(&it->t, k, &g0, &h, 1);
            if (mv) {
                if (e) {   // (a made entry as well: dropped)
                    vk_defer_image(e->pub.image, e->alloc);
                    free(e->gpu_base);
                    free(e);
                }
                mv->checked = mv->seen = ep;
                nvn_hm_put(&by_addr, &k->addr, mv);
                nvn_hm_put(&by_key, k, mv);
                tex_gen_bump(k->addr);
                tex_made_publish(mv, g0, h);
                made++;
                continue;
            }
        }
        if (!e) continue;   // not made, or a hit whose candidate went meanwhile (the serial checks make it)
        if (nvn_hm_get(&by_key, k) || nvn_hm_get(&by_addr, &k->addr)) {   // made meanwhile by another thread
            vk_defer_image(e->pub.image, e->alloc);
            free(e->gpu_base);
            free(e);
            continue;
        }
        e->next_at = NULL;
        e->checked = e->seen = ep;
        nvn_hm_put(&by_addr, &k->addr, e);
        nvn_hm_put(&by_key, k, e);
        tex_gen_bump(k->addr);
        tex_made_publish(e, mk_items[i].g0, mk_items[i].h);
        made++;
    }
    return made;
}

// MKW_TEX_PREFETCH (default 0, 1 in the PS5 profile; "ab"; from upstream b2aa929c's prefetch thread, #899, MIT):
// mirrored textures registered in a descriptor pool are created and uploaded on PF_THREADS background workers ahead of
// their first draw, off tex_lock and with tex_pf_thread = 1. In ko-sw5 (02/12/2026) the only 4 >50 ms frames in 16,000
// frames of Legs 1-2 were synchronous PRECHECK_MAKE bursts (94-344 new textures, 21.5-49.7 ms) when entering a new zone.
// Workers check plat_mem_backed_bytes >= L.size before reading storage so they never read-fault unwritten guest pages or
// unpack cold packed units, pause during active replay precheck/chunks (vk_precheck_busy) or low direct memory, and
// publish via tex_made_publish (deferred write-watch arm + storage hash verification).
// Gate on race_scene_on() and PF_LIVE_CAP: at boot/menus the game registers ~14,800 unused archive/UI textures
// (ko-sw6 frame 150-300: 12,594-14,858 live textures, permanently growing c_heap +494 MiB from 992 -> 1,486 MiB);
// during racing, only upcoming zone textures are registered and live count stays ~1,600-2,200.
enum { PF_THREADS = 2, PF_RING = 4096, PF_LIVE_CAP = 2800 };
#define PF_MAX_BYTES (16ull << 20)
#define PF_DMEM_TOTAL_FLOOR (256ull << 20)
#define PF_DMEM_LARGEST_FLOOR (16ull << 20)
static volatile int pf_seen_race;
typedef struct { tex_t t; TexKey k; } PfJob;
typedef struct { uint64_t lo, hi; int busy; volatile int cancelled; } PfActive;
static struct {
    PlatMutex lock;
    PlatCond work_cv, drain_cv;
    PlatThread *thr[PF_THREADS];
    PfJob ring[PF_RING];
    PfActive active[PF_THREADS];
    uint32_t head, tail;
    int knob, started, stop;
    uint64_t n_enq, n_drop, n_done, n_skip_unbacked, n_skip_dup, n_fail;
} PF = {.knob = -1};

static int pf_overlaps(uint64_t a0, uint64_t a1, uint64_t b0, uint64_t b1) { return a0 < b1 && b0 < a1; }

static void pf_worker(void *arg) {
    int id = (int)(intptr_t)arg;
    plat_thread_background();
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    uint64_t dmem_ok_ms = 0, dmem_cached = UINT64_MAX, log_at = 0;
    for (;;) {
        PfJob j;
        plat_mutex_lock(&PF.lock);
        while (PF.head == PF.tail && !PF.stop) plat_cond_wait_ms(&PF.work_cv, &PF.lock, 100);
        if (PF.stop) {
            plat_mutex_unlock(&PF.lock);
            break;
        }
        // Yield while replay precheck/chunks run so workers never contend on VMA, cmd_lock, or L3 on the frame's
        // critical path; checked before marking active so tex_prefetch_drain never waits on vk_precheck_busy.
        if (__atomic_load_n(&vk_precheck_busy, __ATOMIC_ACQUIRE)) {
            plat_mutex_unlock(&PF.lock);
            plat_sleep_ns(500000);
            continue;
        }
        uint64_t now_ms = plat_now_ms();
        if (now_ms - dmem_ok_ms >= 200) {
            plat_mutex_unlock(&PF.lock);
            uint64_t largest = plat_mem_dmem_avail();
            uint64_t total = plat_mem_dmem_free_total();
            if (total == UINT64_MAX) total = largest;
            dmem_cached = (total >= PF_DMEM_TOTAL_FLOOR && largest >= PF_DMEM_LARGEST_FLOOR) ? 1 : 0;
            dmem_ok_ms = now_ms;
            if (!dmem_cached) {
                plat_sleep_ns(50000000);
                continue;
            }
            plat_mutex_lock(&PF.lock);
            if (PF.stop || PF.head == PF.tail) {
                plat_mutex_unlock(&PF.lock);
                continue;
            }
        } else if (!dmem_cached) {
            plat_mutex_unlock(&PF.lock);
            plat_sleep_ns(50000000);
            continue;
        }
        j = PF.ring[PF.head++ % PF_RING];
        if (!j.t.mem || (!race_scene_on() && !__atomic_load_n(&pf_seen_race, __ATOMIC_RELAXED))) {
            plat_mutex_unlock(&PF.lock);
            continue;
        }
        PF.active[id] = (PfActive){j.k.addr, j.k.addr + j.t.L.size, 1, 0};
        plat_mutex_unlock(&PF.lock);

        // Only prefetch textures whose guest storage is already resident (avoids read-faulting unwritten slots or
        // unpacking cold packed memory).
        int skip = 0;
        if (plat_mem_backed_bytes(j.k.addr, j.t.L.size) < j.t.L.size) {
            __atomic_add_fetch(&PF.n_skip_unbacked, 1, __ATOMIC_RELAXED);
            skip = 1;
        }
        if (!skip) {
            lock();
            if (nvn_hm_get(&by_key, &j.k) || nvn_hm_get(&by_addr, &j.k.addr)) {
                __atomic_add_fetch(&PF.n_skip_dup, 1, __ATOMIC_RELAXED);
                skip = 1;
            }
            unlock();
        }
        if (!skip && !__atomic_load_n(&PF.active[id].cancelled, __ATOMIC_ACQUIRE)) {
            int prev = tex_pf_thread;
            tex_pf_thread = 1;
            tex_pf_failed = 0;
            uint32_t g0 = vk_mem_gen_peek();
            uint64_t h = 0;
            Tex *e = NULL;
            if (vk_texpre_hash_guarded(j.t.mem, j.t.L.size, &h) &&
                !__atomic_load_n(&PF.active[id].cancelled, __ATOMIC_ACQUIRE)) {
                tex_hash_note(j.t.mem, j.t.L.size, h);
                e = create_tex(&j.t, &j.k, 1);
                if (e) {
                    e->t = j.t;
                    e->init_deferred = 1;
                    if (e->pub.mirrored && !e->pub.gpu_owned) upload_first(e);
                    if (tex_pf_failed || !e->uploaded) {
                        vk_defer_image(e->pub.image, e->alloc);
                        free(e->gpu_base);
                        free(e);
                        e = NULL;
                        __atomic_add_fetch(&PF.n_fail, 1, __ATOMIC_RELAXED);
                    }
                } else {
                    __atomic_add_fetch(&PF.n_fail, 1, __ATOMIC_RELAXED);
                }
            }
            tex_pf_thread = prev;
            if (e) {
                int published = 0;
                lock();
                if (__atomic_load_n(&PF.active[id].cancelled, __ATOMIC_ACQUIRE) ||
                    nvn_hm_get(&by_key, &j.k) || nvn_hm_get(&by_addr, &j.k.addr)) {
                    vk_defer_image(e->pub.image, e->alloc);
                    free(e->gpu_base);
                    free(e);
                } else {
                    e->next_at = NULL;
                    e->checked = 0;   // first draw verifies freshness via arm_same or write-watch
                    e->seen = submit_epoch;
                    nvn_hm_put(&by_addr, &j.k.addr, e);
                    nvn_hm_put(&by_key, &j.k, e);
                    tex_gen_bump(j.k.addr);
                    tex_made_publish(e, g0, h);
                    __atomic_add_fetch(&PF.n_done, 1, __ATOMIC_RELAXED);
                    published = 1;
                }
                unlock();
                if (published && !__atomic_load_n(&vk_precheck_busy, __ATOMIC_ACQUIRE))
                    vk_upload_flush_over(8ull << 20);
            }
        }

        plat_mutex_lock(&PF.lock);
        PF.active[id].busy = 0;
        plat_cond_broadcast(&PF.drain_cv);
        plat_mutex_unlock(&PF.lock);

        if (id == 0 && (rt_trace & RT_TRACE_PERF)) {
            uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) / 600;
            if (f != log_at) {
                log_at = f;
                rt_log("perf: frame %llu: texture prefetch (MKW_TEX_PREFETCH): enqueued %llu (dropped %llu), made %llu, "
                       "skipped unbacked %llu dup %llu, failed %llu",
                       (unsigned long long)f * 600,
                       (unsigned long long)__atomic_exchange_n(&PF.n_enq, 0, __ATOMIC_RELAXED),
                       (unsigned long long)__atomic_exchange_n(&PF.n_drop, 0, __ATOMIC_RELAXED),
                       (unsigned long long)__atomic_exchange_n(&PF.n_done, 0, __ATOMIC_RELAXED),
                       (unsigned long long)__atomic_exchange_n(&PF.n_skip_unbacked, 0, __ATOMIC_RELAXED),
                       (unsigned long long)__atomic_exchange_n(&PF.n_skip_dup, 0, __ATOMIC_RELAXED),
                       (unsigned long long)__atomic_exchange_n(&PF.n_fail, 0, __ATOMIC_RELAXED));
            }
        }
    }
}

static int pf_on(void) {   // tex_lock held
    if (PF.knob < 0) {
        PF.knob = rt_knob("TEX_PREFETCH", "0");
        if (PF.knob) {
            plat_mutex_init(&PF.lock);
            plat_cond_init(&PF.work_cv);
            plat_cond_init(&PF.drain_cv);
            PF.stop = 0;
            PF.head = PF.tail = 0;
            int ok = 1;
            for (int i = 0; i < PF_THREADS; i++) {
                PF.active[i] = (PfActive){0};
                PF.thr[i] = plat_thread_new(pf_worker, (void *)(intptr_t)i, "vk tex prefetch");
                if (!PF.thr[i]) ok = 0;
            }
            if (ok) {
                __atomic_store_n(&PF.started, 1, __ATOMIC_RELEASE);
                rt_log("vk: background texture prefetch on %d threads (MKW_TEX_PREFETCH%s)", PF_THREADS,
                       PF.knob == 2 ? ", in the B blocks" : "");
            } else {
                PF.stop = 1;
                plat_cond_broadcast(&PF.work_cv);
                for (int i = 0; i < PF_THREADS; i++)
                    if (PF.thr[i]) plat_thread_join(PF.thr[i]), PF.thr[i] = NULL;
                PF.knob = 0;
                rt_log("vk: MKW_TEX_PREFETCH: could not start worker threads");
            }
        }
    }
    return __atomic_load_n(&PF.started, __ATOMIC_ACQUIRE) && RT_KNOB_ON(PF.knob);
}

static void pf_enqueue(const tex_t *t) {   // tex_lock held
    if (race_scene_on() && !__atomic_load_n(&pf_seen_race, __ATOMIC_RELAXED))
        __atomic_store_n(&pf_seen_race, 1, __ATOMIC_RELAXED);
    int active = race_scene_on() || __atomic_load_n(&pf_seen_race, __ATOMIC_RELAXED);
    if (!t || !active || by_key.n >= PF_LIVE_CAP || !vk_ctx() || vk_astc_mode() == VK_ASTC_CHECK ||
        vk_texpre_on() || !pf_on())
        return;
    if (!make_wanted(t) || t->L.size > PF_MAX_BYTES) return;
    TexKey k;
    make_key(t, &k);
    if (nvn_hm_get(&by_key, &k) || nvn_hm_get(&by_addr, &k.addr)) return;
    plat_mutex_lock(&PF.lock);
    if (PF.tail - PF.head < PF_RING) {
        PF.ring[PF.tail++ % PF_RING] = (PfJob){*t, k};
        __atomic_add_fetch(&PF.n_enq, 1, __ATOMIC_RELAXED);
        plat_cond_signal(&PF.work_cv);
    } else {
        __atomic_add_fetch(&PF.n_drop, 1, __ATOMIC_RELAXED);
    }
    plat_mutex_unlock(&PF.lock);
}

void tex_prefetch_drain(uint64_t lo, uint64_t size) {
    if (!__atomic_load_n(&PF.started, __ATOMIC_ACQUIRE) || !size) return;
    uint64_t hi = lo + size;
    plat_mutex_lock(&PF.lock);
    for (uint32_t i = PF.head; i != PF.tail; i++) {
        PfJob *j = &PF.ring[i % PF_RING];
        if (j->t.mem && pf_overlaps(j->k.addr, j->k.addr + j->t.L.size, lo, hi)) j->t.mem = NULL;
    }
    for (;;) {
        int wait = 0;
        for (int w = 0; w < PF_THREADS; w++)
            if (PF.active[w].busy && pf_overlaps(PF.active[w].lo, PF.active[w].hi, lo, hi)) {
                __atomic_store_n(&PF.active[w].cancelled, 1, __ATOMIC_RELEASE);
                wait = 1;
            }
        if (!wait) break;
        plat_cond_wait(&PF.drain_cv, &PF.lock);
    }
    plat_mutex_unlock(&PF.lock);
}

void tex_prefetch_stop(void) {
    if (!__atomic_load_n(&PF.started, __ATOMIC_ACQUIRE)) return;
    plat_mutex_lock(&PF.lock);
    PF.stop = 1;
    PF.head = PF.tail = 0;
    for (int w = 0; w < PF_THREADS; w++) __atomic_store_n(&PF.active[w].cancelled, 1, __ATOMIC_RELEASE);
    plat_cond_broadcast(&PF.work_cv);
    plat_mutex_unlock(&PF.lock);
    for (int i = 0; i < PF_THREADS; i++)
        if (PF.thr[i]) plat_thread_join(PF.thr[i]), PF.thr[i] = NULL;
    __atomic_store_n(&PF.started, 0, __ATOMIC_RELEASE);
    PF.knob = -1;
}


// vk_dump: the swizzle selectors of the descriptor registered in slot id; 0 when the slot is empty.
int vk_texture_slot_swz(int id, uint8_t swz[4]) {
    lock();
    const TexSlot *s = tslot_used(id);
    int ok = s != NULL;
    if (ok) {
        const nvn_texdesc *d = &s->t.d;
        swz[0] = (uint8_t)d->swizzle_r, swz[1] = (uint8_t)d->swizzle_g, swz[2] = (uint8_t)d->swizzle_b;
        swz[3] = (uint8_t)d->swizzle_a;
    }
    unlock();
    return ok;
}

uint32_t vk_texture_epoch(void) { return __atomic_load_n(&submit_epoch, __ATOMIC_RELAXED); }

void vk_texture_new_submit(void) {
    lock();
    if (!++submit_epoch) submit_epoch = 1;
    tex_pressure();
    static uint64_t log_at;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) / 60;
    if ((rt_trace & RT_TRACE_PERF) && f != log_at && tex_alias > 0) {
        log_at = f;
        rt_log("perf: frame %llu: texture aliases: content copied %llu, filled from storage %llu, left uninitialised %llu; "
               "copies the replay's walk deferred %llu, made at their place %llu, dropped %llu",
               (unsigned long long)f * 60, (unsigned long long)n_alias_copied, (unsigned long long)n_alias_upload,
               (unsigned long long)n_alias_uninit, (unsigned long long)n_alias_deferred,
               (unsigned long long)n_alias_placed, (unsigned long long)n_alias_dropped);
        n_alias_copied = n_alias_upload = n_alias_uninit = 0;
        n_alias_deferred = n_alias_placed = n_alias_dropped = 0;
        tex_zero_tail_recheck(f * 60);
        rt_log("perf: frame %llu: texture re-uploads %llu (%.1f MiB, %.2f ms), after WriteTexels %llu (%.1f MiB, %.2f ms); "
               "region copies from storage %llu (%.1f MiB, %.2f ms); partial skipped %llu subresources (%.1f MiB)",
               (unsigned long long)f * 60, (unsigned long long)ru_n, ru_bytes / 1048576.0, ru_ns / 1e6,
               (unsigned long long)ru_wt_n, ru_wt_bytes / 1048576.0, ru_wt_ns / 1e6, (unsigned long long)rc_n,
               rc_bytes / 1048576.0, rc_ns / 1e6, (unsigned long long)ru_skip_sub, ru_skip_bytes / 1048576.0);
        ru_n = ru_bytes = ru_ns = ru_wt_n = ru_wt_bytes = ru_wt_ns = rc_n = rc_bytes = rc_ns = ru_skip_sub = ru_skip_bytes = 0;
        uint64_t ars[4], uw[6], ls_n, ls_ns, ls_max;
        vk_astc_record_split(ars);
        vk_upload_wait_stats(uw);
        rt_log_slow_stats(&ls_n, &ls_ns, &ls_max);
        rt_log("perf: frame %llu: uploads %llu by phase, ms: precomputed %.2f, batch flush %.2f, staging %.2f, deswizzle "
               "%.2f, record %.2f, end %.2f; texture lock waited %llu times, %.2f ms (longest %.2f); ASTC record %llu calls: "
               "setup %.2f, dispatches %.2f, after %.2f ms; upload lock waited %llu times, %.2f ms (longest %.2f); GPU "
               "wait-and-collect %llu, %.2f ms (longest %.2f); slow log writes %llu, %.2f ms (longest %.2f)",
               (unsigned long long)f * 60, (unsigned long long)up_ph_n, up_ph_ns[UPH_TEXPRE] / 1e6,
               up_ph_ns[UPH_FLUSH] / 1e6, up_ph_ns[UPH_STAGING] / 1e6, up_ph_ns[UPH_DESWIZZLE] / 1e6,
               up_ph_ns[UPH_RECORD] / 1e6, up_ph_ns[UPH_END] / 1e6, (unsigned long long)tl_n, tl_ns / 1e6, tl_max / 1e6,
               (unsigned long long)ars[3], ars[0] / 1e6, ars[1] / 1e6, ars[2] / 1e6, (unsigned long long)uw[0],
               uw[1] / 1e6, uw[2] / 1e6, (unsigned long long)uw[3], uw[4] / 1e6, uw[5] / 1e6,
               (unsigned long long)ls_n, ls_ns / 1e6, ls_max / 1e6);
        if (up_slow.total_ns > 10000000ull)   // the slowest upload, when over 10 ms
            rt_log("perf: frame %llu: slowest upload %.2f ms%s: %#llx %ux%u fmt %#x levels %u layers %u, %.1f KiB; "
                   "precomputed %.2f flush %.2f staging %.2f deswizzle %.2f record %.2f end %.2f",
                   (unsigned long long)f * 60, up_slow.total_ns / 1e6, up_slow.again ? " (again)" : "",
                   (unsigned long long)up_slow.addr, up_slow.w, up_slow.h, up_slow.fmt, up_slow.levels, up_slow.layers,
                   up_slow.bytes / 1024.0, up_slow.ph[UPH_TEXPRE] / 1e6, up_slow.ph[UPH_FLUSH] / 1e6,
                   up_slow.ph[UPH_STAGING] / 1e6, up_slow.ph[UPH_DESWIZZLE] / 1e6, up_slow.ph[UPH_RECORD] / 1e6,
                   up_slow.ph[UPH_END] / 1e6);
        memset(up_ph_ns, 0, sizeof up_ph_ns), up_ph_n = 0, tl_n = tl_ns = tl_max = 0;
        memset(&up_slow, 0, sizeof up_slow);
        uint64_t ck, calls, untr;
        vk_mem_snap_stats(&ck, &calls, &untr);
        rt_log("perf: frame %llu: binding storage checks %llu (texture %llu), write-watch snapshot queries %llu, untracked %llu",
               (unsigned long long)f * 60, (unsigned long long)ck, (unsigned long long)n_checks, (unsigned long long)calls,
               (unsigned long long)untr);
        n_checks = 0;
    }
    unlock();
}

// ---------------------------------------------------------------- samplers (LAS textures.c)
static VkCompareOp compare_op(uint32_t f) {
    switch (f) {
    case NVN_COMPARE_FUNC_NEVER: return VK_COMPARE_OP_NEVER;
    case NVN_COMPARE_FUNC_LESS: return VK_COMPARE_OP_LESS;
    case NVN_COMPARE_FUNC_EQUAL: return VK_COMPARE_OP_EQUAL;
    case NVN_COMPARE_FUNC_LEQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case NVN_COMPARE_FUNC_GREATER: return VK_COMPARE_OP_GREATER;
    case NVN_COMPARE_FUNC_NOTEQUAL: return VK_COMPARE_OP_NOT_EQUAL;
    case NVN_COMPARE_FUNC_GEQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static struct { int init, mirror_clamp_edge, minmax, border_no_format; } sf;

static void sampler_features(VkCtx *c) {
    if (sf.init) return;
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .pNext = c->has_custom_border_color ? &cbf : NULL};
    VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vkGetPhysicalDeviceFeatures2(c->phys, &f2);
    sf.mirror_clamp_edge = f12.samplerMirrorClampToEdge;
    sf.minmax = f12.samplerFilterMinmax;
    sf.border_no_format = c->has_custom_border_color && cbf.customBorderColors && cbf.customBorderColorWithoutFormat;
    sf.init = 1;
}

static VkSampler make_sampler(VkCtx *c, const samp_par *d) {
    sampler_features(c);
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = d->magf == NVN_MAG_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    uint32_t mf = d->minf;
    si.minFilter = mf == 1 || mf == 3 || mf == 5 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = mf == 4 || mf == 5 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    VkSamplerAddressMode modes[3];
    const uint8_t wrap[3] = {d->ws, d->wt, d->wr};
    int border = 0;
    for (int i = 0; i < 3; i++) {
        switch (wrap[i]) {
        case NVN_WRAP_MODE_CLAMP: case NVN_WRAP_MODE_CLAMP_TO_EDGE: modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; break;
        case NVN_WRAP_MODE_MIRROR_CLAMP: case NVN_WRAP_MODE_MIRROR_CLAMP_TO_EDGE:
            modes[i] = sf.mirror_clamp_edge ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            break;
        case NVN_WRAP_MODE_MIRROR_CLAMP_TO_BORDER: case NVN_WRAP_MODE_CLAMP_TO_BORDER:
            modes[i] = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
            border = 1;
            break;
        case NVN_WRAP_MODE_MIRRORED_REPEAT: modes[i] = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT; break;
        default: modes[i] = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    }
    si.addressModeU = modes[0], si.addressModeV = modes[1], si.addressModeW = modes[2];
    si.minLod = d->lod_min;
    si.maxLod = d->lod_max > 1000 ? VK_LOD_CLAMP_NONE : d->lod_max;
    if (mf <= NVN_MIN_FILTER_LINEAR) si.maxLod = si.minLod + 0.25f;   // not mipmapped: stay on the base level
    if (si.maxLod < si.minLod) si.maxLod = si.minLod;
    float lim = c->props.limits.maxSamplerLodBias;
    si.mipLodBias = fmaxf(-lim, fminf(lim, d->lod_bias));
    // MKW_ANISO=N (Graphics tab; "game" by default): at least N-times anisotropic
    // filtering on mipmapped samplers with linear filtering, on top of what the game asks.
    float aniso = d->aniso;
    static float aniso_min = -1;
    if (aniso_min < 0) aniso_min = (float)atof(cfg_value("MKW_ANISO"));   // "game": 0
    if (mf >= NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST && si.minFilter == VK_FILTER_LINEAR && aniso < aniso_min) aniso = aniso_min;
    if (aniso > 1) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = fminf(aniso, c->props.limits.maxSamplerAnisotropy);
    }
    if (d->cmp_mode) {
        si.compareEnable = VK_TRUE;
        si.compareOp = compare_op(d->cmp_func);
    }
    VkSamplerCustomBorderColorCreateInfoEXT cb = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    VkSamplerReductionModeCreateInfo rm = {.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO};
    const void **tail = &si.pNext;
    if (border) {
        const float *b = d->border;
        if (b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 0) si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (b[0] == 1 && b[1] == 1 && b[2] == 1 && b[3] == 1) si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else if (sf.border_no_format) {
            memcpy(cb.customBorderColor.float32, b, 16);
            si.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            *tail = &cb;
            tail = &cb.pNext;
        } else si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    }
    if (d->reduction && sf.minmax && !si.compareEnable) {
        rm.reductionMode = d->reduction == NVN_SAMPLER_REDUCTION_MIN ? VK_SAMPLER_REDUCTION_MODE_MIN : VK_SAMPLER_REDUCTION_MODE_MAX;
        *tail = &rm;
    }
    VkSampler s;
    VkResult r = vkCreateSampler(c->device, &si, NULL, &s);
    if (r != VK_SUCCESS) rt_fatal("vk: vkCreateSampler failed (%d)", (int)r);
    return s;
}

void vk_sampler_register(int id, const samp_par *s) {
    if (id < 0 || id >= (1 << 12)) rt_fatal("vk: sampler slot %d out of range", id);
    lock();
    if (id >= nsslots) {
        int n = nsslots ? nsslots : 256;
        while (n <= id) n *= 2;
        SampSlot *p = realloc(sslots, sizeof *p * (size_t)n);
        if (!p) rt_fatal("vk: out of memory for sampler slots");
        memset(p + nsslots, 0, sizeof *p * (size_t)(n - nsslots));
        sslots = p, nsslots = n;
    }
    sslots[id].p = *s;
    sslots[id].s = sslots[id].sp = VK_NULL_HANDLE;
    sslots[id].used = 1;
    samp_gen++;
    unlock();
}

// Caller holds the lock.
static VkSampler sampler_for(VkCtx *c, const samp_par *s) {
    samp_par k;
    memset(&k, 0, sizeof k);
    k = *s;
    VkSampler v = (VkSampler)nvn_hm_get(&samplers, &k);
    if (!v) {
        v = make_sampler(c, &k);
        nvn_hm_put(&samplers, &k, (void *)v);
    }
    return v;
}

VkSampler vk_sampler_for(const samp_par *s) {
    VkCtx *c = vk_ctx();
    if (!c || !s) return VK_NULL_HANDLE;
    lock();
    VkSampler v = sampler_for(c, s);
    unlock();
    return v;
}

// Samplers live until shutdown, so a slot keeps the one its parameters map to until it is registered again.
VkSampler vk_sampler_by_id_locked(int id) {
    VkCtx *c = vk_ctx();
    if (!c) return VK_NULL_HANDLE;
    VkSampler v = VK_NULL_HANDLE;
    if (id >= 0 && id < nsslots && sslots[id].used) {
        SampSlot *s = &sslots[id];
        if (!s->s) s->s = sampler_for(c, &s->p);
        v = s->s;
    }
    return v;
}

VkSampler vk_sampler_point_by_id_locked(int id) {
    VkCtx *c = vk_ctx();
    if (!c || id < 0 || id >= nsslots || !sslots[id].used) return VK_NULL_HANDLE;
    SampSlot *s = &sslots[id];
    if (!s->sp) {
        samp_par k = s->p;
        k.magf = NVN_MAG_FILTER_NEAREST;
        k.minf = k.minf == NVN_MIN_FILTER_LINEAR ? NVN_MIN_FILTER_NEAREST :
                 k.minf > NVN_MIN_FILTER_LINEAR ? NVN_MIN_FILTER_NEAREST_MIPMAP_NEAREST : k.minf;
        k.aniso = 1;
        s->sp = sampler_for(c, &k);
    }
    return s->sp;
}

VkSampler vk_sampler_by_id(int id) {
    lock();
    VkSampler v = vk_sampler_by_id_locked(id);
    unlock();
    return v;
}

int vk_sampler_params(int id, samp_par *out) {
    lock();
    int ok = id >= 0 && id < nsslots && sslots[id].used;
    if (ok) *out = sslots[id].p;
    unlock();
    return ok;
}

