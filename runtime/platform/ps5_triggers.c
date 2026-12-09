// DualSense adaptive triggers on the PS5, for the four players' pads. MKW_PS5_TRIGGERS: 1 (default) in races; 0 off;
// always in menus too (to feel them without a race); probe as 1 after player 1's pad plays each effect for 1.5 s at
// the start, each scePadSetTriggerEffect result logged. MKW_PS5_TRIGGERS_STRENGTH (0.0-1.0, default 0.65, live).
//
// The model, from the pad's own readings and whether a race runs (race_scene.c) with Pit Stop closed (menu.cpp); no
// hook in the game's memory:
// - outside a race, in Pit Stop, with the pad gone or the switch off: no resistance on either trigger (OFF);
// - R2 (ZR: hop, drift) released: a weapon-style break between zones 3 and 5 of 10, where the game's hop starts
//   (ps5_input.c reads a trigger as pressed from 128 of 255, zone 5); held: a light feedback from zone 5 that grows
//   with the left stick's deflection, the drift's tension (four levels at the default strength, so a drift sends a few
//   commands, not one a frame);
// - L2 (ZL: item) released: the same break, so an item fires on the click; held (trailing an item): a light hold.
// The break at the default strength is 5 of 8 and the drift peaks at 4 of 8: firm, not a wall, for long rallies.
//
// ABI: scePadSetTriggerEffect(handle, const ScePadTriggerEffectParam *) takes a 120-byte block: a trigger mask
// (bit 0 L2, bit 1 R2), then one 56-byte command per trigger (L2 first): a 32-bit mode (0 off, 1 feedback, 2 weapon,
// 3 vibration, 4 slope feedback, 5 multiple-position feedback, 6 multiple-position vibration), 4 bytes of padding and 48
// bytes of the mode's parameters. The payload SDK has no pad header: the layout is the one PS5 titles are documented to
// use, checked on the console by the probe's results (a refused block returns an error, and that pad is left alone).
// The value ranges are the DualSense factory effects' as Nielk1's TriggerEffectGenerator documents them (MIT,
// gist 6d54cc2c, revision 6; ranges only, no code): feedback position 0-9 strength 1-8; weapon start 2-7, end start+1
// to 8, strength 1-8; vibration position 0-9, amplitude 1-8. te_fill clamps to them, so no out-of-range value is sent.
//
// Cost: input.c's pad poll stores four bytes per player (ps5_triggers_feed); this module's own thread looks every 8 ms
// and calls scePadSetTriggerEffect only when a pad's block changes, at most every 33 ms, except OFF, sent at once. A pad
// whose call fails is logged once and left alone until it reconnects; the other pads go on.
//
// Players: the template's player table is its own (PS5_VulkanTemplate platform.c, MIT): player 0 is the user who started
// the title, a new user's pad takes the first free player in the login list's order, a user who signs out frees theirs.
// slots_scan follows that rule on the same list once a second (only users whose pad the template opened) to find each
// player's handle; the two tables differ only if users sign in and out between the two scans.
#ifdef MKW_PS5_NATIVE
#include "platform.h"
#include "ps5_triggers.h"

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

extern void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern const char *cfg_get(const char *name);
extern unsigned cfg_version(void);
extern int race_scene_on(void);
extern int menu_is_open(void);

enum { PLAYERS = 4 };
int sceUserServiceGetInitialUser(int32_t *user_id);
int sceUserServiceGetLoginUserIdList(int32_t list[PLAYERS]);
int scePadGetHandle(int32_t user_id, int32_t port_type, int32_t index);

// ---- the ABI
enum { TE_OFF = 0, TE_FEEDBACK = 1, TE_WEAPON = 2, TE_VIBRATION = 3, TE_MASK_L2 = 1, TE_MASK_R2 = 2 };
typedef struct { uint8_t position, strength, padding[46]; } TeFeedback;
typedef struct { uint8_t start, end, strength, padding[45]; } TeWeapon;
typedef struct { uint8_t position, amplitude, frequency, padding[45]; } TeVibration;
typedef union { uint8_t off[48]; TeFeedback feedback; TeWeapon weapon; TeVibration vibration; } TeData;
typedef struct { uint32_t mode; uint8_t padding[4]; TeData data; } TeCommand;
typedef struct { uint8_t mask; uint8_t padding[7]; TeCommand command[2]; } TeParam;   // command[0] L2, [1] R2
_Static_assert(sizeof(TeData) == 48, "a trigger command's parameters are 48 bytes");
_Static_assert(sizeof(TeCommand) == 56, "a trigger command is 56 bytes");
_Static_assert(sizeof(TeParam) == 120, "ScePadTriggerEffectParam is 120 bytes");
_Static_assert(__builtin_offsetof(TeParam, command) == 8, "the commands start at 8");
_Static_assert(__builtin_offsetof(TeCommand, data) == 8, "a command's parameters start at 8");
int scePadSetTriggerEffect(int32_t handle, const TeParam *param);

