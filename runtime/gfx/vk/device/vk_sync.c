// Submission, fences and the completion thread of the Vulkan back end.
// One timeline semaphore (VkCtx.timeline) orders everything: each submission records its command handles into a
// primary command buffer (vk_exec_record) and signals the next timeline value, which is the NVN fence value
// the front end hands to syncs. The completion thread waits on the timeline and, in submit order, runs the CPU side
// effects queued for each value (event writes, counter reports, sync state), then frees the memory and texture objects whose users
// completed. A value counts as done only after its side effects ran, so a guest woken by fence_wait sees them.
//
// The submission shape (one timeline value per submission, signalled at ALL_COMMANDS, vkWaitSemaphores for waits, a
// failed wait treated as a lost device) follows LAS Recomp runtime/nvn/vulkan/exec.c:39-110, 355-397
// (https://github.com/peiikai/LASRecomp @ da35b83a9611d046a9a681aae668d7085954d37f, MIT, Copyright (c) 2026 Peiikai).
// Side effects written after GPU completion, as MacNativeGames does: games/totk/third_party/d2r_gfx/gfx/nvn/hle_nvn.c:7-9
// (https://github.com/ly05010419/MacNativeGames @ b75be8cfa704df3701e86130c8ced268e79d6b11, MIT, Copyright (c) 2026
// jhaizhou; origin d2r-mobile).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gfx.h"
#include "cfg.h"
#include "hangwatch.h"
#include "host.h"
#include "prof.h"
#include "nvn_api.h"
#include "vk.h"
#include "vk_sync_ts.h"
#include "platform/platform.h"

#define WEAK __attribute__((weak))

typedef struct { uint64_t fence; void (*fn)(void *); void *arg; } Pending;
typedef struct { VkCommandBuffer cb; uint64_t fence; } CmdSlot;   // reusable once the timeline reached fence

static PlatMutex start_lock = PLAT_MUTEX_INIT;
static int started;
static PlatThread *completion_thread;

// Submissions: one at a time, so timeline values are signalled in the order they are handed out.
static PlatMutex sub_lock = PLAT_MUTEX_INIT;
static VkCommandPool cmd_pool;
static CmdSlot *slots;
static int nslots;
static int cur_slot;          // the slot vk_sync_submit records into now (an index: take_slot may move slots)
static uint64_t cur_fence;    // the value of the submission being recorded
// Every vkQueueSubmit2 here (a part of a submission or its last one) also signals the next value of part_sem: what is
// released or idle while a submission is recorded waits for the parts already sent, not for the whole submission
// (vk_mem_note_submit, vk_mem_defer_idle). With the chunked recording the first part goes early, and tying those to the
// value still being recorded kept them alive through it: ht1 died loading the race, staging out of memory with 852 to
// 5 250 objects waiting for a value no wait could reach.
static VkSemaphore part_sem;
static uint64_t part_val;     // newest part value submitted
// MKW_WB_ORDER (vk_mem_wback.c): a part writing bytes of an earlier submission whose write-back is still to come is
// handed to the queue once that value is done (done advances after its write-backs ran). The replay thread waits, not
// the GPU: a GPU wait on a value the CPU signals later made RADV defer the queue's work and a sparse unmap after it
// failed ("Failed to replace a PRT VA region (-22)", device lost at the title, tdiff1).
static uint64_t wb_waits, wb_skips, wb_ns;   // sub_lock: parts that waited since the last log, waits already
                                             // satisfied, time waited

static void wb_wait(uint64_t fence) {   // sub_lock held, before the queue lock
    uint64_t need = vk_mem_wb_need_take(fence);
    if (!need) return;
    if (need <= vk_sync_fence_done()) {
        wb_skips++;
        return;
    }
    uint64_t t0 = kern_now_ns();
    // Submitted already (values reach the queue in order); the cap is against a lock the completion thread's write-backs
    // would need being held here.
    const char *prev = hang_mark_val("replay: wb_wait", need);
    int ok = vk_sync_fence_wait(need, 500000000ull);
    hang_mark(prev);
    if (!ok) {
        rt_log("vk: MKW_WB_ORDER: the write-back of %llu did not come in 500 ms; part of %llu sent without it",
               (unsigned long long)need, (unsigned long long)fence);
    }
    uint64_t dt = kern_now_ns() - t0;
    wb_ns += dt;
    wb_waits++;
    if (rt_trace & RT_TRACE_PERF) perf_fence_site("vk_sync_wb", 0, -1, dt);
}

// Shared with the completion thread (st_lock).
static PlatMutex st_lock = PLAT_MUTEX_INIT;
// Each submission's fence value and time, a 1024-entry ring (st_lock): fence waits split into time waiting for
// the replay to submit and time waiting for the GPU (perf_gpu_line).
static uint64_t sub_val[1024], sub_ns[1024];
// Recording start/end timestamps per fence (MKW_TRACE=perf slow sync_wait breakdown: pre_rec / rec / sub_q / gpu).
static uint64_t rec_val[1024], rec_start_ns[1024], rec_end_ns[1024];
static PlatCond cv_work = PLAT_COND_INIT;   // a submission, a callback or stop
static PlatCond cv_done = PLAT_COND_INIT;   // done advanced
static uint64_t issued, done;     // newest submitted value; newest value whose side effects ran
static uint64_t next_fence;       // sub_lock: newest fence assigned by vk_sync_submit (>= issued while final part is in parts[])
static uint64_t issued_part;      // the part value of issued's last part (MKW_GPU_GUARD)
static uint64_t queued;           // newest value with a part on the GPU queue (MKW_EARLY_READ: what may be running)
static uint64_t reserved;         // asynchronous replay: newest value handed out before its submission (>= issued)
static int stop;
static Pending *queue;            // side effects in the order they were added
static int qhead, qn, qcap;

// MKW_SUBMIT_THREAD (default 1; "ab" in the B blocks only): a part's vkQueueSubmit2 (vk_sync_split_with) is not made
// on the replay thread, the race frame's critical path, but by the thread "vk submit": in the race ~1,700 parts every
// 1,200 submissions spent ~40 ms a second there, a quarter of the replay thread's time in the kernel (kfp1, kfp2). The
// part takes its place in queue order on the replay thread (sparse order, under the queue lock) and waits in parts[];
// whoever takes the queue lock next submits the waiting parts first (vk_queue_lock), so every other queue operation
// (upload batches, sparse binds, the present, the submission's last part) still comes after them.
typedef struct {
    VkCommandBufferSubmitInfo cbi[2 + VK_SPLIT_EXTRA];
    VkSemaphoreSubmitInfo wait, sig[3];
    VkSubmitInfo2 si;
    VkFence upload_fence;   // non-NULL for deferred upload batches (vk_sync_upload_defer_try)
    uint64_t fence, order_sig, at, part_val_done;   // at: when it was deferred (kern_now_ns)
    uint8_t need_order, order_binds, is_final, is_present;   // is_present: present blit deferred from present_main
} PendPart;
#define PEND_CAP 64
static PendPart parts[PEND_CAP];   // queue lock
static int pend_head, pend_n;      // queue lock; pend_n also read without it (atomic)
static PlatMutex pend_mx = PLAT_MUTEX_INIT;
static PlatCond pend_cv = PLAT_COND_INIT;
static PlatThread *submit_thread;
static int submit_on = -1;
static _Thread_local int in_flush, is_submitter;
static uint64_t pend_by_thread, pend_by_other, pend_ns, pend_wait_ns;   // queue lock: parts sent by each, time in
                                                                         // vkQueueSubmit2, from deferral to it

// What the submission side is doing, for the line a fence wait that reaches its limit logs (stall_log, #138): since
// when a vkQueueSubmit2 has been running, and the completion thread waiting for the GPU or running a callback (which
// fn); 0 when not.
static int64_t qsub_since, comp_gpu_since, comp_cb_since;
static void (*comp_cb_fn)(void *);

static VkResult queue_submit_f(VkQueue q, const VkSubmitInfo2 *si, VkFence fence) {
    __atomic_store_n(&qsub_since, (int64_t)kern_now_ns(), __ATOMIC_RELAXED);
    VkResult r = vkQueueSubmit2(q, 1, si, fence);
    __atomic_store_n(&qsub_since, 0, __ATOMIC_RELAXED);
    return r;
}
static VkResult queue_submit(VkQueue q, const VkSubmitInfo2 *si) { return queue_submit_f(q, si, VK_NULL_HANDLE); }

