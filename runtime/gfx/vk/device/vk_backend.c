// The Vulkan graphics back end: gfx_vulkan_backend wires the memory and
// texture layer (vk_memory.c, vk_texture.c), submission and fences (vk_sync.c) and the present. Every entry starts the
// device on first use.
//
// Present: the game texture is resolved on the calling thread and its blit is handed to a present thread, so
// nvnQueuePresentTexture returns at once (section 5). Queue order does the rest: the submissions that wrote the texture
// are already on gfx_queue, and every call that may write or free GPU state the blit reads (submit, finish, pool and
// texture teardown, texel writes) first waits until the queued blit was submitted (vk_present_drain).
//
// Back-edge pacing: the present thread submits the blit at once, then holds the host present (vkQueuePresentKHR) until
// the frame's display time from the pacer (nvn_api_obj.c), so present-to-present intervals stay even whatever the
// replay took. The blit is already on the queue, so the wait blocks no submission. With frame generation
// (vk_framegen.c) the frames made before the game's are blitted with it and presented one step apart, the game's last.
//
// Asynchronous replay (MKW_REPLAY_ASYNC, default 1; 0 turns it off): nvnQueueSubmitCommands
// and nvnQueuePresentTexture only queue. Each item gets its timeline value at enqueue (vk_sync_reserve), in queue
// order; the replay thread runs the synchronous submit and present bodies in that order, so every value is signalled
// by the submission it was handed out for. The game runs at most one frame ahead: queueing present N waits until the
// replay thread handled present N-1. Calls that read or free GPU state that queued work may use drain the queue first
// (replay_drain), each cause counted.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "flight.h"
#include "gfx.h"
#ifdef MKW_PDIRECT
#include "pdirect_backend.h"
#endif
#include "hangwatch.h"
#include "host.h"
#include "nvn_api.h"
#include "vk_reflex_frame.h"
#include "vk_temporal.h"
#include "vk.h"
#include "vk_exec.h"
#include "gate_ops.h"
#include "platform/platform.h"

#define WEAK __attribute__((weak))

typedef struct { VkImage image; VkFormat format; int w, h, has_crop, crop[4]; uint64_t frame, at, queued, value, addr, size; } PresentJob;

static PlatMutex pl = PLAT_MUTEX_INIT;
static PlatCond pcv = PLAT_COND_INIT;   // job queued, job taken, job submitted
static PresentJob job;
static uint64_t busy_addr, busy_size;   // pl: storage range of the job currently blitting
static int pending, busy;
static PlatThread *present_thread;   // kept, not detached: replay_core places it (MKW_SUBMIT_APART)

// Sleeps on a high-resolution timer to 1 ms before at, then yields until at: the timer alone wakes up to ~0.5 ms late.
static void wait_until(uint64_t at) {
    uint64_t now = kern_now_ns();
    if (at > now + 1500000) plat_wait_ns(at - now - 1000000);
    while (kern_now_ns() < at) plat_yield();
}

// Waits until at like wait_until, watching the timeline: how long before at the GPU finished value (the frame's last
// blit), to the 0.5 ms; -1 when it had not by then.
static int64_t ready_slack(uint64_t at, uint64_t value) {
    uint64_t ready = 0;
    for (;;) {
        uint64_t now = kern_now_ns();
        if (!ready && vk_sync_fence_done() >= value) ready = now;
        if (now >= at) break;
        if (at - now > 1000000) plat_wait_ns(500000);
        else plat_yield();
    }
    return ready ? (int64_t)(at - ready) : -1;
}

// Frame generation's flips (MKW_FG_FLIP_THREAD, default on): the present thread hands each game frame's schedule
// (its made frames, then its own, one step apart) to this thread and goes back for the next game frame at once. Held
// on the present thread, the schedule kept the next game frame's job waiting up to a step past its display time, and
// with it the replay's next submission (vk_present_drain waits for the job to be taken): with DLSS-G at 4K HDR10 the
// game frame went over 20 ms in 4 % of the race against none with frame generation off (ab-hl0, base-fgoff,
// 15/11/2026). The swapchain keeps VK_FG_MAX images past its minimum with frame generation (gfx_present.c): two game
// frames of 2x fit, and the present thread waits for flips only when the next frame's would not.
typedef struct { int nf; uint64_t first, step, frame, queued, slot, value; } FlipJob;   // slot: display time; value: the blits' timeline value
static PlatMutex fl_m = PLAT_MUTEX_INIT;
static PlatCond fl_cv = PLAT_COND_INIT;
static FlipJob fl_q[4];
static int fl_head, fl_n, fl_images, fl_thread;   // fl_images: blitted images not flipped yet

typedef struct { uint64_t first, step, previous; int clock; } FlipPace;

// The first call keeps the clock's old behavior because ready_slack waits at that exact time. Later pictures snap the
// requested timestamp to the nearest predicted call: at 119.88 Hz, several hundred microseconds of live phase noise
// at the half-refresh boundary must not ceil every later picture a whole vblank late.
static uint64_t flip_pace_clock(uint64_t t, int first) {
    if (first) return vk_present_flip_time(t);
    double hz = vk_present_refresh_hz();
    if (hz <= 0) return 0;
    uint64_t half = (uint64_t)(5e8 / hz + 0.5);
    return vk_present_flip_time(t > half ? t - half : 0);
}

// The requested step, not one refresh, separates the pictures of one game frame. Each slot is placed from the same
// start so fractional steps can alternate refresh gaps. If a slot is late or already used, advance to a future slot
// so that mailbox does not replace a queued picture before its vblank.
static uint64_t flip_pace_next(FlipPace *p, int k, uint64_t now, int first) {
    uint64_t ideal = p->first + (uint64_t)k * p->step;
    if (!p->clock) return ideal;
    uint64_t at = flip_pace_clock(first && ideal < now ? now : ideal, first);
    if (at && !first && (at < now || at <= p->previous)) {
        uint64_t earliest = p->previous + 1;
        at = vk_present_flip_time(earliest < now ? now : earliest);
    }
    if (!at) {   // the vblank clock is not ready, or the swapchain was renewed during the job
        p->clock = 0;
        return ideal;
    }
    if (first) p->first = at;
    p->previous = at;
    return at;
}

static void trace_present(uint64_t frame, uint64_t t1, uint64_t t0, uint64_t target, uint64_t queued, int made) {
    static uint64_t last, last_queued;
    // MKW_TRACE=present: one line per present: the host present's interval, the interval of the game's present
    // calls (when the host present went out before back-edge pacing), the wait and how far past its target it went;
    // with frame generation, the game's frame and how many were shown before it
    if (rt_trace & RT_TRACE_PRESENT)
        rt_log("present: frame %llu interval %.3f ms, game %.3f ms, waited %.3f ms, %.3f ms past target, %d made",
               (unsigned long long)frame, last ? (t1 - last) / 1e6 : 0.0,
               last_queued ? (queued - last_queued) / 1e6 : 0.0, (t1 - t0) / 1e6,
               target && t1 > target ? (t1 - target) / 1e6 : 0.0, made);
    last = t1;
    last_queued = queued;
}

static void flip_main(void *arg) {
    (void)arg;
    plat_mutex_lock(&fl_m);
    for (;;) {
        while (!fl_n) plat_cond_wait(&fl_cv, &fl_m);
        FlipJob f = fl_q[fl_head];
        plat_mutex_unlock(&fl_m);
        uint64_t t0 = kern_now_ns();
        // On the vblank clock (gfx_present.c, from the presents' display times), each flip is half a refresh before
        // the first vblank that can carry its requested-step target. One refresh per flip was twice too fast for
        // 60 -> 120 on a 240 Hz display and also queued a game frame's pictures back-to-back on 119.88 Hz.
        static int on_clock = -1;
        if (on_clock < 0) on_clock = !(cfg_get("MKW_FG_VBLANK") && !strcmp(cfg_get("MKW_FG_VBLANK"), "0"));
        FlipPace pace = {f.first, f.step, 0, on_clock};
        uint64_t at = flip_pace_next(&pace, 0, t0, 1);
        // The first flip's wait is ready_slack's (it also measures MKW_LOW_LATENCY's slack), so the late test below is
        // for the flips after it: after that wait `at` has always just passed, and tested there it moved every first
        // made frame a refresh late (19 % of flips two refreshes apart, the game at 50 fps instead of 60 with 2x;
        // merged-fsr-display75 against old89aa-current-display75 and ab-fg, 16/11/2026).
        frame_jit_slack(f.slot, ready_slack(at ? at : f.first, f.value));   // MKW_LOW_LATENCY (core/boot/frame_jit.c)
        for (int k = 1; k < f.nf; k++) {
            if (k > 1) at = flip_pace_next(&pace, k - 1, kern_now_ns(), 0);
            wait_until(at);
            uint64_t rfx = vk_rfx_oob_present_start(f.frame);
            uint64_t id = vk_present_flip();
            vk_rfx_oob_present_end(rfx);
            vk_lat_flip(f.slot, k == 1, 0, id);   // MKW_LATENCY: a made frame
            plat_mutex_lock(&fl_m);
            fl_images--;
            plat_cond_broadcast(&fl_cv);
            plat_mutex_unlock(&fl_m);
        }
        uint64_t target = flip_pace_next(&pace, f.nf - 1, kern_now_ns(), 0);
        wait_until(target);
        uint64_t t1 = kern_now_ns();
        uint64_t pid = vk_rfx_present_start(f.frame);   // Reflex: the game frame's present carries its id
        if (!pid) pid = vk_present_game_id(f.frame);   // (or the vblank phase's measure does)
        vk_lat_flip(f.slot, f.nf <= 1, 1, vk_present_flip_id(pid));   // MKW_LATENCY: the game's own picture
        vk_rfx_present_end(pid);
        trace_present(f.frame, t1, t0, target, f.queued, f.nf - 1);
        plat_mutex_lock(&fl_m);
        fl_images--;
        fl_head = (fl_head + 1) % 4, fl_n--;
        plat_cond_broadcast(&fl_cv);
    }
}

static int flip_thread_wanted(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("FG_FLIP_THREAD", "1");   // "ab": with the MKW_AB blocks
    return RT_KNOB_ON(on);
}

// Waits until n more images fit beside the ones still to be flipped (n 0: until every flip went out)
static void flips_wait_room(int n) {
    int room = vk_present_ahead_max();
    plat_mutex_lock(&fl_m);
    while (fl_n && (n ? fl_images + n > room || fl_n == 4 : 1)) plat_cond_wait(&fl_cv, &fl_m);
    plat_mutex_unlock(&fl_m);
}

