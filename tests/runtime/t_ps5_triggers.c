// Host test of runtime/platform/ps5_triggers.c with its console calls stubbed (test_ps5_triggers.py builds it, and
// mutated copies of the module as negative controls): the ABI block's size and offsets, every command inside the
// DualSense's ranges for all inputs, OFF at once on Pit Stop, outside races, on disconnect and at shutdown, no command
// for an unchanged block, the 33 ms gap under constant modulation, a refused pad left alone while the others go on and
// taken back when it reconnects, the switch's values. SRC names the module to include. Prints "ok" or FAILED lines.
#define _GNU_SOURCE
#include <pthread.h>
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
static int s_race = 1, s_menu;
static int32_t s_initial = 100, s_list[4] = {100, -1, -1, -1};
static int s_open[1024];                 // by user: the template opened their pad (handle user + 1000)
static int s_refuse[1024];               // by user: scePadSetTriggerEffect fails
static int s_calls[1024];                // by user: calls made
static unsigned char s_last[1024][120];  // by user: the last block sent
static char s_cfg[4][2][64];
static unsigned s_cfg_ver = 1;
static PlatThreadFn s_spawned;

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void rt_log(const char *fmt, ...) { (void)fmt; }
const char *cfg_get(const char *name) {
    for (int i = 0; i < 4; i++) if (!strcmp(s_cfg[i][0], name)) return s_cfg[i][1];
    return NULL;
}
unsigned cfg_version(void) { return s_cfg_ver; }
static void cfg_put(const char *k, const char *v) {
    for (int i = 0; i < 4; i++)
        if (!s_cfg[i][0][0] || !strcmp(s_cfg[i][0], k)) {
            snprintf(s_cfg[i][0], 64, "%s", k), snprintf(s_cfg[i][1], 64, "%s", v), s_cfg_ver++;
            return;
        }
}
int race_scene_on(void) { return s_race; }
int menu_is_open(void) { return s_menu; }
uint64_t plat_now_ns(void) { return s_now; }
void plat_sleep_ms(uint32_t ms) { s_now += (uint64_t)ms * 1000000u; }
int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    (void)arg, (void)name, (void)stack;
    s_spawned = fn;   // not run: the test steps the thread itself
    return 1;
}
int sceUserServiceGetInitialUser(int32_t *u) { *u = s_initial; return 0; }
int sceUserServiceGetLoginUserIdList(int32_t list[4]) { memcpy(list, s_list, sizeof s_list); return 0; }
int scePadGetHandle(int32_t user, int32_t type, int32_t index) {
    (void)type, (void)index;
    return user >= 0 && user < 1024 && s_open[user] ? user + 1000 : (int)0x80920003;
}

#include SRC

int scePadSetTriggerEffect(int32_t handle, const TeParam *p) {
    int u = handle - 1000;
    if (u < 0 || u >= 1024 || !s_open[u]) return (int)0x80920003;
    s_calls[u]++;
    memcpy(s_last[u], p, sizeof *p);
    return s_refuse[u] ? (int)0x80920001 : 0;
}

// ---- checks
// A block is what the hardware takes: mask L2|R2, zero padding, each command in range or all-zero OFF.
static int block_ok(const unsigned char *b, char *why) {
    if (b[0] != 3) return sprintf(why, "mask %u", b[0]), 0;
    for (int i = 1; i < 8; i++) if (b[i]) return sprintf(why, "padding byte %d", i), 0;
    for (int t = 0; t < 2; t++) {
        const unsigned char *c = b + 8 + 56 * t;
        uint32_t mode;
        memcpy(&mode, c, 4);
        const unsigned char *d = c + 8;
        int used = 0;
        for (int i = 4; i < 8; i++) if (c[i]) return sprintf(why, "command %d padding", t), 0;
        if (mode == TE_OFF) used = 0;
        else if (mode == TE_FEEDBACK) {
            if (d[0] > 9 || d[1] < 1 || d[1] > 8) return sprintf(why, "feedback %u %u", d[0], d[1]), 0;
            used = 2;
        } else if (mode == TE_WEAPON) {
            if (d[0] < 2 || d[0] > 7 || d[1] <= d[0] || d[1] > 8 || d[2] < 1 || d[2] > 8)
                return sprintf(why, "weapon %u %u %u", d[0], d[1], d[2]), 0;
            used = 3;
        } else if (mode == TE_VIBRATION) {
            if (d[0] > 9 || d[1] < 1 || d[1] > 8 || d[2] < 1) return sprintf(why, "vibration %u %u %u", d[0], d[1], d[2]), 0;
            used = 3;
        } else return sprintf(why, "mode %u", mode), 0;
        for (int i = used; i < 48; i++) if (d[i]) return sprintf(why, "command %d byte %d past its values", t, i), 0;
    }
    return 1;
}