static void part_sent(uint64_t fence, VkResult r) {   // queue lock held
    vk_tl_queue_submit(fence);
    __atomic_store_n(&queued, fence, __ATOMIC_RELEASE);
    if (r == VK_ERROR_DEVICE_LOST) vk_exec_recent_log();
    if (r != VK_SUCCESS) rt_fatal("vk: vkQueueSubmit2 of a part of value %llu failed (%d)", (unsigned long long)fence, (int)r);
}

// vk_queue_lock, right after taking it: the waiting parts go to the queue, in order, before what the caller submits.
// parts[] is protected only by pend_mx (never held across vkQueueSubmit2), so the replay thread can append the next
// part/upload in ~200 ns while submit_thread holds g_ql inside a 15-35 ms RADV vkQueueSubmit2 (ko-sw12: split 35.3 ms).
// vk_sparse_order runs here under g_ql right before vkQueueSubmit2 so timeline values always match submission order.
void vk_sync_parts_flush(void) {
    if (!__atomic_load_n(&pend_n, __ATOMIC_ACQUIRE) || in_flush) return;
    in_flush = 1;
    VkQueue q = vk_ctx()->gfx_queue;
    for (;;) {
        plat_mutex_lock(&pend_mx);
        if (!pend_n) {
            plat_mutex_unlock(&pend_mx);
            break;
        }
        PendPart p = parts[pend_head];
        pend_head = (pend_head + 1) % PEND_CAP;
        __atomic_store_n(&pend_n, pend_n - 1, __ATOMIC_RELEASE);
        plat_mutex_unlock(&pend_mx);

        p.si.pCommandBufferInfos = p.cbi;
        if (p.si.waitSemaphoreInfoCount) p.si.pWaitSemaphoreInfos = &p.wait;
        if (p.si.signalSemaphoreInfoCount) p.si.pSignalSemaphoreInfos = p.sig;
        if (p.need_order) {
            VkSparseOrder so = vk_sparse_order(p.fence, p.order_binds);
            if (so.wsem && (so.wait || so.wsem != so.ssem)) {
                p.wait = (VkSemaphoreSubmitInfo){.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                                                 .semaphore = so.wsem, .value = so.wait,
                                                 .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
                p.si.waitSemaphoreInfoCount = 1, p.si.pWaitSemaphoreInfos = &p.wait;
            }
            if (so.ssem) {
                p.sig[p.si.signalSemaphoreInfoCount++] = (VkSemaphoreSubmitInfo){
                    .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = so.ssem, .value = so.signal,
                    .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
                p.si.pSignalSemaphoreInfos = p.sig;
                p.order_sig = so.signal;
            }
        }
        uint64_t t0 = kern_now_ns();
        const char *prev = hang_mark_val("parts flush: vkQueueSubmit2", p.fence);
        uint64_t wns = t0 > p.at ? t0 - p.at : 0;
        pend_wait_ns += wns;
        VkResult r = queue_submit_f(q, &p.si, p.upload_fence);
        hang_mark(prev);
        if (r == VK_SUCCESS && p.order_sig) vk_sparse_order_submitted(p.order_sig);
        uint64_t sns = kern_now_ns() - t0;
        pend_ns += sns;
        if ((rt_trace & RT_TRACE_PERF) && (sns >= 15000000ull || wns >= 15000000ull))
            rt_log("perf: slow qsubmit %.1f ms (wait=%.1f fence=%llu up=%d pres=%d fin=%d pend=%d by_sub=%d)",
                   sns / 1e6, wns / 1e6, (unsigned long long)p.fence, p.upload_fence != VK_NULL_HANDLE,
                   (int)p.is_present, (int)p.is_final, __atomic_load_n(&pend_n, __ATOMIC_RELAXED), is_submitter);
        if (is_submitter) pend_by_thread++;
        else pend_by_other++;
        if (p.is_present) {
            if (r != VK_SUCCESS) {
                rt_log("gfx: deferred present submit failed (%d)", (int)r);
                // Signal the same semaphores (render_done, timeline) as the failed present batch so
                // vkQueuePresentKHR does not wait forever on an unsignaled render_done semaphore.
                VkSubmitInfo2 empty = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                                       .waitSemaphoreInfoCount = p.si.waitSemaphoreInfoCount,
                                       .pWaitSemaphoreInfos = p.si.pWaitSemaphoreInfos,
                                       .signalSemaphoreInfoCount = p.si.signalSemaphoreInfoCount,
                                       .pSignalSemaphoreInfos = p.si.pSignalSemaphoreInfos};
                VkResult re = queue_submit_f(q, &empty, p.upload_fence);
                if (re != VK_SUCCESS) rt_log("gfx: the empty batch after it failed too (%d)", (int)re);
            }
        } else if (p.upload_fence) {
            if (r == VK_ERROR_DEVICE_LOST) vk_exec_recent_log();
            if (r != VK_SUCCESS) rt_fatal("vk: deferred upload submit failed (%d)", (int)r);
        } else {
            part_sent(p.fence, r);
            if (p.is_final) {
                plat_mutex_lock(&st_lock);
                issued_part = p.part_val_done;
                sub_val[p.fence & 1023] = p.fence;
                sub_ns[p.fence & 1023] = kern_now_ns();
                __atomic_store_n(&issued, p.fence, __ATOMIC_RELEASE);
                plat_cond_broadcast(&cv_work);
                plat_mutex_unlock(&st_lock);
            }
        }
    }
    in_flush = 0;
}

static void submit_main(void *arg) {
    (void)arg;
    is_submitter = 1;
    plat_thread_priority(PLAT_PRIO_HIGHEST);
    plat_mutex_lock(&pend_mx);
    for (;;) {
        while (!__atomic_load_n(&pend_n, __ATOMIC_ACQUIRE)) plat_cond_wait(&pend_cv, &pend_mx);
        plat_mutex_unlock(&pend_mx);
        vk_queue_lock();   // sends them
        vk_queue_unlock();
        plat_mutex_lock(&pend_mx);
    }
}

PlatThread *vk_sync_submit_thread(void) { return __atomic_load_n(&submit_thread, __ATOMIC_ACQUIRE); }

// Queue lock held, the part's order taken: parts[] gets it, or the queue now when it is full.
// Enqueues into parts[] under pend_mx only (never takes g_ql unless parts[] is full and allow_drain is set).
// Returns 1 queued, 0 if full and !allow_drain.
static int part_defer_locked(const VkSubmitInfo2 *si, const VkCommandBufferSubmitInfo *cbi, int ncbi,
                             const VkSemaphoreSubmitInfo *sig, VkFence upload_fence, uint64_t fence,
                             int need_order, int order_binds, int allow_drain, int is_final, uint64_t part_val_done) {
    for (;;) {
        plat_mutex_lock(&pend_mx);
        if (!submit_thread) {
            PlatThread *t = plat_thread_new(submit_main, NULL, "vk submit");
            if (!t) rt_fatal("vk: cannot start the submit thread");
            __atomic_store_n(&submit_thread, t, __ATOMIC_RELEASE);
        }
        if (pend_n < PEND_CAP) {
            PendPart *p = &parts[(pend_head + pend_n) % PEND_CAP];
            memset(p, 0, sizeof *p);
            memcpy(p->cbi, cbi, sizeof *cbi * (size_t)ncbi);
            p->si = *si;
            if (si->waitSemaphoreInfoCount) p->wait = *si->pWaitSemaphoreInfos;
            if (si->signalSemaphoreInfoCount) memcpy(p->sig, sig, sizeof *sig * si->signalSemaphoreInfoCount);
            p->upload_fence = upload_fence;
            p->fence = fence;
            p->need_order = (uint8_t)need_order;
            p->order_binds = (uint8_t)order_binds;
            p->is_final = (uint8_t)is_final;
            p->part_val_done = part_val_done;
            p->at = kern_now_ns();
            __atomic_store_n(&pend_n, pend_n + 1, __ATOMIC_RELEASE);
            plat_cond_signal(&pend_cv);
            plat_mutex_unlock(&pend_mx);
            return 1;
        }
        plat_mutex_unlock(&pend_mx);
        if (!allow_drain) return 0;
        vk_queue_lock();
        vk_queue_unlock();
    }
}
int vk_sync_submit_enabled(void) {
    if (submit_on < 0) submit_on = rt_knob("SUBMIT_THREAD", "1");
    return RT_KNOB_ON(submit_on) != 0;
}
int vk_sync_upload_defer_try(VkCommandBuffer cb, VkFence fence) {
#ifdef MKW_PS5_NATIVE
    if (!vk_sync_submit_enabled() || !fence) return 0;
#else
    (void)cb, (void)fence;
    return 0;
#endif
    VkCommandBufferSubmitInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbi};
    return part_defer_locked(&si, &cbi, 1, NULL, fence, 0, 1, 0, 0, 0, 0);
}
int vk_sync_present_defer(const VkSubmitInfo2 *si, VkFence fence) {
#ifdef MKW_PS5_NATIVE
    if (!vk_sync_submit_enabled() || !si || si->commandBufferInfoCount > 2 || si->waitSemaphoreInfoCount > 1 ||
        si->signalSemaphoreInfoCount > 2)
        return 0;
#else
    (void)si, (void)fence;
    return 0;
#endif
    for (;;) {
        plat_mutex_lock(&pend_mx);
        if (!submit_thread) {
            PlatThread *t = plat_thread_new(submit_main, NULL, "vk submit");
            if (!t) rt_fatal("vk: cannot start the submit thread");
            __atomic_store_n(&submit_thread, t, __ATOMIC_RELEASE);
        }
        if (pend_n < PEND_CAP) {
            PendPart *p = &parts[(pend_head + pend_n) % PEND_CAP];
            memset(p, 0, sizeof *p);
            if (si->commandBufferInfoCount)
                memcpy(p->cbi, si->pCommandBufferInfos, sizeof *p->cbi * si->commandBufferInfoCount);
            p->si = *si;
            if (si->waitSemaphoreInfoCount) p->wait = *si->pWaitSemaphoreInfos;
            if (si->signalSemaphoreInfoCount)
                memcpy(p->sig, si->pSignalSemaphoreInfos, sizeof *p->sig * si->signalSemaphoreInfoCount);
            p->upload_fence = fence;
            p->is_present = 1;
            p->at = kern_now_ns();
            __atomic_store_n(&pend_n, pend_n + 1, __ATOMIC_RELEASE);
            plat_cond_signal(&pend_cv);
            plat_mutex_unlock(&pend_mx);
            return 1;
        }
        plat_mutex_unlock(&pend_mx);
        vk_queue_lock();
        vk_queue_unlock();
    }
}