// MKW_ODD_CHECK=1 (diagnosis, default 0): the game's presented pictures sampled at 16x9 pixels and checked for a
// single odd one, with frame generation off too. Why (20/11/2026): the PS5's races flashed for a frame (the lit scene
// black) and nothing in the log said when. The samples and a 320x180 thumbnail are copied right after the present's
// blit, in an upload batch of their own, and read OC_SLOTS presents later once their timeline value is done: the
// present thread never waits for them, and the PNGs of an odd frame and its neighbours are written by a thread of
// their own (writing them there stalled the PS5's present thread for seconds). A picture is odd when it is mostly dark
// between two lit ones, or differs from both neighbours in at least OC_ODD of the samples while they agree within
// OC_CALM; the line gives the frame, the shares and the odd samples' mean colour, and the PNGs go next to the log
// (<log>.odd<frame>-{b,o,a}.png). It found the released volume textures remade cleared (914a46c). Its copy must keep
// later writes of the image waiting, as the blit does: without that, the frame the game renders into the same image
// three presents later could run first, and from 21 to 22/11/2026 the detector reported "giant triangles" and "missing
// scenery" every 30 frames of the countdown that the screen never showed (ODD_CHECK_WAR below; MKW_RTSIG found the
// game's own final pass whole in every one of them).
#define OC_W 16
#define OC_H 9
#define OC_N (OC_W * OC_H)
#define OC_SLOTS 8
#define OC_DIFF 40
#define OC_ODD 0.25f
#define OC_CALM 0.12f
#define OC_TW 320   // thumbnails of each sampled picture (box-filtered), kept for the odd ones and their neighbours
#define OC_TH 180
#define OC_TSZ ((size_t)OC_TW * OC_TH * 4)
#define OC_EVENTS 24   // odd frames whose thumbnails are written (a thread of their own: nothing on the present thread)
typedef struct OcEvent { uint64_t frame; uint8_t *px; struct OcEvent *next; } OcEvent;   // px: 3 thumbnails b, o, a
static struct {
    PlatMutex lock;
    PlatCond cv;
    OcEvent *head, *tail;
    int started, queued;
} OW = {PLAT_MUTEX_INIT, PLAT_COND_INIT, NULL, NULL, 0, 0};
static void oc_writer(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_LOWEST);
    for (;;) {
        plat_mutex_lock(&OW.lock);
        while (!OW.head) plat_cond_wait(&OW.cv, &OW.lock);
        OcEvent *e = OW.head;
        OW.head = e->next;
        if (!OW.head) OW.tail = NULL;
        plat_mutex_unlock(&OW.lock);
        const char *log = rt_log_path();
        char path[1100];
        for (int i = 0; i < 3; i++) {
            snprintf(path, sizeof path, "%s.odd%llu-%c.png", log ? log : "mkw", (unsigned long long)e->frame, "boa"[i]);
            rt_write_png(path, e->px + OC_TSZ * (size_t)i, OC_TW, OC_TH);
        }
        rt_log("vk: odd frame %llu: thumbnails written to %s.odd%llu-{b,o,a}.png (before, odd, after)",
               (unsigned long long)e->frame, log ? log : "mkw", (unsigned long long)e->frame);
        free(e->px);
        free(e);
    }
}
static struct {
    int on;   // 0 unknown, 1 on, -1 off
    VkBuffer buf;
    VmaAllocation alloc;
    uint8_t *map;
    struct { uint64_t frame, value; int bgra, used, thumb; } slot[OC_SLOTS];
    VkImage th;                 // the thumbnail target, in GENERAL once made
    VmaAllocation th_alloc;
    VkFormat th_fmt;
    int th_fresh, th_off;
    VkBuffer tb;                // OC_SLOTS thumbnails, read back with the samples
    VmaAllocation tb_alloc;
    uint8_t *tmap;
    uint8_t thist[3][OC_TSZ];   // the thumbnails of hist[] (zero when none)
    int thave[3];
    uint64_t next;   // presents sampled
    uint64_t done;   // presents read back, in order
    uint8_t hist[3][OC_N * 4];   // the last three read back, oldest first
    uint64_t hframe[3];
    int nh;
    uint64_t odd, dark, checked;
} OC;

static float oc_dist(const uint8_t *a, const uint8_t *b) {
    int d = 0;
    for (int i = 0; i < OC_N; i++)
        d += abs(a[i * 4] - b[i * 4]) > OC_DIFF || abs(a[i * 4 + 1] - b[i * 4 + 1]) > OC_DIFF ||
             abs(a[i * 4 + 2] - b[i * 4 + 2]) > OC_DIFF;
    return (float)d / OC_N;
}
static float oc_dark(const uint8_t *a) {
    int d = 0;
    for (int i = 0; i < OC_N; i++) d += a[i * 4] <= 12 && a[i * 4 + 1] <= 12 && a[i * 4 + 2] <= 12;
    return (float)d / OC_N;
}

// The middle of the three pictures read back last: logged when odd.
static void oc_check(void) {
    const uint8_t *b = OC.hist[0], *o = OC.hist[1], *a = OC.hist[2];
    OC.checked++;
    float db = oc_dist(o, b), da = oc_dist(o, a), ba = oc_dist(b, a);
    float dk = oc_dark(o), dkb = oc_dark(b), dka = oc_dark(a);
    int black = dk >= 0.7f && dkb < 0.3f && dka < 0.3f;
    int odd = db >= OC_ODD && da >= OC_ODD && ba <= OC_CALM;
    if (!black && !odd) return;
    if (black) OC.dark++;
    OC.odd++;
    vk_rtsig_odd(OC.hframe[1]);   // MKW_RTSIG: the frames around the next expected ones are sampled
    uint64_t r = 0, g = 0, bl = 0, n = 0;   // mean colour of the samples that differ from both neighbours
    for (int i = 0; i < OC_N; i++) {
        int x = abs(o[i * 4] - b[i * 4]) > OC_DIFF || abs(o[i * 4 + 1] - b[i * 4 + 1]) > OC_DIFF ||
                abs(o[i * 4 + 2] - b[i * 4 + 2]) > OC_DIFF;
        if (!x) continue;
        r += o[i * 4], g += o[i * 4 + 1], bl += o[i * 4 + 2], n++;
    }
    if (OC.odd <= 500)
        rt_log("vk: odd frame %llu (%s): differs from the frames before and after in %.0f%% and %.0f%% of samples, they "
               "from each other in %.0f%%; dark %.0f%% (before %.0f%%, after %.0f%%); changed samples' mean colour "
               "%llu,%llu,%llu; odd so far %llu of %llu (MKW_ODD_CHECK)", (unsigned long long)OC.hframe[1],
               black ? "dark" : "odd", db * 100, da * 100, ba * 100, dk * 100, dkb * 100, dka * 100,
               (unsigned long long)(n ? r / n : 0), (unsigned long long)(n ? g / n : 0), (unsigned long long)(n ? bl / n : 0),
               (unsigned long long)OC.odd, (unsigned long long)OC.checked);
    if (OC.thave[0] && OC.thave[1] && OC.thave[2] && OW.queued < OC_EVENTS) {
        OcEvent *e = malloc(sizeof *e);
        uint8_t *px = malloc(OC_TSZ * 3);
        if (!e || !px) { free(e), free(px); return; }
        memcpy(px, OC.thist, OC_TSZ * 3);
        *e = (OcEvent){OC.hframe[1], px, NULL};
        plat_mutex_lock(&OW.lock);
        if (!OW.started) OW.started = plat_thread_spawn(oc_writer, NULL, "odd frame png", 0) ? 1 : -1;
        if (OW.started > 0) {
            if (OW.tail) OW.tail->next = e;
            else OW.head = e;
            OW.tail = e, OW.queued++;
            plat_cond_signal(&OW.cv);
            e = NULL;
        }
        plat_mutex_unlock(&OW.lock);
        if (e) free(e->px), free(e);
    }
}

// Reads back the slots whose copies are done, in order (present thread).
static void oc_collect(void) {
    uint64_t done = vk_sync_fence_done();
    while (OC.done < OC.next) {
        __typeof__(OC.slot[0]) *s = &OC.slot[OC.done % OC_SLOTS];
        if (s->used && s->value > done) break;
        if (s->used) {
            vmaInvalidateAllocation(vk_ctx()->vma, OC.alloc, 0, VK_WHOLE_SIZE);
            if (OC.tmap) vmaInvalidateAllocation(vk_ctx()->vma, OC.tb_alloc, 0, VK_WHOLE_SIZE);
            memmove(OC.hist[0], OC.hist[1], sizeof OC.hist[0] * 2);
            memmove(OC.thist[0], OC.thist[1], sizeof OC.thist[0] * 2);
            OC.thave[0] = OC.thave[1], OC.thave[1] = OC.thave[2];
            OC.thave[2] = s->thumb && OC.tmap;
            if (OC.thave[2]) memcpy(OC.thist[2], OC.tmap + OC_TSZ * (size_t)(OC.done % OC_SLOTS), OC_TSZ);
            OC.hframe[0] = OC.hframe[1], OC.hframe[1] = OC.hframe[2];
            uint8_t *dst = OC.hist[2];
            memcpy(dst, OC.map + (size_t)(OC.done % OC_SLOTS) * OC_N * 4, OC_N * 4);
            if (s->bgra)
                for (int i = 0; i < OC_N; i++) { uint8_t t = dst[i * 4]; dst[i * 4] = dst[i * 4 + 2]; dst[i * 4 + 2] = t; }
            OC.hframe[2] = s->frame;
            if (++OC.nh >= 3) oc_check();
        }
        s->used = 0;
        OC.done++;
    }
}

