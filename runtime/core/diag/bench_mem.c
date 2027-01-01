// Memory report of the benchmark: what a long run does to memory, so a leak or a squeeze shows as numbers instead of
// a crash an hour in. MKW_BENCH=ko (a Knockout Tour: one race after another over the open world with no menu between,
// rally after rally) is made for it; tt and gp report it too.
//
// - A thread of its own samples once a second from the window's start (bench.c): nothing is added to the game,
//   replay or present threads (AGENTS.md). It reads only what is lock-free: plat_mem_pressure (PS5: free direct memory
//   over all its areas, on a scan buffer of its own so the governor's scan never finds it busy, and the largest area;
//   the guest's backed memory; free flexible memory; the page-table pools), plat_process_memory/plat_mem_info (Linux
//   and Windows: the process's resident and private memory, the machine's available memory), vk_mem_snap (the census
//   snapshot vk_mem_census refreshes every 15 frames: driver heap usage, VMA blocks, live and released textures,
//   sparse, shadows) and vk_mem_pressure (governor passes by level, bytes they freed, out-of-memory reliefs, deferred
//   staging uploads).
// - "bench: mem t=..." every BENCH_MEM_LOG_S: a run that dies of memory leaves its trend in the log
//   (tools/run/bench_mem.py turns those lines into a table, with or without the final report).
// - The report, per window and segment (bench.c: the rallies of ko, the save-split segments of tt and gp): each
//   measure's value at the start and end, its minimum or maximum, and its trend in MiB/min by least squares over the
//   samples (a leak is a steady rise of resident memory or fall of free memory across segments, where a squeeze is a
//   low minimum); the governor's hard passes, reliefs and deferred uploads within it. The whole window's numbers
//   again as "bench: memresult k=v ..." for tools/ps5/bench.py.
#include <stdio.h>
#include <string.h>

#include "bench_mem.h"
#include "cfg.h"
#include "heap_census.h"
#include "host.h"
#include "vk.h"
#include "platform/platform.h"

#define BENCH_MEM_SAMPLES 14400   // 4 h at one a second (MKW_BENCH_MAX's ceiling)
#define BENCH_MEM_LOG_S 30
#define MIB (1.0 / 1048576.0)

// Every measure in MiB, -1 when the platform has none. free: PS5 free direct memory (all areas), elsewhere the
// machine's available memory; resident: PS5 the guest's backed memory, elsewhere the process's resident memory.
enum { M_FREE, M_LARGEST, M_RESIDENT, M_PRIVATE, M_FLEX, M_CHEAP, M_VRAM, M_VMA, M_TEX, M_TEXREL, M_SPARSE, M_SHADOW, M_PTCPU,
       M_PTGPU, M_VMAHELD, M_N };   // the last: in VMA's blocks and used by nothing
static const struct { const char *name; int low_is_bad; } measure[M_N] = {
    {"free", 1},  {"largest", 1}, {"resident", 0}, {"private", 0}, {"flex_free", 1}, {"c_heap", 0}, {"vram", 0},     {"vma", 0},
    {"tex", 0},   {"tex_rel", 0}, {"sparse", 0},   {"shadow", 0},  {"pt_cpu_free", 1}, {"pt_gpu_free", 1}, {"vma_held", 0},
};
typedef struct {
    uint64_t ns;
    float v[M_N];
    uint32_t gov_soft, gov_hard, relieves, stg_deferred;   // since start
    uint64_t astc_def_lookups, astc_def_frames;            // by_id() zero stand-ins from MKW_ASTC_FRAME_TEXELS
    float gov_freed;                                       // MiB, since start
} Sample;

static Sample samples[BENCH_MEM_SAMPLES];
static volatile uint32_t nsamples;
static volatile int running;
static uint64_t t0;
static int32_t pt_cpu_total, pt_gpu_total;
static PlatThread *thread;

static float mib(int64_t b) { return b < 0 ? -1.0f : (float)(b * MIB); }

