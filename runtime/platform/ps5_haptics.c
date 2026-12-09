// DualSense haptics from the game's HD rumble on the PS5, for each of the four players' pads. MKW_PS5_HAPTICS: 1
// (default) the haptic actuators, as the Switch 2's HD rumble plays both bands; 0 the two-motor rumble as before; probe
// as 1 after a 1 s 160 Hz pulse on player 1's left actuator then the right, logged.
//
// PS5 titles drive the DualSense's voice-coil actuators as audio: an AudioOut port of type 10 (vibration) for the pad's
// user, S16 stereo at 48 kHz, one channel per actuator, with the pad in advanced vibration mode (1); the template puts it
// in compatible mode (2, two emulated motors) when the pad opens (PS5_VulkanTemplate platform.c). The approach is the one
// mcla-recomp shipped on the PS5 (its PR #30) and KytyPS5 documents (its PR #843); ideas only, no code taken. HD rumble
// is two sine bands per side (amp/freq low and high), the same shape: each side's samples are those two sines, phase
// kept across grains, amplitude ramped over each 256-sample grain (5.3 ms, about the game's update rate) so changes do
// not click. A side the game has not updated for 250 ms fades out (ov_input.c's RUMBLE_STALE_NS).
//
// Players: one port per signed-in user's pad, found by ps5_pad_dsp.h's copy of the template's player table (scanned
// once a second here, on this thread). A pad whose port or advanced mode is refused, or whose output keeps failing,
// goes back to compatible mode and the two-motor rumble alone; the other pads go on. One thread writes every port in
// turn: each sceAudioOutOutput blocks until its port has room for the grain, and the ports drain at the same 48 kHz,
// so the loop runs once per grain whatever the number of pads.
//
// The game thread's side: ps5_haptics_set stores into a sequence-locked slot (the writer is ov_input.c's play, one at a
// time under its vib_lock) and ps5_haptics_active is one atomic load; neither takes a lock or makes a system call. Only
// the very first call starts this thread (cfg reads and a thread spawn, once).
//
// MKW_PS5_HAPTICS_AUDIO (0.0-1.0, default 0, live): the game's sound adds a tactile texture under the rumble, at that
// share: ps5_audio.c's output thread pushes each grain it plays, as mono, into a lock-free ring (ps5_pad_dsp.h) this
// thread reads; band-passed to 30-180 Hz (engine, road, boosts and impacts, which the actuators reproduce), gated
// below about -50 dBFS and ducked by half under strong rumble so the game's own effects stay on top; the sum goes
// through the same tanh as the bands. It plays only while the game streams rumble to that pad (a fresh side), scaled by
// the player's rumble strength and silenced by PermitVibration(false), so it follows the game's vibration setting.
// Every pad gets the same texture: there is one TV mix.
#ifdef MKW_PS5_NATIVE
#include "platform.h"
#include "ps5_audio.h"
#include "ps5_haptics.h"
#include "ps5_pad_dsp.h"

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

extern void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern const char *cfg_get(const char *name);
extern unsigned cfg_version(void);

int sceUserServiceGetInitialUser(int32_t *user_id);
int sceUserServiceGetLoginUserIdList(int32_t list[PAD_SLOTS]);
int scePadGetHandle(int32_t user_id, int32_t port_type, int32_t index);
int scePadSetVibrationMode(int32_t handle, int32_t mode);
int sceAudioOutInit(void);
int sceAudioOutOpen(int32_t user_id, int32_t type, int32_t index, uint32_t len, uint32_t freq, uint32_t param);
int sceAudioOutOutput(int32_t port, const void *ptr);
int sceAudioOutClose(int32_t port);

enum { PORT_VIBRATION = 10, FMT_S16_STEREO = 1, GRAIN = 256, RATE = 48000, MODE_ADVANCED = 1, MODE_COMPATIBLE = 2 };
#define STALE_NS 250000000ull
#define SCAN_NS 1000000000ull
#define TWO_PI 6.28318530718f
// The tactile band's drive before the share: the TV mix's 30-180 Hz content peaks around 0.1-0.3 of full scale in a
// race (bass of a loud mix), so 3x brings it near the bands' range. Untuned until the console feel check (T-036).
#define AUDIO_DRIVE 3.0f
#define ALREADY_INIT 0x8026000e

