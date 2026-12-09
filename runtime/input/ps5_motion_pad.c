// The DualSense's six-axis sensor on the PS5 for players 1-4: a thread of its own takes every report the pad sends
// (about 200 a second), converts and calibrates it (ps5_motion.c) and feeds that player's motion_player()
// (motion_fusion.c), so the game's own six-axis sensor and its tilt steering work; with MKW_PS5_GYRO_STEER=1 it also
// keeps each player's tilt as a left-stick value that input.c adds in races (ps5_motion_steer). input.c reads one
// atomic per player.
//
// The reports are the ones PS5_VulkanTemplate's pad_poll already reads with scePadRead for the game's input: the
// template (its platform.c, pinned) keeps buttons and sticks and drops the rest, so tools/ps5/build_game.py compiles it
// with -DscePadRead=ps5_pad_read_tap, and the tap below calls scePadRead, returns its samples untouched and copies each
// one's timestamp, acceleration and gyro into a per-pad ring (a 40-byte copy per report, only while motion is wanted).
// This thread drains the rings every 4 ms; the calibration, the fusion and the steering stay off the input thread.
// Not scePadReadState (until T-046): on the PS5 it takes the reports out of scePadRead's queue too. Polled every 4 ms
// it left the game ~22 of ~200 reports a second, 62 % of frames with no new one, and the input the game read 16 ms old
// at the median and 115 ms at p95 instead of 2.5 and 10 ms (console A/B in one run, 09/12/2026).
// The cost: gyro steering is one game poll later than a direct read could be (the reports reach the ring when the game
// polls, and the game reads the steering in the same poll), about one frame; the buttons and sticks lose nothing.
//
// Players: the template's (signed-in user -> player) rule, followed on the same login list as ps5_haptics.c does
// (ps5_pad_dsp.h), each pad by scePadGetHandle(user, 0, 0), the handle the template opened. A pad that disconnects, or
// whose handle changes, starts its calibration over. scePadSetMotionSensorState(handle, true) once per handle and again
// every 2 s, as the template may reopen a pad (the haptics thread re-sets its vibration mode for the same reason).
//
// MKW_PS5_GYRO_STEER=probe: every 0.5 s per pad, the raw reading, the Switch-frame one, bias, roll and steering, to
// check the axes on the console (lying flat face up: Switch acc z = -1; right side down: roll and steer positive).
#include "input.h"
#include "ps5_motion.h"
#include "ps5_pad_dsp.h"
#include "platform/platform.h"

#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

extern void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern const char *cfg_get(const char *name);
extern unsigned cfg_version(void);
extern uint64_t kern_now_ns(void);

int sceUserServiceGetInitialUser(int32_t *user_id);
int sceUserServiceGetLoginUserIdList(int32_t list[PAD_SLOTS]);
int scePadGetHandle(int32_t user_id, int32_t port_type, int32_t index);
int scePadRead(int32_t handle, void *data, int32_t count);
int scePadSetMotionSensorState(int32_t handle, bool enable);

#define TICK_NS 4000000ull
#define SCAN_NS 1000000000ull
#define ENABLE_NS 2000000000ull
#define PROBE_NS 500000000ull
#define STEER_STALE_NS 100000000ull   // no fresh tilt for 100 ms: no steering

typedef struct {
    int32_t user, handle;
    int live;             // the last read gave a connected reading
    Ps5MotionCal cal;
    uint64_t last_ns, enabled_ns, probe_ns;
    // probe counters since the last probe line: reads, acceleration exactly (0, 1, 0), acc+gyro byte-identical to the
    // previous read, new pad timestamps, still windows broken before they committed (T-040 console run 1: the bias
    // never learnt, and a few probe lines read exactly (0, 1, 0) between real readings)
    uint32_t n_reads, n_unit, n_same, n_newts, n_broken;
    uint8_t prev_imu[24];
    uint64_t prev_ts;
    uint64_t last_ts;   // the report timestamp of the last good sample, us: dt between reports
    struct Tap *tap;    // the ring of this handle, once the tap has seen it
    uint32_t fails;     // the tap's failed reads of it, as last seen
} MotionPad;