static void sample(Sample *s) {
    memset(s, 0, sizeof *s);
    s->ns = kern_now_ns();
    for (int m = 0; m < M_N; m++) s->v[m] = -1.0f;
    PlatMemPressure p;
    plat_mem_pressure(&p);
    if (p.dmem_free >= 0 || p.guest_backed >= 0) {   // the PS5
        s->v[M_FREE] = mib(p.dmem_free), s->v[M_LARGEST] = mib(p.dmem_largest), s->v[M_RESIDENT] = mib(p.guest_backed);
        s->v[M_FLEX] = mib(p.flex_free);
        s->v[M_PTCPU] = (float)p.pt_cpu_free, s->v[M_PTGPU] = (float)p.pt_gpu_free;
        pt_cpu_total = p.pt_cpu_total, pt_gpu_total = p.pt_gpu_total;
    } else {
        uint64_t res = 0, priv = 0;
        float used = -1, total = -1, proc = -1;
        plat_process_memory(&res, &priv);
        plat_mem_info(&used, &total, &proc);
        if (res) s->v[M_RESIDENT] = (float)(res * MIB);
        if (priv) s->v[M_PRIVATE] = (float)(priv * MIB);
        if (used >= 0 && total > 0) s->v[M_FREE] = total - used;
    }
    // The runtime's own C heap: on the PS5 the SDK's title heap, direct memory it has mapped (ps5_sys.c); elsewhere
    // what the allocator reports (mapped, else in use). A leak of the runtime's own allocations shows here.
    uint64_t h_use = 0, h_free = 0, h_map = 0;
    plat_heap_stats(&h_use, &h_free, &h_map);
    if (h_map || h_use) s->v[M_CHEAP] = (float)((h_map ? h_map : h_use) * MIB);
    VkMemSnap vs;
    vk_mem_snap(&vs);
    s->v[M_VRAM] = vs.drv_usage ? (float)(vs.drv_usage * MIB) : -1.0f;   // 0: no VK_EXT_memory_budget
    s->v[M_VMAHELD] = (float)((vs.vma_block > vs.vma_used ? vs.vma_block - vs.vma_used : 0) * MIB);
    s->v[M_VMA] = (float)(vs.vma_block * MIB), s->v[M_TEX] = (float)(vs.tex_live * MIB);
    s->v[M_TEXREL] = (float)(vs.tex_released * MIB), s->v[M_SPARSE] = (float)(vs.sparse * MIB);
    s->v[M_SHADOW] = (float)(vs.shadow * MIB);
    VkMemPressure vp;
    vk_mem_pressure(&vp);
    s->gov_soft = (uint32_t)vp.gov_soft, s->gov_hard = (uint32_t)vp.gov_hard, s->relieves = (uint32_t)vp.relieves;
    s->stg_deferred = (uint32_t)vp.stg_deferred, s->gov_freed = (float)(vp.gov_freed * MIB);
    vk_tex_astc_deferred(&s->astc_def_lookups, &s->astc_def_frames);
}

static void log_sample(const Sample *s) {
    char line[512];
    int o = snprintf(line, sizeof line, "bench: mem t=%.0f", (s->ns - t0) / 1e9);
    for (int m = 0; m < M_N && o < (int)sizeof line; m++)
        if (s->v[m] >= 0) o += snprintf(line + o, sizeof line - o, " %s=%.0f", measure[m].name, s->v[m]);
    if (o < (int)sizeof line)
        snprintf(line + o, sizeof line - o, " gov_hard=%u gov_soft=%u gov_freed=%.0f relieves=%u stg_deferred=%u",
                 s->gov_hard, s->gov_soft, s->gov_freed, s->relieves, s->stg_deferred);
    rt_log("%s", line);
}