// Before the blit of present `frame` (present thread): its samples copied by the upload batch. 0 when not sampled.
static int oc_sample(VkImage src, VkFormat fmt, int w, int h, const int crop[4], uint64_t frame) {
    if (!OC.on) OC.on = cfg_get("MKW_ODD_CHECK") && atoi(cfg_get("MKW_ODD_CHECK")) > 0 ? 1 : -1;
    if (OC.on < 0 || w < OC_W || h < OC_H) return 0;
    int bgra = fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB;
    if (!bgra && fmt != VK_FORMAT_R8G8B8A8_UNORM && fmt != VK_FORMAT_R8G8B8A8_SRGB) {
        static int said;
        if (!said++) rt_log("vk: odd frame check: present format %d is not 8-bit RGBA: not checked", (int)fmt);
        return 0;
    }
    VkCtx *c = vk_ctx();
    if (!OC.buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)OC_N * 4 * OC_SLOTS,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(c->vma, &bi, &ai, &OC.buf, &OC.alloc, &info) != VK_SUCCESS) {
            rt_log("vk: odd frame check off: no memory for its samples");
            OC.on = -1;
            return 0;
        }
        OC.map = info.pMappedData;
        rt_log("vk: odd frame check on: each presented game frame sampled at %dx%d pixels, read back %d presents later "
               "(MKW_ODD_CHECK)", OC_W, OC_H, OC_SLOTS);
    }
    oc_collect();
    __typeof__(OC.slot[0]) *s = &OC.slot[OC.next % OC_SLOTS];
    if (s->used) return 0;   // its copy not read yet (the GPU is OC_SLOTS presents behind): this present goes unchecked
    // the game's picture: the crop rectangle {x, y, w, h} the present blits (vk_present_image), else the whole image
    int cx = 0, cy = 0, cw = w, ch = h;
    if (crop && crop[2] > 0 && crop[3] > 0 && crop[0] >= 0 && crop[1] >= 0 && crop[0] + crop[2] <= w && crop[1] + crop[3] <= h)
        cx = crop[0], cy = crop[1], cw = crop[2], ch = crop[3];
    if (cw < OC_W || ch < OC_H) return 0;
    VkBufferImageCopy r[OC_N];
    for (int i = 0; i < OC_N; i++)
        r[i] = (VkBufferImageCopy){.bufferOffset = (VkDeviceSize)(OC.next % OC_SLOTS) * OC_N * 4 + (VkDeviceSize)i * 4,
                                   .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                   .imageOffset = {cx + (2 * (i % OC_W) + 1) * cw / (2 * OC_W),
                                                   cy + (2 * (i / OC_W) + 1) * ch / (2 * OC_H), 0},
                                   .imageExtent = {1, 1, 1}};
    // the thumbnail target, made once for the present's format (sRGB stays sRGB: the PNG gets the bytes shown)
    VkFormat tf = fmt == VK_FORMAT_R8G8B8A8_SRGB || fmt == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_R8G8B8A8_SRGB
                                                                                    : VK_FORMAT_R8G8B8A8_UNORM;
    if (!OC.th && !OC.th_off) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = tf,
                                .extent = {OC_TW, OC_TH, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ia = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkBufferCreateInfo tbi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = OC_TSZ * OC_SLOTS,
                                  .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ta = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo tinfo;
        if (vmaCreateImage(c->vma, &ci, &ia, &OC.th, &OC.th_alloc, NULL) != VK_SUCCESS) OC.th = VK_NULL_HANDLE;
        else if (vmaCreateBuffer(c->vma, &tbi, &ta, &OC.tb, &OC.tb_alloc, &tinfo) != VK_SUCCESS) OC.tb = VK_NULL_HANDLE;
        else OC.tmap = tinfo.pMappedData, OC.th_fmt = tf, OC.th_fresh = 1;
        if (!OC.tmap) OC.th_off = 1, rt_log("vk: odd frame check: no memory for thumbnails; odd frames are only logged");
    }
    int thumb = OC.tmap && OC.th_fmt == tf;
    VkCommandBuffer cb = vk_upload_begin();
    if (!cb) return 0;
    VkMemoryBarrier2 pre = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                            .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                            .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
    VkDependencyInfo pd = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &pre};
    vkCmdPipelineBarrier2(cb, &pd);
    vkCmdCopyImageToBuffer(cb, src, VK_IMAGE_LAYOUT_GENERAL, OC.buf, OC_N, r);
    if (thumb) {
        VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                    .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                    .srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                    .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                    .oldLayout = OC.th_fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL,
                                    .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = OC.th,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo id = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                               .pImageMemoryBarriers = &ib};
        vkCmdPipelineBarrier2(cb, &id);
        OC.th_fresh = 0;
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .srcOffsets = {{cx, cy, 0}, {cx + cw, cy + ch, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {OC_TW, OC_TH, 1}}};
        vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, OC.th, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL, ib.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        ib.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier2(cb, &id);
        VkBufferImageCopy tc = {.bufferOffset = OC_TSZ * (VkDeviceSize)(OC.next % OC_SLOTS),
                                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {OC_TW, OC_TH, 1}};
        vkCmdCopyImageToBuffer(cb, OC.th, VK_IMAGE_LAYOUT_GENERAL, OC.tb, 1, &tc);
    }
    VkMemoryBarrier2 hb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                           .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo hd = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &hb};
    vkCmdPipelineBarrier2(cb, &hd);
    // Later submissions that write the game's image wait for these reads, as the present's blit makes them wait for
    // its own (gfx_present.c): the game renders 3 frames later into the same image, and without it that frame's first
    // passes could run before these copies, which then read a picture half drawn (sky, karts, road, no scenery). The
    // game's final pass was whole in every frame the detector called odd (rtsigf-3, 22/11/2026); with the barrier, 0, 0
    // and 6 odd frames in three races (war-1..3, the 6 neighbours of a lighting change) against 20-67 in each before.
    // MKW_ODD_CHECK_WAR=0 (or "ab") leaves it out.
    static int war = -1;
    if (war < 0) war = rt_knob("ODD_CHECK_WAR", "1");
    if (RT_KNOB_ON(war)) {
        VkMemoryBarrier2 wb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
        VkDependencyInfo wd = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &wb};
        vkCmdPipelineBarrier2(cb, &wd);
    }
    vk_upload_end();
    vk_upload_flush(0);
    s->frame = frame, s->bgra = bgra, s->used = 1, s->thumb = thumb, s->value = UINT64_MAX;   // its value: the blit's submission below
    OC.next++;
    return 1;
}

static void present_main(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_HIGHEST);
    uint64_t last = 0, last_queued = 0;
    plat_mutex_lock(&pl);
    for (;;) {
        hang_mark(NULL);
        while (!pending) plat_cond_wait(&pcv, &pl);
        hang_mark("present thread: blit and its submission");
        PresentJob j = job;
        pending = 0;
        busy = 1;
        busy_addr = j.addr, busy_size = j.size;
        plat_cond_broadcast(&pcv);
        plat_mutex_unlock(&pl);
        if (flight_on) vk_thumbs_frame(j.frame);
        // Frame generation (vk_framegen.c): the made frames and the game's, all blitted now, each presented below at
        // its time; the blits read only frame generation's own images, written in queue order before them
        VkImage fo[VK_FG_MAX];
        int fw = 0, fh = 0;
        uint64_t step = 0;
        vk_fg_game_frame = j.frame;   // DLSS-G and FSR 3.1 take that frame's depth and motion (vk_temporal.c)
        vk_fg_src_format = j.format;
        uint64_t b0 = kern_now_ns();
        int nf = vk_fg_frame(j.image, j.w, j.h, j.has_crop ? j.crop : NULL, j.at, j.frame, fo, &fw, &fh, &step);
        uint64_t b1 = kern_now_ns();
        int threaded = nf && flip_thread_wanted();
        if (fl_thread) flips_wait_room(threaded ? nf : 0);   // (without: every flip of the thread goes out first)
        if (nf) vk_present_queue(vk_fg_queue());   // the frames were written there: blitted and presented there
        for (int k = 0; k < nf; k++) vk_present_blit_ahead(fo[k], VK_IMAGE_LAYOUT_GENERAL, vk_fg_out_format, fw, fh, NULL);
        vk_present_queue(VK_NULL_HANDLE);
        if (!nf) vk_present_blit(j.image, VK_IMAGE_LAYOUT_GENERAL, j.format, j.w, j.h, j.has_crop ? j.crop : NULL);
        uint64_t f = vk_sync_submit(NULL, 0);   // a timeline value after the blit: deferred destruction waits for the blit too
        {   // how long each present job held the replay's next submission (vk_present_drain): frame generation, blits
            static double fg_sum, bl_sum, mx;
            static unsigned cnt;
            uint64_t b2 = kern_now_ns();
            fg_sum += (b1 - b0) / 1e6, bl_sum += (b2 - b1) / 1e6, cnt++;
            if ((b2 - b0) / 1e6 > mx) mx = (b2 - b0) / 1e6;
            if (cnt == 600) {
                if (nf) rt_log("present: busy per game frame %.2f ms (frame generation %.2f, blits and submit %.2f), max %.2f",
                               (fg_sum + bl_sum) / cnt, fg_sum / cnt, bl_sum / cnt, mx);
                fg_sum = bl_sum = mx = 0, cnt = 0;
            }
        }
        // MKW_ODD_CHECK: the game's picture sampled after the blit was sent, so it reads what the screen got (sampled
        // before, the start's streak frames had no HUD, 21/11/2026); its samples are read once the next present's
        // value is done, which the queue reaches after them
        if (oc_sample(j.image, j.format, j.w, j.h, j.has_crop ? j.crop : NULL, j.frame))
            OC.slot[(OC.next - 1) % OC_SLOTS].value = f + 1;
        if (j.value && f != j.value)
            rt_fatal("vk: the present of frame %llu signalled %llu, queued as %llu", (unsigned long long)j.frame,
                     (unsigned long long)f, (unsigned long long)j.value);
        plat_mutex_lock(&pl);
        busy = 0;
        plat_cond_broadcast(&pcv);
        plat_mutex_unlock(&pl);
        uint64_t t0 = kern_now_ns();
        // with frame generation the first frame at the display time, or now when that has passed, the next ones one
        // step apart: the game's frame goes out last
        uint64_t first = nf && t0 > j.at ? t0 : j.at;
        if (threaded) {
            plat_mutex_lock(&fl_m);
            if (!fl_thread) {
                if (!plat_thread_spawn(flip_main, NULL, "vk flip", 0)) rt_fatal("vk: cannot start the flip thread");
                fl_thread = 1;
            }
            fl_q[(fl_head + fl_n) % 4] = (FlipJob){nf, first, step, j.frame, j.queued, j.at, f};
            fl_n++, fl_images += nf;
            plat_cond_broadcast(&fl_cv);
            plat_mutex_unlock(&fl_m);
            vk_pipeline_autosave();
            plat_mutex_lock(&pl);
            continue;
        }
        frame_jit_slack(j.at, ready_slack(nf ? first : j.at, f));   // MKW_LOW_LATENCY (core/boot/frame_jit.c)
        for (int k = 1; k < nf; k++) {
            wait_until(first + (uint64_t)(k - 1) * step);
            uint64_t rfx = vk_rfx_oob_present_start(j.frame);
            uint64_t id = vk_present_flip();
            vk_rfx_oob_present_end(rfx);
            vk_lat_flip(j.at, k == 1, 0, id);   // MKW_LATENCY: a made frame
        }
        uint64_t target = nf ? first + (uint64_t)(nf - 1) * step : j.at;
        // the game's frame alone: half a refresh before a vblank on the vblank clock (gfx_present.c), so with the tick
        // locked to the display its phase cannot sit on a vblank for the session (MKW_FG_VBLANK=0: at its time)
        static int clock_on = -1;
        if (clock_on < 0) clock_on = !(cfg_get("MKW_FG_VBLANK") && !strcmp(cfg_get("MKW_FG_VBLANK"), "0"));
        if (!nf && clock_on && vk_fg_wanted()) {   // (without frame generation, at its time as in main)
            uint64_t q = vk_present_flip_time(target);
            if (q) target = q;
        }
        wait_until(target);
        uint64_t t1 = kern_now_ns();
        uint64_t pid = vk_rfx_present_start(j.frame);   // Reflex: the game frame's present carries its id
        if (!pid) pid = vk_present_game_id(j.frame);   // (or the vblank phase's measure does)
        vk_lat_flip(j.at, nf <= 1, 1, vk_present_flip_id(pid));   // MKW_LATENCY: the game's own picture
        vk_rfx_present_end(pid);
        // MKW_TRACE=present: one line per present: the host present's interval, the interval of the game's present
        // calls (when the host present went out before back-edge pacing), the wait and how far past its target it went;
        // with frame generation, the game's frame and how many were shown before it
        if (rt_trace & RT_TRACE_PRESENT)
            rt_log("present: frame %llu interval %.3f ms, game %.3f ms, waited %.3f ms, %.3f ms past target, %d made",
                   (unsigned long long)j.frame, last ? (t1 - last) / 1e6 : 0.0,
                   last_queued ? (j.queued - last_queued) / 1e6 : 0.0, (t1 - t0) / 1e6,
                   target && t1 > target ? (t1 - target) / 1e6 : 0.0, nf ? nf - 1 : 0);
        last = t1;
        last_queued = j.queued;
        vk_pipeline_autosave();   // starts the autosave thread once
#ifdef MKW_PS5_NATIVE
        // Pre-acquire the next swapchain image while busy == 0 so PS5 FIFO's 6-16 ms vkAcquireNextImageKHR wait
        // overlaps with replay_thread recording the next frame instead of stalling vk_present_drain (ko-sw16: 29% drain).
        vk_present_preacquire();
#endif
        plat_mutex_lock(&pl);
    }
    return;
}