// The tap's rings, one per pad handle the template reads (at most 4 players, so 8 slots outlast several reopened
// pads; the slot written least recently is reused). One writer, the template's pad_poll (input.c calls it under its
// lock), and one reader, this thread: head is the writer's, tail the reader's. A full ring drops the new reports
// (the reader is 256 ms behind; its calibration takes the gap as a pause).
#define TAP_SLOTS 8
#define TAP_RING 64
typedef struct { uint64_t ts; float acc[3], gyro[3]; uint32_t buttons, connected; } TapSample;
typedef struct Tap {
    _Atomic int32_t handle1;           // handle + 1; 0 free
    _Atomic uint32_t head, tail, fails;
    uint64_t used_ns;                  // writer only
    TapSample ring[TAP_RING];
} Tap;
static Tap taps[TAP_SLOTS];
static _Atomic int tap_wanted;         // this thread wants the reports (MKW_MOTION or gyro steering on)

static MotionPad mpads[PAD_SLOTS];
static _Atomic int32_t steer[PAD_SLOTS];
static _Atomic uint64_t steer_at[PAD_SLOTS];
static _Atomic int mode = -1;   // MKW_PS5_GYRO_STEER: 0 off, 1 on, 2 probe; -1 not read yet
static double sens = 1.0, deadzone = 0.05;
static unsigned cfg_seen = ~0u;
static _Atomic int started;

// MKW_PS5_GYRO_STEER, MKW_PS5_GYRO_SENS and MKW_PS5_GYRO_DEADZONE, read again when the settings change (live).
static void knobs(void) {
    unsigned v = cfg_version();
    if (v == cfg_seen) return;
    cfg_seen = v;
    int bad, m = ps5_gyro_steer_mode(cfg_get("MKW_PS5_GYRO_STEER"));
    const char *s = cfg_get("MKW_PS5_GYRO_SENS"), *d = cfg_get("MKW_PS5_GYRO_DEADZONE");
    double ns = ps5_motion_knob(s, 0.25, 2.5, 1.0, &bad);
    if (bad) rt_log("input: MKW_PS5_GYRO_SENS=%s is not 0.25-2.5: 1.0", s);
    double nd = ps5_motion_knob(d, 0, 0.25, 0.05, &bad);
    if (bad) rt_log("input: MKW_PS5_GYRO_DEADZONE=%s is not 0-0.25: 0.05", d);
    if (m != atomic_load(&mode) || ns != sens || nd != deadzone)
        rt_log("input: PS5 gyro steering %s, sensitivity %.2f, dead zone %.2f", m == 2 ? "probe" : m ? "on" : "off",
               ns, nd);
    sens = ns, deadzone = nd;
    atomic_store(&mode, m);
}

// The writer's ring for handle, claiming a free slot or the least recently written one. Input thread only.
static Tap *tap_claim(int32_t handle, uint64_t now) {
    Tap *lru = &taps[0];
    for (int i = 0; i < TAP_SLOTS; i++) {
        int32_t h1 = atomic_load_explicit(&taps[i].handle1, memory_order_relaxed);
        if (h1 == handle + 1) return &taps[i];
        if (!h1) { lru = &taps[i]; break; }
        if (taps[i].used_ns < lru->used_ns) lru = &taps[i];
    }
    lru->used_ns = now;
    atomic_store_explicit(&lru->handle1, handle + 1, memory_order_release);   // the reader skips what it held before
    return lru;
}

