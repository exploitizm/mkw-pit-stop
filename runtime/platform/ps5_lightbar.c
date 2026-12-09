// DualSense light bar on the PS5, for the four players' pads. MKW_PS5_LIGHTBAR (live):
// - dynamic (default): with one pad connected its bar follows the race (below); with two or more each shows its
//   player's colour, so split-screen players keep track of their controllers, and one pad again goes back to dynamic;
// - player: each pad its player's colour (blue, red, green, pink: input.c's player_colour), as before this module;
// - off: (0, 0, 0);
// - probe (mkw.ini only): player 1's bar steps through blue, orange, purple, red, cyan and white for 0.8 s each at the
//   start, each step logged, then dynamic.
//
// Dynamic, from the pad's own readings, the game's HD rumble and whether a race runs (race_scene.c) with Pit Stop
// closed (menu.cpp); no hook in the game's memory:
// - Pit Stop open: its ice cyan, at once;
// - outside a race: the player's colour;
// - in a race: a steady racing blue. R2 (ZR: hop, drift) held while the left stick is out by a third or more starts a
//   drift; while R2 stays held it charges, at full rate with the stick out and half rate with it back near the centre
//   (holding R2 driving straight is a hop and charges nothing). 0.8 s of charge shows cyan blue (mini-turbo), 2.0 s
//   orange (super), 3.8 s purple (ultra), the game's three spark colours and roughly its charge times. Letting go of R2
//   after the first tier flashes that tier's colour, brighter, for 0.4 s;
// - a rumble spike (0.45 of full or more, at least 0.25 above the rumble's level of the last half second: a shell, a
//   wall, lightning) flashes crimson for 0.35 s, then no other spike flash for 1.2 s, so off-road rumble that stays
//   high raises the level and does not strobe;
// - L2 (ZL: item) held while not drifting: gold, trailing an item.
// input.c feeds L1 and R1 (L, R) as fully pressed L2 and R2: the game takes either for the item and the hop.
// Flashes, Pit Stop, off and player start at once; everything else eases in (an exponential slew of 0.1 s per step).
//
// Cost: input.c's pad poll stores two words per player (ps5_lightbar_feed), the game's vibration path a compare-and-swap
// (ps5_lightbar_rumble). This module's thread looks every 10 ms and calls pad_player_light_bar (the template's
// scePadSetLightBar) only when a pad's colour changes, at most every 34 ms (29 Hz), skipping a fade's last step of 1 per
// channel; a flash, Pit Stop, off, player and a newly connected pad go at once. Nothing runs on the game or replay
// thread beyond those stores.
#ifdef MKW_PS5_NATIVE
#include "platform.h"
#include "ps5_lightbar.h"

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

extern void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern const char *cfg_get(const char *name);
extern unsigned cfg_version(void);
extern int race_scene_on(void);
extern int menu_is_open(void);
extern void pad_player_light_bar(int player, uint8_t r, uint8_t g, uint8_t b);

enum { PLAYERS = 4 };
enum { MODE_DYNAMIC, MODE_PLAYER, MODE_OFF };
// What a bar shows, for knowing when it changes to something that starts at once.
enum { CTX_NONE, CTX_OFF, CTX_PLAYER, CTX_PITSTOP, CTX_MENU, CTX_RACE };

typedef struct { float r, g, b; } Rgb;
static const Rgb PITSTOP = {40, 200, 220};     // Pit Stop's ice cyan
static const Rgb RACE = {30, 60, 140};         // steady racing blue, calm on a dark wall
static const Rgb ITEM = {255, 170, 0};         // gold: an item held behind
static const Rgb IMPACT = {255, 0, 24};        // crimson
static const Rgb TIER[4] = {{30, 60, 140}, {0, 140, 255}, {255, 110, 0}, {200, 0, 255}};   // none, mini, super, ultra
static const Rgb BLACK = {0, 0, 0};

#define PRESS 128        // ps5_input.c: a trigger is pressed from 128
#define RELEASE 112      // and let go again below 112 here, as ps5_triggers.c
#define ENGAGE 0.35f     // the stick out this far (of full) while R2 is held starts a drift
#define TIER1_S 0.8f
#define TIER2_S 2.0f
#define TIER3_S 3.8f
#define BOOST_NS 400000000ull
#define IMPACT_NS 350000000ull
#define IMPACT_COOL_NS 1200000000ull   // after the flash
#define IMPACT_AMP 0.45f              // T-042's first console run: no hit reached 0.6 (the first rumble was 0.32)
#define IMPACT_RISE 0.25f
#define LEVEL_TAU_S 0.5f               // the rumble level a spike stands out from
#define SLEW_TAU_S 0.1f
#define MIN_GAP_NS 34000000ull         // 29 Hz at most
#define TICK_MS 10