// Weak stand-in for vk_exec.c's replay: only empty recordings ({OP_BEGIN, OP_END}) can be submitted.
WEAK int vk_exec_record(VkCommandBuffer cb, const uint64_t *handles, int n, uint64_t fence) {
    (void)cb, (void)fence;
    for (int i = 0; i < n; i++) {
        const op_hdr *h = handles[i] ? nvn_op_first(handles[i]) : NULL;
        if (!h || h->op != OP_BEGIN || h->size < sizeof *h || nvn_op_next(h)->op != OP_END)
            rt_fatal("vk: op replay is not linked");
    }
    return 0;
}

// MKW_TRACE_TL: the completion thread's side effects by callback, run between a value being reached and its waiters
// being released (tl-se1: 1.5 ms a frame on the race frame's critical path). Every 3000 values, the costliest.
static struct { void (*fn)(void *); uint64_t ns, n; } cb_cost[32];
static uint64_t cb_values;

static void cb_note(void (*fn)(void *), uint64_t ns) {   // st_lock not held; completion thread only
    int i = 0;
    while (i < 32 && cb_cost[i].fn && cb_cost[i].fn != fn) i++;
    if (i == 32) return;
    cb_cost[i].fn = fn, cb_cost[i].ns += ns, cb_cost[i].n++;
}

static void cb_log(uint64_t values) {
    cb_values += values;
    if (cb_values < 3000) return;
    char buf[1200];
    int k = 0;
    for (int i = 0; i < 32 && cb_cost[i].fn && k < (int)sizeof buf - 80; i++)
        k += snprintf(buf + k, sizeof buf - (size_t)k, "; build/mkw+%#llx %.3f ms (%llu)",
                      (unsigned long long)((uintptr_t)cb_cost[i].fn - plat_exe_base()),
                      cb_cost[i].ns / 1e6 / (double)cb_values, (unsigned long long)cb_cost[i].n);
    rt_log("vk: completion side effects per value over %llu values (MKW_TRACE_TL, tools/run/sym.py)%s",
           (unsigned long long)cb_values, buf);
    memset(cb_cost, 0, sizeof cb_cost), cb_values = 0;
}

// A slow load can leave the timeline still for seconds; if it finishes, the report below says it was slow. The report
// has to come before the kernel resets the GPU: under amdgpu's lockup_timeout (5 s for gfx on the Steam Deck, SteamOS's
// amdgpu.lockup_timeout=5000,...) a 5 s report lost that race and mkw ended without a line (three hangs on
// 13-14/11/2026, "ring gfx_0.0.0 timeout ... Process mkw"). So on amdgpu it comes after two fifths of the gfx
// timeout (2 s on the Deck, at least 1 s), and elsewhere after 5 s as #297 validated it for NVIDIA (Xid 109).
// An unavailable, empty or zero parameter leaves the kernel default unknown: current upstream uses 2 s, older kernels
// used 10 s (docs.kernel.org/gpu/amdgpu/module-parameters.html and docs.kernel.org/5.16/gpu/amdgpu.html). Use 1 s then
// so the report precedes the shortest documented default, even though slow loads may produce more reports.
// MKW_GPU_HANG_MS sets it (0: no report).
static uint64_t hang_ns(const VkCtx *c) {
    const char *e = cfg_get("MKW_GPU_HANG_MS");
    if (e && *e) return strtoull(e, NULL, 10) * 1000000ull;
    uint64_t ms = 5000;
#if defined(__linux__)
    if (c->props.vendorID == 0x1002) {
        FILE *f = fopen("/sys/module/amdgpu/parameters/lockup_timeout", "r");
        long t = 0;   // the gfx timeout in ms is the first of the list; a negative value means no kernel timeout
        int read = f ? fscanf(f, "%ld", &t) : 0;
        if (read != 1 || t == 0) {
            ms = 1000;
            rt_log("vk: hang report after %llu ms (amdgpu lockup_timeout unavailable or default)",
                   (unsigned long long)ms);
        } else if (t > 0 && (uint64_t)t * 2 / 5 < ms) {
            ms = (uint64_t)t * 2 / 5 < 1000 ? 1000 : (uint64_t)t * 2 / 5;
            rt_log("vk: hang report after %llu ms (amdgpu lockup_timeout %ld ms)", (unsigned long long)ms, t);
        }
        if (f) fclose(f);
    }
#else
    (void)c;
#endif
    return ms * 1000000ull;
}