void vk_present_drain(void) {
    uint64_t p0 = perf_begin();
    plat_mutex_lock(&pl);
    while (pending || busy) plat_cond_wait(&pcv, &pl);
    plat_mutex_unlock(&pl);
    perf_end(PERF_DRAIN, p0);
}

// Wait for the present thread only if its pending or in-flight blit overlaps [lo, lo + size): non-display pool
// finalizes and texture releases (~30,000 / 30 s) no longer stall behind the present blit's queue lock.
static void vk_present_drain_range(uint64_t lo, uint64_t size) {
    if (!lo || !size) return;
    uint64_t hi = lo + size;
    uint64_t p0 = perf_begin();
    plat_mutex_lock(&pl);
    while ((pending && job.size && job.addr < hi && lo < job.addr + job.size) ||
           (busy && busy_size && busy_addr < hi && lo < busy_addr + busy_size))
        plat_cond_wait(&pcv, &pl);
    plat_mutex_unlock(&pl);
    perf_end(PERF_DRAIN, p0);
}

// MKW_BLACK_CHECK (vk_framegen.c): what each recent present showed, by frame, for its log lines about an odd picture:
// whether the game presented another texture that frame or the same texture came out as another Vulkan image
#define SRC_RING 64
static struct { uint64_t frame, serial; const void *mem; VkImage image; int w, h, crop[4]; uint32_t fmt; } src_ring[SRC_RING];
static PlatMutex src_lk = PLAT_MUTEX_INIT;

void vk_present_source_note(uint64_t frame, const tex_t *t, VkImage image, int w, int h, const int crop[4]) {
    plat_mutex_lock(&src_lk);
    src_ring[frame % SRC_RING].frame = frame, src_ring[frame % SRC_RING].serial = t->serial;
    src_ring[frame % SRC_RING].mem = t->mem, src_ring[frame % SRC_RING].image = image;
    src_ring[frame % SRC_RING].w = w, src_ring[frame % SRC_RING].h = h, src_ring[frame % SRC_RING].fmt = t->d.format;
    for (int i = 0; i < 4; i++) src_ring[frame % SRC_RING].crop[i] = crop ? crop[i] : 0;
    plat_mutex_unlock(&src_lk);
}

int vk_present_source_desc(uint64_t frame, char *out, size_t n) {
    plat_mutex_lock(&src_lk);
    int r = src_ring[frame % SRC_RING].frame == frame;
    if (r)
        snprintf(out, n, "present %llu: texture %p serial %llu fmt %#x, image %p %dx%d crop %d,%d %dx%d",
                 (unsigned long long)frame, src_ring[frame % SRC_RING].mem,
                 (unsigned long long)src_ring[frame % SRC_RING].serial, src_ring[frame % SRC_RING].fmt,
                 (void *)src_ring[frame % SRC_RING].image, src_ring[frame % SRC_RING].w, src_ring[frame % SRC_RING].h,
                 src_ring[frame % SRC_RING].crop[0], src_ring[frame % SRC_RING].crop[1], src_ring[frame % SRC_RING].crop[2],
                 src_ring[frame % SRC_RING].crop[3]);
    else
        snprintf(out, n, "present %llu: not kept", (unsigned long long)frame);
    plat_mutex_unlock(&src_lk);
    return r;
}

