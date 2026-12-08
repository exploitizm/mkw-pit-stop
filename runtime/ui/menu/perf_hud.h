// The compact performance HUD (MKW_PERF_OVERLAY=compact) and the overlay's mode switch: what menu.cpp draws, kept out of
// it so tests/runtime/test_perf_hud.py checks it under ASan and UBSan without Vulkan or ImGui. A ring of the last
// PERF_HUD_N game frame times for the sparkline, the severity of a frame time against the frame rate the game aims at,
// the graph's vertical scale, and the direct-memory headroom's severity. Present thread only; nothing allocates.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// MKW_PERF_OVERLAY's modes. The numbers 0-2 are those perfmon_mode and perf_set_overlay already take (2 full: the
// sampling thread and the event counts); compact is 3 so it never reads as full there (perf_hud_perfmon_mode).
// compact draws from the present thread's own clock and the platform's cached numbers only, so perfmon gets 0 for it:
// no sampling thread and no perfmon_frame on the render thread (perf.c perf_present), which fps already costs.
enum { PERF_MODE_OFF, PERF_MODE_FPS, PERF_MODE_FULL, PERF_MODE_COMPACT };
int perf_hud_mode_of(const char *value);           // "off" "fps" "compact" "full"; anything else is off
const char *perf_hud_mode_next(const char *value);   // the F10 cycle: off -> fps -> compact -> full -> off
int perf_hud_perfmon_mode(int mode);               // what perfmon_mode gets: compact counts as off

#define PERF_HUD_N 120        // two seconds of game frames at 60 fps
#define PERF_HUD_STALL_NS 2000000000ull   // a gap the ring should not draw (a load, the console's rest mode)

typedef struct {
    float ms[PERF_HUD_N];     // game frame times in ms, oldest at (head - count)
    int head, count;
    uint64_t last_present_ns, last_game_ns;
} PerfHud;

void perf_hud_reset(PerfHud *h);
// One present at now_ns; game: it shows a new game frame (frame generation's made frames do not). A gap over
// PERF_HUD_STALL_NS since the last present starts the ring over.
void perf_hud_present(PerfHud *h, uint64_t now_ns, int game);
void perf_hud_add(PerfHud *h, float ms);           // a frame time; NaN, infinite or negative ones are dropped
float perf_hud_at(const PerfHud *h, int i);        // i-th of the count frames, 0 the oldest; 0 out of range

// The frame time the game aims at: interval vsync ticks of hz (MKW_LOGIC_HZ; 0 is 60).
float perf_hud_target_ms(int interval, int hz);
// The graph's top in ms: 50 at 60 fps, twice the target at 30 fps and slower (66.7), so a missed frame stays inside.
float perf_hud_top_ms(float target_ms);
// ms as a height 0..1 of a graph whose top is top_ms; NaN and negatives are 0, past the top 1.
float perf_hud_norm(float ms, float top_ms);

enum { PERF_SEV_GOOD, PERF_SEV_WARN, PERF_SEV_BAD };
// A frame time against the target: within 10 % good; bad past one more 60 Hz refresh (33.3 ms at 60 fps, 50 at 30:
// smo-recomp's slow frame); warn between.
int perf_hud_sev_ms(float ms, float target_ms);
int perf_hud_sev_fps(float fps, float target_ms);  // a rate (the lows) as its frame time
// Direct-memory headroom in MiB (free in all areas, the largest area): bad under 128 free or 32 largest, warn under
// 300 or 128. A negative value is unknown and does not count.
int perf_hud_sev_dmem(int64_t free_mib, int64_t largest_mib);

// "1080p FIX" or "720p DYN" (MKW_FIXED_RES); "" for lines <= 0.
void perf_hud_res_label(char *out, int cap, int lines, int fixed);

#ifdef __cplusplus
}
#endif