typedef struct { float al, fl, ah, fh, scale; uint64_t at; } Side;
// A player's two sides as the game last sent them, sequence-locked: seq odd while the game thread writes.
typedef struct {
    _Atomic uint32_t seq;
    _Atomic float v[2][5];       // al fl ah fh scale per side
    _Atomic uint64_t at[2];
} Want;
static Want wants[PAD_SLOTS];
static _Atomic int live[PAD_SLOTS];   // 1 while that player's vibration port plays
static _Atomic int state;             // 0 not started, 1 the thread runs, -1 off or failed
static PlatMutex start_lock = PLAT_MUTEX_INIT;   // the one-time start only
static int probe;

// MKW_PS5_HAPTICS_GAIN (0.5-4, default 2, live): the bands' sum is scaled by it and soft-clipped (tanh), so one band
// reaches near full drive and two loud ones round off instead of clipping. Halving the sum to keep two full bands in
// range left the rumble soft on the hand (first race, 29/11/2026: probe pulses felt, the game's rumble "soft").
static float gain = 2.0f, audio_share;
static unsigned cfg_seen = ~0u;
static PadRing tap;   // ps5_audio.c's output thread -> this one

typedef struct {
    int32_t user, pad, port;   // port -1: none (not opened, refused or given back)
    int refused;               // this user's port or mode was refused: not tried again until the user changes
    float cur_l[2], cur_h[2], ph_l[2], ph_h[2];
    int errors;
} Pad;
static Pad pads[PAD_SLOTS];

// NaN reads as 20 Hz and an amplitude as 0 (ov_input.c already turns a non-finite value into the neutral one; a NaN
// phase here would never recover).
static float freq(float f) { return !(f >= 20) ? 20 : f > 1300 ? 1300 : f; }
static float amp(float a) { return a >= 0 && a <= 4 ? a : 0; }

static void want_read(int p, Side w[2]) {
    Want *x = &wants[p];
    for (int tries = 0; tries < 64; tries++) {
        uint32_t s0 = atomic_load_explicit(&x->seq, memory_order_acquire);
        if (s0 & 1) continue;
        Side t[2];
        for (int s = 0; s < 2; s++) {
            t[s].al = atomic_load_explicit(&x->v[s][0], memory_order_relaxed);
            t[s].fl = atomic_load_explicit(&x->v[s][1], memory_order_relaxed);
            t[s].ah = atomic_load_explicit(&x->v[s][2], memory_order_relaxed);
            t[s].fh = atomic_load_explicit(&x->v[s][3], memory_order_relaxed);
            t[s].scale = atomic_load_explicit(&x->v[s][4], memory_order_relaxed);
            t[s].at = atomic_load_explicit(&x->at[s], memory_order_relaxed);
        }
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&x->seq, memory_order_relaxed) == s0) {
            memcpy(w, t, sizeof t);
            return;
        }
    }
    // the writer was preempted mid-write 64 times over: keep the last grain's values (w as the caller left it)
}

// One grain of a pad's two actuators from its sides' values plus the tactile texture tac (NULL: none); a stale side's
// target is silence.
static void synth(Pad *pd, int16_t *out, const Side *w, uint64_t now, const float *tac) {
    for (int s = 0; s < 2; s++) {
        int fresh = w[s].at && now - w[s].at <= STALE_NS;
        float tl = fresh ? amp(w[s].al) : 0, th = fresh ? amp(w[s].ah) : 0;
        float share = fresh && tac ? audio_share * amp(w[s].scale) : 0;
        float dl = TWO_PI * freq(w[s].fl) / RATE, dh = TWO_PI * freq(w[s].fh) / RATE;
        for (int i = 0; i < GRAIN; i++) {
            float t = (float)(i + 1) / GRAIN;
            float a = pd->cur_l[s] + (tl - pd->cur_l[s]) * t, b = pd->cur_h[s] + (th - pd->cur_h[s]) * t;
            float x = gain * (a * sinf(pd->ph_l[s]) + b * sinf(pd->ph_h[s]));
            if (share > 0) {
                float duck = 1.0f - 0.5f * fminf(1.0f, a + b);
                x += share * AUDIO_DRIVE * duck * tac[i];
            }
            pd->ph_l[s] += dl, pd->ph_h[s] += dh;
            if (pd->ph_l[s] >= TWO_PI) pd->ph_l[s] -= TWO_PI;
            if (pd->ph_h[s] >= TWO_PI) pd->ph_h[s] -= TWO_PI;
            out[2 * i + s] = pad_s16(x);
        }
        pd->cur_l[s] = tl, pd->cur_h[s] = th;
    }
}