// Texture churn (vk.h VkTexChurn) since the window's start: what was destroyed by cause, how much of it came back and
// how soon, and what creating entries cost. Cumulative: a segment's share is the difference of two lines.
static VkTexChurn churn0;
static void churn_log(const char *label) {
    VkTexChurn c;
    vk_tex_churn(&c);
    uint64_t made = c.made - churn0.made, mir = c.made_mir - churn0.made_mir, vn = c.vma_n - churn0.vma_n;
    char line[1600];
    int o = snprintf(line, sizeof line, "bench: tex churn %s: made %llu (mirrored %llu), create %.3f ms avg (vma %.3f)",
                     label, (unsigned long long)made, (unsigned long long)mir,
                     made ? (c.create_ns - churn0.create_ns) / 1e6 / made : 0.0,
                     vn ? (c.vma_ns - churn0.vma_ns) / 1e6 / vn : 0.0);
    for (int k = 0; k < VK_TC_N; k++)
        for (int r = 0; r < 2; r++) {
            uint64_t g = c.gone[k][r] - churn0.gone[k][r], b[VK_TC_AGES], bt = 0;
            for (int a = 0; a < VK_TC_AGES; a++) b[a] = c.back[k][r][a] - churn0.back[k][r][a], bt += b[a];
            if (!g || o >= (int)sizeof line) continue;
            o += snprintf(line + o, sizeof line - o, "; %s%s gone %llu back %llu (<1s %llu <5s %llu <30s %llu later %llu)",
                          vk_tc_names[k], r ? "/released" : "", (unsigned long long)g, (unsigned long long)bt,
                          (unsigned long long)b[0], (unsigned long long)b[1], (unsigned long long)b[2],
                          (unsigned long long)b[3]);
        }
    rt_log("%s", line);
    uint64_t d[VK_TD_N][VK_TD_WHY], t[VK_TD_N] = {0}, all = 0;
    for (int k = 0; k < VK_TD_N; k++)
        for (int w = 0; w < VK_TD_WHY; w++) d[k][w] = c.def[k][w] - churn0.def[k][w], t[k] += d[k][w], all += d[k][w];
    uint64_t lm = c.lod_made - churn0.lod_made, lr = c.lod_refined - churn0.lod_refined, lg = c.lod_gpu - churn0.lod_gpu;
    if (lm) rt_log("bench: astc low-detail %s: made %llu, made full later %llu, left low (GPU-written) %llu", label,
                   (unsigned long long)lm, (unsigned long long)lr, (unsigned long long)lg);
    if (!all) return;
    static const char *const cn[VK_TD_N] = {"never made", "gone >30s", "made before, record lost"};
    o = snprintf(line, sizeof line, "bench: astc deferred %s: %llu texture-frames in %llu episodes", label,
                 (unsigned long long)all, (unsigned long long)(c.def_episodes - churn0.def_episodes));
    for (int k = 0; k < VK_TD_N && o < (int)sizeof line; k++)
        o += snprintf(line + o, sizeof line - o, "; %s %llu (small cap %llu, large cap %llu, texel cap %llu)", cn[k],
                      (unsigned long long)t[k], (unsigned long long)d[k][0], (unsigned long long)d[k][1],
                      (unsigned long long)d[k][2]);
    if (o < (int)sizeof line)
        snprintf(line + o, sizeof line - o, "; levels 1: %llu (%.1f M texels) 2: %llu more: %llu (both %.1f M texels, "
                 "%.1f M two levels lower)", (unsigned long long)(c.def_lv[0] - churn0.def_lv[0]),
                 (c.def_tx_one - churn0.def_tx_one) / 1e6, (unsigned long long)(c.def_lv[1] - churn0.def_lv[1]),
                 (unsigned long long)(c.def_lv[2] - churn0.def_lv[2]), (c.def_tx - churn0.def_tx) / 1e6,
                 (c.def_tx_drop - churn0.def_tx_drop) / 1e6);
    rt_log("%s", line);
}

