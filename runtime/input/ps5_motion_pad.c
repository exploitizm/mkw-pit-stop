// The DualSense's six-axis sensor on the PS5 for players 1-4: a thread of its own reads each pad's newest state every
// 4 ms (scePadReadState, as the desktop's motion thread reads SDL's newest sample at 250 Hz), converts and calibrates it
// (ps5_motion.c) and feeds that player's motion_player() (motion_fusion.c), so the game's own six-axis sensor and its
// tilt steering work; with MKW_PS5_GYRO_STEER=1 it also keeps each player's tilt as a left-stick value that input.c
// adds in races (ps5_motion_steer). Nothing here runs on the game thread: input.c reads one atomic per player.
//
// Why a thread and scePadReadState rather than the samples PS5_VulkanTemplate's pad_poll already reads: the template
// keeps buttons and sticks of each sample and drops the rest (its platform.c, pinned), and pad_poll runs on the thread
// that polls the game's input, which motion work should stay off (AGENTS.md). scePadReadState reads the newest state
// without taking samples from scePadRead's queue.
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
int scePadReadState(int32_t handle, void *data);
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
} MotionPad;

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

static void pad_drop(int p, const char *why) {
    MotionPad *mp = &mpads[p];
    if (mp->live) rt_log("input: DualSense motion of player %d stopped (%s)", p + 1, why);
    mp->live = 0;
    ps5_motion_cal_reset(&mp->cal);
    mp->last_ns = 0;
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

// One read of player p's pad. dt from the last good read, 4 ms at the start or after a gap (motion_feed does the same).
static void pad_read(int p, uint64_t now, int m, int feed) {
    MotionPad *mp = &mpads[p];
    if (mp->handle < 0) return;
    _Alignas(16) uint8_t data[PS5_PAD_DATA_SIZE];
    memset(data, 0, sizeof data);
    int rc = scePadReadState(mp->handle, data);
    uint32_t buttons;
    memcpy(&buttons, data + PS5_PAD_DATA_BUTTONS, sizeof buttons);
    if (rc < 0 || !data[PS5_PAD_DATA_CONNECTED]) {
        if (mp->live) pad_drop(p, rc < 0 ? "read failed" : "disconnected");
        return;
    }
    if (buttons & PS5_PAD_DATA_INTERCEPTED) return;   // the system has the pad: the game's sensor goes quiet (stale)
    float a[3], g[3];
    memcpy(a, data + PS5_PAD_DATA_ACC, sizeof a);
    memcpy(g, data + PS5_PAD_DATA_GYRO, sizeof g);
    if (m == 2) {
        uint64_t ts;
        memcpy(&ts, data + PS5_PAD_DATA_TIMESTAMP, sizeof ts);
        mp->n_reads++;
        mp->n_unit += a[0] == 0 && a[1] == 1 && a[2] == 0;
        mp->n_same += !memcmp(mp->prev_imu, data + PS5_PAD_DATA_ACC, sizeof mp->prev_imu);
        mp->n_newts += ts != mp->prev_ts;
        memcpy(mp->prev_imu, data + PS5_PAD_DATA_ACC, sizeof mp->prev_imu);
        mp->prev_ts = ts;
    }
    double dt = mp->last_ns && now > mp->last_ns ? (double)(now - mp->last_ns) / 1e9 : 0.004;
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
    mp->last_ns = now;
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
        if (!feed && !m) {   // nothing wants the sensor: look again at the next scan
            plat_wait_ns(SCAN_NS / 4);
            continue;
        }
        for (int p = 0; p < PAD_SLOTS; p++) pad_read(p, now, m, feed);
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