static void pad_close(int p, const char *why, int rc) {
    Pad *pd = &pads[p];
    atomic_store_explicit(&live[p], 0, memory_order_release);   // the game thread's next value goes to the motors
    if (pd->port >= 0) {
        if (why) rt_log("hid: PS5 haptics of player %d off (%s, 0x%08x): back to the two-motor rumble", p + 1, why,
                        (unsigned)rc);
        sceAudioOutClose(pd->port);
        if (pd->pad >= 0) scePadSetVibrationMode(pd->pad, MODE_COMPATIBLE);
    }
    pd->port = -1;
    memset(pd->cur_l, 0, sizeof pd->cur_l), memset(pd->cur_h, 0, sizeof pd->cur_h);
}

static void pad_try_open(int p) {
    Pad *pd = &pads[p];
    if (pd->user < 0 || pd->port >= 0 || pd->refused) return;
    pd->pad = scePadGetHandle(pd->user, 0, 0);   // the handle the template opened for this user
    if (pd->pad < 0) return;                     // not opened yet: the next scan tries again
    int port = sceAudioOutOpen(pd->user, PORT_VIBRATION, 0, GRAIN, RATE, FMT_S16_STEREO);
    if (port < 0) {
        rt_log("hid: PS5 haptics of player %d: vibration port refused (0x%08x): two-motor rumble", p + 1, (unsigned)port);
        pd->refused = 1;
        return;
    }
    int rc = scePadSetVibrationMode(pd->pad, MODE_ADVANCED);
    if (rc < 0) {
        rt_log("hid: PS5 haptics of player %d: advanced mode refused (0x%08x): two-motor rumble", p + 1, (unsigned)rc);
        sceAudioOutClose(port);
        scePadSetVibrationMode(pd->pad, MODE_COMPATIBLE);
        pd->refused = 1;
        return;
    }
    pd->port = port, pd->errors = 0;
    rt_log("hid: PS5 haptics of player %d: vibration port %d (user %d, pad %d), gain %.1f, audio %.2f", p + 1, port,
           pd->user, pd->pad, (double)gain, (double)audio_share);
    atomic_store_explicit(&live[p], 1, memory_order_release);
}

// The login list again; players whose user changed are closed and opened again for the new user.
static void scan(PadSlots *slots) {
    int32_t list[PAD_SLOTS] = {-1, -1, -1, -1};
    if (sceUserServiceGetLoginUserIdList(list) < 0) return;
    for (int i = 0; i < PAD_SLOTS; i++)   // only users whose pad the template opened (it skips the others too)
        if (list[i] >= 0 && scePadGetHandle(list[i], 0, 0) < 0) list[i] = -1;
    unsigned changed = pad_slots_scan(slots, list);
    for (int p = 0; p < PAD_SLOTS; p++) {
        if (changed & (1u << p)) {
            pad_close(p, NULL, 0);
            pads[p].user = slots->user[p], pads[p].refused = 0;
        }
        pad_try_open(p);
    }
}