// One trigger's wanted effect: mode and up to three values (feedback: position, strength; weapon: start, end,
// strength; vibration: position, amplitude, frequency).
typedef struct { uint8_t mode, a, b, c; } Eff;

static uint8_t clampu(int v, int lo, int hi) { return (uint8_t)(v < lo ? lo : v > hi ? hi : v); }

// e as a command in the hardware's ranges; a zero strength or amplitude is OFF.
static void te_fill(TeCommand *c, Eff e) {
    memset(c, 0, sizeof *c);
    switch (e.mode) {
    case TE_FEEDBACK:
        if (!e.b) break;
        c->mode = TE_FEEDBACK;
        c->data.feedback.position = clampu(e.a, 0, 9), c->data.feedback.strength = clampu(e.b, 1, 8);
        break;
    case TE_WEAPON: {
        if (!e.c) break;
        uint8_t s = clampu(e.a, 2, 7);
        c->mode = TE_WEAPON;
        c->data.weapon.start = s, c->data.weapon.end = clampu(e.b, s + 1, 8), c->data.weapon.strength = clampu(e.c, 1, 8);
        break;
    }
    case TE_VIBRATION:
        if (!e.b || !e.c) break;
        c->mode = TE_VIBRATION;
        c->data.vibration.position = clampu(e.a, 0, 9), c->data.vibration.amplitude = clampu(e.b, 1, 8);
        c->data.vibration.frequency = e.c;
        break;
    default:
        break;
    }
}
static void te_param(TeParam *p, Eff l2, Eff r2) {
    memset(p, 0, sizeof *p);
    p->mask = TE_MASK_L2 | TE_MASK_R2;
    te_fill(&p->command[0], l2), te_fill(&p->command[1], r2);
}
static int te_is_off(const TeParam *p) { return p->command[0].mode == TE_OFF && p->command[1].mode == TE_OFF; }

// ---- the model
#define PRESS 128     // ps5_input.c: a trigger is pressed from 128
#define RELEASE 112   // and let go again below 112 here, so a finger resting at the edge does not flip the effect
static const Eff OFF = {TE_OFF, 0, 0, 0};

typedef struct { int l2_held, r2_held; } Hold;

// The wanted effects of one player from a reading, the strength (0-1) and whether the triggers are active.
static void model(Hold *h, int active, float strength, uint8_t l2, uint8_t r2, uint8_t lx, Eff *el2, Eff *er2) {
    h->l2_held = l2 >= PRESS || (h->l2_held && l2 >= RELEASE);
    h->r2_held = r2 >= PRESS || (h->r2_held && r2 >= RELEASE);
    if (!active || !(strength > 0)) { *el2 = *er2 = OFF; return; }
    int click = (int)lroundf(8 * strength), drift_max = (int)lroundf(6 * strength);
    click = click < 1 ? 1 : click > 8 ? 8 : click;
    drift_max = drift_max < 1 ? 1 : drift_max > 8 ? 8 : drift_max;
    const Eff brk = {TE_WEAPON, 3, 5, (uint8_t)click};
    *el2 = h->l2_held ? (Eff){TE_FEEDBACK, 6, 1, 0} : brk;
    if (!h->r2_held) { *er2 = brk; return; }
    float steer = fabsf(((float)lx - 128.0f) / 127.0f);
    int level = steer < 0.25f ? 1 : 1 + (int)lroundf((steer - 0.25f) / 0.75f * (float)(drift_max - 1));
    *er2 = (Eff){TE_FEEDBACK, 5, (uint8_t)(level > drift_max ? drift_max : level), 0};
}

// ---- the players
typedef struct { _Atomic uint32_t v; } Feed;   // connected << 24 | l2 << 16 | r2 << 8 | lx, 0 never fed
static Feed feeds[PLAYERS];

typedef struct {
    int32_t user, handle;
    int bad;               // a call failed: left alone until the pad reconnects or the user changes
    int have_last;         // last holds what the pad has
    TeParam last;
    uint64_t sent_at;
    int was_connected;
    Hold hold;
} Pad;
static Pad pads[PLAYERS];
static int32_t slot_user[PLAYERS];

#define MIN_GAP_NS 33000000ull
static int mode_on, always, probe;
static float strength = 0.65f;
static unsigned cfg_seen = ~0u;
static _Atomic int state;      // 0 not started, 1 runs, -1 off, 2 starting
static _Atomic int stopping;
static uint64_t sends, skipped_same, deferred;