// The block census (vk.h VkTexBlocks), with the churn line: what whole-block eviction could give back.
static void blocks_log(void) {
    VkTexBlocks b;
    vk_tex_block_census(&b);
    const double M = 1048576.0;
    static const char *const pn[3] = {"mir", "rt", "texpool"};
    char line[1800];
    int o = snprintf(line, sizeof line, "bench: tex blocks: all %u blocks %.0f/%.0f MiB (%u holes, largest %.1f)",
                     b.all_blocks, b.all_block / M, b.all_alloc / M, b.all_holes, b.all_hole_max / M);
    for (int k = 0; k < 3 && o < (int)sizeof line; k++)
        o += snprintf(line + o, sizeof line - o, "; %s %u blocks %.0f/%.0f MiB (%u holes, largest %.1f)", pn[k],
                      b.pool_blocks[k], b.pool_block[k] / M, b.pool_alloc[k] / M, b.pool_holes[k], b.pool_hole_max[k] / M);
    if (o < (int)sizeof line)
        o += snprintf(line + o, sizeof line - o, "; mir entries %u in %u blocks %.0f MiB; would empty at idle", b.entries,
                      b.mir_blocks, b.mir_live / M);
    for (int t = 0; t < VK_TB_T && o < (int)sizeof line; t++)
        o += snprintf(line + o, sizeof line - o, " >%u: %u blocks (%.0f MiB live, %u more >=75%%, idle anywhere %.0f MiB)",
                      VK_TB_IDLE[t], b.empty_n[t], b.empty_live[t] / M, b.most_n[t], b.idle_live[t] / M);
    if (o < (int)sizeof line)
        o += snprintf(line + o, sizeof line - o,
                      "; rt targets %u + kept %u (%.0f MiB) in %u blocks %.0f MiB, %u kept-only, %u single, fill "
                      "<25%% %u <50%% %u <75%% %u more %u; would empty at idle",
                      b.rt_entries, b.rr_n, b.rr_bytes / M, b.rt_blocks, b.rt_live / M, b.rt_rr_only, b.rt_one,
                      b.rt_fill[0], b.rt_fill[1], b.rt_fill[2], b.rt_fill[3]);
    for (int t = 0; t < VK_TB_T && o < (int)sizeof line; t++)
        o += snprintf(line + o, sizeof line - o, " >%u: %u (%.0f MiB)", VK_TB_IDLE[t], b.rt_empty_n[t], b.rt_empty_live[t] / M);
    if (o < (int)sizeof line)
        snprintf(line + o, sizeof line - o, "; %.2f ms (tex_lock %.2f)", b.ms, b.lock_ms);
    rt_log("%s", line);
}

// MKW_GATE_MEM=1: the least free memory and the largest C heap of every 5 samples, from the first present on: the peak of a whole
// route with its start, not only of the race.
static void gate_mem(const Sample *s) {
    static int on = -1, k;
    static float least, heap;
    if (on < 0) on = cfg_get("MKW_GATE_MEM") != NULL;
    if (!on) return;
    if (!k || s->v[M_FREE] < least) least = s->v[M_FREE];
    if (!k || s->v[M_CHEAP] > heap) heap = s->v[M_CHEAP];
    if (++k == 5) rt_log("gatemem %.0f: least_free %.0f most_heap %.0f", (double)s->ns / 1e9, (double)least, (double)heap), k = 0;
}

static void sampler(void *arg) {
    (void)arg;
    uint64_t next_log = 0;
    while (__atomic_load_n(&running, __ATOMIC_ACQUIRE)) {
        uint32_t n = nsamples;
        if (n < BENCH_MEM_SAMPLES) {
            sample(&samples[n]);
            __atomic_store_n(&nsamples, n + 1, __ATOMIC_RELEASE);
            gate_mem(&samples[n]);
            if (samples[n].ns >= next_log) {
                log_sample(&samples[n]);
                churn_log("so far");
                blocks_log();
                next_log = samples[n].ns + BENCH_MEM_LOG_S * 1000000000ull;
            }
        }
        plat_sleep_ms(1000);
    }
}

void bench_mem_start(uint64_t t0_ns) {
    if (thread) return;
    t0 = t0_ns;
    vk_tex_churn(&churn0);
    __atomic_store_n(&running, 1, __ATOMIC_RELEASE);
    if (!(thread = plat_thread_new(sampler, NULL, "bench-mem"))) {
        rt_log("bench: no memory sampler thread: no memory report");
        running = 0;
        return;
    }
    plat_thread_set_priority(thread, PLAT_PRIO_BELOW_NORMAL);
    rt_log("bench: memory sampled every second (bench-mem thread), a line every %d s", BENCH_MEM_LOG_S);
    heap_census_start();   // MKW_HEAP_CENSUS: the game's own heaps, free and backed (heap_census.c)
}

void bench_mem_stop(void) {
    if (!thread) return;
    __atomic_store_n(&running, 0, __ATOMIC_RELEASE);
    plat_thread_join_ns(thread, 1500000000ull);   // a sample takes well under a second; the report does not wait on it
}

