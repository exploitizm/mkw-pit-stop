// The compact performance HUD's state and rules (perf_hud.h): the frame-time ring, the target and its severities, the
// graph's scale and the memory headroom. Pure C, no allocation: the present thread calls it once per present.
#include "ui/menu/perf_hud.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

int perf_hud_mode_of(const char *v) {
    if (!v) return PERF_MODE_OFF;
    return !strcmp(v, "full") ? PERF_MODE_FULL : !strcmp(v, "compact") ? PERF_MODE_COMPACT
         : !strcmp(v, "fps") ? PERF_MODE_FPS : PERF_MODE_OFF;
}

const char *perf_hud_mode_next(const char *v) {
    switch (perf_hud_mode_of(v)) {
    case PERF_MODE_OFF: return "fps";
    case PERF_MODE_FPS: return "compact";
    case PERF_MODE_COMPACT: return "full";
    default: return "off";
    }
}

int perf_hud_perfmon_mode(int mode) { return mode == PERF_MODE_COMPACT ? PERF_MODE_OFF : mode; }

void perf_hud_reset(PerfHud *h) { memset(h, 0, sizeof *h); }

void perf_hud_add(PerfHud *h, float ms) {
    if (!(ms >= 0 && ms <= 3.4e38f)) return;   // NaN, negative or infinite (the SDK's isinf warns: generic assoc)
    h->ms[h->head] = ms;
    h->head = (h->head + 1) % PERF_HUD_N;
    if (h->count < PERF_HUD_N) h->count++;
}

void perf_hud_present(PerfHud *h, uint64_t now, int game) {
    if (h->last_present_ns && (now < h->last_present_ns || now - h->last_present_ns > PERF_HUD_STALL_NS)) {
        perf_hud_reset(h);   // a stall: the graph starts over instead of drawing one 5 s spike
    }
    if (game) {
        if (h->last_game_ns && now > h->last_game_ns) perf_hud_add(h, (float)((double)(now - h->last_game_ns) / 1e6));
        h->last_game_ns = now;
    }
    h->last_present_ns = now;
}

float perf_hud_at(const PerfHud *h, int i) {
    if (i < 0 || i >= h->count) return 0;
    return h->ms[(h->head - h->count + i + PERF_HUD_N) % PERF_HUD_N];
}

float perf_hud_target_ms(int interval, int hz) {
    if (interval < 1) interval = 1;
    if (hz <= 0) hz = 60;
    return 1000.0f * (float)interval / (float)hz;
}

float perf_hud_top_ms(float target_ms) {
    if (!(target_ms > 0)) target_ms = 1000.0f / 60;
    float t = 2 * target_ms;
    return t > 50 ? t : 50;
}

float perf_hud_norm(float ms, float top_ms) {
    if (!(ms > 0) || !(top_ms > 0)) return 0;
    float v = ms / top_ms;
    return v > 1 ? 1 : v;
}

int perf_hud_sev_ms(float ms, float target_ms) {
    if (!(target_ms > 0)) target_ms = 1000.0f / 60;
    if (!(ms >= 0)) return PERF_SEV_GOOD;
    if (ms > target_ms + 1000.0f / 60 + 0.05f) return PERF_SEV_BAD;   // 33.38 at 60 fps: 33.33 is two refreshes
    if (ms > target_ms * 1.1f) return PERF_SEV_WARN;
    return PERF_SEV_GOOD;
}

int perf_hud_sev_fps(float fps, float target_ms) {
    if (!(fps > 0)) return PERF_SEV_BAD;
    return perf_hud_sev_ms(1000.0f / fps, target_ms);
}

int perf_hud_sev_dmem(int64_t free_mib, int64_t largest_mib) {
    if ((free_mib >= 0 && free_mib < 128) || (largest_mib >= 0 && largest_mib < 32)) return PERF_SEV_BAD;
    if ((free_mib >= 0 && free_mib < 300) || (largest_mib >= 0 && largest_mib < 128)) return PERF_SEV_WARN;
    return PERF_SEV_GOOD;
}

void perf_hud_res_label(char *out, int cap, int lines, int fixed) {
    if (cap <= 0) return;
    if (lines <= 0) {
        out[0] = 0;
        return;
    }
    snprintf(out, (size_t)cap, "%dp %s", lines, fixed ? "FIX" : "DYN");
}