// The template's rule on the login list (users < 0 are empty); the users whose pad it has not opened are skipped.
static unsigned slots_scan(const int32_t in[PLAYERS]) {
    int32_t list[PLAYERS];
    for (int i = 0; i < PLAYERS; i++) list[i] = in[i] >= 0 && scePadGetHandle(in[i], 0, 0) >= 0 ? in[i] : -1;
    unsigned changed = 0;
    for (int p = 1; p < PLAYERS; p++) {
        if (slot_user[p] < 0) continue;
        int there = 0;
        for (int i = 0; i < PLAYERS; i++) there |= list[i] == slot_user[p];
        if (!there) slot_user[p] = -1, changed |= 1u << p;
    }
    for (int i = 0; i < PLAYERS; i++) {
        int known = list[i] < 0;
        for (int p = 0; p < PLAYERS && !known; p++) known = slot_user[p] == list[i];
        for (int p = 0; p < PLAYERS && !known; p++)
            if (slot_user[p] < 0) {
                slot_user[p] = list[i], changed |= 1u << p;
                break;
            }
    }
    return changed;
}

static void knobs(void) {
    unsigned v = cfg_version();
    if (v == cfg_seen) return;
    cfg_seen = v;
    const char *e = cfg_get("MKW_PS5_TRIGGERS_STRENGTH");
    float s = 0.65f;
    if (e && *e) {
        char *end;
        float x = strtof(e, &end);
        if (end != e && !*end && x >= 0 && x <= 1) s = x;
        else rt_log("hid: MKW_PS5_TRIGGERS_STRENGTH=%s is not 0.0-1.0: 0.65", e);
    }
    if (s != strength) rt_log("hid: adaptive trigger strength %.2f", (double)s);
    strength = s;
}

// Sends p to player i's pad when it differs from what the pad has; OFF at once, anything else at most every 33 ms.
static void put(int i, const TeParam *p, uint64_t now, int force) {
    Pad *pd = &pads[i];
    if (pd->bad || pd->handle < 0) return;
    if (pd->have_last && !memcmp(&pd->last, p, sizeof *p)) { skipped_same++; return; }
    if (!force && !te_is_off(p) && pd->have_last && now - pd->sent_at < MIN_GAP_NS) { deferred++; return; }
    int rc = scePadSetTriggerEffect(pd->handle, p);
    sends++;
    if (rc < 0) {
        rt_log("hid: adaptive triggers of player %d refused (0x%08x): off for that pad until it reconnects", i + 1,
               (unsigned)rc);
        pd->bad = 1, pd->have_last = 0;
        return;
    }
    pd->last = *p, pd->have_last = 1, pd->sent_at = now;
}

static void player_tick(int i, uint64_t now, int race) {
    Pad *pd = &pads[i];
    uint32_t f = atomic_load_explicit(&feeds[i].v, memory_order_relaxed);
    int connected = f >> 24 & 1;
    if (connected && !pd->was_connected) {   // (re)connected: ask the pad again, from a clean state
        pd->handle = pd->user >= 0 ? scePadGetHandle(pd->user, 0, 0) : -1;
        pd->bad = 0, pd->have_last = 0, pd->hold = (Hold){0};
    }
    Eff l2, r2;
    // paused: Home, the Control Center or a suspend has the pads (ps5_lifecycle.c): OFF, as in Pit Stop
    int active = mode_on && connected && !atomic_load_explicit(&stopping, memory_order_relaxed) &&
                 !plat_life_paused() && (always || (race && !menu_is_open()));
    model(&pd->hold, active, strength, (uint8_t)(f >> 16), (uint8_t)(f >> 8), (uint8_t)f, &l2, &r2);
    TeParam p;
    te_param(&p, l2, r2);
    if (connected) {
        put(i, &p, now, 0);
    } else if (pd->was_connected) {   // just gone: an OFF if the handle still takes it (the template may have closed
        if (pd->handle >= 0 && !pd->bad && pd->have_last && !te_is_off(&pd->last))   // it: no complaint then), and the
            scePadSetTriggerEffect(pd->handle, &p), sends++;                        // next connection starts over
        pd->have_last = 0;
    }
    pd->was_connected = connected;
}

static void scan_players(void) {
    int32_t list[PLAYERS] = {-1, -1, -1, -1};
    if (sceUserServiceGetLoginUserIdList(list) < 0) return;
    unsigned changed = slots_scan(list);
    for (int i = 0; i < PLAYERS; i++)
        if (changed & (1u << i)) {
            if (pads[i].handle >= 0 && pads[i].have_last && !te_is_off(&pads[i].last)) {
                TeParam off;
                te_param(&off, OFF, OFF);
                put(i, &off, plat_now_ns(), 1);
            }
            pads[i] = (Pad){.user = slot_user[i], .handle = slot_user[i] >= 0 ? scePadGetHandle(slot_user[i], 0, 0) : -1};
        }
}