// Least-squares slope of measure m over samples [a, b), in MiB per minute; 0 with fewer than 2 valid samples.
static double slope(int m, uint32_t a, uint32_t b) {
    double n = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (uint32_t i = a; i < b; i++) {
        if (samples[i].v[m] < 0) continue;
        double x = (samples[i].ns - t0) / 60e9, y = samples[i].v[m];
        n++, sx += x, sy += y, sxx += x * x, sxy += x * y;
    }
    double d = n * sxx - sx * sx;
    return n >= 2 && d > 0 ? (n * sxy - sx * sy) / d : 0;
}

void bench_mem_report(const char *label, uint64_t a_ns, uint64_t b_ns, int result) {
    uint32_t n = __atomic_load_n(&nsamples, __ATOMIC_ACQUIRE), a = 0, b;
    while (a < n && samples[a].ns < a_ns) a++;
    for (b = a; b < n && samples[b].ns < b_ns; b++) {}
    if (b - a < 2) {
        rt_log("bench: mem %s%u samples: no memory statistics", label, b - a);
        return;
    }
    const Sample *f = &samples[a], *l = &samples[b - 1];
    rt_log("bench: mem %s%u samples over %.0f s (MiB; start -> end, worst, trend per minute):", label, b - a,
           (l->ns - f->ns) / 1e9);
    char res[1600];   // the memresult line, under rt_log's 2048 bytes
    int o = 0;
    for (int m = 0; m < M_N; m++) {
        float worst = -1;
        double worst_t = 0;
        int any = 0;
        for (uint32_t i = a; i < b; i++) {
            float v = samples[i].v[m];
            if (v < 0) continue;
            if (!any || (measure[m].low_is_bad ? v < worst : v > worst)) worst = v, worst_t = (samples[i].ns - t0) / 1e9;
            any = 1;
        }
        if (!any) continue;
        double tr = slope(m, a, b);
        const char *unit = m == M_PTCPU || m == M_PTGPU ? " units" : "";
        int32_t tot = m == M_PTCPU ? pt_cpu_total : m == M_PTGPU ? pt_gpu_total : 0;
        char of[32] = "";
        if (tot > 0) snprintf(of, sizeof of, " of %d", tot);
        rt_log("bench: mem %s  %-11s %8.0f -> %8.0f, %s %8.0f%s%s at %.0f s, %+.1f/min", label, measure[m].name, f->v[m],
               l->v[m], measure[m].low_is_bad ? "min" : "max", worst, unit, of, worst_t, tr);
        if (result && o < (int)sizeof res)
            o += snprintf(res + o, sizeof res - o, " %s_start=%.0f %s_end=%.0f %s_%s=%.0f %s_trend=%.1f", measure[m].name,
                          f->v[m], measure[m].name, l->v[m], measure[m].name, measure[m].low_is_bad ? "min" : "max",
                          worst, measure[m].name, tr);
    }
    uint32_t hard = l->gov_hard - f->gov_hard, soft = l->gov_soft - f->gov_soft, rel = l->relieves - f->relieves,
             def = l->stg_deferred - f->stg_deferred;
    uint64_t astc_def = l->astc_def_lookups - f->astc_def_lookups, astc_def_f = l->astc_def_frames - f->astc_def_frames;
    rt_log("bench: mem %s  governor %u hard and %u soft passes freeing %.0f MiB, %u out-of-memory reliefs, %u staging "
           "uploads deferred, %llu ASTC lookups deferred (%llu frames)", label, hard, soft, l->gov_freed - f->gov_freed,
           rel, def, (unsigned long long)astc_def, (unsigned long long)astc_def_f);
    if (result) churn_log("whole window");
    if (result) {
        if (o > (int)sizeof res - 1) o = (int)sizeof res - 1;
        rt_log("bench: memresult samples=%u secs=%.0f gov_hard=%u gov_soft=%u gov_freed=%.0f relieves=%u "
               "stg_deferred=%u astc_deferred=%llu astc_deferred_frames=%llu%s", b - a, (l->ns - f->ns) / 1e9, hard,
               soft, l->gov_freed - f->gov_freed, rel, def, (unsigned long long)astc_def,
               (unsigned long long)astc_def_f, o ? res : "");
    }
}