static Rgb rgb_of(uint32_t v) { return (Rgb){(float)(v >> 16 & 255), (float)(v >> 8 & 255), (float)(v & 255)}; }
// A tier's release flash: its colour a quarter of the way to white.
static Rgb bright(Rgb c) { return (Rgb){c.r + (255 - c.r) * 0.25f, c.g + (255 - c.g) * 0.25f, c.b + (255 - c.b) * 0.25f}; }
static uint8_t chan(float v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : lroundf(v)); }

static uint32_t rumble_max, rumble_over[3], impacts;   // the last minute's rumble peaks (0-255) and impact flashes

// ---- the model: one pad's bar
typedef struct {
    int l2_held, r2_held;
    int drift, tier;
    float charge;                  // seconds of drift charge
    uint64_t flash_until;          // a boost or impact flash shows until then
    Rgb flash;
    int flash_impact;
    uint64_t impact_quiet_until;   // no new impact flash before then
    float level;                   // the rumble's recent level
    int ctx;
    Rgb cur;
    int have_cur;
} Model;

typedef struct {
    int mode, multi, race, pitstop;
    uint8_t l2, r2, lx;
    float peak;                    // strongest rumble since the last step
    uint32_t player_rgb;
} Input;

// One step of dt seconds at now: the colour the bar should show (*out) and whether it starts at once (1) or eases (0).
static int model_step(Model *m, const Input *in, uint64_t now, float dt, Rgb *out) {
    m->l2_held = in->l2 >= PRESS || (m->l2_held && in->l2 >= RELEASE);
    m->r2_held = in->r2 >= PRESS || (m->r2_held && in->r2 >= RELEASE);
    float level = m->level;
    m->level += (in->peak - m->level) * (1 - expf(-dt / LEVEL_TAU_S));
    int ctx, snap = 0;
    Rgb t;
    if (in->mode == MODE_OFF) {
        ctx = CTX_OFF, t = BLACK;
    } else if (in->mode == MODE_PLAYER || in->multi) {
        ctx = CTX_PLAYER, t = rgb_of(in->player_rgb);
    } else if (in->pitstop) {
        ctx = CTX_PITSTOP, t = PITSTOP;
    } else if (!in->race) {
        ctx = CTX_MENU, t = rgb_of(in->player_rgb);
    } else {
        ctx = CTX_RACE;
        float steer = fabsf(((float)in->lx - 128.0f) / 127.0f);
        if (m->r2_held) {
            if (!m->drift && steer >= ENGAGE) m->drift = 1;
            if (m->drift) m->charge += dt * (steer >= ENGAGE ? 1.0f : 0.5f);
            m->tier = m->charge >= TIER3_S ? 3 : m->charge >= TIER2_S ? 2 : m->charge >= TIER1_S ? 1 : 0;
        } else {
            if (m->drift && m->tier >= 1 && !(m->flash_impact && now < m->flash_until))
                m->flash = bright(TIER[m->tier]), m->flash_until = now + BOOST_NS, m->flash_impact = 0, snap = 1;
            m->drift = 0, m->tier = 0, m->charge = 0;
        }
        if (in->peak >= IMPACT_AMP && in->peak - level >= IMPACT_RISE && now >= m->impact_quiet_until) {
            m->flash = IMPACT, m->flash_until = now + IMPACT_NS, m->flash_impact = 1, snap = 1;
            m->impact_quiet_until = m->flash_until + IMPACT_COOL_NS;
            impacts++;
        }
        if (now < m->flash_until) t = m->flash;
        else if (m->tier >= 1) t = TIER[m->tier];
        else if (m->l2_held && !m->drift) t = ITEM;
        else t = RACE;
    }
    if (ctx != CTX_RACE) m->drift = 0, m->tier = 0, m->charge = 0, m->flash_until = 0;
    if (ctx != m->ctx && (ctx == CTX_OFF || ctx == CTX_PLAYER || ctx == CTX_PITSTOP)) snap = 1;
    m->ctx = ctx;
    if (snap || !m->have_cur) {
        m->cur = t, m->have_cur = 1;
    } else {
        float k = 1 - expf(-dt / SLEW_TAU_S);
        m->cur.r += (t.r - m->cur.r) * k, m->cur.g += (t.g - m->cur.g) * k, m->cur.b += (t.b - m->cur.b) * k;
    }
    *out = t;
    return snap;
}

// ---- the players
typedef struct { _Atomic uint32_t v; } Word;
static Word feeds[PLAYERS];        // connected << 24 | l2 << 16 | r2 << 8 | lx
static Word colours[PLAYERS];      // the player's 0xRRGGBB
static Word peaks[PLAYERS];        // the strongest rumble since the last look, 0-255