// probe: player 1's pad plays each effect on both triggers for 1.5 s, then nothing, each result logged.
static void run_probe(void) {
    Pad *pd = &pads[0];
    if (pd->handle < 0) pd->handle = pd->user >= 0 ? scePadGetHandle(pd->user, 0, 0) : -1;
    if (pd->handle < 0) { rt_log("hid: adaptive trigger probe: player 1 has no pad"); return; }
    static const struct { const char *name; Eff e; } steps[] = {
        {"weapon 3-5 strength 6", {TE_WEAPON, 3, 5, 6}},
        {"feedback from 3 strength 5", {TE_FEEDBACK, 3, 5, 0}},
        {"vibration from 2 amplitude 6 at 30 Hz", {TE_VIBRATION, 2, 6, 30}},
        {"off", {TE_OFF, 0, 0, 0}},
    };
    for (unsigned k = 0; k < sizeof steps / sizeof *steps; k++) {
        TeParam p;
        te_param(&p, steps[k].e, steps[k].e);
        int rc = scePadSetTriggerEffect(pd->handle, &p);
        rt_log("hid: adaptive trigger probe: %s on L2 and R2: 0x%08x", steps[k].name, (unsigned)rc);
        if (rc < 0) { pd->bad = 1; return; }
        plat_sleep_ms(1500);
    }
    pd->have_last = 0;
}

static void tick(uint64_t now) {
    if (atomic_load_explicit(&stopping, memory_order_acquire)) return;   // shutdown sent the OFFs: nothing after
    int race = race_scene_on();
    for (int i = 0; i < PLAYERS; i++) player_tick(i, now, race);
}

static void thread_main(void *arg) {
    (void)arg;
    int32_t initial = -1;
    if (sceUserServiceGetInitialUser(&initial) < 0) initial = -1;
    for (int i = 0; i < PLAYERS; i++) slot_user[i] = -1;
    slot_user[0] = initial;
    for (int i = 0; i < PLAYERS; i++) pads[i] = (Pad){.user = slot_user[i], .handle = -1};
    knobs();
    scan_players();
    if (probe) run_probe();
    uint64_t scanned = plat_now_ns(), logged = scanned;
    while (!atomic_load_explicit(&stopping, memory_order_acquire)) {
        uint64_t now = plat_now_ns();
        if (now - scanned >= 1000000000ull) knobs(), scan_players(), scanned = now;
        tick(now);
        if (now - logged >= 60000000000ull) {   // one line a minute: what the dedup saved
            rt_log("hid: adaptive triggers: %llu commands sent, %llu identical skipped, %llu deferred (last minute)",
                   (unsigned long long)sends, (unsigned long long)skipped_same, (unsigned long long)deferred);
            sends = skipped_same = deferred = 0, logged = now;
        }
        plat_sleep_ms(8);
    }
}

static int start(void) {
    const char *e = cfg_get("MKW_PS5_TRIGGERS");
    static const char *const no[] = {"0", "off", "false", "no"}, *const yes[] = {"1", "on", "true", "yes"};
    for (int i = 0; e && i < 4; i++) {   // cfg_bool's words, as the menu's toggle reads them
        if (!strcasecmp(e, no[i])) return 0;
        if (!strcasecmp(e, yes[i])) e = NULL;
    }
    if (e && *e && strcmp(e, "always") && strcmp(e, "probe")) {
        rt_log("hid: MKW_PS5_TRIGGERS=%s is not 0, 1, always or probe: 1", e);
        e = NULL;
    }
    mode_on = 1;
    always = e && !strcmp(e, "always");
    probe = e && !strcmp(e, "probe");
    if (!plat_thread_spawn(thread_main, NULL, "pad triggers", 0)) { rt_log("hid: adaptive triggers: no thread"); return 0; }
    rt_log("hid: adaptive triggers on (%s)", always ? "always" : probe ? "races, probe first" : "races");
    return 1;
}

void ps5_triggers_feed(int player, int connected, uint8_t l2, uint8_t r2, uint8_t lx) {
    if (player < 0 || player >= PLAYERS) return;
    if (atomic_load_explicit(&state, memory_order_acquire) == 0) {
        int was = 0;
        if (atomic_compare_exchange_strong(&state, &was, 2)) atomic_store(&state, start() ? 1 : -1);
    }
    uint32_t v = (uint32_t)!!connected << 24 | (uint32_t)l2 << 16 | (uint32_t)r2 << 8 | lx;
    atomic_store_explicit(&feeds[player].v, v, memory_order_relaxed);
}

void ps5_triggers_shutdown(void) {
    atomic_store_explicit(&stopping, 1, memory_order_release);
    if (atomic_load(&state) != 1) return;
    TeParam off;
    te_param(&off, OFF, OFF);
    for (int i = 0; i < PLAYERS; i++)
        if (pads[i].handle >= 0 && !pads[i].bad) scePadSetTriggerEffect(pads[i].handle, &off);
}
#endif