static void completion_main(void *arg) {
    VkCtx *c = arg;
    const uint64_t hang = hang_ns(c);
    plat_mutex_lock(&st_lock);
    for (;;) {
        while (!stop && done == issued && !(qn && queue[qhead].fence <= done))
            plat_cond_wait(&cv_work, &st_lock);
        if (stop) break;
        uint64_t reached = done;
        if (issued > done) {
            uint64_t want = done + 1;
            plat_mutex_unlock(&st_lock);
            VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                      .pSemaphores = &c->timeline, .pValues = &want};
            hang_mark_val("completion: waiting for the GPU", want);
            __atomic_store_n(&comp_gpu_since, (int64_t)kern_now_ns(), __ATOMIC_RELAXED);
            VkResult r = vkWaitSemaphores(c->device, &wi, 100000000ull);   // 100 ms: stop is checked between waits
            __atomic_store_n(&comp_gpu_since, 0, __ATOMIC_RELAXED);
            hang_mark(NULL);
            if (r == VK_ERROR_DEVICE_LOST) vk_exec_recent_log();
            if (r != VK_SUCCESS && r != VK_TIMEOUT) rt_fatal("vk: vkWaitSemaphores failed (%d; device lost?)", (int)r);
            vkGetSemaphoreCounterValue(c->device, c->timeline, &reached);
            // A hang the driver never reports as a lost device (NVIDIA 620.70.06 on Linux, Xid 109 "CTX SWITCH
            // TIMEOUT", six times on 13/11/2026: this wait timed out for ever and the log named nothing; #13, #206):
            // after `hang` without the timeline moving, the breadcrumbs say what the GPU had started and not finished.
            // Once per stuck episode: a false report during a long load does not use up a later real one.
            static uint64_t stuck_since;   // this thread only
            static int hang_logged;
            if (reached >= want) {
                if (hang_logged)   // a long submission, not a hang: 4 of 22 Deck runs (0.1.11, 2 s), all in loads
                    rt_log("vk: the GPU finished submission %llu after %.1f s: it was slow, not hung",
                           (unsigned long long)want, (kern_now_ns() - stuck_since) / 1e9);
                stuck_since = 0, hang_logged = 0;
            } else if (!stuck_since) stuck_since = kern_now_ns();
            else if (hang && !hang_logged && kern_now_ns() - stuck_since >= hang) {
                rt_log("vk: the GPU has not finished submission %llu in %.1f s and the driver reports no device loss",
                       (unsigned long long)want, hang / 1e9);
                vk_crumbs_report_hang();
                hang_logged = 1;
            }
            plat_mutex_lock(&st_lock);
            if (reached > issued) reached = issued;
            if (reached > done) vk_tl_reached(done, reached, 0);
        }
        while (qn && queue[qhead].fence <= reached) {
            Pending p = queue[qhead++];
            qn--;
            plat_mutex_unlock(&st_lock);
            hang_mark("completion: running a side effect (slot_reap takes sp_lock)");
            __atomic_store_n(&comp_cb_fn, p.fn, __ATOMIC_RELAXED);
            __atomic_store_n(&comp_cb_since, (int64_t)kern_now_ns(), __ATOMIC_RELAXED);
            uint64_t cb0 = kern_now_ns();
            p.fn(p.arg);
            uint64_t cb_ns = kern_now_ns() - cb0;
            if (vk_tl_on() > 0) cb_note(p.fn, cb_ns);
            // MKW_TRACE=perf: a side effect of 2 ms or more runs before the fence's waiters are released (below), so
            // the game's nvnSyncWait waits for it too: the stall trace of 28/11/2026 had this thread 45 ms in side
            // effects through a 79 ms frame
            if ((rt_trace & RT_TRACE_PERF) && cb_ns >= 2000000) {
                static volatile int32_t n_slow;
                if (plat_inc32(&n_slow) <= 200) {
                    char d[160];
                    prof_pc_describe((uint64_t)(uintptr_t)p.fn, d, sizeof d);
                    rt_log("vk: completion side effect %s took %.1f ms (fence %llu, %d more queued)", d, cb_ns / 1e6,
                           (unsigned long long)p.fence, qn);
                }
            }
            hang_mark(NULL);
            __atomic_store_n(&comp_cb_since, 0, __ATOMIC_RELAXED);
            plat_mutex_lock(&st_lock);
        }
        if (reached > done) {
            // Waiters are released first: freeing what the completed work used is not a side effect the guest sees,
            // and the game's main thread waits on these fences (nvnSyncWait 40% of it in the cup movie, live33).
            uint64_t was = done;
            __atomic_store_n(&done, reached, __ATOMIC_RELEASE);
            plat_cond_broadcast(&cv_done);
            plat_mutex_unlock(&st_lock);
            vk_tl_reached(was, reached, 1);
            if (vk_tl_on() > 0) cb_log(reached - was);
            vk_mem_collect();
            plat_mutex_lock(&st_lock);
        }
    }
    plat_mutex_unlock(&st_lock);
    return;
}

void vk_sync_start(void) {
    if (__atomic_load_n(&started, __ATOMIC_ACQUIRE)) return;
    plat_mutex_lock(&start_lock);
    if (!started) {
        if (!vk_init()) rt_fatal("vk: no usable Vulkan device (see the vk: lines above; MKW_GPU=null runs without a GPU)");
        VkCtx *c = vk_ctx();
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                      .queueFamilyIndex = c->gfx_family};
        if (vkCreateCommandPool(c->device, &pi, NULL, &cmd_pool) != VK_SUCCESS) rt_fatal("vk: submission command pool");
        vk_ts_start(c);
        uint64_t now = 0;
        vkGetSemaphoreCounterValue(c->device, c->timeline, &now);
        if (issued > now) {   // a new device after vk_shutdown: values keep increasing for the front end
            VkSemaphoreSignalInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = c->timeline,
                                        .value = issued};
            if (vkSignalSemaphore(c->device, &si) != VK_SUCCESS) rt_fatal("vk: timeline restart at %llu", (unsigned long long)issued);
            now = issued;
        }
        plat_mutex_lock(&st_lock);
        issued = done = now;
        __atomic_store_n(&next_fence, now, __ATOMIC_RELEASE);
        if (reserved < now) reserved = now;
        stop = 0;
        plat_mutex_unlock(&st_lock);
        if (!part_sem) {
            VkSemaphoreTypeCreateInfo ti = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = part_val};
            VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &ti};
            if (vkCreateSemaphore(c->device, &si, NULL, &part_sem) != VK_SUCCESS) rt_fatal("vk: part semaphore");
        }
        vk_mem_note_submit(part_val);
        completion_thread = plat_thread_new(completion_main, c, "vk completion");
        if (!completion_thread) rt_fatal("vk: cannot start the completion thread");
        __atomic_store_n(&started, 1, __ATOMIC_RELEASE);
        vk_astc_mode();   // decides MKW_ASTC and builds the ASTC decoder now, not at the first ASTC upload
    }
    plat_mutex_unlock(&start_lock);
}

// The index of a command buffer the GPU no longer uses, claimed for value `fence`. Called with sub_lock held; may move
// slots[].
static int claim_slot(VkCtx *c, uint64_t fence) {
    uint64_t gpu = 0;
    vkGetSemaphoreCounterValue(c->device, c->timeline, &gpu);
    for (int i = 0; i < nslots; i++)
        if (slots[i].fence <= gpu) {
            slots[i].fence = fence;
            return i;
        }
    CmdSlot *n = realloc(slots, sizeof *n * (size_t)(nslots + 1));
    if (!n) rt_fatal("vk: out of memory (command buffers)");
    slots = n;
    CmdSlot *s = &slots[nslots];
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cmd_pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (vkAllocateCommandBuffers(c->device, &ai, &s->cb) != VK_SUCCESS) rt_fatal("vk: command buffer allocation");
    s->fence = fence;
    return nslots++;
}

static CmdSlot *take_slot(VkCtx *c, uint64_t fence) {
    cur_slot = claim_slot(c, fence);
    return &slots[cur_slot];
}

// The copies the replay's first accesses to VRAM mirrors queued (vk_memory.c), in a command buffer of their own that is
// submitted right before the part that needs them and timed like a part; VK_NULL_HANDLE when there are none. After the
// part was recorded, sub_lock held; may move slots[].
// First brings the shadow storage up to date with the CPU's writes, which needs no command buffer.
static uint64_t fe_waits, fe_ns;   // sub_lock: MKW_FENCE_EARLY's waits before a shadow copy, since the last log

static VkCommandBuffer prologue(VkCtx *c, uint64_t fence) {
    // MKW_FENCE_EARLY: the game was told a fence was done once recorded and may now rewrite what that GPU work still
    // reads; the copy into shadow storage that would carry those writes waits for it. As wb_wait, under sub_lock: the
    // completion thread does not take it.
    // MKW_FENCE_EARLY_GUARD: 1 this wait before every part (fe1: 7.7 ms each, ~0.6 a frame); 0 none (a measurement:
    // fe3 found 20 copies over bytes a running submission read); unset or 2 the precise one, only the copies that change
    // such bytes wait (vk_mem_race.c race_wait), which also covers the shadow thread's copies.
    static int guard = -1;
    if (guard < 0) guard = cfg_get("MKW_FENCE_EARLY_GUARD") ? atoi(cfg_get("MKW_FENCE_EARLY_GUARD")) : 2;
    uint64_t rel = __atomic_load_n(&mem_early_rel, __ATOMIC_ACQUIRE);
    if (mem_fence_early && guard == 1 && rel > vk_sync_fence_done()) {
        uint64_t t0 = kern_now_ns();
        vk_sync_fence_wait(rel, 2000000000ull);
        uint64_t dt = kern_now_ns() - t0;
        fe_waits++, fe_ns += dt;
        if (rt_trace & RT_TRACE_PERF) perf_fence_site("vk_sync_split", 0, -1, dt);
    }
    vk_mem_shadow_sync(fence);   // shadow storage: the CPU's writes go in before the part is submitted
    if (!vk_mem_mirror_pending()) return VK_NULL_HANDLE;
    int i = claim_slot(c, fence);   // before reading slots: the claim may move it
    VkCommandBuffer cb = slots[i].cb;
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    if (vk_guard_on()) vk_guard_cb_begin(cb);
    int pair = vk_ts_open(cb);
    vk_mem_mirror_prologue(cb);
    vk_ts_close(cb, pair, fence);
    if (vkEndCommandBuffer(cb) != VK_SUCCESS) {
        static int warned;
        if (!warned++) rt_log("vk: prologue command buffer recording failed: skipped");
        return VK_NULL_HANDLE;
    }
    return cb;
}