typedef struct {
    Model m;
    uint8_t sent[3];
    int have_sent;
    uint64_t sent_at;
    int was_connected;
} Pad;
static Pad pads[PLAYERS];

static int mode = MODE_DYNAMIC, probe;
static unsigned cfg_seen = ~0u;
static _Atomic int state;          // 0 not started, 1 runs, -1 off, 2 starting
static _Atomic int stopping;
static uint64_t last_tick, sends, skipped_same, skipped_fade, deferred;

static int mode_of(const char *e, int *is_probe) {
    *is_probe = 0;
    if (!e || !*e || !strcmp(e, "dynamic")) return MODE_DYNAMIC;
    if (!strcmp(e, "player")) return MODE_PLAYER;
    if (!strcmp(e, "off") || !strcmp(e, "0")) return MODE_OFF;
    if (!strcmp(e, "probe")) return *is_probe = 1, MODE_DYNAMIC;
    rt_log("hid: MKW_PS5_LIGHTBAR=%s is not dynamic, player, off or probe: dynamic", e);
    return MODE_DYNAMIC;
}

static void knobs(void) {
    unsigned v = cfg_version();
    if (v == cfg_seen) return;
    cfg_seen = v;
    int p, m = mode_of(cfg_get("MKW_PS5_LIGHTBAR"), &p);
    static const char *const names[] = {"dynamic", "player", "off"};
    if (m != mode) rt_log("hid: light bar %s", names[m]);
    mode = m;
}

// Sends rgb to player i's pad unless it has it: at once when forced, else at most every 34 ms, and not for a fade's
// last step of 1 per channel short of where it is going (want).
static void put(int i, const uint8_t rgb[3], const uint8_t want[3], uint64_t now, int force) {
    Pad *pd = &pads[i];
    if (pd->have_sent && !memcmp(pd->sent, rgb, 3)) { skipped_same++; return; }
    if (!force && pd->have_sent && memcmp(rgb, want, 3)) {
        int near = 1;
        for (int c = 0; c < 3; c++) near &= rgb[c] - pd->sent[c] <= 1 && pd->sent[c] - rgb[c] <= 1;
        if (near) { skipped_fade++; return; }
    }
    if (!force && pd->have_sent && now - pd->sent_at < MIN_GAP_NS) { deferred++; return; }
    if (atomic_load_explicit(&stopping, memory_order_acquire)) return;   // shutdown restored the bar mid-tick
    pad_player_light_bar(i, rgb[0], rgb[1], rgb[2]);
    sends++;
    memcpy(pd->sent, rgb, 3), pd->have_sent = 1, pd->sent_at = now;
}

static void tick(uint64_t now) {
    if (atomic_load_explicit(&stopping, memory_order_acquire)) return;   // shutdown restored the bars: nothing after
    knobs();
    float dt = last_tick ? (float)(now - last_tick) / 1e9f : TICK_MS / 1000.0f;
    dt = dt < 0 ? 0 : dt > 0.1f ? 0.1f : dt;
    last_tick = now;
    uint32_t f[PLAYERS];
    int connected = 0;
    for (int i = 0; i < PLAYERS; i++) {
        f[i] = atomic_load_explicit(&feeds[i].v, memory_order_relaxed);
        connected += f[i] >> 24 & 1;
    }
    // paused (Home, the Control Center, a suspend: ps5_lifecycle.c): the menus' calm player colour, no drift, item or
    // flash from a race the game is not running; the race's colours come back on the first tick after
    int paused = plat_life_paused();
    Input in = {.mode = mode, .multi = connected >= 2, .race = race_scene_on() && !paused, .pitstop = menu_is_open()};
    for (int i = 0; i < PLAYERS; i++) {
        Pad *pd = &pads[i];
        uint32_t peak = atomic_exchange_explicit(&peaks[i].v, 0, memory_order_relaxed);
        if (peak > rumble_max) rumble_max = peak;
        for (int b = 0; b < 3; b++) rumble_over[b] += peak >= 77u + 64u * (unsigned)b;   // 0.3, 0.55, 0.8
        if (!(f[i] >> 24 & 1)) {   // gone: the next connection starts from a clean bar
            if (pd->was_connected) *pd = (Pad){0};
            continue;
        }
        int fresh = !pd->was_connected;
        if (fresh) *pd = (Pad){.was_connected = 1};
        in.l2 = paused ? 0 : (uint8_t)(f[i] >> 16), in.r2 = paused ? 0 : (uint8_t)(f[i] >> 8), in.lx = (uint8_t)f[i];
        in.peak = paused ? 0.0f : (float)peak / 255.0f;
        in.player_rgb = atomic_load_explicit(&colours[i].v, memory_order_relaxed);
        Rgb t;
        int snap = model_step(&pd->m, &in, now, dt, &t);
        uint8_t rgb[3] = {chan(pd->m.cur.r), chan(pd->m.cur.g), chan(pd->m.cur.b)};
        uint8_t want[3] = {chan(t.r), chan(t.g), chan(t.b)};
        put(i, rgb, want, now, snap || fresh);
    }
}