int ps5_pad_read_tap(int32_t handle, void *data, int32_t count) {
    int n = scePadRead(handle, data, count);
    if (handle < 0 || !atomic_load_explicit(&tap_wanted, memory_order_relaxed)) return n;
    uint64_t now = kern_now_ns();
    Tap *t = tap_claim(handle, now);
    t->used_ns = now;
    if (n < 0) {
        atomic_fetch_add_explicit(&t->fails, 1, memory_order_release);
        return n;
    }
    uint32_t h = atomic_load_explicit(&t->head, memory_order_relaxed);
    uint32_t tl = atomic_load_explicit(&t->tail, memory_order_acquire);
    const uint8_t *d = data;
    for (int i = 0; i < n && h - tl < TAP_RING; i++, h++, d += PS5_PAD_DATA_SIZE) {
        TapSample *s = &t->ring[h % TAP_RING];
        memcpy(&s->ts, d + PS5_PAD_DATA_TIMESTAMP, sizeof s->ts);
        memcpy(s->acc, d + PS5_PAD_DATA_ACC, sizeof s->acc);
        memcpy(s->gyro, d + PS5_PAD_DATA_GYRO, sizeof s->gyro);
        memcpy(&s->buttons, d + PS5_PAD_DATA_BUTTONS, sizeof s->buttons);
        s->connected = d[PS5_PAD_DATA_CONNECTED];
    }
    atomic_store_explicit(&t->head, h, memory_order_release);
    return n;
}

static Tap *tap_find(int32_t handle) {
    for (int i = 0; i < TAP_SLOTS; i++)
        if (atomic_load_explicit(&taps[i].handle1, memory_order_acquire) == handle + 1) return &taps[i];
    return NULL;
}

static void pad_drop(int p, const char *why) {
    MotionPad *mp = &mpads[p];
    if (mp->live) rt_log("input: DualSense motion of player %d stopped (%s)", p + 1, why);
    mp->live = 0;
    ps5_motion_cal_reset(&mp->cal);
    mp->last_ns = mp->last_ts = 0;
    atomic_store(&steer[p], 0);
}

// The login list again: a player whose user changed, or whose pad's handle changed, starts over.
static void scan(PadSlots *slots, uint64_t now) {
    int32_t list[PAD_SLOTS] = {-1, -1, -1, -1};
    if (sceUserServiceGetLoginUserIdList(list) >= 0) {
        for (int i = 0; i < PAD_SLOTS; i++)   // only users whose pad the template opened (it skips the others too)
            if (list[i] >= 0 && scePadGetHandle(list[i], 0, 0) < 0) list[i] = -1;
        unsigned changed = pad_slots_scan(slots, list);
        for (int p = 0; p < PAD_SLOTS; p++)
            if (changed & (1u << p)) pad_drop(p, "user changed"), mpads[p].user = slots->user[p], mpads[p].handle = -1;
    }
    for (int p = 0; p < PAD_SLOTS; p++) {
        MotionPad *mp = &mpads[p];
        int32_t h = mp->user >= 0 ? scePadGetHandle(mp->user, 0, 0) : -1;
        if (h != mp->handle) {
            pad_drop(p, "pad changed");
            mp->handle = h < 0 ? -1 : h;
            mp->enabled_ns = 0;
            mp->tap = NULL;   // the new handle may take the old one's ring slot: start from its next reports
            if (h >= 0) motion_restart(motion_player(p));
        }
        if (mp->handle >= 0 && (!mp->enabled_ns || now - mp->enabled_ns >= ENABLE_NS)) {
            int rc = scePadSetMotionSensorState(mp->handle, true);
            if (!mp->enabled_ns && rc < 0)
                rt_log("input: DualSense of player %d: motion sensor refused (0x%08x)", p + 1, (unsigned)rc);
            mp->enabled_ns = now;
        }
    }
}

