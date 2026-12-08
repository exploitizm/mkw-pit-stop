// Host harness for runtime/ui/menu/perf_hud.c (tests/runtime/test_perf_hud.py): the module is included as SRC so a
// mutated copy can be built in its place. Prints "ok" or the failed checks ("FAILED ...") and exits non-zero.
#include <math.h>
#include <stdio.h>
#include <string.h>

#include SRC

static int fails;
#define CHECK(c, what)                                                \
    do {                                                              \
        if (!(c)) printf("FAILED %s (line %d)\n", what, __LINE__), fails++; \
    } while (0)
#define NEAR(a, b) (fabsf((float)(a) - (float)(b)) < 1e-3f)

static void modes(void) {
    CHECK(perf_hud_mode_of("off") == PERF_MODE_OFF && perf_hud_mode_of("fps") == PERF_MODE_FPS &&
              perf_hud_mode_of("compact") == PERF_MODE_COMPACT && perf_hud_mode_of("full") == PERF_MODE_FULL,
          "mode names");
    CHECK(perf_hud_mode_of(NULL) == PERF_MODE_OFF && perf_hud_mode_of("") == PERF_MODE_OFF &&
              perf_hud_mode_of("Compact") == PERF_MODE_OFF && perf_hud_mode_of("2") == PERF_MODE_OFF,
          "unknown modes are off");
    // full stays 2: perfmon_mode and perf_set_overlay read 2 as full
    CHECK(PERF_MODE_FULL == 2 && PERF_MODE_FPS == 1 && PERF_MODE_OFF == 0, "perfmon's numbers kept");
    const char *v = "off";
    static const char *const want[] = {"fps", "compact", "full", "off", "fps"};
    for (int i = 0; i < 5; i++) {
        v = perf_hud_mode_next(v);
        CHECK(!strcmp(v, want[i]), "cycle off -> fps -> compact -> full -> off");
    }
    CHECK(!strcmp(perf_hud_mode_next("bogus"), "fps"), "an unknown value cycles as off");
    CHECK(perf_hud_perfmon_mode(PERF_MODE_COMPACT) == 0, "compact is off for perfmon (no sampler)");
    CHECK(perf_hud_perfmon_mode(PERF_MODE_FULL) == 2 && perf_hud_perfmon_mode(PERF_MODE_FPS) == 1 &&
              perf_hud_perfmon_mode(PERF_MODE_OFF) == 0,
          "other modes pass through");
}

static void ring(void) {
    static PerfHud h;
    perf_hud_reset(&h);
    CHECK(h.count == 0 && perf_hud_at(&h, 0) == 0, "empty after reset");
    for (int i = 0; i < 50; i++) perf_hud_add(&h, (float)i);
    CHECK(h.count == 50 && NEAR(perf_hud_at(&h, 0), 0) && NEAR(perf_hud_at(&h, 49), 49), "partial ring in order");
    for (int i = 50; i < 300; i++) perf_hud_add(&h, (float)i);
    CHECK(h.count == PERF_HUD_N, "count stops at the ring size");
    int ordered = 1;
    for (int i = 0; i < PERF_HUD_N; i++) ordered &= NEAR(perf_hud_at(&h, i), 300 - PERF_HUD_N + i);
    CHECK(ordered, "wrapped ring oldest first, newest last");
    CHECK(perf_hud_at(&h, -1) == 0 && perf_hud_at(&h, PERF_HUD_N) == 0, "out of range reads are 0");
    int before = h.count, head = h.head;
    perf_hud_add(&h, NAN);
    perf_hud_add(&h, -1);
    perf_hud_add(&h, INFINITY);
    CHECK(h.count == before && h.head == head, "NaN, negative and infinite frame times dropped");
    perf_hud_add(&h, 0);
    CHECK(NEAR(perf_hud_at(&h, PERF_HUD_N - 1), 0), "a 0 ms frame is kept");
    perf_hud_reset(&h);   // a mode switch
    CHECK(h.count == 0 && h.head == 0 && h.last_game_ns == 0 && h.last_present_ns == 0, "reset on mode switch");
}