// MKW_PS5_HAPTICS_GAIN and MKW_PS5_HAPTICS_AUDIO, read again when the settings change (the menu's sliders).
static void knobs(void) {
    unsigned v = cfg_version();
    if (v == cfg_seen) return;
    cfg_seen = v;
    const char *g = cfg_get("MKW_PS5_HAPTICS_GAIN");
    float ng = 2.0f;
    if (g && *g) {
        float x = strtof(g, NULL);
        if (x >= 0.5f && x <= 4.0f) ng = x;
        else rt_log("hid: MKW_PS5_HAPTICS_GAIN=%s is not 0.5-4: 2.0", g);
    }
    int bad;
    const char *a = cfg_get("MKW_PS5_HAPTICS_AUDIO");
    float na = pad_knob01(a, 0.0f, &bad);
    if (bad) rt_log("hid: MKW_PS5_HAPTICS_AUDIO=%s is not 0.0-1.0: 0", a);
    if (ng != gain || na != audio_share) rt_log("hid: PS5 haptics gain %.1f, audio %.2f", (double)ng, (double)na);
    gain = ng;
    if ((na > 0) != (audio_share > 0)) {
        if (na > 0) pad_ring_reset(&tap);
        ps5_audio_tap_set(PS5_TAP_HAPTICS, na > 0 ? &tap : NULL);
    }
    audio_share = na;
}

// probe: 1 s at 160 Hz and 30 % on one of player 1's actuators, then the other, with each output's result and the
// grain's time.
static void probe_pulses(int16_t *buf) {
    Pad *pd = &pads[0];
    for (int s = 0; s < 2 && pd->port >= 0; s++) {
        Side w[2] = {{0}};
        uint64_t t0 = plat_now_ns(), worst = 0;
        int first_rc = 0;
        for (int g = 0; g < RATE / GRAIN; g++) {
            w[s] = (Side){0.3f, 160, 0, 320, 1, plat_now_ns()};
            synth(pd, buf, w, plat_now_ns(), NULL);
            uint64_t a = plat_now_ns();
            int rc = sceAudioOutOutput(pd->port, buf);
            uint64_t d = plat_now_ns() - a;
            if (d > worst) worst = d;
            if (!g) first_rc = rc;
            if (rc < 0) { pad_close(0, "probe output failed", rc); return; }
        }
        double ms = (double)(plat_now_ns() - t0) / 1e6;
        rt_log("hid: PS5 haptics probe: %s actuator 1 s at 160 Hz 30 %%: first output 0x%08x, %d grains in %.1f ms "
               "(%.2f ms each, longest %.2f ms)", s ? "right" : "left", (unsigned)first_rc, RATE / GRAIN, ms,
               ms / (RATE / GRAIN), (double)worst / 1e6);
        Side z[2] = {{0}};
        for (int g = 0; g < 60; g++) synth(pd, buf, z, plat_now_ns(), NULL), sceAudioOutOutput(pd->port, buf);   // 0.3 s quiet
    }
}

static void feeder(void *arg) {
    (void)arg;
    static int16_t buf[GRAIN * 2];
    static float mono[GRAIN], tac[GRAIN];
    static PadTactile tf;
    static PadSlots slots;
    static Side last[PAD_SLOTS][2];
    int32_t initial = -1;
    int rc = sceUserServiceGetInitialUser(&initial);
    if (rc < 0) rt_log("hid: PS5 haptics: no initial user (0x%08x)", (unsigned)rc);
    pad_slots_init(&slots, initial);
    for (int p = 0; p < PAD_SLOTS; p++) pads[p] = (Pad){.user = slots.user[p], .pad = -1, .port = -1};
    pad_tactile_init(&tf, RATE);
    knobs();
    scan(&slots);
    if (probe) {
        if (pads[0].port < 0) plat_sleep_ms(1000), scan(&slots);   // the pad may publish a moment after the start
        if (pads[0].port >= 0) probe_pulses(buf);
        else rt_log("hid: PS5 haptics probe: player 1 has no vibration port");
    }
    uint64_t scanned = plat_now_ns(), moded = scanned, resumed = 0;
    uint32_t gen = plat_life_resume_gen();
    for (;;) {
        uint64_t now = plat_now_ns();
        if (plat_life_resume_gen() != gen) {   // back from Home or a suspend (ps5_lifecycle.c): a port the system
            gen = plat_life_resume_gen();      // closed meanwhile is opened again, at once
            resumed = now, scanned = 0, moded = 0;
            for (int p = 0; p < PAD_SLOTS; p++) pads[p].refused = 0, pads[p].errors = 0;
        }
        if (now - scanned >= SCAN_NS) knobs(), scan(&slots), scanned = now;
        int any = 0;
        for (int p = 0; p < PAD_SLOTS; p++) any |= pads[p].port >= 0;
        if (!any) { plat_sleep_ms(100); continue; }
        if (now - moded > 2000000000ull) {   // the template sets compatible mode again when a pad reopens
            for (int p = 0; p < PAD_SLOTS; p++)
                if (pads[p].port >= 0) scePadSetVibrationMode(pads[p].pad, MODE_ADVANCED);
            moded = now;
        }
        const float *t = NULL;
        if (audio_share > 0) {
            pad_ring_pop(&tap, mono, GRAIN, GRAIN * 2);
            for (int i = 0; i < GRAIN; i++) tac[i] = pad_tactile_run(&tf, mono[i]);
            t = tac;
        }
        for (int p = 0; p < PAD_SLOTS; p++) {
            Pad *pd = &pads[p];
            if (pd->port < 0) continue;
            want_read(p, last[p]);
            if (plat_life_paused()) last[p][0].at = last[p][1].at = 0;   // the system UI has the pad: quiet at once
            synth(pd, buf, last[p], now, t);
            int orc = sceAudioOutOutput(pd->port, buf);   // blocks until the port has room: paces the thread
            if (orc >= 0) { pd->errors = 0; continue; }
            if (++pd->errors == 1) rt_log("hid: PS5 haptics of player %d: output failed 0x%08x", p + 1, (unsigned)orc);
            // failing for good, unless just after a resume: then the port is opened again at the next scan
            if (pd->errors >= 50) pad_close(p, "output keeps failing", orc), pd->refused = now - resumed > 10000000000ull;
            else plat_sleep_ms(5);
        }
    }
}