// The present after the frame count: resolves the image and hands the blit to the present thread. queued: when the game
// presented; value: the timeline value queued for this present (asynchronous replay), 0 for the next one (synchronous).
static void present_image(const tex_t *t, const int crop[4], uint64_t at_ns, uint64_t queued, uint64_t frame,
                          uint64_t value) {
    static volatile int32_t n_skipped;
    if (vk_pt_on()) vk_pt_frame(frame);
    vk_spec_frame(frame);
    vk_exec_present_note(frame);   // before vk_exec_frame_log, which resets the frame's draw counts
    vk_tmp_present(frame);         // the temporal upscalers' frame boundary (vk_temporal.c)
    if (t) vk_tmp_present_size(t->d.width, t->d.height);
    vk_rfx_submitted(frame);       // Reflex: the frame's work is recorded (vk_reflex_frame.c)
    vk_exec_frame_log(t, frame);
    vk_mem_census(frame);
    if (vk_dump_armed) vk_dump_present(frame);
    __atomic_store_n(&gfx_counters.validation_errors, (uint64_t)vk_validation_errors_total(), __ATOMIC_RELAXED);
    const VkTexImage *img = vk_texture_get(t);
    if (!img || !(img->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {
        if (plat_inc32(&n_skipped) <= 8)
            rt_log("vk: present of texture %p (format %#x) skipped: no colour image", (const void *)t, t ? t->d.format : 0);
        if (value) {   // the queued value is still signalled, in order
            vk_present_drain();
            uint64_t f = vk_sync_submit(NULL, 0);
            if (f != value) rt_fatal("vk: skipped present signalled %llu, queued as %llu", (unsigned long long)f, (unsigned long long)value);
        }
        return;
    }
    // The window's format says whether the game draws HDR (RGB10A2 0x3d or RGBA16F 0x29 instead of RGBA8 0x25 when
    // nn::vi says HDR10, gfx_hdr.c): logged at each change
    static uint32_t last_fmt;
    if (t->d.format != __atomic_exchange_n(&last_fmt, t->d.format, __ATOMIC_RELAXED))
        rt_log("vk: present of NVN format %#x (Vulkan %d) from frame %llu", t->d.format, (int)img->format,
               (unsigned long long)frame);
    vk_present_source_note(frame, t, img->image, (int)img->width, (int)img->height, crop);
    PresentJob j = {.image = img->image, .format = img->format, .w = (int)img->width, .h = (int)img->height, .frame = frame,
                    .at = at_ns, .queued = queued, .value = value,
                    .addr = t->mem ? (uintptr_t)t->mem : img->addr, .size = t->L.size ? t->L.size : 1};
    if (crop) {
        j.has_crop = 1;
        for (int i = 0; i < 4; i++) j.crop[i] = crop[i];
    }
    vk_upload_flush(0);   // an upload vk_texture_get just recorded goes before the blit
    plat_mutex_lock(&pl);
    if (!present_thread && !(present_thread = plat_thread_new(present_main, NULL, "vk present")))
        rt_fatal("vk: cannot start the present thread");
    while (pending) plat_cond_wait(&pcv, &pl);   // one present in waiting at most
    job = j;
    pending = 1;
    plat_cond_broadcast(&pcv);
    plat_mutex_unlock(&pl);
    if (rdoc_active()) { vk_present_drain(); rdoc_after_present(frame); }
}

// ---- Asynchronous replay
enum { RI_SUBMIT, RI_PRESENT, RI_RELEASE, RI_TEXREG, RI_SAMPREG };
// A held submission (submit_held): its handles once held_fill gave them (ready, under rl). The replay thread frees it.
typedef struct { int ready, n; uint64_t *h, submit_no; } Held;
typedef struct {
    int kind, n, has_crop, crop[4];
    uint64_t value, submit_no, at, queued;
    uint64_t *h;
    Held *held;         // RI_SUBMIT of a held submission: its handles come in there
    const tex_t *tex;   // RI_RELEASE, RI_TEXREG: a copy the item owns (the game may reuse the object's memory)
    void *reg;          // RI_TEXREG: the view (NULL none) and RI_SAMPREG: the sampler state, copies the item owns
    int id;             // RI_TEXREG, RI_SAMPREG: the slot
    uint32_t reg_at;    // RI_SUBMIT with MKW_REG_LATE: the texture registrations made before it (vk_tex_reg_limit)
} ReplayItem;
#define RQ_CAP 8192   // a frame queues 1 submit and 1 present, up to a few hundred releases and, with
                     // MKW_REG_QUEUED, its texture and sampler registrations
enum { DR_POOL_FINI, DR_MAP_VIRTUAL, DR_TEX_RELEASE, DR_PROG_RELEASE, DR_FINISH, DR_READ_TEXELS, DR_WRITE_TEXELS,
       DR_GUEST_READ, DR_FRAME, DR_FULL, DR_CHECK, DR_N };
static const char *const dr_name[DR_N] = {
    "pool_fini", "map_virtual", "texture_release (queued)", "program_release", "finish", "read_texels (writer fence)",
    "write_texels", "guest_read (writer fence)", "frame bound", "queue full", "check drain"};

static PlatMutex rl = PLAT_MUTEX_INIT;
static PlatCond rcv = PLAT_COND_INIT;   // item queued, item taken, item done
static ReplayItem rq[RQ_CAP];
static int rq_head, rq_n, r_busy, r_started;
static uint64_t r_presents_queued, r_presents_done, r_submit_done, game_frames;

// The id of the frame the game thread is about to simulate: the number its present will get (vk_be_present).
uint64_t vk_be_next_frame_id(void) {
    return (gfx_replay_async() ? __atomic_load_n(&game_frames, __ATOMIC_RELAXED)
                               : __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED)) + 1;
}
// Under rl: calls, calls that waited and the time waited per cause, since the last replay_log line and over the run.
static uint64_t dr_calls[DR_N], dr_waits[DR_N], dr_ns[DR_N], dr_tcalls[DR_N], dr_twaits[DR_N], dr_tns[DR_N];
// MKW_REPLAY_CHECK: ReadTexels compared with a read after a full drain (under rl): checked, differing, differing
// although no submission recorded a write to the texture in between, differing with the queue idle at the first read.
static uint64_t ck_reads, ck_diff, ck_diff_unexplained, ck_diff_idle;

int vk_replay_async(void) {
    static int on = -1;
    if (on < 0) {
        on = cfg_bool("MKW_REPLAY_ASYNC");   // on by default: race 40.0 -> 32.1 and 45.4 -> 35.3 ms (rt-t*), one frame of latency more
        rt_log("vk: replay %s (MKW_REPLAY_ASYNC=%d)",
               on ? "on its own thread, at most one frame behind the game" : "on the submitting thread", on);
    }
    return on;
}

// The front end's view (nvn_api_core.c, nvn_api_cmd.c): replay is asynchronous only on this back end.
// Not the null back end: the Vulkan one, wrapped or not (runtime/gfx/cap: a capture must not change how the run replays).
int gfx_replay_async(void) {
#ifdef MKW_PDIRECT
    if (gfx_backend() == &gfx_pdirect_backend) return 1;
#endif
    return gfx_backend() != &gfx_null_backend && vk_replay_async();
}

// The newest submit number (nvn_submit_count) whose replay is done: recording copies it used may be freed.
uint64_t gfx_replayed_submits(void) {
    if (!gfx_replay_async()) return nvn_submit_count();
#ifdef MKW_PDIRECT
    if (gfx_backend() == &gfx_pdirect_backend) return pd_replayed_submits();
#endif
    plat_mutex_lock_shared(&rl);
    uint64_t v = r_submit_done;
    plat_mutex_unlock_shared(&rl);
    return v;
}

void nvn_pin_sweep_point(void);   // nvn_api_cmd.c

static uint64_t submit_sync(const uint64_t *handles, int n) {
    vk_sync_start();
    vk_present_drain();
    vk_texture_new_submit();
    return vk_sync_submit(handles, n);
}

// The replay reached a held submission: its handles come when the other queue's submit that its waits need does
// (nvn_qorder.c). After MKW_QUEUE_HOLD_MS (50) without them the front end lets it go as it stands, its waits broken.
// 3 (Hookshot's first) was too short once the replay got faster: on a 6-core Zen 4 (12 threads, RX 7600) in a 3-player
// race it let go 760-1760 waits per 1,500 submits (none on v0.1.18), and the views drew with each other's distance fog,
// the sky and the far scenery flickering; at 30 and 100 none were let go, the longest wait was 32 ms and the speed the
// same. Replay thread, rl not held.
static uint64_t hd_items, hd_waited, hd_forced, hd_ns, hd_max_ns, hd_presents, hd_drains;
static void held_wait(Held *h) {
    static int hold_ms = -1;
    if (hold_ms < 0) hold_ms = cfg_get("MKW_QUEUE_HOLD_MS") ? atoi(cfg_get("MKW_QUEUE_HOLD_MS")) : 50;
    plat_mutex_lock(&rl);
    uint64_t t0 = kern_now_ns(), d = 0;
    hd_items++;
    if (!h->ready) hd_waited++;
    while (!h->ready) {
        d = kern_now_ns() - t0;
        uint64_t limit = (uint64_t)hold_ms * 1000000u;
        if (d < limit) {
            plat_cond_wait_ns(&rcv, &rl, limit - d);
            continue;
        }
        hd_forced++;
        plat_mutex_unlock(&rl);
        gfx_held_force();
        plat_mutex_lock(&rl);
    }
    d = kern_now_ns() - t0;
    hd_ns += d;
    if (d > hd_max_ns) hd_max_ns = d;
    plat_mutex_unlock(&rl);
}

// MKW_REPLAY_CORE (default 1 with 6 physical cores or more and SMT, else 0; "ab" switches it with the A/B blocks): the
// replay thread alone on the last physical core (one of its logical processors, the sibling left idle) and every other
// thread off that core. Hookshot measured the replay ~1.7x slower sharing a core with the game's threads; the
// replay's recording is on the race frame's critical path (frame-carrera). rc-ab1..4
// (6 cores with SMT, Radeon 660M, 08/11/2026): race frame -1.17 ms (means), -1.03 (medians) with the scene balanced.
// wrc1/wrc1i (i5-8400, 6 cores without SMT, GTX 1050 Ti): +4.8 ms, a whole core taken from the game's threads. Fewer
// cores were not measured. The core is the last of the fastest ones (plat_cpu_fast): the last core alone was an
// efficiency core on a hybrid CPU, processor 27 of an i7-14700F at 4.2 GHz against 5.4, and the race frame took
// +4.0 ms (means, +5.1 medians, scene balanced: rc1/rc1i, RX 6700 XT, 16/11/2026) against the replay thread left
// unpinned. The others are every processor but those of that core (plat_cpu_core_of): taking the lower-numbered ones
// assumed SMT siblings numbered together, which AMD's are not on Linux (0 and 16 on 16 cores), and left the game's
// threads half the processors there. A fast core is taken only when FAST_CORES_MIN fast processors are left besides
// it: on a CPU with 4 P-cores and 4 E-cores (12 processors) it left the game's threads and the recording chunks 3
// P-cores, and the game went from 30 fps in 0.1.12 (replay on the last E-core) to 18 (#497, RTX 3050 laptop, Linux);
// there the last physical core is kept, as before. Applied at each present, on the replay thread.
// MKW_FAST_CORES (default 1 on Linux with a hybrid CPU and FAST_CORES_MIN fast processors to spare, else 0; "ab"): the
// frame's threads (the game's, the recording chunks, the recorder, the completion and shadow threads, the render
// thread) on the fastest cores only (plat_cpu_fast), the replay core aside; background work (pipeline builds,
// prewarming, video decoding: plat_thread_background) keeps every processor. On an i7-14700F (8 P-cores, 12 E-cores; RX
// 6700 XT, RADV with the clock held at peak by MKW_GPU_CLOCKS, game 1.8.0 at 1280x720, race at a fixed 60 fps, no GPU
// memory cap; fc-gc2 and its inverted twin, 17/11/2026) every window with it ran at the 16.67 ms cap, against 12 of 34
// over 17.5 ms without it; the slowest frame of a 60-frame window 20.0 ms against 26.7 (means), the replay thread's
// recording -1.6 ms, the frame -0.68 ms (means, scene balanced; -0.16 medians, most windows being at the cap both
// ways). Before the clock was held (fc-ab1/fc-ab2 and twins, 16/11) the frame was ~20 ms and took 3.9 ms less (medians;
// 6.3 means). By default only when at least FAST_CORES_MIN fast processors are left besides the replay core: 14 on that
// i7, but 2 on an i5-1235U (2 P-cores), 3 on Lunar Lake (4 P-cores without SMT), 6 on a Ryzen AI 9 HX 370 (4 Zen 5
// cores), where the game's ~95 threads and the recording would most likely lose more than the E-cores' slower clock
// costs them. 8 is a hypothesis, not a measurement: no CPU with few P-cores was tried. With the replay thread kept on
// a slow core for want of fast ones (#497) it stays off: 0.1.12's split, the one measured there. Off on Windows until measured
// there: its scheduler places threads by their activity, and its process mask would also hold the background threads.
// PS5: off by default until a console A/B (MKW_AB with MKW_REPLAY_CORE=ab) shows a gain; MKW_FAST_CORES too (no hybrid CPU). Before 14/11/2026 the pin
// never applied there (the affinity calls failed, ps5_threads.c). A title runs on CPUs 0-12, siblings numbered 2k and
// 2k+1, and CPU 12's sibling is the system's: the replay takes CPU 10, and CPUs 10 and 11 leave the others' mask.
#define FAST_CORES_MIN 8
// MKW_SUBMIT_APART (default 1; 0 the old placement; "ab" in the B blocks only): the threads "vk submit" and "vk present"
// with the frame's threads, not on the replay thread's processor. On Linux a thread starts on its creator's
// processors, and both are started by the replay thread after it has pinned itself (the first part to defer, the
// first present), so they shared its one processor: on an i7-14700F in a Grand Prix run, "vk replay", "vk submit" and
// "vk present" on processor 14, every other frame thread on 0-13 (aff2, 18/11/2026). Each submit then waits for the
// replay thread to give up its processor, so the replay thread sent more parts itself (vk_sync_parts_flush). In-run A/B
// and its inverted twin (sb-ab0, sb-ab1, 18/11/2026, Grand Prix, 60 s): a part waited 34-39 us from its deferral to
// its vkQueueSubmit2 together, 11-13 us apart; others than the submit thread sent 9.0-10.4 % of the parts together,
// 1.5-2.3 % apart. The frame the same (-0.00 ms, scene balanced): that machine holds the 60 fps cap with the replay
// thread at ~6.5 ms; a CPU the frame waits on (the 660M) was not measured. The present thread is not measured on its
// own. They are moved by handle, at each change and when one starts (the next frame: one frame on the replay's
// processor).
static void helpers_place(uint64_t mask) {
    PlatThread *h[2] = {vk_sync_submit_thread(), present_thread};
    for (int i = 0; i < 2; i++)
        if (h[i]) plat_thread_affinity(h[i], mask);
}

static void replay_core(void) {
    static int mode = -1, fmode = 0, smode = 0, applied = 0, placed = 0, c = -1;
#ifdef __PROSPERO__
    static int ccx_mode = 0;
    static uint64_t ccx0, ccx1;
#endif
    static uint64_t all, own, fast, own_core;
    if (mode < 0) {
        uint64_t first;
        int cores = plat_cpu_cores(&all, &first);
        fast = plat_cpu_fast() & all;
#ifdef __PROSPERO__
        // MKW_PS5_CCX (default 0; 1 on; "ab" in the B blocks): partition the PS5's two Zen 2 CCXs so the game's
        // 6 virtual cores stay on CCX-0 (CPUs 0-7, shared L3) and the Vulkan replay, parallel chunk workers, submit
        // and present threads run on CCX-1 (CPUs 8-12, shared L3) instead of bouncing cache lines across CCXs. The
        // other runtime threads (logs, audio, the hang watch...) keep every processor.
        ccx_mode = rt_knob("PS5_CCX", "0");
        ccx0 = all & 0x00ffull;
        ccx1 = all & 0x1f00ull;
        if (ccx_mode && ccx0 && ccx1) {
            mode = 0;
            rt_log("vk: PS5 CCX partition: game on CCX-0 (%#llx), Vulkan replay/chunks/helpers on CCX-1 (%#llx)%s "
                   "(MKW_PS5_CCX)", (unsigned long long)ccx0, (unsigned long long)ccx1,
                   ccx_mode == 2 ? " in the B blocks" : "");
        } else {
            ccx_mode = 0;
            mode = rt_knob("REPLAY_CORE", "0");
            for (int k = 31; k >= 0 && c < 0; k--)
                if ((all >> (2 * k) & 3) == 3) c = 2 * k;
            if (mode && cores >= 2 && c >= 0) {
                own = 1ull << c, own_core = 3ull << c;
                rt_log("vk: the replay thread alone on processor %d, the others off its core%s (MKW_REPLAY_CORE)", c,
                       mode == 2 ? " in the B blocks" : "");
#else
        mode = rt_knob("REPLAY_CORE", cores >= 6 && __builtin_popcountll(all) > cores ? "1" : "0");
        if (mode && cores >= 2) {
            uint64_t ff = fast & first, pick = first;
            if (ff && ff != first) {   // a hybrid CPU: its fast cores, if enough are left for the frame's threads
                int spare = __builtin_popcountll(fast & ~plat_cpu_core_of(63 - __builtin_clzll(ff)));
                if (spare >= FAST_CORES_MIN) pick = ff;
                else rt_log("vk: replay core: only %d fast processors would be left besides a fast one, %d needed: the "
                            "last physical core instead (MKW_REPLAY_CORE)", spare, FAST_CORES_MIN);
            } else if (ff) {
                pick = ff;
            }
            c = 63 - __builtin_clzll(pick);
            own = 1ull << c, own_core = plat_cpu_core_of(c);
            rt_log("vk: the replay thread alone on processor %d (the last of %d %s cores), the others off its core%s "
                   "(MKW_REPLAY_CORE)", c, __builtin_popcountll(pick), pick == first ? "physical" : "fastest",
                   mode == 2 ? " in the B blocks" : "");
#endif
            smode = rt_knob("SUBMIT_APART", "1");
            rt_log("vk: vk submit and vk present %s (MKW_SUBMIT_APART)",
                   smode == 2 ? "with the frame's threads in the B blocks, on the replay's processor in the A blocks"
                   : smode ? "with the frame's threads, off the replay's processor" : "on the replay's processor");
        } else {
            mode = 0;
        }
#ifdef __PROSPERO__
        }
#endif
        if (fast && fast != all) {
            int left = __builtin_popcountll(mode ? fast & ~own_core : fast);
#if defined(_WIN32) || defined(__PROSPERO__)
            int def = 0;
#else
            int def = left >= FAST_CORES_MIN && (!mode || own & fast);   // the replay core fast: enough to spare
#endif
            fmode = rt_knob("FAST_CORES", def ? "1" : "0");
            if (fmode)
                rt_log("vk: the frame's threads on %d fast processors (%#llx, the replay core's aside), background "
                       "work on all %d (MKW_FAST_CORES%s)", left, (unsigned long long)fast,
                       __builtin_popcountll(all), fmode == 2 ? ", in the B blocks" : "");
            else if (left < FAST_CORES_MIN)
                rt_log("vk: the frame's threads on every processor: only %d fast ones besides the replay core, the "
                       "default needs %d (MKW_FAST_CORES=1 forces it)", left, FAST_CORES_MIN);
        }
    }
#ifdef __PROSPERO__
    if (ccx_mode) {
        int on = RT_KNOB_ON(ccx_mode);
        int helpers = !!vk_sync_submit_thread() + !!present_thread + (vk_exec_par_thread_count() << 2);
        if (on == applied && helpers == placed) return;
        if (on != applied) {
            // The game's threads on CCX-0, every other one where it likes (not the whole process on CCX-0: that froze
            // the game, ps5_threads.c plat_guest_affinity), the replay on CCX-1.
            plat_process_affinity(all);
            plat_guest_affinity(on ? ccx0 : 0);
            plat_thread_affinity(NULL, on ? ccx1 : all);
        }
        helpers_place(on ? ccx1 : all);
        vk_exec_par_affinity(on ? ccx1 : all);
        applied = on, placed = helpers;
        return;
    }
#endif
    int on = RT_KNOB_ON(mode), fon = fmode ? RT_KNOB_ON(fmode) : 0, son = smode ? RT_KNOB_ON(smode) : 0,
        state = on | fon << 1 | son << 2, helpers = !!vk_sync_submit_thread() + !!present_thread;
    if (state == applied && helpers == placed) return;
    uint64_t base = fon ? fast : all, others = on ? base & ~own_core : base;
    if (state != applied) {
        plat_process_affinity(others);
        plat_thread_affinity(NULL, on ? own : base);
    }
    if (mode) helpers_place(on && !son ? own : others);
    applied = state, placed = helpers;
}

// MKW_REPLAY_DELAY_US (a measurement, default 0): the replay thread waits that long before each
// submission, so a capture's replay (--replay with MKW_REPLAY_ASYNC=1) restores the memory the game wrote after a submit
// while that submit is still to be recorded, as the game's threads do in a run.
static _Thread_local int on_replay_thread;   // vk_be_held_fill: no capture there (held_wait's forced fills)
static uint64_t gate_cpu, gate_draws, gate_frames, gate_t0;                // MKW_GATE=1 (gate_ops.h): as "pdirect: frame"
static void gate_log(uint64_t frame) {
    const uint64_t now = kern_now_ns();
    gate_frames++;
    gate_present(frame);
    if (!gate_on() && !gate_ops_on()) return;
    if (!gate_t0) { gate_t0 = now, gate_cpu = gate_draws = gate_frames = 0; return; }
    if (now - gate_t0 < 5000000000ull) return;
    rt_log("gate: frame %llu: %.2f ms a frame, %.0f draws, CPU time of submissions %.2f ms (%.3f us a draw)", (unsigned long long)frame, (double)(now - gate_t0) / 1e6 / (double)gate_frames,
           (double)gate_draws / (double)gate_frames, (double)gate_cpu / 1e6 / (double)gate_frames, (double)gate_cpu / 1e3 / (double)(gate_draws ? gate_draws : 1));
    gate_ops_log(frame, gate_frames);
    gate_t0 = now, gate_cpu = gate_draws = gate_frames = 0;
}
static void replay_main(void *arg) {
    (void)arg;
    on_replay_thread = 1;
    plat_thread_priority(PLAT_PRIO_ABOVE_NORMAL);
    perf_replay_thread();
    const char *de = cfg_get("MKW_REPLAY_DELAY_US");
    uint64_t delay_ns = de ? strtoull(de, NULL, 10) * 1000 : 0;
    if (delay_ns) rt_log("vk: the replay waits %llu us before each submission (MKW_REPLAY_DELAY_US)", (unsigned long long)(delay_ns / 1000));
    plat_mutex_lock(&rl);
    for (;;) {
        int64_t w0 = vk_tl_on() > 0 ? (int64_t)plat_now_ns() : 0;
        hang_mark(NULL);   // waiting for work: idle, not hung
        while (!rq_n) plat_cond_wait(&rcv, &rl);
        int64_t w1 = w0 ? (int64_t)plat_now_ns() : 0;
        if (w0) vk_tl_replay_time(VK_TL_IDLE, w1 - w0);
        ReplayItem it = rq[rq_head];
        rq_head = (rq_head + 1) % RQ_CAP;
        rq_n--;
        r_busy = 1;
        plat_cond_broadcast(&rcv);
        plat_mutex_unlock(&rl);
        hang_mark(it.kind == RI_SUBMIT ? "replay: a submission" : it.kind == RI_PRESENT ? "replay: a present"
                  : it.kind == RI_RELEASE ? "replay: a texture release" : "replay: a registration");
        if (it.kind == RI_SUBMIT && it.held) {
            held_wait(it.held);
            it.h = it.held->h, it.n = it.held->n;
            if (it.held->submit_no > it.submit_no) it.submit_no = it.held->submit_no;   // it holds work submitted since
            free(it.held);
        }
        if (it.kind == RI_SUBMIT) {
            if (delay_ns) plat_wait_ns(delay_ns);
            __atomic_store_n(&vk_replay_submit, it.submit_no, __ATOMIC_RELAXED);   // shadow syncs apply captures up to it
            vk_tl_replay(it.value, 0);
            vk_tex_reg_limit = it.reg_at;
            const uint64_t gate_c0 = gate_on() ? plat_self_cpu_ns() : 0, gate_d0 = vk_exec_frame.draws_seen;
            if (gate_ops_on()) for (int i = 0; i < it.n; i++) gate_ops_walk(nvn_op_first(it.h[i]), 0);
            uint64_t f = submit_sync(it.h, it.n);
            gate_cpu += gate_on() ? plat_self_cpu_ns() - gate_c0 : 0, gate_draws += vk_exec_frame.draws_seen - gate_d0;
            vk_tex_reg_limit = 0;
            nvn_pin_sweep_point();   // the replay state is this thread's (nvn_api_cmd.c)
            vk_tl_replay(it.value, 1);
            if (f != it.value)
                rt_fatal("vk: replayed submission signalled %llu, queued as %llu", (unsigned long long)f,
                         (unsigned long long)it.value);
            free(it.h);
        } else if (it.kind == RI_RELEASE) {
            if (it.tex && it.tex->mem)
                vk_present_drain_range((uintptr_t)it.tex->mem, it.tex->L.size ? it.tex->L.size : 1);
            vk_texture_release(it.tex);
            free((void *)it.tex);
        } else if (it.kind == RI_TEXREG) {
            vk_texture_register(it.id, it.tex, it.reg);
            free((void *)it.tex), free(it.reg);
        } else if (it.kind == RI_SAMPREG) {
            vk_sampler_register(it.id, it.reg);
            free(it.reg);
        } else {
            replay_core();
            vk_pstate_frame();
            uint64_t frame = __atomic_add_fetch(&gfx_counters.frames, 1, __ATOMIC_RELAXED);
            present_image(it.tex, it.has_crop ? it.crop : NULL, it.at, it.queued, frame, it.value);
            gate_log(frame);
            vk_tl_present(it.value, frame);
            vk_texture_spin_update();
        }
        if (w0) vk_tl_replay_time(it.kind == RI_SUBMIT ? VK_TL_SUBMIT : it.kind == RI_RELEASE ? VK_TL_RELEASE
                                  : it.kind == RI_PRESENT ? VK_TL_PRESENT : VK_TL_REG, (int64_t)plat_now_ns() - w1);
        plat_mutex_lock(&rl);
        // Only presents count: a release counted as one let the frame bound (vk_be_present) pass while the replay was
        // still a frame or more behind (a frame queues up to a few hundred releases).
        if (it.kind == RI_SUBMIT) r_submit_done = it.submit_no;
        else if (it.kind == RI_PRESENT) r_presents_done++;
        r_busy = 0;
        plat_cond_broadcast(&rcv);
    }
    return;
}

static void wait_counted(int why, uint64_t t0) {   // rl held
    uint64_t d = kern_now_ns() - t0;
    dr_waits[why]++, dr_twaits[why]++;
    dr_ns[why] += d, dr_tns[why] += d;
    perf_end(PERF_DRAIN, t0);
}

// A guest thread waiting for the replay gives its virtual core up, as around any blocking host wait (NVN_BLOCKING):
// guest_read (memcpy, pool invalidate), pool and texture finalize run without it, and a drain lasts up to a replay.
// Called and returning with rl held; rl is not held while the core is taken back.
static int core_away_unlocked(void) {
    plat_mutex_unlock(&rl);
    int away = kern_core_away();
    plat_mutex_lock(&rl);
    return away;
}
static void core_back_unlocked(int *away) {
    if (!*away) return;
    plat_mutex_unlock(&rl);
    kern_core_back(away);
    plat_mutex_lock(&rl);
}

// Queues an item (waits while the queue is full) and returns its value, reserved under rl so values follow queue order.
static int reg_late(void);
static uint64_t replay_enqueue(ReplayItem *it) {
    plat_mutex_lock(&rl);
    if (!r_started) {
        if (!plat_thread_spawn(replay_main, NULL, "vk replay", 0)) rt_fatal("vk: cannot start the replay thread");
        r_started = 1;
    }
    // rl is dropped while the core is taken back, and another thread may fill the queue again meanwhile: check again.
    while (rq_n == RQ_CAP) {
        uint64_t p0 = perf_begin();
        dr_calls[DR_FULL]++, dr_tcalls[DR_FULL]++;
        int away = core_away_unlocked();
        while (rq_n == RQ_CAP) plat_cond_wait(&rcv, &rl);
        wait_counted(DR_FULL, p0);
        core_back_unlocked(&away);
    }
    it->value = it->kind == RI_SUBMIT || it->kind == RI_PRESENT ? vk_sync_reserve() : 0;   // the others signal nothing
    if (it->kind == RI_SUBMIT && reg_late()) it->reg_at = vk_texture_reg_serial();
    if (it->kind == RI_SUBMIT) vk_tl_sub(it->value);   // before the replay thread can take it
    rq[(rq_head + rq_n) % RQ_CAP] = *it;
    rq_n++;
    plat_cond_broadcast(&rcv);
    plat_mutex_unlock(&rl);
    return it->value;
}

// Returns once every queued item was replayed and submitted. Back-end entries only: the replay thread never calls them.
static void replay_drain(int why) {
    if (!gfx_replay_async()) return;
    int let_go = gfx_held_force();   // (held work waits for a submit that may come only after this returns)
    plat_mutex_lock(&rl);
    hd_drains += (uint64_t)let_go;
    dr_calls[why]++, dr_tcalls[why]++;
    if (rq_n || r_busy) {
        uint64_t p0 = perf_begin();
        int away = core_away_unlocked();
        while (rq_n || r_busy) plat_cond_wait(&rcv, &rl);
        wait_counted(why, p0);
        core_back_unlocked(&away);
    }
    plat_mutex_unlock(&rl);
}

// What made the game wait for the replay: since the last line (every 1800 game frames), or over the run (at exit).
static void replay_log(uint64_t frame, int total) {
    char buf[1024];
    int k = 0;
    plat_mutex_lock(&rl);
    const uint64_t *c = total ? dr_tcalls : dr_calls, *w = total ? dr_twaits : dr_waits, *t = total ? dr_tns : dr_ns;
    for (int i = 0; i < DR_N && k < (int)sizeof buf - 96; i++)
        if (c[i] || w[i])
            k += snprintf(buf + k, sizeof buf - (size_t)k, "%s %s %llu calls, %llu waited %.1f ms", k ? ";" : "", dr_name[i],
                          (unsigned long long)c[i], (unsigned long long)w[i], t[i] / 1e6);
    if (ck_reads && k < (int)sizeof buf - 128)
        k += snprintf(buf + k, sizeof buf - (size_t)k, "; check (run): %llu reads, %llu differ, %llu without a recorded write, %llu with the queue idle",
                      (unsigned long long)ck_reads, (unsigned long long)ck_diff, (unsigned long long)ck_diff_unexplained,
                      (unsigned long long)ck_diff_idle);
    if (hd_items && k < (int)sizeof buf - 200)   // (run totals)
        k += snprintf(buf + k, sizeof buf - (size_t)k, "; held submissions (run): %llu, %llu reached empty, %llu let go "
                      "after MKW_QUEUE_HOLD_MS, waited %.1f ms (%.2f at most); waits let go at presents %llu, at drains "
                      "%llu", (unsigned long long)hd_items, (unsigned long long)hd_waited, (unsigned long long)hd_forced,
                      hd_ns / 1e6, hd_max_ns / 1e6, (unsigned long long)hd_presents, (unsigned long long)hd_drains);
    memset(dr_calls, 0, sizeof dr_calls);
    memset(dr_waits, 0, sizeof dr_waits);
    memset(dr_ns, 0, sizeof dr_ns);
    plat_mutex_unlock(&rl);
    rt_log("vk: replay queue %s frame %llu:%s", total ? "over the run to" : "at", (unsigned long long)frame,
           k ? buf : " no waits");
}

// The run total, once: the game exits through prof_write (boot.c _exit, the window close), probes through
// vk_backend_shutdown.
void gfx_exit_log(void) {
    static int32_t done;
    if (gfx_replay_async() && r_started && !plat_xchg32(&done, 1)) replay_log(game_frames, 1);
}

static void vk_be_present(const tex_t *t, const int crop[4], uint64_t at_ns) {
    vk_sync_start();
    if (vk_glyphs_due()) {   // the button icons changed: their sheet goes up again, as a WriteTexels would
        replay_drain(DR_WRITE_TEXELS);
        vk_present_drain();
        vk_glyphs_redo();
    }
    if (!gfx_replay_async()) {
        uint64_t frame = __atomic_add_fetch(&gfx_counters.frames, 1, __ATOMIC_RELAXED);
        perf_present(frame);   // before vk_exec_frame_log, which resets the frame's exec counts the flight recorder reads
        present_image(t, crop, at_ns, kern_now_ns(), frame, 0);
        return;
    }
    // Held work goes before the present as it stands (nvn_qorder.c): on the console the present is the main queue's and
    // does not wait for a worker queue stopped at a wait (one stopped at the end of a frame is let on only by the next
    // frame's first submit); behind it on our one queue, the frame would show the next one's work begun.
    int let_go = gfx_held_force();
    // Frame bound: the replay thread handled the previous present before this one is queued.
    plat_mutex_lock(&rl);
    hd_presents += (uint64_t)let_go;
    dr_calls[DR_FRAME]++, dr_tcalls[DR_FRAME]++;
    if (r_presents_done < r_presents_queued) {
        uint64_t p0 = perf_begin();
        while (r_presents_done < r_presents_queued) plat_cond_wait(&rcv, &rl);
        wait_counted(DR_FRAME, p0);
    }
    r_presents_queued++;
    plat_mutex_unlock(&rl);
    uint64_t frame = ++game_frames;
    perf_present(frame);
    if (frame % 1800 == 0) replay_log(frame, 0);
    ReplayItem it = {.kind = RI_PRESENT, .tex = t, .at = at_ns, .queued = kern_now_ns()};
    if (crop) {
        it.has_crop = 1;
        for (int i = 0; i < 4; i++) it.crop[i] = crop[i];
    }
    replay_enqueue(&it);
}

// vk_pipeline.c drops a released program's pipelines here.
WEAK void vk_program_release(const prog_t *p) { (void)p; }

static int vk_be_pool_init(pool_t *p) { vk_sync_start(); return vk_pool_init(p); }
// By the NVN rule the game finalizes a pool only after waiting for the GPU's last use of it, so no queued replay
// submission still names it (verified by n_gone_hits in vk_memory.c). Draining the replay queue on imported pools
// stalled the game thread 15-50 ms (~1,500 ms / 30 s) behind unrelated zone-entry precheck_make bursts (ko-sw14).
// MKW_POOL_FINI_DRAIN=1 restores the drain for diagnosis; vk_pool_fini still waits for the pool's own last_fence.
static void vk_be_pool_fini(pool_t *p) {
    static int drain_on = -1;
#ifdef MKW_PS5_NATIVE
    if (drain_on < 0) drain_on = rt_knob("POOL_FINI_DRAIN", "0");
#else
    if (drain_on < 0) drain_on = rt_knob("POOL_FINI_DRAIN", "1");
#endif
    vk_sync_start();
    if (RT_KNOB_ON(drain_on) && vk_pool_needs_drain(p)) replay_drain(DR_POOL_FINI);
    else if (gfx_replay_async()) {
        plat_mutex_lock(&rl);
        dr_calls[DR_POOL_FINI]++, dr_tcalls[DR_POOL_FINI]++;
        plat_mutex_unlock(&rl);
    }
    if (p && p->mem && p->size) vk_present_drain_range((uintptr_t)p->mem, p->size);
    vk_pool_fini(p);
}
// MapVirtual changes the page table at the call, as NVN does on the CPU timeline; the game remaps pages only once the
// GPU is done with them. A drain made the loading wait for the queued replays, 94 times and 2.4 s over a course load
// (rt-u1). MKW_MAPV_DRAIN=1 drains as before (the queued replays then resolve with the old mapping).
static void vk_be_mapv_drain(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("MAPV_DRAIN", "0");
    if (RT_KNOB_ON(on)) replay_drain(DR_MAP_VIRTUAL);
    else if (gfx_replay_async()) {
        plat_mutex_lock(&rl);
        dr_calls[DR_MAP_VIRTUAL]++, dr_tcalls[DR_MAP_VIRTUAL]++;
        plat_mutex_unlock(&rl);
    }
}
static int vk_be_pool_map_virtual(pool_t *v, int n, const void *requests) {
    vk_sync_start();
    vk_be_mapv_drain();
    vk_present_drain();
    return vk_pool_map_virtual(v, n, requests);
}
// MKW_REG_QUEUED (default 0; a measurement until the flicker it targets is shown gone): texture and sampler slots
// registered in queue order, as releases are. Applied at once, a replay a few submits behind the game resolved a slot
// to what the game registered there for a later frame: a target not rendered yet has no image and binds a stand-in
// (the title's shadow map did the same between chunks, grabacion-paralela).
static int reg_queued(void) {
    static int on = -1;
    if (on < 0) on = cfg_get("MKW_REG_QUEUED") && atoi(cfg_get("MKW_REG_QUEUED"));
    return on && gfx_replay_async();
}
// MKW_REG_LATE=1 (a measurement): with the registrations applied at once, which lookups of the replay see one made after
// their submission (vk_tex_slots.c late_note)
static int reg_late(void) {
    static int on = -1;
    if (on < 0) {
        on = cfg_get("MKW_REG_LATE") && atoi(cfg_get("MKW_REG_LATE")) > 0 && !reg_queued() && gfx_replay_async();
        if (on) rt_log("vk: slot lookups of a registration made after their submission logged per frame (MKW_REG_LATE)");
    }
    return on;
}
static void vk_be_texture_register(int id, const tex_t *t, const view_t *v) {
    vk_sync_start();
    if (!reg_queued()) {
        vk_texture_register(id, t, v);
        return;
    }
    tex_t *tc = malloc(sizeof *tc);
    view_t *vc = v ? malloc(sizeof *vc) : NULL;
    if (!tc || (v && !vc)) rt_fatal("vk: out of memory (replay queue)");
    *tc = *t;
    if (v) *vc = *v;
    ReplayItem it = {.kind = RI_TEXREG, .tex = tc, .reg = vc, .id = id};
    replay_enqueue(&it);
}
static void vk_be_sampler_register(int id, const samp_par *s) {
    vk_sync_start();
    if (!reg_queued()) {
        vk_sampler_register(id, s);
        return;
    }
    samp_par *sc = malloc(sizeof *sc);
    if (!sc) rt_fatal("vk: out of memory (replay queue)");
    *sc = *s;
    ReplayItem it = {.kind = RI_SAMPREG, .reg = sc, .id = id};
    replay_enqueue(&it);
}
// Asynchronous: the release is queued behind the submissions before it, so their replay still resolves the texture's
// slots to its image (a released slot follows another live texture at the storage), and the ones after it see it
// released, the order of the synchronous replay. vk_texture_release reads only the object's key fields: a copy.
static void vk_be_texture_release(const tex_t *t) {
    vk_sync_start();
    if (!gfx_replay_async()) {
        vk_present_drain();
        vk_texture_release(t);
        return;
    }
    if (!t || !t->mem) return;
    tex_t *copy = malloc(sizeof *copy);
    if (!copy) rt_fatal("vk: out of memory (replay queue)");
    *copy = *t;
    ReplayItem it = {.kind = RI_RELEASE, .tex = copy};
    plat_mutex_lock(&rl);
    dr_calls[DR_TEX_RELEASE]++, dr_tcalls[DR_TEX_RELEASE]++;
    plat_mutex_unlock(&rl);
    replay_enqueue(&it);
}
static void vk_be_program_release(const prog_t *p) { replay_drain(DR_PROG_RELEASE); vk_program_release(p); }
// Asynchronous: the handles (nvn_submit_prepare_async ran under the front end's submit lock) are copied and queued;
// the value returned is the one the replay will signal.
static uint64_t vk_be_submit(const uint64_t *handles, int n) {
    if (!gfx_replay_async()) {
        uint64_t f = submit_sync(handles, n);
        nvn_pin_sweep_point();
        return f;
    }
    vk_sync_start();
    ReplayItem it = {.kind = RI_SUBMIT, .n = n, .submit_no = nvn_submit_count()};
    vk_mem_shadow_capture(it.submit_no);   // before the replay can sync for it
    vk_usnap_take(handles, n);              // MKW_USNAP_AT_SUBMIT: the uniform blocks as the submit finds them
    if (n > 0) {
        it.h = malloc(sizeof *it.h * (size_t)n);
        if (!it.h) rt_fatal("vk: out of memory (replay queue)");
        memcpy(it.h, handles, sizeof *it.h * (size_t)n);
    }
    return replay_enqueue(&it);
}
static uint64_t vk_be_submit_held(void **slot) {
    vk_sync_start();
    Held *h = calloc(1, sizeof *h);
    if (!h) rt_fatal("vk: out of memory (held submission)");
    *slot = h;
    ReplayItem it = {.kind = RI_SUBMIT, .submit_no = nvn_submit_count(), .held = h};
    vk_mem_shadow_capture(it.submit_no);
    return replay_enqueue(&it);
}
static void vk_be_held_fill(void *slot, const uint64_t *handles, int n) {
    Held *h = slot;
    uint64_t *c = n > 0 ? malloc(sizeof *c * (size_t)n) : NULL;
    if (n > 0 && !c) rt_fatal("vk: out of memory (replay queue)");
    if (n > 0) memcpy(c, handles, sizeof *c * (size_t)n);
    // Capture shadowed pools before waking the replay thread: nvn_qorder_submit fills held slots before
    // submit()/submit_held() captures the triggering submit, and a present's gfx_held_force fills them without a submit
    // call. Not on the replay thread (held_wait letting a slot go after MKW_QUEUE_HOLD_MS): a copy there sits on the
    // race frame's critical path and would read the game's memory while its thread writes it, not at a submit. That
    // slot replays with the captures the game's submits made, as it did before.
    uint64_t sub = nvn_submit_count();
    if (!on_replay_thread) sub = vk_mem_shadow_capture(sub);
    vk_usnap_take(handles, n);   // MKW_USNAP_AT_SUBMIT: as the game's last submit of its part finds the blocks
    plat_mutex_lock(&rl);
    h->h = c, h->n = n, h->submit_no = sub, h->ready = 1;
    plat_cond_broadcast(&rcv);
    plat_mutex_unlock(&rl);
}
static void vk_be_finish(void) { vk_sync_start(); replay_drain(DR_FINISH); vk_present_drain(); vk_sync_finish_submissions(); }
static int replay_check(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("MKW_REPLAY_CHECK");
        on = e && strcmp(e, "0");
        if (on) rt_log("vk: MKW_REPLAY_CHECK: every ReadTexels is read again after a full replay drain and compared");
    }
    return on;
}

// ReadTexels with the replay queued: waits for the newest submission recorded to write the texture (replayed and
// completed), not for the whole queue. The readback copy goes through the upload batch on the same queue, after every
// submission the replay has submitted. Submissions still queued or being recorded run after the copy, as on hardware
// when the GPU has not reached them yet: the game only sees their texels after waiting on a sync, and every sync
// value covers replay and GPU, so a read the game synchronised sees them. MKW_REPLAY_CHECK compares with a full drain.
static void vk_be_read_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint8_t *dst, uint64_t row,
                              uint64_t img) {
    vk_sync_start();
    if (!gfx_replay_async()) {
        vk_read_texels(t, v, r, dst, row, img);
        return;
    }
    uint64_t f = vk_texture_last_write(t);
    plat_mutex_lock(&rl);
    dr_calls[DR_READ_TEXELS]++, dr_tcalls[DR_READ_TEXELS]++;
    int idle = !rq_n && !r_busy;
    plat_mutex_unlock(&rl);
    if (f && vk_sync_fence_done() < f) {
        uint64_t t0 = kern_now_ns();
        vk_sync_fence_wait(f, UINT64_MAX);   // counts as a fence wait in perf
        uint64_t d = kern_now_ns() - t0;
        if (rt_trace & RT_TRACE_PERF) perf_fence_site("vk_be_read_texels", 0, -1, d);
        plat_mutex_lock(&rl);
        dr_waits[DR_READ_TEXELS]++, dr_twaits[DR_READ_TEXELS]++;
        dr_ns[DR_READ_TEXELS] += d, dr_tns[DR_READ_TEXELS] += d;
        plat_mutex_unlock(&rl);
    }
    vk_read_texels(t, v, r, dst, row, img);
    if (!replay_check()) return;
    size_t n = vk_texture_texel_span(t, v, r, row, img);
    uint8_t *again = n ? malloc(n) : NULL;
    if (!again) return;
    memcpy(again, dst, n);   // bytes between the rows stay the caller's
    uint64_t f0 = vk_texture_last_write(t);
    replay_drain(DR_CHECK);
    uint64_t f1 = vk_texture_last_write(t);
    vk_read_texels(t, v, r, again, row, img);
    int differ = memcmp(again, dst, n) != 0;
    static volatile int32_t n_logged;
    if (differ && plat_inc32(&n_logged) <= 40) {
        size_t at = 0;
        while (at < n && again[at] == dst[at]) at++;
        rt_log("vk: replay check: ReadTexels of %p (format %#x, %dx%dx%d at %d,%d,%d) differs at byte %zu of %zu; writer "
               "fence %llu at the read, %llu after the drain, done %llu; queue %s at the read",
               (void *)t->mem, t->d.format, r->width, r->height, r->depth, r->xoffset, r->yoffset, r->zoffset, at, n,
               (unsigned long long)f0, (unsigned long long)f1, (unsigned long long)vk_sync_fence_done(), idle ? "idle" : "busy");
    }
    plat_mutex_lock(&rl);
    ck_reads++;
    if (differ) {
        ck_diff++;
        if (f1 == f0) ck_diff_unexplained++;
        if (idle) ck_diff_idle++;
    }
    plat_mutex_unlock(&rl);
    free(again);
}
static void vk_be_write_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, const uint8_t *src, uint64_t row,
                               uint64_t img) {
    vk_sync_start();
    replay_drain(DR_WRITE_TEXELS);
    vk_present_drain();
    vk_write_texels(t, v, r, src, row, img);
}
static void vk_be_guest_written(uint64_t addr, uint64_t size) { vk_sync_start(); vk_guest_written(addr, size); }
static void vk_be_host_rewrote(uint64_t addr, uint64_t size) {
    vk_sync_start();
    vk_guest_written(addr, size);
    vk_texture_host_rewrote(addr);
}
// A CPU read of GPU-written mirrored storage (memcpy, pool invalidate). With the replay queued it waits for the newest
// submission recorded to write the textures there, not for the whole queue: the write-back copy then runs after their
// renders, and clears gpu_dirty only for content that is on the queue. Submissions not replayed yet render after the
// copy, as on hardware when the GPU has not reached them; they mark the texture dirty again for a later read.
static void vk_be_guest_read(uint64_t addr, uint64_t size) {
    if (!vk_texture_cpu_stale(addr, size)) return;
    vk_sync_start();
    if (gfx_replay_async()) {
        uint64_t f = vk_texture_dirty_fence(addr, size);
        plat_mutex_lock(&rl);
        dr_calls[DR_GUEST_READ]++, dr_tcalls[DR_GUEST_READ]++;
        plat_mutex_unlock(&rl);
        if (f && vk_sync_fence_done() < f) {
            uint64_t t0 = kern_now_ns();
            NVN_BLOCKING();
            vk_sync_fence_wait(f, UINT64_MAX);
            uint64_t d = kern_now_ns() - t0;
            plat_mutex_lock(&rl);
            dr_waits[DR_GUEST_READ]++, dr_twaits[DR_GUEST_READ]++;
            dr_ns[DR_GUEST_READ] += d, dr_tns[DR_GUEST_READ] += d;
            plat_mutex_unlock(&rl);
        }
    }
    vk_present_drain();
    vk_texture_write_back(addr, size);
}
// After a fence wait: the value is done, so its replay is too; a later submission the replay records meanwhile marks
// its targets with a later fence, which write_back_small leaves alone. No drain.
static void vk_be_cpu_synced(uint64_t fence) {
    if (!vk_texture_small_dirty(fence)) return;
    vk_sync_start();
    uint64_t t0 = (rt_trace & RT_TRACE_PERF) ? plat_now_ns() : 0, t1 = 0, t2 = 0;
    // The present thread is waited for only when an image has to be read: copies recorded with their dispatch
    // (MKW_TEX_READBACK) are bytes in host memory already. The game's main thread waits here, right after the fence.
    // MKW_SYNC_NODRAIN (default 1; 0: always waited for, as before; "ab").
    static int nodrain = -1;
    if (nodrain < 0) nodrain = rt_knob("SYNC_NODRAIN", "1");
    if (!RT_KNOB_ON(nodrain) || !vk_texture_write_back_small(fence, 0)) {
        if (t0) t1 = plat_now_ns();
        vk_present_drain();
        if (t0) t2 = plat_now_ns();
        vk_texture_write_back_small(fence, 1);
    }
    if (t0) perf_ledger(PERF_LG_SYNC_DRAIN, t2 - t1), perf_ledger(PERF_LG_SYNC_BACK, plat_now_ns() - t0 - (t2 - t1));
}