// MKW_TRACE=perf: where a submission's time goes, summed per log line (every 1200 submissions): waiting for sub_lock
// (another thread's submission), the walk and recording, the uploads, the shadow sync and the queue submit.
// The split's last stretch is told apart: vkQueueSubmit2 itself, claiming the next buffer and beginning it.
enum { SS_LOCK, SS_RECORD, SS_RECORD_CPU, SS_WALK, SS_UPLOAD, SS_PROLOGUE, SS_QUEUE, SS_SPLIT_END, SS_SPLIT_PRO, SS_SPLIT_Q,
       SS_SPLIT_SUBMIT2, SS_SPLIT_CLAIM, SS_SPLIT_BEGIN, SS_N };

// The recording's CPU time on its thread: against its wall time, how long the thread was off the CPU meanwhile.
static uint64_t thread_cpu_ns(void) { return plat_self_cpu_ns(); }
static uint64_t ss_ns[SS_N], ss_subs, ss_t0;   // sub_lock, except ss_ns[SS_LOCK]'s add (atomic)
static uint64_t ss_splits;                      // sub_lock: parts submitted since the last line

static void ss_log(void) {
    static const char *const name[SS_N] = {"waiting for another thread's submission", "recording", "of it on the CPU",
                                           "of it in vk_exec_record", "uploads", "shadow sync and prologue", "queue submit",
                                           "splits: recorder drain and end", "splits: uploads, shadow sync, prologue",
                                           "splits: queue submit and next buffer", "of it vkQueueSubmit2",
                                           "of it claiming the next buffer", "of it beginning it"};
    uint64_t now = kern_now_ns(), span = ss_t0 ? now - ss_t0 : 0;
    ss_t0 = now;
    if (span) {
        char buf[1024];
        int k = 0;
        for (int i = 0; i < SS_N; i++)
            k += snprintf(buf + k, sizeof buf - (size_t)k, "%s%s %.1f", i ? ", " : "", name[i],
                          __atomic_load_n(&ss_ns[i], __ATOMIC_RELAXED) * 1e3 / (double)span);
        rt_log("perf: submit time in ms per s of wall clock over %llu submissions and %llu parts: %s",
               (unsigned long long)ss_subs, (unsigned long long)ss_splits, buf);
        vk_queue_lock();
        if (pend_by_thread || pend_by_other)
            rt_log("perf: parts sent by the submit thread %llu, by others taking the queue lock %llu, vkQueueSubmit2 "
                   "%.1f ms per s, %.1f us a part from its deferral to it (MKW_SUBMIT_THREAD)",
                   (unsigned long long)pend_by_thread, (unsigned long long)pend_by_other, pend_ns * 1e3 / (double)span,
                   pend_wait_ns / 1e3 / (double)(pend_by_thread + pend_by_other));
        pend_by_thread = pend_by_other = pend_ns = pend_wait_ns = 0;
        vk_queue_unlock();
        if (plat_lock_report(0, buf, sizeof buf)) rt_log("perf: lock waits since the last line (MKW_LOCK_PROF):%s", buf);
        if (plat_lock_report(1, buf, sizeof buf))
            rt_log("perf: lock holds a thread slept on since the last line (MKW_LOCK_PROF):%s", buf);
    }
    for (int i = 0; i < SS_N; i++) __atomic_store_n(&ss_ns[i], 0, __ATOMIC_RELAXED);
    ss_subs = ss_splits = 0;
}

VkCommandBuffer vk_sync_split(void) { return vk_sync_split_with(NULL, 0); }

VkCommandBuffer vk_sync_split_with(const VkCommandBuffer *extra, int nextra) {
    VkCtx *c = vk_ctx();
    VkCommandBuffer cb = slots[cur_slot].cb;
    int ss = (rt_trace & RT_TRACE_PERF) != 0;
    uint64_t q0 = ss ? kern_now_ns() : 0, q1;
    rec_end();   // every command of the part is in cb
    // The extra command buffers (MKW_REPLAY_PAR's chunks) come from the pools of the threads that recorded them, and
    // those threads ended them: this thread must not record into them or end them, because their thread may already be
    // recording its next chunk from the same pool, and a VkCommandPool is used by one thread at a time (Vulkan's
    // external synchronization). Doing it here made the validation layer report "THREADING ERROR: VkCommandPool is
    // simultaneously used" in vkCmdWriteTimestamp and vkEndCommandBuffer, and amdvlk64.dll crash (c0000005) after ~3
    // minutes of race (RX 7900 GRE, AMD 26.10.1, 11/11/2026). The part's GPU time still spans the chunks after it: its
    // end timestamp goes into a command buffer of this thread's own pool, submitted after them.
    VkCommandBuffer tail = VK_NULL_HANDLE;
    if (nextra && vk_ts_pending()) {
        int ti = claim_slot(c, cur_fence);   // first, on its own: it may move slots (cb was read before)
        tail = slots[ti].cb;
        VkCommandBufferBeginInfo tbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(tail, &tbi);
        if (vk_guard_on()) vk_guard_cb_begin(tail);
        vk_ts_end(tail, cur_fence);
        vkEndCommandBuffer(tail);
    } else {
        vk_ts_end(cb, cur_fence);   // with chunks but untimed, this only forgets the part's (unused) pair
    }
    if (vkEndCommandBuffer(cb) != VK_SUCCESS) {
        static int warned;
        if (!warned++) rt_log("vk: split command buffer recording failed: part skipped");
        if (ss) q1 = kern_now_ns(), ss_ns[SS_SPLIT_END] += q1 - q0, q0 = q1;
        goto split_next;
    }
    if (ss) q1 = kern_now_ns(), ss_ns[SS_SPLIT_END] += q1 - q0, q0 = q1;
    if (vk_sparse_binds_queued()) {
        vk_queue_lock();
        vk_sparse_order(cur_fence, 2);   // its sparse binds first: the uploads may copy into the levels they bind
        vk_queue_unlock();
    }
    vk_upload_flush(0);   // the uploads this part asked for precede it in queue order
    VkCommandBuffer pro = prologue(c, cur_fence);
    if (ss) q1 = kern_now_ns(), ss_ns[SS_SPLIT_PRO] += q1 - q0, q0 = q1;
    VkCommandBufferSubmitInfo cbi[3 + VK_SPLIT_EXTRA] = {
        {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = pro},
        {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb}};
    if (nextra > VK_SPLIT_EXTRA) rt_fatal("vk: %d command buffers after a part (at most %d)", nextra, VK_SPLIT_EXTRA);
    for (int i = 0; i < nextra; i++)
        cbi[2 + i] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = extra[i]};
    if (tail) cbi[2 + nextra] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = tail};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                        .commandBufferInfoCount = (pro ? 2u : 1u) + (uint32_t)nextra + (tail ? 1u : 0u),
                        .pCommandBufferInfos = pro ? cbi : cbi + 1};
    VkSemaphoreSubmitInfo sig[2] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = part_sem,
                                     .value = part_val + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    wb_wait(cur_fence);
    uint64_t k0 = ss ? kern_now_ns() : 0;
    if (vk_sync_submit_enabled()) {
        si.signalSemaphoreInfoCount = 1, si.pSignalSemaphoreInfos = sig;
        part_defer_locked(&si, pro ? cbi : cbi + 1, (int)si.commandBufferInfoCount, sig, VK_NULL_HANDLE, cur_fence,
                          1, 1, 1, 0, 0);
    } else {
        vk_queue_lock();
        VkSparseOrder so = vk_sparse_order(cur_fence, 1);   // sparse binds made for it, behind every earlier submission
        VkSemaphoreSubmitInfo bw = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = so.wsem, .value = so.wait,
                                    .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                              os = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = so.ssem, .value = so.signal,
                                    .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
        if (so.wsem && (so.wait || so.wsem != so.ssem)) si.waitSemaphoreInfoCount = 1, si.pWaitSemaphoreInfos = &bw;
        if (so.ssem) sig[1] = os;
        si.signalSemaphoreInfoCount = so.ssem ? 2 : 1, si.pSignalSemaphoreInfos = sig;
        const char *prev = hang_mark_val("replay part: vkQueueSubmit2", cur_fence);
        VkResult r = queue_submit(c->gfx_queue, &si);
        hang_mark(prev);
        if (r == VK_SUCCESS && so.ssem) vk_sparse_order_submitted(so.signal);
        part_sent(cur_fence, r);
        vk_queue_unlock();
    }
    if (ss) ss_ns[SS_SPLIT_SUBMIT2] += kern_now_ns() - k0, ss_splits++;