static void presents(void) {
    static PerfHud h;
    perf_hud_reset(&h);
    uint64_t t = 1000000000ull;
    perf_hud_present(&h, t, 1);
    CHECK(h.count == 0, "the first game frame has no interval");
    for (int i = 1; i <= 10; i++) perf_hud_present(&h, t + (uint64_t)i * 16666667ull, 1);
    CHECK(h.count == 10 && NEAR(perf_hud_at(&h, 9), 16.666667f), "game frames at 60 fps");
    // frame generation's made frames: presents with game 0 add nothing, the next game frame spans them
    uint64_t at = t + 10 * 16666667ull;
    perf_hud_present(&h, at + 8333333ull, 0);
    perf_hud_present(&h, at + 16666667ull, 1);
    CHECK(h.count == 11 && NEAR(perf_hud_at(&h, 10), 16.666667f), "made frames are not game frames");
    // a 3 s stall: the ring starts over rather than drawing it
    at += 16666667ull;
    perf_hud_present(&h, at + 3000000000ull, 1);
    CHECK(h.count == 0, "a stall over 2 s resets the ring");
    perf_hud_present(&h, at + 3000000000ull + 33333333ull, 1);
    CHECK(h.count == 1 && NEAR(perf_hud_at(&h, 0), 33.333333f), "frames after the stall count again");
    // exactly 2 s is not a stall (a 0.5 fps frame is drawn, clamped)
    uint64_t b = at + 4000000000ull;
    perf_hud_present(&h, b, 1);
    perf_hud_present(&h, b + PERF_HUD_STALL_NS, 1);
    CHECK(h.count >= 2 && NEAR(perf_hud_at(&h, h.count - 1), 2000), "a 2 s frame is kept");
    // a clock going back resets too
    perf_hud_present(&h, b, 1);
    CHECK(h.count == 0, "time going back resets the ring");
}

static void graph(void) {
    float t60 = perf_hud_target_ms(1, 60), t30 = perf_hud_target_ms(2, 60);
    CHECK(NEAR(t60, 16.666667f) && NEAR(t30, 33.333333f), "targets at 60 and 30 fps");
    CHECK(NEAR(perf_hud_target_ms(0, 0), 16.666667f) && NEAR(perf_hud_target_ms(-3, -1), 16.666667f),
          "bad interval or rate fall back to 60 fps");
    CHECK(NEAR(perf_hud_target_ms(4, 120), 33.333333f), "120 Hz logic, interval 4");
    CHECK(NEAR(perf_hud_top_ms(t60), 50) && NEAR(perf_hud_top_ms(t30), 66.666667f), "graph top 50 / 66.7 ms");
    CHECK(NEAR(perf_hud_top_ms(0), 50) && NEAR(perf_hud_top_ms(NAN), 50), "graph top without a target");
    float top = 50;
    CHECK(perf_hud_norm(0, top) == 0, "0 ms at the bottom");
    CHECK(NEAR(perf_hud_norm(16.666667f, top), 1.0f / 3), "16.7 ms a third up");
    CHECK(NEAR(perf_hud_norm(33.333333f, top), 2.0f / 3), "33.3 ms two thirds up");
    CHECK(perf_hud_norm(100, top) == 1 && perf_hud_norm(1e9f, top) == 1, "spikes clamp to the top");
    CHECK(perf_hud_norm(NAN, top) == 0 && perf_hud_norm(-5, top) == 0, "NaN and negatives at the bottom");
    CHECK(perf_hud_norm(10, 0) == 0 && perf_hud_norm(10, NAN) == 0, "no top: bottom, no division by 0");
    CHECK(perf_hud_norm(INFINITY, top) == 1, "infinite clamps to the top");
}

