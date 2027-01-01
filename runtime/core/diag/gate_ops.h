// gate_ops.h: with MKW_GATE=1, CPU time of the submissions and the times between presents; with MKW_GATE_OPS=1, what the game asked for in a window of frames, the same for both back ends. For comparing them only.
#pragma once
#include "cfg.h"
#include "nvn_api.h"
#include "platform/platform.h"
#include "bench_mem.h"
static struct { uint64_t op[OP_COUNT_], samples, empty; struct { int w, h, f, d; uint64_t n, v; } rt[128]; } gate_o;
static const p_set_rt *gate_rt;
static void gate_draw(uint64_t v) {
    const tex_t *t = gate_rt ? gate_rt->n > 0 && gate_rt->color[0] ? gate_rt->color[0] : gate_rt->depth : NULL;
    const int w = t ? t->d.width : 0, h = t ? t->d.height : 0, f = t ? t->d.format : 0, d = gate_rt && gate_rt->depth ? 1 : 0;
    for (int i = 0; i < 128; i++) {
        if (gate_o.rt[i].n && (gate_o.rt[i].w != w || gate_o.rt[i].h != h || gate_o.rt[i].f != f || gate_o.rt[i].d != d)) continue;
        gate_o.rt[i].w = w, gate_o.rt[i].h = h, gate_o.rt[i].f = f, gate_o.rt[i].d = d, gate_o.rt[i].n++, gate_o.rt[i].v += v;
        return;
    }
}
static void gate_ops_walk(const op_hdr *h, int depth) {
    while (h) {
        const void *a = nvn_op_payload(h);
        if (h->op == OP_JUMP) { uint64_t t; memcpy(&t, a, 8); h = (const op_hdr *)(uintptr_t)t; continue; }
        if (h->op == OP_END) return;
        if (h->op < OP_COUNT_) gate_o.op[h->op]++;
        if (h->op == OP_REPORT_COUNTER) gate_o.samples += ((const p_report_counter *)a)->type == NVN_COUNTER_TYPE_SAMPLES_PASSED;
        if (h->op == OP_CALL) { uint64_t t; memcpy(&t, a, 8); if (depth < 8) gate_ops_walk((const op_hdr *)(uintptr_t)t, depth + 1); }
        else if (h->op == OP_SET_RT) gate_rt = a;
        else if (h->op == OP_DRAW) gate_draw((uint64_t)((const p_draw *)a)->count), gate_o.empty += ((const p_draw *)a)->count <= 0 || ((const p_draw *)a)->instances <= 0;
        else if (h->op == OP_DRAW_IDX) gate_draw((uint64_t)((const p_draw_idx *)a)->count), gate_o.empty += ((const p_draw_idx *)a)->count <= 0 || ((const p_draw_idx *)a)->instances <= 0;
        else if (h->op == OP_DRAW_IDX_IND || h->op == OP_DRAW_MESH) gate_draw(0);
        h = (const op_hdr *)(const void *)((const uint8_t *)h + ((h->size + 7) & ~7u));
    }
}
// The times between presents, for the percentiles of a race: called at every present, by the thread that presents.
static float gate_ms[600]; static uint32_t gate_n;
static int gate_on(void) { static int on = -1; if (on < 0) on = cfg_get("MKW_GATE") != NULL; return on; }
static void gate_present(uint64_t frame) {
    static uint64_t was;
    const uint64_t now = plat_now_ns();
    if (!was && cfg_get("MKW_GATE_MEM")) bench_mem_start(now);           // bench.c's own start comes later and changes nothing
    if (was && gate_on()) {
        if (gate_n == 250) {
            char s[250 * 7 + 1]; int n = 0;
            for (uint32_t i = 0; i < gate_n; i++) n += snprintf(s + n, sizeof s - (size_t)n, "%.1f ", (double)(gate_ms[i] > 999 ? 999 : gate_ms[i]));
            rt_log("gatems %llu: %s", (unsigned long long)frame, s), gate_n = 0;
        }
        gate_ms[gate_n++] = (float)((double)(now - was) / 1e6);
    }
    was = now;
}
static int gate_ops_on(void) { static int on = -1; if (on < 0) on = cfg_get("MKW_GATE_OPS") != NULL; return on; }
static void gate_ops_log(uint64_t frame, uint64_t frames) {
    if (!gate_ops_on() || !frames) return;
    char s[2000]; int n = 0;
    for (int i = 0; i < OP_COUNT_; i++) if (gate_o.op[i]) n += snprintf(s + n, sizeof s - (size_t)n, " %s=%.1f", nvn_op_name(i), (double)gate_o.op[i] / (double)frames);
    rt_log("gateops %llu: samples=%.1f empty=%.1f%s", (unsigned long long)frame, (double)gate_o.samples / (double)frames, (double)gate_o.empty / (double)frames, s);
    n = 0;
    for (int i = 0; i < 128 && gate_o.rt[i].n && n < 1900; i++) n += snprintf(s + n, sizeof s - (size_t)n, " %dx%d:%x:%d=%.1f", gate_o.rt[i].w, gate_o.rt[i].h, gate_o.rt[i].f, gate_o.rt[i].d, (double)gate_o.rt[i].n / (double)frames);
    rt_log("gatert %llu:%s", (unsigned long long)frame, s);
    memset(&gate_o, 0, sizeof gate_o);
}