split_next:;
    vk_mem_note_submit(++part_val);   // objects destroyed from here on may be in use by the part just submitted
    if (ss) k0 = kern_now_ns();
    CmdSlot *s = take_slot(c, cur_fence);   // the submitted part keeps its slot until the value is reached
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (ss) q1 = kern_now_ns(), ss_ns[SS_SPLIT_CLAIM] += q1 - k0, k0 = q1;
    vkBeginCommandBuffer(s->cb, &bi);
    if (ss) ss_ns[SS_SPLIT_BEGIN] += kern_now_ns() - k0;
    if (vk_guard_on()) vk_guard_cb_begin(s->cb);
    vk_ts_begin(s->cb);
    rec_begin(s->cb);
    if (ss) ss_ns[SS_SPLIT_Q] += kern_now_ns() - q0;
    return s->cb;
}

// Asynchronous replay (vk_backend.c): the value the next queued submission or present will signal. Values are handed
// out in queue order and the replay thread submits them in that order, so each vk_sync_submit gets exactly its value.
uint64_t vk_sync_reserve(void) {
    vk_sync_start();
    plat_mutex_lock(&st_lock);
    uint64_t nf = __atomic_load_n(&next_fence, __ATOMIC_ACQUIRE);
    if (reserved < issued) reserved = issued;
    if (reserved < nf) reserved = nf;
    uint64_t v = ++reserved;
    plat_mutex_unlock(&st_lock);
    return v;
}