static void feed_all(int connected, uint8_t l2, uint8_t r2, uint8_t lx) {
    for (int p = 0; p < 4; p++) ps5_triggers_feed(p, connected, l2, r2, lx);
}
static void step(int n) {   // n of the thread's 8 ms ticks
    for (int i = 0; i < n; i++) tick(s_now), s_now += 8000000ull;
}
static uint32_t mode_of(int user, int trigger) {
    uint32_t m;
    memcpy(&m, s_last[user] + 8 + 56 * trigger, 4);
    return m;
}

int main(void) {
    char why[64];
    // the ABI
    CHECK(sizeof(TeParam) == 120, "ScePadTriggerEffectParam %zu bytes", sizeof(TeParam));
    CHECK(offsetof(TeParam, command[0].mode) == 8 && offsetof(TeParam, command[0].data) == 16, "L2 command offsets");
    CHECK(offsetof(TeParam, command[1].mode) == 64 && offsetof(TeParam, command[1].data) == 72, "R2 command offsets");
    CHECK(offsetof(TeParam, command[1].data.weapon.strength) == 74, "weapon strength offset");
    CHECK(offsetof(TeParam, command[1].data.vibration.frequency) == 74, "vibration frequency offset");

    // every command in range, whatever the values asked (all four modes and some out of the enum)
    long bad = 0;
    for (int mode = 0; mode < 6; mode++)
        for (int a = 0; a < 256; a += (a < 12 ? 1 : 17))
            for (int b = 0; b < 256; b += (b < 12 ? 1 : 17))
                for (int c = 0; c < 256; c += (c < 12 ? 1 : 17)) {
                    TeParam p;
                    Eff e = {(uint8_t)mode, (uint8_t)a, (uint8_t)b, (uint8_t)c};
                    te_param(&p, e, e);
                    if (!block_ok((const unsigned char *)&p, why) && bad++ < 3) CHECK(0, "mode %d %d %d %d: %s", mode, a, b, c, why);
                }
    CHECK(!bad, "%ld out-of-range blocks", bad);
    // the model at every strength and reading: valid blocks; inactive or zero strength: OFF
    bad = 0;
    for (int si = 0; si <= 20; si++)
        for (int l2 = 0; l2 < 256; l2 += 15)
            for (int r2 = 0; r2 < 256; r2 += 15)
                for (int lx = 0; lx < 256; lx += 15)
                    for (int act = 0; act < 2; act++) {
                        Hold h = {0};
                        Eff a, b;
                        model(&h, act, (float)si / 20, (uint8_t)l2, (uint8_t)r2, (uint8_t)lx, &a, &b);
                        TeParam p;
                        te_param(&p, a, b);
                        if (!block_ok((const unsigned char *)&p, why)) bad++;
                        if ((!act || !si) && !te_is_off(&p)) bad++;
                    }
    CHECK(!bad, "%ld bad model blocks", bad);
    Hold h = {0};
    Eff a, b;
    model(&h, 1, 0.65f, 0, 0, 128, &a, &b);
    CHECK(a.mode == TE_WEAPON && b.mode == TE_WEAPON && b.c == 5 && b.a == 3 && b.b == 5, "released: break 3-5 at 5");
    model(&h, 1, 0.65f, 0, 200, 128, &a, &b);
    CHECK(b.mode == TE_FEEDBACK && b.b == 1, "R2 held straight: light tension %d", b.b);
    model(&h, 1, 0.65f, 0, 200, 255, &a, &b);
    CHECK(b.mode == TE_FEEDBACK && b.b == 4, "R2 held, full steer: drift tension 4, got %d", b.b);
    model(&h, 1, 0.65f, 0, 120, 255, &a, &b);
    CHECK(b.mode == TE_FEEDBACK, "R2 at 120 after a press stays held (hysteresis)");
    model(&h, 1, 0.65f, 0, 100, 255, &a, &b);
    CHECK(b.mode == TE_WEAPON, "R2 below 112 is released");

    // the switch: 0 and off start nothing
    cfg_put("MKW_PS5_TRIGGERS", "off");
    ps5_triggers_feed(0, 1, 0, 0, 128);
    CHECK(!s_spawned && atomic_load(&state) == -1, "MKW_PS5_TRIGGERS=off started the thread");
    atomic_store(&state, 0);
    cfg_put("MKW_PS5_TRIGGERS", "1");
    ps5_triggers_feed(0, 1, 0, 0, 128);
    CHECK(s_spawned == thread_main && atomic_load(&state) == 1 && mode_on && !always, "1 should start in races mode");

    // the thread's set-up (thread_main without its loop): users 100-400 sign in
    for (int u = 100; u <= 400; u += 100) s_open[u] = 1;
    for (int i = 0; i < 4; i++) slot_user[i] = -1;
    slot_user[0] = s_initial;
    for (int i = 0; i < 4; i++) pads[i] = (Pad){.user = slot_user[i], .handle = -1};
    knobs();
    int32_t l4[4] = {100, 200, 300, 400};
    memcpy(s_list, l4, sizeof l4);
    scan_players();
    CHECK(pads[1].user == 200 && pads[3].user == 400 && pads[3].handle == 1400, "players' users and handles");

    // a race, Pit Stop closed: one command per pad, then none while nothing changes
    feed_all(1, 0, 0, 128);
    step(1);
    for (int u = 100; u <= 400; u += 100) {
        CHECK(s_calls[u] == 1 && mode_of(u, 0) == TE_WEAPON && mode_of(u, 1) == TE_WEAPON, "user %d: first block", u);
        CHECK(block_ok(s_last[u], why), "user %d: %s", u, why);
    }
    step(300);
    for (int u = 100; u <= 400; u += 100) CHECK(s_calls[u] == 1, "user %d: %d calls for an unchanged block", u, s_calls[u]);

    // constant modulation: R2 held, the stick sweeping every tick for 1 s: no more than one block per 33 ms
    int before = s_calls[100];
    for (int i = 0; i < 125; i++) {
        ps5_triggers_feed(0, 1, 0, 255, (uint8_t)(i * 37));
        step(1);
    }
    int n = s_calls[100] - before;
    CHECK(n >= 5 && n <= 1000 / 33 + 1, "modulation for 1 s sent %d blocks", n);
    CHECK(block_ok(s_last[100], why), "modulated block: %s", why);

    // Pit Stop opens mid-modulation: OFF at once (inside the 33 ms gap), then nothing
    ps5_triggers_feed(0, 1, 0, 255, 255);
    step(1);
    s_menu = 1;
    before = s_calls[100];
    step(1);
    CHECK(s_calls[100] == before + 1 && mode_of(100, 0) == TE_OFF && mode_of(100, 1) == TE_OFF, "Pit Stop: OFF at once");
    step(50);
    CHECK(s_calls[100] == before + 1, "OFF repeated");
    s_menu = 0;
    step(1);
    CHECK(mode_of(100, 1) != TE_OFF, "back in the race after Pit Stop");
    // Home, the Control Center or a suspend (ps5_lifecycle.c's pause) mid-race: OFF at once, back after
    step(5);
    plat_life_paused_v = 1;
    before = s_calls[100];
    step(1);
    CHECK(s_calls[100] == before + 1 && mode_of(100, 0) == TE_OFF && mode_of(100, 1) == TE_OFF, "paused: OFF at once");
    step(50);
    CHECK(s_calls[100] == before + 1, "paused: OFF repeated");
    plat_life_paused_v = 0;
    step(5);
    CHECK(mode_of(100, 1) != TE_OFF, "back in the race after the pause");
    // out of the race: OFF
    s_race = 0;
    step(1);
    CHECK(mode_of(100, 0) == TE_OFF && mode_of(200, 1) == TE_OFF, "menus: OFF");
    s_race = 1;
    step(10);

    // player 2's pad refuses: left alone, the others go on; reconnecting takes it back
    s_refuse[200] = 1;
    feed_all(1, 200, 0, 128);   // L2 held everywhere: a new block for every pad
    step(10);
    int c2 = s_calls[200];
    CHECK(pads[1].bad && !pads[0].bad && !pads[2].bad && !pads[3].bad, "only player 2 should be off");
    feed_all(1, 0, 0, 128);
    step(10);
    CHECK(s_calls[200] == c2 && s_calls[100] > 1 && mode_of(300, 0) == TE_WEAPON, "player 2 retried or others stopped");
    s_refuse[200] = 0;
    ps5_triggers_feed(1, 0, 0, 0, 128);
    step(2);
    ps5_triggers_feed(1, 1, 0, 0, 128);
    step(2);
    CHECK(!pads[1].bad && s_calls[200] > c2 && mode_of(200, 0) == TE_WEAPON, "player 2 not taken back on reconnect");

    // disconnect: OFF sent once, no complaint when the handle is gone
    before = s_calls[300];
    ps5_triggers_feed(2, 0, 0, 0, 128);
    step(5);
    CHECK(s_calls[300] == before + 1 && mode_of(300, 0) == TE_OFF, "disconnect: OFF");
    s_open[400] = 0;   // the template closed player 4's handle before the disconnect reached us
    ps5_triggers_feed(3, 0, 0, 0, 128);
    step(5);
    CHECK(!pads[3].bad, "a closed handle at disconnect marked the pad refused");
    s_open[400] = 1;
    ps5_triggers_feed(2, 1, 0, 0, 128), ps5_triggers_feed(3, 1, 0, 0, 128);
    step(2);
    CHECK(mode_of(300, 1) == TE_WEAPON && mode_of(400, 1) == TE_WEAPON, "reconnected pads not resumed");

    // strength: 0 loosens everything, live
    cfg_put("MKW_PS5_TRIGGERS_STRENGTH", "0");
    knobs();
    step(2);
    CHECK(mode_of(100, 0) == TE_OFF && mode_of(100, 1) == TE_OFF, "strength 0 not OFF");
    cfg_put("MKW_PS5_TRIGGERS_STRENGTH", "3");
    knobs();
    CHECK(strength == 0.65f, "strength 3 accepted: %g", (double)strength);
    step(10);

    // a user signs out: OFF to their pad, the player freed
    int32_t l3[4] = {100, 300, 400, -1};
    memcpy(s_list, l3, sizeof l3);
    before = s_calls[200];
    scan_players();
    CHECK(s_calls[200] == before + 1 && mode_of(200, 0) == TE_OFF && pads[1].user < 0, "sign-out: OFF and freed");

    // shutdown: OFF everywhere, and the thread sends nothing after
    ps5_triggers_shutdown();
    CHECK(mode_of(100, 1) == TE_OFF && mode_of(300, 1) == TE_OFF && mode_of(400, 1) == TE_OFF, "shutdown: OFF");
    before = s_calls[100];
    feed_all(1, 0, 255, 0);
    step(10);
    CHECK(s_calls[100] == before, "commands after shutdown");

    // always: active in menus too
    atomic_store(&state, 0), atomic_store(&stopping, 0);
    cfg_put("MKW_PS5_TRIGGERS", "always");
    ps5_triggers_feed(0, 1, 0, 0, 128);
    CHECK(always && mode_on, "always not taken");
    s_race = 0, s_menu = 1;
    pads[0].have_last = 0;
    step(2);
    CHECK(mode_of(100, 1) == TE_WEAPON, "always: no break in menus");

    if (failures) return 1;
    printf("ok\n");
    return 0;
}