// probe: player 1's bar steps through six colours for 0.8 s each, each logged.
static void run_probe(void) {
    static const struct { const char *name; uint8_t r, g, b; } steps[] = {
        {"blue", 0, 60, 255}, {"orange", 255, 110, 0}, {"purple", 200, 0, 255},
        {"red", 255, 0, 24},  {"cyan", 40, 200, 220},  {"white", 200, 200, 200},
    };
    for (unsigned k = 0; k < sizeof steps / sizeof *steps && !atomic_load(&stopping); k++) {
        pad_player_light_bar(0, steps[k].r, steps[k].g, steps[k].b);
        rt_log("hid: light bar probe: %s (%u, %u, %u)", steps[k].name, steps[k].r, steps[k].g, steps[k].b);
        plat_sleep_ms(800);
    }
    pads[0].have_sent = 0;   // the next step sends again
}

static void thread_main(void *arg) {
    (void)arg;
    knobs();
    if (probe) run_probe();
    uint64_t logged = plat_now_ns();
    while (!atomic_load_explicit(&stopping, memory_order_acquire)) {
        uint64_t now = plat_now_ns();
        tick(now);
        if (now - logged >= 60000000000ull) {   // one line a minute: what the dedup and the gap saved
            rt_log("hid: light bar: %llu colours sent, %llu identical and %llu fade steps skipped, %llu deferred; rumble "
                   "peak %.2f, ticks over 0.3/0.55/0.8 %u/%u/%u, %u impact flashes (last minute)",
                   (unsigned long long)sends, (unsigned long long)skipped_same, (unsigned long long)skipped_fade,
                   (unsigned long long)deferred, rumble_max / 255.0, rumble_over[0], rumble_over[1], rumble_over[2],
                   impacts);
            sends = skipped_same = skipped_fade = deferred = 0, logged = now;
            rumble_max = rumble_over[0] = rumble_over[1] = rumble_over[2] = impacts = 0;
        }
        plat_sleep_ms(TICK_MS);
    }
}

static int start(void) {
    int p;
    mode = mode_of(cfg_get("MKW_PS5_LIGHTBAR"), &p);
    probe = p;
    cfg_seen = cfg_version();
    if (!plat_thread_spawn(thread_main, NULL, "pad light bar", 0)) { rt_log("hid: light bar: no thread"); return 0; }
    static const char *const names[] = {"dynamic", "player", "off"};
    rt_log("hid: light bar %s%s", names[mode], probe ? ", probe first" : "");
    return 1;
}

void ps5_lightbar_feed(int player, int connected, uint8_t l2, uint8_t r2, uint8_t lx, uint32_t player_rgb) {
    if (player < 0 || player >= PLAYERS) return;
    if (atomic_load_explicit(&state, memory_order_acquire) == 0) {
        int was = 0;
        if (atomic_compare_exchange_strong(&state, &was, 2)) atomic_store(&state, start() ? 1 : -1);
    }
    atomic_store_explicit(&colours[player].v, player_rgb & 0xffffff, memory_order_relaxed);
    uint32_t v = (uint32_t)!!connected << 24 | (uint32_t)l2 << 16 | (uint32_t)r2 << 8 | lx;
    atomic_store_explicit(&feeds[player].v, v, memory_order_relaxed);
}

void ps5_lightbar_rumble(int player, float amp) {
    if (player < 0 || player >= PLAYERS || !(amp > 0)) return;
    uint32_t a = amp >= 1 ? 255 : (uint32_t)lroundf(amp * 255.0f);
    uint32_t cur = atomic_load_explicit(&peaks[player].v, memory_order_relaxed);
    while (a > cur && !atomic_compare_exchange_weak_explicit(&peaks[player].v, &cur, a, memory_order_relaxed,
                                                              memory_order_relaxed)) {}
}

int ps5_lightbar_owns(void) { return atomic_load_explicit(&state, memory_order_acquire) == 1; }

void ps5_lightbar_shutdown(void) {
    atomic_store_explicit(&stopping, 1, memory_order_release);
    if (atomic_load(&state) != 1) return;
    for (int i = 0; i < PLAYERS; i++) {
        if (!(atomic_load_explicit(&feeds[i].v, memory_order_relaxed) >> 24 & 1)) continue;
        uint32_t c = mode == MODE_OFF ? 0 : atomic_load_explicit(&colours[i].v, memory_order_relaxed);
        pad_player_light_bar(i, (uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c);
    }
}
#endif