const GfxBackend gfx_vulkan_backend = {
    .name = "vulkan",
    .pool_init = vk_be_pool_init,
    .pool_fini = vk_be_pool_fini,
    .pool_map_virtual = vk_be_pool_map_virtual,
    .texture_register = vk_be_texture_register,
    .sampler_register = vk_be_sampler_register,
    .texture_release = vk_be_texture_release,
    .program_release = vk_be_program_release,
    .submit = vk_be_submit,
    .submit_held = vk_be_submit_held,
    .held_fill = vk_be_held_fill,
    .fence_wait = vk_sync_fence_wait,
    .fence_done = vk_sync_fence_done,
    .fence_queued = vk_sync_fence_queued,
    .fence_wait_issued = vk_sync_issued_wait,
    .fence_wait_split = vk_sync_last_wait_split,
    .present = vk_be_present,
    .finish = vk_be_finish,
    .read_texels = vk_be_read_texels,
    .write_texels = vk_be_write_texels,
    .guest_written = vk_be_guest_written,
    .host_rewrote = vk_be_host_rewrote,
    .guest_read = vk_be_guest_read,
    .cpu_synced = vk_be_cpu_synced,
};

void vk_backend_shutdown(void) {
    replay_drain(DR_FINISH);
    gfx_exit_log();
    vk_present_drain();
    vk_texture_wb_async_stop();   // it waits for submission parts
    vk_sync_shutdown();
    vk_rtstats_shutdown();
    vk_dump_shutdown();
    vk_mem_shutdown();
    vk_shutdown();
}