static void probe_log(int p, const float a[3], const float g[3], const double acc[3], const double gyro[3],
                      double roll, int32_t st) {
    MotionPad *mp = &mpads[p];
    const Ps5MotionCal *c = &mp->cal;
    rt_log("input: gyro probe P%d raw acc %+.4f %+.4f %+.4f G gyro %+.4f %+.4f %+.4f rad/s | switch acc %+.2f %+.2f "
           "%+.2f gyro %+.2f %+.2f %+.2f (sign %+d) | bias %+.4f %+.4f %+.4f roll %+.1f deg steer %d | reads %u unit %u "
           "same %u newts %u broken %u still %.2f s", p + 1,
           (double)a[0], (double)a[1], (double)a[2], (double)g[0], (double)g[1], (double)g[2], acc[0], acc[1], acc[2],
           gyro[0], gyro[1], gyro[2], c->acc_sign, c->bias[0], c->bias[1], c->bias[2], roll * 180 / M_PI, (int)st,
           mp->n_reads, mp->n_unit, mp->n_same, mp->n_newts, mp->n_broken, c->still_s);
    mp->n_reads = mp->n_unit = mp->n_same = mp->n_newts = mp->n_broken = 0;
}

// One report of player p's pad, taken at now (the kernel clock). dt from the reports' own timestamps, 4 ms at the
// start or after a gap (motion_feed does the same).
static void pad_sample(int p, const TapSample *smp, uint64_t now, int m, int feed) {
    MotionPad *mp = &mpads[p];
    if (!smp->connected) {
        if (mp->live) pad_drop(p, "disconnected");
        return;
    }
    if (smp->buttons & PS5_PAD_DATA_INTERCEPTED) return;   // the system has the pad: the game's sensor goes quiet
    const float *a = smp->acc, *g = smp->gyro;
    if (m == 2) {
        mp->n_reads++;
        mp->n_unit += a[0] == 0 && a[1] == 1 && a[2] == 0;
        mp->n_same += !memcmp(mp->prev_imu, a, 12) && !memcmp(mp->prev_imu + 12, g, 12);
        mp->n_newts += smp->ts != mp->prev_ts;
        memcpy(mp->prev_imu, a, 12), memcpy(mp->prev_imu + 12, g, 12);
        mp->prev_ts = smp->ts;
    }
    double dt = mp->last_ts && smp->ts > mp->last_ts ? (double)(smp->ts - mp->last_ts) / 1e6 : 0.004;
    if (dt > 0.05) dt = 0.004;
    int sign = ps5_motion_sign_vote(&mp->cal, a, g, dt);
    double acc[3] = {0}, gyro[3] = {0};
    if (!sign || !ps5_motion_axes(a, g, sign, acc, gyro)) {
        if (m == 2 && now - mp->probe_ns >= PROBE_NS)
            mp->probe_ns = now, probe_log(p, a, g, acc, gyro, 0, 0);
        return;
    }
    if (!mp->live) {
        mp->live = 1;
        rt_log("input: DualSense motion of player %d on (accelerometer reads %s)", p + 1,
               sign > 0 ? "the push against gravity" : "gravity");
    }
    mp->last_ns = now, mp->last_ts = smp->ts;
    const double was_still = mp->cal.still_s, b0 = mp->cal.bias[0], b1 = mp->cal.bias[1], b2 = mp->cal.bias[2];
    ps5_motion_cal_step(&mp->cal, acc, gyro, dt);
    mp->n_broken += was_still > 0 && mp->cal.still_s == 0 && b0 == mp->cal.bias[0] && b1 == mp->cal.bias[1] &&
                    b2 == mp->cal.bias[2];
    if (feed) motion_feed(motion_player(p), acc, gyro, now);
    double roll = ps5_motion_roll(&mp->cal);
    int32_t st = m == 1 ? ps5_gyro_steer_value(roll, sens, deadzone) : 0;
    atomic_store_explicit(&steer[p], st, memory_order_relaxed);
    atomic_store_explicit(&steer_at[p], now, memory_order_release);
    if (m == 2 && now - mp->probe_ns >= PROBE_NS) mp->probe_ns = now, probe_log(p, a, g, acc, gyro, roll, st);
}