uint64_t vk_sync_submit(const uint64_t *handles, int n) {
    vk_sync_start();
    VkCtx *c = vk_ctx();
    int ss = (rt_trace & RT_TRACE_PERF) != 0;
    uint64_t q0 = ss ? kern_now_ns() : 0, q1;
    plat_mutex_lock(&sub_lock);
    uint64_t c0 = 0;
    if (ss) q1 = kern_now_ns(), __atomic_fetch_add(&ss_ns[SS_LOCK], q1 - q0, __ATOMIC_RELAXED), q0 = q1, c0 = thread_cpu_ns();
    vk_mem_dirty_submit();   // MKW_TRACE=perf: what a mirror would upload before this submit
    uint64_t fence = __atomic_add_fetch(&next_fence, 1, __ATOMIC_ACQ_REL);
    uint64_t rec0_ns = ss ? kern_now_ns() : 0;
    cur_fence = fence;
    vk_mem_recording(fence);
    CmdSlot *s = take_slot(c, fence);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    uint64_t t0 = perf_begin();
    vkBeginCommandBuffer(s->cb, &bi);
    if (vk_guard_on()) vk_guard_cb_begin(s->cb);
    vk_ts_begin(s->cb);
    rec_begin(s->cb);
    int recorded = vk_exec_record(s->cb, handles, n, fence);
    if (ss) ss_ns[SS_WALK] += kern_now_ns() - q0;
    s = &slots[cur_slot];   // the last part (vk_sync_split)
    rec_end();
    if (recorded) vk_ts_end(s->cb, fence);
    else vk_ts_drop();
    if (vkEndCommandBuffer(s->cb) != VK_SUCCESS) {
        static int warned;
        if (!warned++) rt_log("vk: submission command buffer recording failed: draws skipped");
        recorded = 0;
    }
    perf_replay(t0);
    if (ss) q1 = kern_now_ns(), ss_ns[SS_RECORD] += q1 - q0, q0 = q1, ss_ns[SS_RECORD_CPU] += thread_cpu_ns() - c0;
    // After the recording: the uploads it asked for (and every earlier one) precede it in queue order, behind the
    // sparse binds it made (the uploads may copy into the levels they bind). Only take g_ql when binds are queued
    // (ko-sw13: unconditional g_ql here flushed parts[] synchronously on the replay thread for 73.2 ms/s).
    if (vk_sparse_binds_queued()) {
        vk_queue_lock();
        vk_sparse_order(fence, 2);
        vk_queue_unlock();
    }
    vk_upload_flush(0);
    if (ss) q1 = kern_now_ns(), ss_ns[SS_UPLOAD] += q1 - q0, q0 = q1;
    VkCommandBuffer pro = prologue(c, fence);
    if (ss) q1 = kern_now_ns(), ss_ns[SS_PROLOGUE] += q1 - q0, q0 = q1;
    s = &slots[cur_slot];
    VkCommandBufferSubmitInfo cbi[2] = {{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = pro},
                                        {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->cb}};
    VkSemaphoreSubmitInfo sig[3] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = c->timeline,
                                     .value = fence, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                    {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = part_sem,
                                     .value = part_val + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
                        .commandBufferInfoCount = (pro ? 1u : 0u) + (recorded ? 1u : 0u),
                        .pCommandBufferInfos = pro ? cbi : cbi + 1, .signalSemaphoreInfoCount = 2,
                        .pSignalSemaphoreInfos = sig};
    wb_wait(fence);
    s->fence = recorded ? fence : 0;
    uint64_t pv = ++part_val;
    vk_mem_note_submit(pv);
    vk_mem_recording(0);
    if (ss) {
        uint64_t rec1_ns = kern_now_ns();
        __atomic_store_n(&rec_start_ns[fence & 1023], rec0_ns, __ATOMIC_RELAXED);
        __atomic_store_n(&rec_end_ns[fence & 1023], rec1_ns, __ATOMIC_RELAXED);
        __atomic_store_n(&rec_val[fence & 1023], fence, __ATOMIC_RELEASE);
    }
#ifdef MKW_PS5_NATIVE
    if (vk_sync_submit_enabled()) {
        // Defer the final submission part to submit_thread on PS5 so the replay thread moves straight to the next
        // submission while submit_thread runs RADV vkQueueSubmit2 (eliminating 20-42 ms post-replay stalls in ko-sw13).
        part_defer_locked(&si, pro ? cbi : cbi + 1, (int)si.commandBufferInfoCount, sig, VK_NULL_HANDLE, fence,
                          1, 1, 1, 1, pv);
    } else {
#else
    {
#endif
        vk_queue_lock();
        VkSparseOrder so = vk_sparse_order(fence, 1);   // sparse binds made for it, behind every earlier submission
        VkSemaphoreSubmitInfo bw = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = so.wsem, .value = so.wait,
                                    .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
        sig[2] = (VkSemaphoreSubmitInfo){.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = so.ssem,
                                         .value = so.signal, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
        if (so.ssem) si.signalSemaphoreInfoCount = 3;
        if (so.wsem && (so.wait || so.wsem != so.ssem)) si.waitSemaphoreInfoCount = 1, si.pWaitSemaphoreInfos = &bw;
        const char *prev = hang_mark_val("replay submission: vkQueueSubmit2", fence);
        VkResult r = queue_submit(c->gfx_queue, &si);
        hang_mark(prev);
        if (r == VK_SUCCESS && so.ssem) vk_sparse_order_submitted(so.signal);
        vk_queue_unlock();
        vk_tl_queue_submit(fence);
        __atomic_store_n(&queued, fence, __ATOMIC_RELEASE);
        if (r == VK_ERROR_DEVICE_LOST) vk_exec_recent_log();
        if (r != VK_SUCCESS) rt_fatal("vk: vkQueueSubmit2 of value %llu failed (%d)", (unsigned long long)fence, (int)r);
        plat_mutex_lock(&st_lock);
        issued_part = pv;
        sub_val[fence & 1023] = fence;
        sub_ns[fence & 1023] = kern_now_ns();
        __atomic_store_n(&issued, fence, __ATOMIC_RELEASE);
        plat_cond_broadcast(&cv_work);
        plat_mutex_unlock(&st_lock);
    }
    static unsigned subs;
    if (++subs % 4096 == 0) {
        rec_stats_log();
        if (wb_waits || wb_skips)
            rt_log("vk: %llu parts waited %.1f ms in all for an earlier write-back, %llu found it done (MKW_WB_ORDER)",
                   (unsigned long long)wb_waits, (double)wb_ns / 1e6, (unsigned long long)wb_skips);
        wb_waits = wb_skips = wb_ns = 0;
        if (mem_fence_early)
            rt_log("vk: %llu parts waited %.1f ms in all for the GPU of a fence released early before their shadow copy "
                   "(MKW_FENCE_EARLY)", (unsigned long long)fe_waits, (double)fe_ns / 1e6);
        fe_waits = fe_ns = 0;
    }
    if (ss) {
        ss_ns[SS_QUEUE] += kern_now_ns() - q0;
        if (++ss_subs >= 1200) ss_log();
    }
    plat_mutex_unlock(&sub_lock);
    return fence;
}

static _Thread_local VkCompletionList *defer_to;

void vk_completion_defer(VkCompletionList *l) { defer_to = l; }

void vk_completion_add(uint64_t fence, void (*fn)(void *), void *arg) {
    if (defer_to) {
        VkCompletionList *l = defer_to;
        if (l->n == l->cap) {
            l->cap = l->cap ? l->cap * 2 : 64;
            if (!(l->e = realloc(l->e, sizeof *l->e * (size_t)l->cap))) rt_fatal("vk: out of memory (completion list)");
        }
        l->e[l->n++] = (VkCompletionEnt){fence, fn, arg};
        return;
    }
    plat_mutex_lock(&st_lock);
    if (qhead + qn == qcap) {
        if (qhead) {
            memmove(queue, queue + qhead, sizeof *queue * (size_t)qn);
            qhead = 0;
        } else {
            int cap = qcap ? qcap * 2 : 256;
            Pending *q = realloc(queue, sizeof *q * (size_t)cap);
            if (!q) rt_fatal("vk: out of memory (completion queue)");
            queue = q, qcap = cap;
        }
    }
    queue[qhead + qn++] = (Pending){fence, fn, arg};
    // The completion thread sleeps only while nothing is issued beyond done: a callback for a later value (the replay's,
    // for the submission it records: counter reports, freed resources) becomes due through the submit, which wakes it.
    if (fence <= done) plat_cond_broadcast(&cv_work);
    plat_mutex_unlock(&st_lock);
}

// st_lock: ring of recent submission timestamps so fence_wait_impl can split waiting on replay vs GPU.

static int fence_wait_impl(uint64_t value, uint64_t timeout_ns, uint64_t *replay_ns);

int vk_sync_fence_wait(uint64_t value, uint64_t timeout_ns) {
    uint64_t p0 = perf_begin();
    int64_t w0 = vk_tl_on() > 0 && vk_sync_fence_done() < value ? (int64_t)plat_now_ns() : 0;
    const char *prev = hang_mark("fence wait (the completion thread's done)");
    uint64_t rep_ns = 0;
    int ok = fence_wait_impl(value, timeout_ns, &rep_ns);
    hang_mark(prev);
    if (w0) vk_tl_wait(value, w0, (int64_t)plat_now_ns());
    perf_end(PERF_FENCE, p0);
    perf_gpu_wait_split(p0, rep_ns);
    return ok;
}

// A wait that reached its limit (100 ms or more): where the value is (reserved by the replay, handed to the queue,
// reached by the GPU, released to waiters) and what the submission side was doing, to tell a GPU that has not finished
// from a submission held up (by the driver, a callback or the replay). The first 20, then one in 50.
static void stall_log(uint64_t value, uint64_t waited_ns, uint64_t res, uint64_t iss, uint64_t dn) {
    static unsigned n;
    unsigned k = __atomic_add_fetch(&n, 1, __ATOMIC_RELAXED);
    if (k > 20 && k % 50) return;
    VkCtx *c = vk_ctx();
    uint64_t gpu = 0;
    vkGetSemaphoreCounterValue(c->device, c->timeline, &gpu);
    int64_t now = (int64_t)kern_now_ns();
    int64_t qs = __atomic_load_n(&qsub_since, __ATOMIC_RELAXED), gs = __atomic_load_n(&comp_gpu_since, __ATOMIC_RELAXED);
    int64_t cs = __atomic_load_n(&comp_cb_since, __ATOMIC_RELAXED);
    void (*fn)(void *) = __atomic_load_n(&comp_cb_fn, __ATOMIC_RELAXED);
    unsigned inflight;
    int building;
    vk_pipeline_async_busy(&inflight, &building);
    char sub[48] = "idle", comp[96] = "idle";
    if (qs) snprintf(sub, sizeof sub, "in vkQueueSubmit2 for %.1f ms", (double)(now - qs) / 1e6);
    if (cs)
        snprintf(comp, sizeof comp, "in the callback build/mkw+%#llx for %.1f ms",
                 (unsigned long long)((uintptr_t)fn - plat_exe_base()), (double)(now - cs) / 1e6);
    else if (gs)
        snprintf(comp, sizeof comp, "waiting for the GPU for %.1f ms", (double)(now - gs) / 1e6);
    rt_log("vk: fence wait %u for %llu gave up after %.1f ms: reserved %llu issued %llu queued %llu gpu %llu done %llu, "
           "parts waiting %d; submit %s; completion thread %s; pipelines %u queued or building, %d workers busy", k,
           (unsigned long long)value, (double)waited_ns / 1e6, (unsigned long long)res, (unsigned long long)iss,
           (unsigned long long)vk_sync_fence_queued(), (unsigned long long)gpu, (unsigned long long)dn,
           __atomic_load_n(&pend_n, __ATOMIC_ACQUIRE), sub, comp, inflight, building);
}

// Per-thread breakdown of the most recent fence_wait_impl call so nvnSyncWait can split its ledger into
// PERF_LG_SYNC_REPLAY (pre_rec + rec), PERF_LG_SYNC_SUBQ (vkQueueSubmit2), and true PERF_LG_SYNC_GPU. Why: the
// PS5 knockout runs' sync_gpu frames (T-025/T-026, 07-08/12/2026) were mostly a part's vkQueueSubmit2 of 15-27 ms
// with the frame's last part queued behind it (the console holding sceAgcDriverSubmitDcb during a long
// sceAgcSuspendPoint), while the GPU's own wait stayed under ~5 ms: one ledger kind blamed the GPU for the queue.
typedef struct { uint64_t fence, replay_ns, subq_ns, gpu_ns; int valid; } SyncWaitSplit;
static _Thread_local SyncWaitSplit last_wait_split;

int vk_sync_last_wait_split(uint64_t value, uint64_t *replay_ns, uint64_t *subq_ns, uint64_t *gpu_ns) {
    if (!last_wait_split.valid || last_wait_split.fence != value) return 0;
    if (replay_ns) *replay_ns = last_wait_split.replay_ns;
    if (subq_ns) *subq_ns = last_wait_split.subq_ns;
    if (gpu_ns) *gpu_ns = last_wait_split.gpu_ns;
    last_wait_split.valid = 0;
    return 1;
}

static int fence_wait_impl(uint64_t value, uint64_t timeout_ns, uint64_t *replay_ns) {
    vk_sync_start();
    last_wait_split.valid = 0;
    plat_mutex_lock(&st_lock);
    int ok;
    uint64_t waited = 0, res = 0, iss = 0, dn = 0;
    *replay_ns = 0;
    if (value > issued && value > reserved && value > __atomic_load_n(&next_fence, __ATOMIC_ACQUIRE)) {
        ok = 0;   // never submitted nor queued: never reached (as in the null back end)
    } else {
        uint64_t t0 = kern_now_ns();
        int waited_replay = issued < value;
        while (done < value) {
            if (timeout_ns < (1ull << 62)) {
                uint64_t el = kern_now_ns() - t0;
                if (el >= timeout_ns) break;
                plat_cond_wait_ns(&cv_done, &st_lock, timeout_ns - el);
            } else {
                plat_cond_wait(&cv_done, &st_lock);
            }
        }
        uint64_t t1 = kern_now_ns();
        uint64_t sn = (sub_val[value & 1023] == value) ? sub_ns[value & 1023] : 0;
        if (waited_replay) {
            if (issued < value) *replay_ns = t1 - t0;
            else if (sn > t0) *replay_ns = sn - t0;
        }
        ok = done >= value;
        if (!ok) waited = kern_now_ns() - t0, res = reserved, iss = issued, dn = done;
        int perf_on_now = (rt_trace & RT_TRACE_PERF) != 0;
        int log_slow = perf_on_now && ok && (t1 - t0) >= 20000000ull;
        uint64_t rs = 0, re = 0;
        if (perf_on_now && __atomic_load_n(&rec_val[value & 1023], __ATOMIC_ACQUIRE) == value) {
            rs = __atomic_load_n(&rec_start_ns[value & 1023], __ATOMIC_RELAXED);
            re = __atomic_load_n(&rec_end_ns[value & 1023], __ATOMIC_RELAXED);
        }
        plat_mutex_unlock(&st_lock);
        if (perf_on_now) {
            uint64_t tot_ns = t1 > t0 ? t1 - t0 : 0;
            uint64_t rep_part = 0, subq_part = 0, gpu_part = 0;
            int have_rec = (rs > 0 && re >= rs);
            int have_sub = (sn > 0);
            if (have_rec) {
                uint64_t re_c = re < t0 ? t0 : (re > t1 ? t1 : re);
                rep_part = re_c - t0;
                if (have_sub) {
                    uint64_t sn_c = sn < re_c ? re_c : (sn > t1 ? t1 : sn);
                    subq_part = sn_c - re_c;
                    gpu_part = t1 > sn_c ? t1 - sn_c : 0;
                } else {
                    subq_part = t1 > re_c ? t1 - re_c : 0;
                }
            } else if (have_sub) {
                uint64_t sn_c = sn < t0 ? t0 : (sn > t1 ? t1 : sn);
                if (waited_replay) rep_part = sn_c - t0;
                else subq_part = sn_c - t0;
                gpu_part = t1 > sn_c ? t1 - sn_c : 0;
            } else {
                if (waited_replay) rep_part = tot_ns;
                else gpu_part = tot_ns;
            }
            last_wait_split = (SyncWaitSplit){value, rep_part, subq_part, gpu_part, 1};
        }
        if (log_slow) {
            double tot = (double)(t1 - t0) / 1e6;
            double pre = (rs > t0) ? (double)(rs - t0) / 1e6 : 0.0;
            uint64_t rlo = rs > t0 ? rs : t0;
            double rec = (re > rlo) ? (double)(re - rlo) / 1e6 : 0.0;
            uint64_t slo = re > t0 ? re : t0;
            double subq = (sn > slo) ? (double)(sn - slo) / 1e6 : 0.0;
            uint64_t glo = sn > t0 ? sn : t0;
            double gpu = (sn && t1 > glo) ? (double)(t1 - glo) / 1e6 : 0.0;
            rt_log("perf: slow sync_wait fence=%llu frame=%llu total=%.1f ms (pre_rec=%.1f rec=%.1f sub_q=%.1f gpu=%.1f)",
                   (unsigned long long)value, (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED),
                   tot, pre, rec, subq, gpu);
        }
        if (!ok && waited >= 100000000ull) stall_log(value, waited, res, iss, dn);
        return ok;
    }
    plat_mutex_unlock(&st_lock);
    if (!ok && waited >= 100000000ull) stall_log(value, waited, res, iss, dn);
    return ok;
}

uint64_t vk_sync_fence_done(void) { return __atomic_load_n(&done, __ATOMIC_ACQUIRE); }

uint64_t vk_sync_fence_queued(void) { return __atomic_load_n(&queued, __ATOMIC_ACQUIRE); }
// The newest value handed out (vk_sync_reserve) or submitted: no submission recorded so far, or being recorded now,
// signals a later one. Read without st_lock: a value only grows, and a stale one is still at least the fence of any
// submission whose recording began before the call.
uint64_t vk_sync_fence_reserved(void) {
    uint64_t r = __atomic_load_n(&reserved, __ATOMIC_ACQUIRE), i = __atomic_load_n(&issued, __ATOMIC_ACQUIRE);
    uint64_t nf = __atomic_load_n(&next_fence, __ATOMIC_ACQUIRE);
    uint64_t m = r > i ? r : i;
    return nf > m ? nf : m;
}

uint64_t vk_sync_issued(void) { return __atomic_load_n(&issued, __ATOMIC_ACQUIRE); }

// MKW_FENCE_EARLY: value is recorded and its last part handed to the queue (issued moves under st_lock and broadcasts
// cv_work). A value the replay will never record (beyond what was handed out) is never reached.
int vk_sync_issued_wait(uint64_t value, uint64_t timeout_ns) {
    vk_sync_start();
    plat_mutex_lock(&st_lock);
    uint64_t t0 = kern_now_ns();
    while (issued < value && (value <= reserved || value <= __atomic_load_n(&next_fence, __ATOMIC_ACQUIRE))) {
        uint64_t el = kern_now_ns() - t0;
        if (el >= timeout_ns) break;
        plat_cond_wait_ns(&cv_work, &st_lock, timeout_ns - el);
    }
    int ok = issued >= value;
    plat_mutex_unlock(&st_lock);
    return ok;
}

uint64_t vk_sync_part_next(void) { return __atomic_load_n(&part_val, __ATOMIC_ACQUIRE) + 1; }

uint64_t vk_sync_issued_pair(uint64_t *part) {
    plat_mutex_lock(&st_lock);
    uint64_t f = issued;
    *part = issued_part;
    plat_mutex_unlock(&st_lock);
    return f;
}

uint64_t vk_sync_part_done(void) {
    VkCtx *c = vk_ctx();
    uint64_t v = 0;
    if (c && part_sem) vkGetSemaphoreCounterValue(c->device, part_sem, &v);
    return v;
}

void vk_sync_part_wait(uint64_t value) {
    VkCtx *c = vk_ctx();
    if (!c || !part_sem) return;
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                              .pSemaphores = &part_sem, .pValues = &value};
    const char *prev = hang_mark_val("part wait (vkWaitSemaphores)", value);
    if (vkWaitSemaphores(c->device, &wi, UINT64_MAX) != VK_SUCCESS) rt_fatal("vk: wait for part %llu failed", (unsigned long long)value);
    hang_mark(prev);
}

void vk_sync_finish_submissions(void) {
    vk_sync_start();
    vk_queue_lock();
    vk_queue_unlock();
    vk_sync_fence_wait(__atomic_load_n(&issued, __ATOMIC_ACQUIRE), UINT64_MAX);
    vk_upload_flush(1);
}

void vk_sync_shutdown(void) {
    plat_mutex_lock(&start_lock);
    if (started) {
        vk_sync_finish_submissions();
        plat_mutex_lock(&st_lock);
        stop = 1;
        plat_cond_broadcast(&cv_work);
        plat_mutex_unlock(&st_lock);
        plat_thread_join(completion_thread);
        completion_thread = NULL;
        plat_mutex_lock(&st_lock);
        qhead = qn = 0;   // callbacks of values never submitted
        plat_mutex_unlock(&st_lock);
        plat_mutex_lock(&sub_lock);
        VkCtx *c = vk_ctx();
        if (c && cmd_pool) vkDestroyCommandPool(c->device, cmd_pool, NULL);
        vk_ts_shutdown(c);
        if (c && part_sem) vkDestroySemaphore(c->device, part_sem, NULL);
        part_sem = VK_NULL_HANDLE;
        cmd_pool = VK_NULL_HANDLE;
        free(slots);
        slots = NULL;
        nslots = 0;
        plat_mutex_unlock(&sub_lock);
        __atomic_store_n(&started, 0, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&start_lock);
}