static int start(void) {
    const char *e = cfg_get("MKW_PS5_HAPTICS");
    if (e && !strcmp(e, "0")) return 0;
    if (e && *e && strcmp(e, "1") && strcmp(e, "probe"))
        rt_log("hid: MKW_PS5_HAPTICS=%s is not 0, 1 or probe: 1", e);
    probe = e && !strcmp(e, "probe");
    int rc = sceAudioOutInit();   // ps5_audio.c's does it too, but not when the sound is off (MKW_AUDIO=none)
    if (rc < 0 && rc != (int)ALREADY_INIT) { rt_log("hid: PS5 haptics: sceAudioOutInit 0x%08x", (unsigned)rc); return 0; }
    if (!plat_thread_spawn(feeder, NULL, "pad haptics", 0)) { rt_log("hid: PS5 haptics: no thread"); return 0; }
    rt_log("hid: PS5 haptics on%s: the pads' vibration ports open on their thread", probe ? ", probe first" : "");
    return 1;
}

int ps5_haptics_active(int player) {
    int s = atomic_load_explicit(&state, memory_order_acquire);
    if (!s) {
        plat_mutex_lock(&start_lock);
        if (!atomic_load(&state)) atomic_store_explicit(&state, start() ? 1 : -1, memory_order_release);
        plat_mutex_unlock(&start_lock);
        s = atomic_load_explicit(&state, memory_order_acquire);
    }
    if (s < 0 || player < 0 || player >= PAD_SLOTS) return 0;
    return atomic_load_explicit(&live[player], memory_order_acquire);
}

void ps5_haptics_set(int player, int side, float amp_low, float freq_low, float amp_high, float freq_high, float scale) {
    if (player < 0 || player >= PAD_SLOTS || side < 0 || side > 1) return;
    Want *x = &wants[player];
    uint32_t s = atomic_load_explicit(&x->seq, memory_order_relaxed);
    atomic_store_explicit(&x->seq, s + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&x->v[side][0], amp_low, memory_order_relaxed);
    atomic_store_explicit(&x->v[side][1], freq_low, memory_order_relaxed);
    atomic_store_explicit(&x->v[side][2], amp_high, memory_order_relaxed);
    atomic_store_explicit(&x->v[side][3], freq_high, memory_order_relaxed);
    atomic_store_explicit(&x->v[side][4], scale, memory_order_relaxed);
    atomic_store_explicit(&x->at[side], plat_now_ns(), memory_order_relaxed);
    atomic_store_explicit(&x->seq, s + 2, memory_order_release);
}
#endif