// The reports the tap has kept for player p's pad since the last call, in order. Each is placed on the kernel clock
// by its timestamp's distance from the newest one (taken as now), never before the previous one: the fusion sees the
// 4 ms steps the pad sent, not this thread's wake-ups.
static void pad_drain(int p, uint64_t now, int m, int feed) {
    MotionPad *mp = &mpads[p];
    if (mp->handle < 0) return;
    Tap *t = tap_find(mp->handle);
    if (!t) return;   // the template has not read this pad since the tap was wanted
    uint32_t fails = atomic_load_explicit(&t->fails, memory_order_acquire);
    if (t != mp->tap) {   // a new ring (or reused slot): start from what comes next
        mp->tap = t, mp->fails = fails;
        atomic_store_explicit(&t->tail, atomic_load_explicit(&t->head, memory_order_acquire), memory_order_release);
        return;
    }
    if (fails != mp->fails) {
        mp->fails = fails;
        if (mp->live) pad_drop(p, "read failed");
    }
    uint32_t h = atomic_load_explicit(&t->head, memory_order_acquire);
    uint32_t tl = atomic_load_explicit(&t->tail, memory_order_relaxed);
    if (h == tl) return;
    if (h - tl > TAP_RING) tl = h - TAP_RING;   // the slot changed hands under us: what is there now
    uint64_t newest = t->ring[(h - 1) % TAP_RING].ts;
    for (; tl != h; tl++) {
        TapSample smp = t->ring[tl % TAP_RING];
        uint64_t back_ns = newest > smp.ts ? (newest - smp.ts) * 1000 : 0;
        uint64_t at = back_ns < now ? now - back_ns : now;
        if (mp->last_ns && at <= mp->last_ns) at = mp->last_ns + 1;   // a later wake-up placed it before the last one
        pad_sample(p, &smp, at, m, feed);
    }
    atomic_store_explicit(&t->tail, h, memory_order_release);
}

static void motion_pad_main(void *arg) {
    (void)arg;
    static PadSlots slots;
    int32_t initial = -1;
    int rc = sceUserServiceGetInitialUser(&initial);
    if (rc < 0) rt_log("input: PS5 motion: no initial user (0x%08x)", (unsigned)rc);
    pad_slots_init(&slots, initial);
    for (int p = 0; p < PAD_SLOTS; p++) mpads[p] = (MotionPad){.user = slots.user[p], .handle = -1};
    uint64_t scanned = 0;
    for (;;) {
        uint64_t now = kern_now_ns();
        if (!scanned || now - scanned >= SCAN_NS) knobs(), scan(&slots, now), scanned = now;
        const int m = atomic_load(&mode), feed = input_motion_enabled();
        atomic_store_explicit(&tap_wanted, feed || m, memory_order_relaxed);
        if (!feed && !m) {   // nothing wants the sensor: look again at the next scan
            for (int p = 0; p < PAD_SLOTS; p++) mpads[p].tap = NULL;   // and start from fresh reports then
            plat_wait_ns(SCAN_NS / 4);
            continue;
        }
        for (int p = 0; p < PAD_SLOTS; p++) pad_drain(p, now, m, feed);
        plat_wait_ns(TICK_NS);
    }
}

void ps5_motion_start(void) {
    int expected = 0;
    if (!atomic_compare_exchange_strong(&started, &expected, 1)) return;
    if (!plat_thread_spawn(motion_pad_main, NULL, "ps5-motion", 0)) {
        rt_log("input: cannot start the PS5 motion thread: no motion");
        return;
    }
    rt_log("input: PS5 motion thread for players 1-%d", PAD_SLOTS);
}

int32_t ps5_motion_steer(int player, uint64_t now) {
    if (player < 0 || player >= PAD_SLOTS || atomic_load_explicit(&mode, memory_order_relaxed) != 1) return 0;
    uint64_t at = atomic_load_explicit(&steer_at[player], memory_order_acquire);
    if (!at || (now > at && now - at > STEER_STALE_NS)) return 0;
    return atomic_load_explicit(&steer[player], memory_order_relaxed);
}
