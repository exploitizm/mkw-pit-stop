// Host test of the DualSense pieces (test_ps5_haptics_speaker.py builds it three ways):
//   PART 1: ps5_pad_dsp.h alone: the ring (wraparound, all-or-nothing push, silence when short, the lag drop, and with
//           THREADS a producer and a consumer at once: every frame read once, in order, or counted as dropped), the
//           tactile and speaker bands (pass and stop bands, NaN and huge inputs, the gate), the soft clipper and volume,
//           the chime (length, peak, pitch by zero crossings), the player table and the knob parser.
//   PART 2: runtime/platform/ps5_haptics.c itself, with its console calls stubbed: four users signing in and out (ports
//           opened and closed per player, the two-motor fallback per pad on a refused port or mode, a pad not opened
//           yet), the sequence-locked values (with THREADS a writer racing the reader: never a torn pair), the grain's
//           samples bounded with the audio texture at full share, the share following PermitVibration.
//   PART 3: runtime/platform/ps5_pad_speaker.c itself: the modes, the mono port and its stereo fallback, a refused
//           port, the probe's chime and the menu's chime request; 1 is the chimes alone, tv adds the TV copy.
// Prints "ok" and exits 0, or prints FAILED and exits 1.
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c, ...) do { if (!(c)) { printf("FAILED %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

#if PART == 1
#include "ps5_pad_dsp.h"
#define RATE 48000.0f

static float sine_gain(void *st, float (*run)(void *, float), float hz) {
    double in = 0, out = 0;
    for (int i = 0; i < 48000; i++) {
        float x = 0.5f * sinf(6.2831853f * hz * (float)i / RATE), y = run(st, x);
        if (i >= 24000) in += (double)x * x, out += (double)y * y;   // after the filters settle
    }
    return (float)sqrt(out / in);
}
static float run_tac(void *s, float x) { return pad_tactile_run(s, x); }
static float run_spk(void *s, float x) { return pad_speaker_band_run(s, x); }

static void test_ring(void) {
    static PadRing r;
    pad_ring_reset(&r);
    float in[300], out[300];
    uint64_t next_in = 0, next_out = 0;
    for (int round = 0; round < 2000; round++) {   // ~600,000 frames through a 4096-frame ring: many wraps
        uint32_t n = 1 + (uint32_t)(round * 37 % 300);
        for (uint32_t i = 0; i < n; i++) in[i] = (float)(next_in + i);
        CHECK(pad_ring_try_push(&r, in, n), "push of %u frames into a ring holding %u", n, pad_ring_count(&r));
        next_in += n;
        uint32_t got = pad_ring_pop(&r, out, n, PAD_RING_FRAMES);
        CHECK(got == n, "pop got %u of %u", got, n);
        for (uint32_t i = 0; i < got; i++) CHECK(out[i] == (float)(next_out + i), "frame %llu read as %g",
                                                 (unsigned long long)(next_out + i), (double)out[i]);
        next_out += got;
        if (failures) return;
    }
    // full: all or nothing, counted as dropped
    pad_ring_reset(&r);
    float big[PAD_RING_FRAMES];
    for (int i = 0; i < PAD_RING_FRAMES; i++) big[i] = 1;
    CHECK(pad_ring_try_push(&r, big, PAD_RING_FRAMES - 10), "push to near full");
    CHECK(!pad_ring_try_push(&r, big, 11), "push past full accepted");
    CHECK(pad_ring_count(&r) == PAD_RING_FRAMES - 10, "a refused push wrote frames");
    CHECK(atomic_load(&r.dropped) == 11, "dropped %llu, want 11", (unsigned long long)atomic_load(&r.dropped));
    CHECK(pad_ring_try_push(&r, big, 10), "push to exactly full");
    CHECK(!pad_ring_try_push(&r, big, PAD_RING_FRAMES + 1), "a push larger than the ring accepted");
    // the lag drop: a ring of 4096 read with keep 512 skips to the newest 512 + n
    for (int i = 0; i < PAD_RING_FRAMES; i++) big[i] = (float)i;
    pad_ring_reset(&r);
    pad_ring_try_push(&r, big, PAD_RING_FRAMES);
    uint32_t got = pad_ring_pop(&r, out, 256, 512);
    CHECK(got == 256 && out[0] == (float)(PAD_RING_FRAMES - 512 - 256), "lag drop read %u from %g", got, (double)out[0]);
    CHECK(pad_ring_count(&r) == 512, "lag drop left %u", pad_ring_count(&r));
    // short and empty: silence for the rest
    pad_ring_reset(&r);
    pad_ring_try_push(&r, big + 1, 100);
    for (int i = 0; i < 256; i++) out[i] = 99;
    got = pad_ring_pop(&r, out, 256, 512);
    CHECK(got == 100 && out[99] == 100 && out[100] == 0 && out[255] == 0, "short pop: %u, tail %g", got, (double)out[255]);
    got = pad_ring_pop(&r, out, 256, 512);
    CHECK(got == 0 && out[0] == 0, "empty pop gave %u frames", got);
}

#ifdef THREADS
static PadRing sr;
static _Atomic int done;
#define TOTAL 3000000u
static void *producer(void *arg) {
    (void)arg;
    float buf[256];
    uint32_t v = 0, seed = 1;
    while (v < TOTAL) {
        seed = seed * 1103515245u + 12345u;
        uint32_t n = 1 + (seed >> 16) % 256;
        if (n > TOTAL - v) n = TOTAL - v;
        for (uint32_t i = 0; i < n; i++) buf[i] = (float)(v + i);
        pad_ring_try_push(&sr, buf, n);   // a refused chunk is lost, as the output thread's grain would be
        v += n;
    }
    atomic_store(&done, 1);
    return NULL;
}
static void test_ring_threads(void) {
    pad_ring_reset(&sr);
    pthread_t t;
    pthread_create(&t, NULL, producer, NULL);
    float out[256];
    double last = -1;
    uint64_t seen = 0;
    for (;;) {
        int fin = atomic_load(&done);
        uint32_t got = pad_ring_pop(&sr, out, 256, PAD_RING_FRAMES);   // keep the whole ring: no lag drop
        for (uint32_t i = 0; i < got; i++) {
            if (!(out[i] > last)) { CHECK(0, "frame %g after %g: out of order or read twice", (double)out[i], last); break; }
            last = out[i];
        }
        seen += got;
        if (failures || (fin && !got && !pad_ring_count(&sr))) break;
    }
    pthread_join(t, NULL);
    uint64_t dropped = atomic_load(&sr.dropped);
    CHECK(seen + dropped == TOTAL, "read %llu + dropped %llu != %u", (unsigned long long)seen, (unsigned long long)dropped,
          TOTAL);
}
#endif

static void test_filters(void) {
    PadTactile t;
    pad_tactile_init(&t, RATE);
    float g100 = sine_gain(&t, run_tac, 100);
    pad_tactile_init(&t, RATE);
    float g1k = sine_gain(&t, run_tac, 1000);
    pad_tactile_init(&t, RATE);
    float g10 = sine_gain(&t, run_tac, 10);
    CHECK(g100 > 0.7f && g100 < 1.1f, "tactile 100 Hz gain %g", (double)g100);
    CHECK(g1k < 0.01f, "tactile 1 kHz gain %g (want < -40 dB)", (double)g1k);
    CHECK(g10 < 0.05f, "tactile 10 Hz gain %g", (double)g10);
    pad_tactile_init(&t, RATE);
    for (int i = 0; i < 4800; i++) CHECK(pad_tactile_run(&t, 0) == 0, "silence made sound");
    for (int i = 0; i < 4800; i++) {   // a quiet bed under the gate stays silent
        float y = pad_tactile_run(&t, 0.001f * sinf(6.2831853f * 80 * (float)i / RATE));
        if (i > 2400) CHECK(y == 0, "the gate let %g through at %d", (double)y, i);
        if (failures) return;
    }
    PadSpeakerBand s;
    pad_speaker_band_init(&s, RATE);
    float s2k = sine_gain(&s, run_spk, 2000);
    pad_speaker_band_init(&s, RATE);
    float s100 = sine_gain(&s, run_spk, 100);
    CHECK(s2k > 0.8f && s2k < 1.1f, "speaker 2 kHz gain %g", (double)s2k);
    CHECK(s100 < 0.01f, "speaker 100 Hz gain %g (want < -40 dB)", (double)s100);
    // NaN, Inf and huge inputs: finite output, and the filter recovers
    pad_tactile_init(&t, RATE);
    pad_speaker_band_init(&s, RATE);
    float bad[] = {NAN, INFINITY, -INFINITY, 1e30f, -1e30f};
    for (int k = 0; k < 5; k++)
        for (int i = 0; i < 100; i++) {
            float a = pad_tactile_run(&t, bad[k]), b = pad_speaker_band_run(&s, bad[k]);
            CHECK(isfinite(a) && isfinite(b), "input %g gave %g, %g", (double)bad[k], (double)a, (double)b);
            int16_t q = pad_s16(a * 1e9f), r = pad_s16(b);
            CHECK(q >= -32767 && q <= 32767 && r >= -32767 && r <= 32767, "s16 out of range");
        }
    float g = sine_gain(&t, run_tac, 100);
    CHECK(g > 0.7f && g < 1.1f, "tactile after NaN: gain %g", (double)g);
}

static void test_clip(void) {
    float xs[] = {0, 0.5f, -0.5f, 1, -1, 3, -3, 1e9f, -1e9f, INFINITY, -INFINITY, NAN};
    for (unsigned i = 0; i < sizeof xs / sizeof *xs; i++) {
        float v = pad_soft(xs[i]);
        int16_t s = pad_s16(xs[i]);
        CHECK(isfinite(v) && fabsf(v) <= 1, "soft(%g) = %g", (double)xs[i], (double)v);
        CHECK(s >= -32767 && s <= 32767, "s16(%g) = %d", (double)xs[i], s);
    }
    CHECK(pad_s16(NAN) == 0, "NaN not silent");
    int prev = -1;
    for (int k = 0; k <= 20; k++) {   // volume 0.0-1.0 on a full sample: 0 at 0, rising, never past full scale
        int16_t s = pad_s16(0.05f * (float)k * 0.9f);
        CHECK(k || s == 0, "volume 0 gave %d", s);
        CHECK(s > prev || (k == 0 && s == 0), "volume %g gave %d after %d", 0.05 * k, s, prev);
        prev = s;
    }
}

static void test_chime(void) {
    PadChime c;
    pad_chime_start(&c, 880, 24000, 0.6f);
    static float buf[24000 + 512];
    memset(buf, 0, sizeof buf);
    int n = 0, playing = 1;
    while (playing && n < 30000) playing = pad_chime_mix(&c, buf + n, 256, RATE), n += 256;
    CHECK(!playing && n >= 24000 && n <= 24256, "chime played %d frames, want 0.5 s", n);
    float peak = 0;
    int crossings = 0;
    for (int i = 0; i < 24000; i++) {
        CHECK(isfinite(buf[i]), "chime sample %d not finite", i);
        if (fabsf(buf[i]) > peak) peak = fabsf(buf[i]);
        if (i && (buf[i - 1] < 0) != (buf[i] < 0)) crossings++;
    }
    for (int i = 24000; i < 24000 + 256; i++) CHECK(buf[i] == 0, "chime wrote past its end at %d", i);
    CHECK(peak > 0.3f && peak <= 0.6f, "chime peak %g", (double)peak);
    float hz = (float)crossings / 2 / 0.5f;
    CHECK(fabsf(hz - 880) < 10, "chime pitch %g Hz", (double)hz);
    CHECK(!pad_chime_mix(&c, buf, 256, RATE), "a finished chime still plays");
}

static void test_slots(void) {
    PadSlots s;
    pad_slots_init(&s, 100);
    int32_t l1[4] = {100, -1, -1, -1};
    CHECK(pad_slots_scan(&s, l1) == 0 && s.user[0] == 100, "the initial user alone changed the table");
    int32_t l2[4] = {200, 100, 300, -1};
    unsigned c = pad_slots_scan(&s, l2);
    CHECK(c == 6 && s.user[1] == 200 && s.user[2] == 300 && s.user[3] < 0, "two sign-ins: mask %x, %d %d %d", c,
          s.user[1], s.user[2], s.user[3]);
    int32_t l3[4] = {100, 300, -1, -1};   // 200 signs out: player 2 freed, player 3 keeps 300
    c = pad_slots_scan(&s, l3);
    CHECK(c == 2 && s.user[1] < 0 && s.user[2] == 300, "sign-out: mask %x", c);
    int32_t l4[4] = {400, 100, 300, 500};   // two new users: the first free players in list order
    c = pad_slots_scan(&s, l4);
    CHECK(c == 10 && s.user[1] == 400 && s.user[3] == 500, "refill: mask %x, %d %d", c, s.user[1], s.user[3]);
    int32_t l5[4] = {-1, -1, -1, -1};   // everyone gone: player 1 stays the initial user's
    c = pad_slots_scan(&s, l5);
    CHECK(c == 14 && s.user[0] == 100, "all signed out: mask %x, player 1 %d", c, s.user[0]);
    PadSlots t;   // the same history twice gives the same table (two threads following the template)
    pad_slots_init(&t, 100);
    const int32_t *hist[] = {l1, l2, l3, l4, l5, l2};
    pad_slots_init(&s, 100);
    for (int i = 0; i < 6; i++) pad_slots_scan(&s, hist[i]), pad_slots_scan(&t, hist[i]);
    CHECK(!memcmp(&s, &t, sizeof s), "the same history gave two tables");
}

static void test_tap_knob(void) {
    int16_t st[4] = {32767, 32767, -32768, -32768}, c8[8] = {32767, 32767, 32767, 32767, 0, 0, 0, 0};
    float o[2];
    pad_tap_mono(st, 2, 2, 0, o);
    CHECK(fabsf(o[0] - 1) < 1e-3f && fabsf(o[1] + 1) < 1e-3f, "stereo mono %g %g", (double)o[0], (double)o[1]);
    pad_tap_mono(c8, 1, 8, 1, o);
    CHECK(fabsf(o[0]) <= 1.0f, "8ch haptic mono %g past full scale", (double)o[0]);
    pad_tap_mono(c8, 1, 8, 0, o);
    CHECK(fabsf(o[0]) <= 1.0f, "8ch speaker mono %g past full scale", (double)o[0]);
    int bad;
    CHECK(pad_knob01(NULL, 0.5f, &bad) == 0.5f && !bad, "unset");
    CHECK(pad_knob01("0.25", 0.5f, &bad) == 0.25f && !bad, "0.25");
    CHECK(pad_knob01("1", 0.5f, &bad) == 1.0f && !bad, "1");
    CHECK(pad_knob01("1.5", 0.5f, &bad) == 0.5f && bad, "1.5 accepted");
    CHECK(pad_knob01("x", 0.5f, &bad) == 0.5f && bad, "x accepted");
    CHECK(pad_knob01("nan", 0.5f, &bad) == 0.5f && bad, "nan accepted");
}

int main(void) {
    test_ring();
#ifdef THREADS
    test_ring_threads();
#endif
    test_filters();
    test_clip();
    test_chime();
    test_slots();
    test_tap_knob();
    if (failures) return 1;
    printf("ok\n");
    return 0;
}

#else   // PART 2 and 3: a module with its console calls stubbed
#include "platform.h"
#include "ps5_pad_dsp.h"

volatile int32_t plat_life_paused_v, plat_life_resume_gen_v;   // common.c's: the PS5 lifecycle's pause

// ---- the stubs: users, pads and ports as the test sets them
static int32_t s_initial = 100, s_list[4] = {100, -1, -1, -1};
static int s_handle_ok[1024];            // by user: scePadGetHandle succeeds
static int s_refuse_type = -1, s_refuse_fmt = -1, s_refuse_mode;   // sceAudioOutOpen / SetVibrationMode refusals
static int s_open_ports, s_next_port = 1, s_port_type[64], s_port_user[64], s_port_fmt[64], s_port_open[64];
static int s_mode[1024];                 // by pad handle (user + 1000): the vibration mode last set
static int s_out_fail;                   // sceAudioOutOutput fails while set
static int16_t s_last_out[64][512];
static uint64_t s_now = 1000000000ull;
static char s_cfg[8][2][64];
static unsigned s_cfg_ver = 1;
static PadRing *s_tap[2];

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void rt_log(const char *fmt, ...) { (void)fmt; }
const char *cfg_get(const char *name) {
    for (int i = 0; i < 8; i++) if (!strcmp(s_cfg[i][0], name)) return s_cfg[i][1];
    return NULL;
}
unsigned cfg_version(void) { return s_cfg_ver; }
static void cfg_put(const char *k, const char *v) {
    for (int i = 0; i < 8; i++)
        if (!s_cfg[i][0][0] || !strcmp(s_cfg[i][0], k)) {
            snprintf(s_cfg[i][0], 64, "%s", k), snprintf(s_cfg[i][1], 64, "%s", v), s_cfg_ver++;
            return;
        }
}
uint64_t plat_now_ns(void) { return __atomic_load_n(&s_now, __ATOMIC_RELAXED); }
void plat_sleep_ms(uint32_t ms) { (void)ms; }
static PlatThreadFn s_spawned;
int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    (void)arg, (void)name, (void)stack;
    s_spawned = fn;   // not run: the test drives the thread's steps itself
    return 1;
}
void plat_thread_priority(int prio) { (void)prio; }
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
void plat_mutex_lock(PlatMutex *m) { (void)m; pthread_mutex_lock(&s_mx); }
void plat_mutex_unlock(PlatMutex *m) { (void)m; pthread_mutex_unlock(&s_mx); }
int sceUserServiceGetInitialUser(int32_t *u) { *u = s_initial; return 0; }
int sceUserServiceGetLoginUserIdList(int32_t list[PAD_SLOTS]) { memcpy(list, s_list, sizeof s_list); return 0; }
int scePadGetHandle(int32_t user, int32_t type, int32_t index) {
    (void)type, (void)index;
    return user >= 0 && user < 1024 && s_handle_ok[user] ? user + 1000 : (int)0x80920003;
}
int scePadSetVibrationMode(int32_t h, int32_t mode) {
    if (mode == 1 && s_refuse_mode) return (int)0x80920001;
    if (h - 1000 >= 0 && h - 1000 < 1024) s_mode[h - 1000] = mode;
    return 0;
}
int sceAudioOutInit(void) { return 0; }
int sceAudioOutOpen(int32_t user, int32_t type, int32_t index, uint32_t len, uint32_t freq, uint32_t param) {
    (void)index;
    if (type == s_refuse_type && (s_refuse_fmt < 0 || (int)param == s_refuse_fmt)) return (int)0x80260005;
    if (len != 256 || freq != 48000 || s_next_port >= 64) return (int)0x80260004;
    int p = s_next_port++;
    s_port_type[p] = type, s_port_user[p] = user, s_port_fmt[p] = (int)param, s_port_open[p] = 1, s_open_ports++;
    return p;
}
int sceAudioOutOutput(int32_t port, const void *ptr) {
    if (port <= 0 || port >= 64 || !s_port_open[port]) return (int)0x80260006;
    if (s_out_fail) return (int)0x80260007;
    if (ptr) memcpy(s_last_out[port], ptr, (s_port_fmt[port] == 0 ? 1 : 2) * 256 * sizeof(int16_t));
    return 0;
}
int sceAudioOutClose(int32_t port) {
    if (port > 0 && port < 64 && s_port_open[port]) s_port_open[port] = 0, s_open_ports--;
    return 0;
}
void ps5_audio_tap_set(int which, PadRing *ring) { if (which >= 0 && which < 2) s_tap[which] = ring; }

static int port_of(int type, int user) {
    for (int p = 1; p < 64; p++) if (s_port_open[p] && s_port_type[p] == type && s_port_user[p] == user) return p;
    return -1;
}

#if PART == 2
#include "ps5_haptics.c"

#ifdef THREADS
static _Atomic int w_done;
static void *writer(void *arg) {   // the game thread: pairs whose four values always match
    (void)arg;
    for (int i = 1; i <= 200000; i++) {
        float v = (float)i;
        ps5_haptics_set(1, i & 1, v, v, v, v, v);
    }
    atomic_store(&w_done, 1);
    return NULL;
}
#endif

int main(void) {
    for (int u = 100; u <= 500; u += 100) s_handle_ok[u] = 1;
    s_handle_ok[300] = 0;   // user 300 signs in before the template has opened their pad
    // off: no thread, nothing active
    cfg_put("MKW_PS5_HAPTICS", "0");
    CHECK(!ps5_haptics_active(0) && !s_spawned, "MKW_PS5_HAPTICS=0 started the thread");
    atomic_store(&state, 0);
    cfg_put("MKW_PS5_HAPTICS", "1");
    CHECK(!ps5_haptics_active(0) && s_spawned == feeder, "the first call should start the thread, with no port yet");

    // the thread's start, step by step (feeder's set-up without its loop)
    static PadSlots slots;
    pad_slots_init(&slots, s_initial);
    for (int p = 0; p < PAD_SLOTS; p++) pads[p] = (Pad){.user = slots.user[p], .pad = -1, .port = -1};
    knobs();
    scan(&slots);
    CHECK(ps5_haptics_active(0) && !ps5_haptics_active(1), "player 1 should be live alone");
    CHECK(port_of(10, 100) > 0 && s_mode[100] == 1, "player 1: vibration port and advanced mode");
    CHECK(s_tap[0] == NULL, "the audio tap set with MKW_PS5_HAPTICS_AUDIO unset");

    // users 200, 300 (pad not open yet), 400 sign in
    int32_t l2[4] = {100, 200, 300, 400};
    memcpy(s_list, l2, sizeof l2);
    scan(&slots);
    CHECK(ps5_haptics_active(1) && ps5_haptics_active(2) && !ps5_haptics_active(3), "players 2 and 3 live, 4 not");
    CHECK(pads[1].user == 200 && pads[2].user == 400, "players: %d %d (user 300's pad not open: skipped as the "
          "template skips it)", pads[1].user, pads[2].user);
    s_handle_ok[300] = 1;   // the template opens it at its next scan; so do we
    scan(&slots);
    CHECK(ps5_haptics_active(3) && pads[3].user == 300 && port_of(10, 300) > 0, "player 4 after the pad opened");
    CHECK(s_open_ports == 4, "%d ports open, want 4", s_open_ports);

    // user 200 signs out: player 2's port closed, pad back to compatible; user 500's vibration port is refused
    s_refuse_type = 10;
    int32_t l3[4] = {100, 300, 400, 500};
    memcpy(s_list, l3, sizeof l3);
    scan(&slots);
    CHECK(!ps5_haptics_active(1) && port_of(10, 200) < 0 && s_mode[200] == 2, "player 2 not let go");
    CHECK(pads[1].user == 500 && pads[1].refused && pads[1].port < 0, "user 500's refused port");
    CHECK(s_open_ports == 3, "%d ports open, want 3", s_open_ports);
    scan(&slots);
    CHECK(s_open_ports == 3 && !ps5_haptics_active(1), "a refused port retried every scan");
    s_refuse_type = -1;

    // advanced mode refused for a new user: the port is closed again, the pad stays compatible
    s_refuse_mode = 1;
    int32_t l4[4] = {100, 300, 400, -1};
    memcpy(s_list, l4, sizeof l4);
    scan(&slots);
    int32_t l5[4] = {100, 300, 400, 200};
    memcpy(s_list, l5, sizeof l5);
    scan(&slots);
    CHECK(!ps5_haptics_active(1) && port_of(10, 200) < 0 && s_mode[200] == 2 && s_open_ports == 3,
          "advanced mode refused: port %d, mode %d, %d open", port_of(10, 200), s_mode[200], s_open_ports);
    s_refuse_mode = 0;

    // values and grains: full bands at the highest gain with the texture at full share stay bounded
    cfg_put("MKW_PS5_HAPTICS_GAIN", "4");
    cfg_put("MKW_PS5_HAPTICS_AUDIO", "1");
    knobs();
    CHECK(gain == 4.0f && audio_share == 1.0f && s_tap[0] == &tap, "knobs: gain %g, share %g", (double)gain,
          (double)audio_share);
    ps5_haptics_set(0, 0, 1, 160, 1, 320, 1);
    ps5_haptics_set(0, 1, 1, 40, 1, 1300, 1);
    Side w[2] = {{0}};
    want_read(0, w);
    CHECK(w[0].al == 1 && w[0].fl == 160 && w[1].fh == 1300 && w[1].scale == 1, "values read back wrong");
    static int16_t buf[512];
    float tac[256];
    for (int i = 0; i < 256; i++) tac[i] = (i & 1) ? 1e6f : -1e6f;   // a texture far past full scale
    for (int g = 0; g < 100; g++) {
        synth(&pads[0], buf, w, plat_now_ns(), tac);
        for (int i = 0; i < 512; i++) CHECK(buf[i] >= -32767 && buf[i] <= 32767, "sample out of range");
    }
    // PermitVibration(false): scale 0, amplitudes 0: the texture goes too, the grain fades to silence
    ps5_haptics_set(0, 0, 0, 160, 0, 320, 0);
    ps5_haptics_set(0, 1, 0, 40, 0, 1300, 0);
    want_read(0, w);
    synth(&pads[0], buf, w, plat_now_ns(), tac);   // the ramp down
    synth(&pads[0], buf, w, plat_now_ns(), tac);
    int loud = 0;
    for (int i = 0; i < 512; i++) loud |= buf[i] != 0;
    CHECK(!loud, "vibration not permitted, yet the texture played");
    // a stale side: silence although the texture plays
    ps5_haptics_set(0, 0, 1, 160, 1, 320, 1);
    ps5_haptics_set(0, 1, 1, 160, 1, 320, 1);
    want_read(0, w);
    s_now += 300000000ull;   // 300 ms with no value
    synth(&pads[0], buf, w, plat_now_ns(), tac);
    synth(&pads[0], buf, w, plat_now_ns(), tac);
    loud = 0;
    for (int i = 0; i < 512; i++) loud |= buf[i] != 0;
    CHECK(!loud, "a stale side kept playing");
    // NaN from the game is never a NaN sample
    ps5_haptics_set(0, 0, NAN, NAN, NAN, NAN, NAN);
    want_read(0, w);
    synth(&pads[0], buf, w, plat_now_ns(), tac);
    synth(&pads[0], buf, w, plat_now_ns(), NULL);
    ps5_haptics_set(0, 0, 0.5f, 160, 0, 320, 1);   // and a normal value after it plays again
    want_read(0, w);
    synth(&pads[0], buf, w, plat_now_ns(), NULL);
    synth(&pads[0], buf, w, plat_now_ns(), NULL);
    loud = 0;
    for (int i = 0; i < 256; i++) loud |= buf[2 * i] != 0;
    CHECK(loud && isfinite(pads[0].ph_l[0]), "no sound after a NaN value (phase %g)", (double)pads[0].ph_l[0]);
    cfg_put("MKW_PS5_HAPTICS_AUDIO", "0");
    knobs();
    CHECK(s_tap[0] == NULL, "the tap stayed set after MKW_PS5_HAPTICS_AUDIO=0");
    cfg_put("MKW_PS5_HAPTICS_AUDIO", "2");
    knobs();
    CHECK(audio_share == 0 && s_tap[0] == NULL, "MKW_PS5_HAPTICS_AUDIO=2 accepted");

    // an output that keeps failing gives that pad back
    for (int p = 0; p < PAD_SLOTS; p++) pads[p].cur_l[0] = pads[p].cur_l[1] = 0;
    s_out_fail = 1;
    for (int k = 0; k < 50; k++) {
        int orc = sceAudioOutOutput(pads[2].port, buf);
        if (++pads[2].errors >= 50) pad_close(2, "output keeps failing", orc), pads[2].refused = 1;
    }
    s_out_fail = 0;
    CHECK(!ps5_haptics_active(2) && pads[2].port < 0 && s_mode[400] == 2, "a failing pad not given back");
    CHECK(ps5_haptics_active(0) && ps5_haptics_active(3), "the other pads should go on");
    for (int p = 0; p < PAD_SLOTS; p++) pad_close(p, NULL, 0);
    CHECK(s_open_ports == 0, "%d ports left open at teardown", s_open_ports);

#ifdef THREADS
    pthread_t t;
    pthread_create(&t, NULL, writer, NULL);
    int torn = 0;
    while (!atomic_load(&w_done)) {
        Side r[2] = {{0}};
        want_read(1, r);
        for (int s = 0; s < 2; s++)
            torn |= r[s].al != r[s].fl || r[s].al != r[s].ah || r[s].al != r[s].fh || r[s].al != r[s].scale;
    }
    pthread_join(t, NULL);
    CHECK(!torn, "a torn value read while the game thread wrote");
#endif
    if (failures) return 1;
    printf("ok\n");
    return 0;
}

#elif PART == 3
#include "ps5_pad_speaker.c"

int main(void) {
    for (int u = 100; u <= 400; u += 100) s_handle_ok[u] = 1;
    // off by default
    ps5_pad_speaker_start();
    CHECK(!s_spawned && atomic_load(&state) == -1, "started with MKW_PS5_PAD_SPEAKER unset");
    ps5_pad_speaker_chime(PS5_CHIME_OPEN);
    CHECK(atomic_load(&chime_req) == 0, "a chime queued while off");
    atomic_store(&state, 0);
    cfg_put("MKW_PS5_PAD_SPEAKER", "bogus");
    ps5_pad_speaker_start();
    CHECK(!s_spawned, "MKW_PS5_PAD_SPEAKER=bogus started it");
    atomic_store(&state, 0);
    cfg_put("MKW_PS5_PAD_SPEAKER", "probe");
    ps5_pad_speaker_start();
    CHECK(s_spawned == speaker && atomic_load(&state) == 1 && mode == 1 && probe, "probe (chimes, no TV copy): state %d mode %d",
          atomic_load(&state), mode);
    ps5_pad_speaker_start();   // twice: once only
    // ports: player 1 mono; player 2's mono refused, stereo taken; player 3 refused outright
    static PadSlots slots;
    pad_slots_init(&slots, s_initial);
    for (int p = 0; p < PAD_SLOTS; p++) spk[p] = (Spk){.user = slots.user[p], .port = -1};
    knobs();
    CHECK(vol == 0.5f, "default volume %g", (double)vol);
    scan(&slots);
    CHECK(spk[0].port > 0 && spk[0].ch == 1 && s_port_type[spk[0].port] == 4 && s_port_fmt[spk[0].port] == 0,
          "player 1: PADSPK (4) mono (0) port");
    s_refuse_type = 4, s_refuse_fmt = 0;
    int32_t l2[4] = {100, 200, -1, -1};
    memcpy(s_list, l2, sizeof l2);
    scan(&slots);
    CHECK(spk[1].port > 0 && spk[1].ch == 2 && s_port_fmt[spk[1].port] == 1, "player 2: the stereo fallback");
    s_refuse_fmt = -1;
    int32_t l3[4] = {100, 200, 300, -1};
    memcpy(s_list, l3, sizeof l3);
    scan(&slots);
    CHECK(spk[2].port < 0 && spk[2].refused, "player 3's refused port");
    s_refuse_type = -1;
    // the volume, and an out-of-range one
    cfg_put("MKW_PS5_PAD_SPEAKER_VOL", "0");
    knobs();
    CHECK(vol == 0, "volume 0");
    cfg_put("MKW_PS5_PAD_SPEAKER_VOL", "7");
    knobs();
    CHECK(vol == 0.5f, "volume 7 accepted: %g", (double)vol);
    // the menu's chime request reaches the thread
    ps5_pad_speaker_chime(PS5_CHIME_CLOSE);
    CHECK(atomic_exchange(&chime_req, 0) == PS5_CHIME_CLOSE, "the close chime was not queued");
    // sign-out closes; teardown leaves nothing open
    int32_t l4[4] = {100, -1, -1, -1};
    memcpy(s_list, l4, sizeof l4);
    scan(&slots);
    CHECK(spk[1].port < 0 && port_of(4, 200) < 0, "player 2's speaker not closed");
    for (int p = 0; p < PAD_SLOTS; p++) spk_close(p, NULL, 0);
    CHECK(s_open_ports == 0, "%d ports open at teardown", s_open_ports);
    // 1: chimes alone; tv: the TV copy too (opt-in: it carries the music, console 08/12/2026); the old "ui" refused
    atomic_store(&state, 0);
    cfg_put("MKW_PS5_PAD_SPEAKER", "1");
    ps5_pad_speaker_start();
    CHECK(mode == 1 && !probe, "1: mode %d", mode);
    atomic_store(&state, 0);
    cfg_put("MKW_PS5_PAD_SPEAKER", "tv");
    ps5_pad_speaker_start();
    CHECK(mode == 2 && !probe, "tv: mode %d", mode);
    atomic_store(&state, 0);
    cfg_put("MKW_PS5_PAD_SPEAKER", "ui");
    s_spawned = NULL;
    ps5_pad_speaker_start();
    CHECK(atomic_load(&state) == -1 && !s_spawned, "ui accepted");
    if (failures) return 1;
    printf("ok\n");
    return 0;
}
#endif
#endif
