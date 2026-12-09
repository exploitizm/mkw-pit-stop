// Host test of runtime/platform/ps5_lightbar.c with its console calls stubbed (test_ps5_lightbar.py builds it, and
// mutated copies of the module as negative controls): the drift tiers at their charge times and the release flash, no
// charge driving straight, the impact flash and its anti-strobe guard, the item colour, the 2-4 player fallback to
// player colours and back, Pit Stop, menus, player, off and shutdown at once, no call for an unchanged colour and at
// most 30 a second under constant change, the switch's values. SRC names the module to include. Prints "ok" or
// FAILED lines.
#define _GNU_SOURCE
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c, ...) do { if (!(c)) { printf("FAILED %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

#include "platform.h"

volatile int32_t plat_life_paused_v, plat_life_resume_gen_v;   // common.c's: the PS5 lifecycle's pause

// ---- stubs
static uint64_t s_now = 1000000000ull;
static int s_race, s_menu;
static char s_bar[32] = "dynamic";
static unsigned s_cfg_ver = 1;
static int s_calls[4];
static uint8_t s_rgb[4][3];
static uint64_t s_at[4];

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void rt_log(const char *fmt, ...) { (void)fmt; }
const char *cfg_get(const char *name) { return !strcmp(name, "MKW_PS5_LIGHTBAR") ? s_bar : NULL; }
unsigned cfg_version(void) { return s_cfg_ver; }
static void set_bar(const char *v) { snprintf(s_bar, sizeof s_bar, "%s", v), s_cfg_ver++; }
int race_scene_on(void) { return s_race; }
int menu_is_open(void) { return s_menu; }
uint64_t plat_now_ns(void) { return s_now; }
void plat_sleep_ms(uint32_t ms) { s_now += (uint64_t)ms * 1000000u; }
int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    (void)fn, (void)arg, (void)name, (void)stack;
    return 1;   // not run: the test steps the thread itself
}
void pad_player_light_bar(int player, uint8_t r, uint8_t g, uint8_t b) {
    if (player < 0 || player >= 4) return;
    s_calls[player]++, s_rgb[player][0] = r, s_rgb[player][1] = g, s_rgb[player][2] = b, s_at[player] = s_now;
}

#include SRC

// ---- helpers
#define P1 0x000040u   // input.c's player colours
#define P2 0x400000u
#define P3 0x004000u
#define P4 0x400028u
static const uint32_t PC[4] = {P1, P2, P3, P4};
static uint8_t in_l2[4], in_r2[4], in_lx[4] = {128, 128, 128, 128};
static int in_on[4];

static void feed(void) {
    for (int p = 0; p < 4; p++) ps5_lightbar_feed(p, in_on[p], in_l2[p], in_r2[p], in_lx[p], PC[p]);
}
static void step(int n) {   // n of the thread's 10 ms ticks, the pad poll feeding before each
    for (int i = 0; i < n; i++) feed(), tick(s_now), s_now += 10000000ull;
}
static void steps_s(float s) { step((int)(s * 100.0f + 0.5f)); }
static int is(int p, Rgb c) { return s_rgb[p][0] == chan(c.r) && s_rgb[p][1] == chan(c.g) && s_rgb[p][2] == chan(c.b); }
static int is_u(int p, uint32_t c) { return is(p, rgb_of(c)); }
static void show(int p, char *buf) { sprintf(buf, "(%u, %u, %u)", s_rgb[p][0], s_rgb[p][1], s_rgb[p][2]); }
static void neutral(int p) { in_l2[p] = 0, in_r2[p] = 0, in_lx[p] = 128; }

int main(void) {
    char got[40];
    int k;
    // the switch's values
    CHECK(mode_of(NULL, &k) == MODE_DYNAMIC && !k, "unset: dynamic");
    CHECK(mode_of("player", &k) == MODE_PLAYER && mode_of("off", &k) == MODE_OFF, "player, off");
    CHECK(mode_of("probe", &k) == MODE_DYNAMIC && k, "probe: dynamic after the probe");
    CHECK(mode_of("rainbow", &k) == MODE_DYNAMIC && !k, "an unknown value: dynamic");

    // the rumble feed keeps the strongest since the last look
    ps5_lightbar_rumble(0, 0.3f), ps5_lightbar_rumble(0, 0.9f), ps5_lightbar_rumble(0, 0.5f);
    CHECK(atomic_load(&peaks[0].v) == 230, "peak kept %u", atomic_load(&peaks[0].v));
    atomic_store(&peaks[0].v, 0);
    ps5_lightbar_rumble(9, 1), ps5_lightbar_rumble(-1, 1), ps5_lightbar_rumble(0, -1);   // ignored

    // one pad in the menus: its player colour at once, then nothing while nothing changes
    in_on[0] = 1;
    step(1);
    CHECK(ps5_lightbar_owns(), "the thread owns the bar");
    CHECK(s_calls[0] == 1 && is_u(0, P1), "connected: player colour at once, %d calls", s_calls[0]);
    step(300);
    CHECK(s_calls[0] == 1, "unchanged menus for 3 s: %d calls, want 1", s_calls[0]);

    // a race: eases to the racing blue, at most 30 calls a second, then none
    s_race = 1;
    int c0 = s_calls[0];
    steps_s(1.0f);
    show(0, got);
    CHECK(is(0, RACE), "race blue after 1 s: %s", got);
    CHECK(s_calls[0] - c0 <= 30 && s_calls[0] - c0 >= 2, "the fade took %d calls", s_calls[0] - c0);
    c0 = s_calls[0];
    steps_s(2.0f);
    CHECK(s_calls[0] == c0, "steady race blue: %d redundant calls", s_calls[0] - c0);

    // R2 held driving straight: a hop, no charge
    in_r2[0] = 255, in_lx[0] = 128;
    steps_s(5.0f);
    CHECK(pads[0].m.tier == 0 && pads[0].m.charge == 0 && is(0, RACE), "straight R2 charged %.2f s", (double)pads[0].m.charge);
    in_r2[0] = 0;
    step(5);

    // a drift: tiers at 0.8, 2.0 and 3.8 s of charge with the stick out
    in_r2[0] = 255, in_lx[0] = 255;
    steps_s(0.7f);
    CHECK(pads[0].m.tier == 0, "tier %d before 0.8 s", pads[0].m.tier);
    steps_s(0.2f);
    CHECK(pads[0].m.tier == 1, "tier %d at 0.9 s, want 1", pads[0].m.tier);
    steps_s(0.7f);   // 1.6 s
    show(0, got);
    CHECK(pads[0].m.tier == 1 && is(0, TIER[1]), "mini-turbo cyan blue at 1.6 s: tier %d %s", pads[0].m.tier, got);
    steps_s(0.5f);   // 2.1 s
    CHECK(pads[0].m.tier == 2, "tier %d at 2.1 s, want 2", pads[0].m.tier);
    steps_s(1.2f);   // 3.3 s
    show(0, got);
    CHECK(pads[0].m.tier == 2 && is(0, TIER[2]), "super orange at 3.3 s: tier %d %s", pads[0].m.tier, got);
    steps_s(0.4f);   // 3.7 s
    CHECK(pads[0].m.tier == 2, "tier %d at 3.7 s, want 2", pads[0].m.tier);
    steps_s(0.2f);   // 3.9 s
    CHECK(pads[0].m.tier == 3, "tier %d at 3.9 s, want 3", pads[0].m.tier);
    steps_s(0.8f);
    show(0, got);
    CHECK(is(0, TIER[3]), "ultra purple: %s", got);
    // the release: the tier's bright flash on that very tick, 0.4 s, then back to blue
    in_r2[0] = 0;
    c0 = s_calls[0];
    step(1);
    show(0, got);
    CHECK(s_calls[0] == c0 + 1 && is(0, bright(TIER[3])), "boost flash at once: %s", got);
    CHECK(pads[0].m.tier == 0 && pads[0].m.charge == 0, "charge reset on release");
    steps_s(0.3f);
    CHECK(is(0, bright(TIER[3])), "the flash holds 0.4 s");
    steps_s(1.0f);
    show(0, got);
    CHECK(is(0, RACE), "eased back to blue: %s", got);
    // stick back near the centre during a drift: still charging, at half rate
    in_r2[0] = 255, in_lx[0] = 255;
    step(2);
    in_lx[0] = 140;
    steps_s(1.0f);
    CHECK(pads[0].m.drift && pads[0].m.charge > 0.45f && pads[0].m.charge < 0.6f, "half-rate charge %.2f",
          (double)pads[0].m.charge);
    in_r2[0] = 0, in_lx[0] = 128;
    steps_s(1.0f);

    // an impact: crimson at once, 0.35 s; steady rumble after it does not flash again
    c0 = s_calls[0];
    ps5_lightbar_rumble(0, 0.9f);
    step(1);
    show(0, got);
    CHECK(s_calls[0] == c0 + 1 && is(0, IMPACT), "impact flash at once: %s", got);
    steps_s(0.2f);
    CHECK(is(0, IMPACT), "the impact holds");
    int flashes = 0;
    for (int i = 0; i < 400; i++) {   // 4 s of steady off-road rumble at 0.8
        ps5_lightbar_rumble(0, 0.8f);
        uint64_t before = pads[0].m.flash_until;
        step(1);
        flashes += pads[0].m.flash_until != before && pads[0].m.flash_impact;
    }
    CHECK(flashes == 0, "steady rumble flashed %d times", flashes);
    steps_s(1.0f);
    // spikes every 200 ms for 3 s: the guard keeps it to one flash per 1.55 s
    flashes = 0;
    for (int i = 0; i < 300; i++) {
        if (i % 20 == 0) ps5_lightbar_rumble(0, 1.0f);
        uint64_t before = pads[0].m.flash_until;
        step(1);
        flashes += pads[0].m.flash_until != before && pads[0].m.flash_impact;
    }
    CHECK(flashes >= 1 && flashes <= 2, "spikes every 200 ms for 3 s flashed %d times, want 1-2", flashes);
    steps_s(2.0f);

    // L2 held, not drifting: gold
    in_l2[0] = 255;
    steps_s(1.0f);
    show(0, got);
    CHECK(is(0, ITEM), "item gold: %s", got);
    in_l2[0] = 0;
    steps_s(1.0f);

    // constant change (item on and off every 150 ms for 5 s): at most 30 calls a second, none closer than 34 ms
    c0 = s_calls[0];
    uint64_t last = s_at[0], closest = ~0ull;
    for (int i = 0; i < 500; i++) {
        in_l2[0] = (i / 15) % 2 ? 255 : 0;
        step(1);
        if (s_at[0] != last) {
            if (s_at[0] - last < closest) closest = s_at[0] - last;
            last = s_at[0];
        }
    }
    CHECK(s_calls[0] - c0 <= 150, "constant change: %d calls in 5 s", s_calls[0] - c0);
    CHECK(closest >= MIN_GAP_NS, "two calls %llu ns apart", (unsigned long long)closest);
    in_l2[0] = 0;
    steps_s(1.0f);

    // a second pad: both show their player colours at once; it goes, and player 1 is dynamic again
    in_r2[0] = 255, in_lx[0] = 255;
    steps_s(1.5f);   // player 1 mid-drift, tier 1
    in_on[1] = 1, neutral(1);
    int c1 = s_calls[1];
    step(1);
    CHECK(is_u(0, P1) && is_u(1, P2) && s_calls[1] == c1 + 1, "2 pads: player colours at once (%d calls on pad 2)",
          s_calls[1] - c1);
    steps_s(3.0f);
    CHECK(is_u(0, P1) && is_u(1, P2) && pads[0].m.tier == 0, "2 pads: no dynamic colour while drifting");
    in_on[2] = 1, in_on[3] = 1, neutral(2), neutral(3);
    step(1);
    CHECK(is_u(2, P3) && is_u(3, P4) && is_u(0, P1), "4 pads: four player colours");
    in_on[1] = in_on[2] = in_on[3] = 0;
    steps_s(1.6f);   // tier 1 from 0.8 s, eased in by 1.6 s
    show(0, got);
    CHECK(pads[0].m.tier == 1 && is(0, TIER[1]), "1 pad again: back to dynamic (tier %d %s)", pads[0].m.tier, got);
    in_r2[0] = 0, in_lx[0] = 128;
    steps_s(1.5f);

    // Pit Stop: its cyan on the next tick; closed: eases back
    s_menu = 1;
    step(1);
    CHECK(is(0, PITSTOP), "Pit Stop cyan at once");
    s_menu = 0;
    steps_s(1.0f);
    CHECK(is(0, RACE), "Pit Stop closed: racing blue again");
    // out of the race: the player colour
    s_race = 0;
    steps_s(1.0f);
    CHECK(is_u(0, P1), "menus: player colour");
    s_race = 1;
    steps_s(1.0f);
    // Home, the Control Center or a suspend (ps5_lifecycle.c's pause) while holding an item: the calm player colour,
    // not gold; the race's colour again after
    in_l2[0] = 255;
    steps_s(1.0f);
    plat_life_paused_v = 1;
    steps_s(1.0f);
    CHECK(is_u(0, P1), "paused: player colour, not the item's gold");
    plat_life_paused_v = 0, in_l2[0] = 0;
    steps_s(1.0f);
    CHECK(is(0, RACE), "after the pause: racing blue again");

    // the switch, live: player and off at once, dynamic again
    set_bar("player");
    step(1);
    CHECK(is_u(0, P1), "player: at once");
    set_bar("off");
    step(1);
    CHECK(s_rgb[0][0] == 0 && s_rgb[0][1] == 0 && s_rgb[0][2] == 0, "off: dark at once");
    c0 = s_calls[0];
    steps_s(2.0f);
    CHECK(s_calls[0] == c0, "off: no redundant calls");
    set_bar("dynamic");
    steps_s(1.0f);
    CHECK(is(0, RACE), "dynamic again: racing blue");

    // a pad that goes and comes back starts from a clean bar, its colour sent at once
    in_on[0] = 0;
    step(3);
    in_on[0] = 1;
    c0 = s_calls[0];
    step(1);
    CHECK(s_calls[0] == c0 + 1, "reconnected: sent at once");

    // shutdown: each connected pad to its player colour (off: dark), nothing after
    in_on[1] = 1;
    step(2);
    ps5_lightbar_shutdown();
    CHECK(is_u(0, P1) && is_u(1, P2), "shutdown: player colours");
    c0 = s_calls[0];
    step(50);
    CHECK(s_calls[0] == c0, "after shutdown: %d calls", s_calls[0] - c0);
    mode = MODE_OFF;
    ps5_lightbar_shutdown();
    CHECK(s_rgb[0][0] == 0 && s_rgb[0][1] == 0 && s_rgb[0][2] == 0, "shutdown with off: dark");

    if (failures) return 1;
    printf("ok\n");
    return 0;
}