static void severity(void) {
    float t60 = 1000.0f / 60, t30 = 1000.0f / 30;
    CHECK(perf_hud_sev_ms(16.7f, t60) == PERF_SEV_GOOD && perf_hud_sev_ms(18.0f, t60) == PERF_SEV_GOOD,
          "60: on target is good");
    CHECK(perf_hud_sev_ms(20.0f, t60) == PERF_SEV_WARN && perf_hud_sev_ms(33.33f, t60) == PERF_SEV_WARN,
          "60: a dip up to 33.3 ms warns");
    CHECK(perf_hud_sev_ms(33.5f, t60) == PERF_SEV_BAD && perf_hud_sev_ms(100, t60) == PERF_SEV_BAD,
          "60: past 33.3 ms is bad");
    CHECK(perf_hud_sev_ms(33.4f, t30) == PERF_SEV_GOOD && perf_hud_sev_ms(16.7f, t30) == PERF_SEV_GOOD,
          "30: on target or faster is good");
    CHECK(perf_hud_sev_ms(40, t30) == PERF_SEV_WARN && perf_hud_sev_ms(50, t30) == PERF_SEV_WARN, "30: to 50 ms warns");
    CHECK(perf_hud_sev_ms(51, t30) == PERF_SEV_BAD, "30: past 50 ms is bad");
    CHECK(perf_hud_sev_ms(NAN, t60) == PERF_SEV_GOOD && perf_hud_sev_ms(20, 0) == PERF_SEV_WARN,
          "NaN good; no target is 60 fps");
    CHECK(perf_hud_sev_fps(60, t60) == PERF_SEV_GOOD && perf_hud_sev_fps(45, t60) == PERF_SEV_WARN &&
              perf_hud_sev_fps(25, t60) == PERF_SEV_BAD,
          "lows at 60 fps");
    CHECK(perf_hud_sev_fps(30, t30) == PERF_SEV_GOOD && perf_hud_sev_fps(22, t30) == PERF_SEV_WARN &&
              perf_hud_sev_fps(15, t30) == PERF_SEV_BAD,
          "lows at 30 fps");
    CHECK(perf_hud_sev_fps(0, t60) == PERF_SEV_BAD && perf_hud_sev_fps(NAN, t60) == PERF_SEV_BAD, "no rate is bad");
    // direct memory: > 300 good, < 300 warn, < 128 bad; largest < 128 warn, < 32 bad
    CHECK(perf_hud_sev_dmem(1500, 800) == PERF_SEV_GOOD && perf_hud_sev_dmem(301, 128) == PERF_SEV_GOOD,
          "dmem: plenty is good");
    CHECK(perf_hud_sev_dmem(299, 200) == PERF_SEV_WARN && perf_hud_sev_dmem(1500, 127) == PERF_SEV_WARN,
          "dmem: under 300 free or 128 largest warns");
    CHECK(perf_hud_sev_dmem(127, 100) == PERF_SEV_BAD && perf_hud_sev_dmem(1500, 31) == PERF_SEV_BAD,
          "dmem: under 128 free or 32 largest is bad");
    CHECK(perf_hud_sev_dmem(-1, 500) == PERF_SEV_GOOD && perf_hud_sev_dmem(-1, 20) == PERF_SEV_BAD &&
              perf_hud_sev_dmem(-1, -1) == PERF_SEV_GOOD,
          "dmem: unknown values do not count");
}

static void labels(void) {
    char b[24];
    perf_hud_res_label(b, sizeof b, 1080, 1);
    CHECK(!strcmp(b, "1080p FIX"), "1080p FIX");
    perf_hud_res_label(b, sizeof b, 2160, 0);
    CHECK(!strcmp(b, "2160p DYN"), "2160p DYN");
    perf_hud_res_label(b, sizeof b, 0, 1);
    CHECK(!b[0], "no lines, no label");
    char s[6];
    perf_hud_res_label(s, sizeof s, 1440, 1);
    CHECK(strlen(s) == 5 && !strncmp(s, "1440p", 5), "truncated to the buffer");
}

int main(void) {
    modes();
    ring();
    presents();
    graph();
    severity();
    labels();
    if (fails) return 1;
    printf("ok\n");
    return 0;
}
