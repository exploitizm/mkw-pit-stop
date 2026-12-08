// The DualSense's signal pieces, shared by ps5_haptics.c and ps5_pad_speaker.c and tested on the host alone
// (tests/runtime/test_ps5_pad_dsp.py): the single-producer single-consumer ring the sound output thread feeds them
// through, RBJ biquads, an envelope gate, the soft clipper, the chime and the table of which signed-in user plays as
// which player. Plain C11 with no console call, so a host compiler builds it under ASan/UBSan and TSan.
//
// Why a ring and not a lock: the producer is ps5_audio.c's output thread, which must hand its grain to sceAudioOutOutput
// on time or the TV's sound gaps; a push never waits (a full ring drops the grain) and a pop never waits (a short ring
// reads as silence), so neither side can stall the other. The filters are the Audio EQ Cookbook's (Robert
// Bristow-Johnson, public domain formulas), as audio_effects.c's biquads.
#pragma once

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// ---- the ring: mono float frames, capacity a power of two
#define PAD_RING_FRAMES 4096   // 85 ms at 48 kHz: a few 256-frame grains of jitter between the output threads
typedef struct PadRing {
    _Atomic uint64_t wr, rd;       // frames written and read since the start; wr only by the producer, rd the consumer
    _Atomic uint64_t dropped;      // frames the producer dropped on a full ring (a stalled consumer)
    float buf[PAD_RING_FRAMES];
} PadRing;

static inline void pad_ring_reset(PadRing *r) {
    atomic_store(&r->wr, 0), atomic_store(&r->rd, 0), atomic_store(&r->dropped, 0);
}
static inline uint32_t pad_ring_count(PadRing *r) {
    uint64_t w = atomic_load_explicit(&r->wr, memory_order_acquire), d = atomic_load_explicit(&r->rd, memory_order_acquire);
    return (uint32_t)(w - d);
}
// Producer: all n frames or none (a partial grain would click). Returns 1 when written.
static inline int pad_ring_try_push(PadRing *r, const float *src, uint32_t n) {
    uint64_t w = atomic_load_explicit(&r->wr, memory_order_relaxed), d = atomic_load_explicit(&r->rd, memory_order_acquire);
    if (n > PAD_RING_FRAMES || w - d > PAD_RING_FRAMES - n) {
        atomic_fetch_add_explicit(&r->dropped, n, memory_order_relaxed);
        return 0;
    }
    for (uint32_t i = 0; i < n; i++) r->buf[(w + i) & (PAD_RING_FRAMES - 1)] = src[i];
    atomic_store_explicit(&r->wr, w + n, memory_order_release);
    return 1;
}
// Consumer: n frames, zeros for what the ring lacks. A ring holding more than keep frames first drops the oldest down
// to keep, so the pad does not lag the TV when the consumer started late or the producer ran ahead. Returns frames read.
static inline uint32_t pad_ring_pop(PadRing *r, float *dst, uint32_t n, uint32_t keep) {
    uint64_t d = atomic_load_explicit(&r->rd, memory_order_relaxed), w = atomic_load_explicit(&r->wr, memory_order_acquire);
    if (w - d > keep + n) d = w - keep - n;
    uint32_t have = (uint32_t)(w - d), take = have < n ? have : n;
    for (uint32_t i = 0; i < take; i++) dst[i] = r->buf[(d + i) & (PAD_RING_FRAMES - 1)];
    if (take < n) memset(dst + take, 0, (size_t)(n - take) * sizeof *dst);
    atomic_store_explicit(&r->rd, d + take, memory_order_release);
    return take;
}

// The output thread's grain as one mono channel. haptic: the mid with the LFE (bass is what the hand feels); speaker:
// the mid with the centre (dialogue, menu sounds and most effects sit in the centre or the middle of the stereo pair).
static inline void pad_tap_mono(const int16_t *grain, uint32_t frames, int ch, int haptic, float *out) {
    const float k = 1.0f / 32768.0f;
    for (uint32_t i = 0; i < frames; i++) {
        const int16_t *f = grain + (size_t)i * (size_t)ch;
        float v;
        if (ch >= 6) v = haptic ? 0.35f * (f[0] + f[1]) + 0.3f * f[3] : 0.25f * (f[0] + f[1]) + 0.5f * f[2];
        else if (ch == 2) v = 0.5f * (f[0] + f[1]);
        else v = f[0];
        out[i] = v * k;
    }
}

// ---- biquads (Direct Form I, float state)
typedef struct { float b0, b1, b2, a1, a2, x1, x2, y1, y2; } PadBiquad;

static inline void pad_bq_set(PadBiquad *q, int highpass, float hz, float rate, float qf) {
    const float w = 6.28318530718f * hz / rate, c = cosf(w), alpha = sinf(w) / (2 * qf), a0 = 1 + alpha;
    float b0 = highpass ? (1 + c) / 2 : (1 - c) / 2, b1 = highpass ? -(1 + c) : 1 - c;
    *q = (PadBiquad){b0 / a0, b1 / a0, b0 / a0, -2 * c / a0, (1 - alpha) / a0, 0, 0, 0, 0};
}
static inline float pad_bq_run(PadBiquad *q, float x) {
    float y = q->b0 * x + q->b1 * q->x1 + q->b2 * q->x2 - q->a1 * q->y1 - q->a2 * q->y2;
    if (!(y > -1e6f && y < 1e6f)) y = 0, q->x1 = q->x2 = q->y1 = q->y2 = 0;   // NaN or runaway: start the filter over
    if (fabsf(y) < 1e-20f) y = 0;                                              // no denormals in the silence's tail
    q->x2 = q->x1, q->x1 = x, q->y2 = q->y1, q->y1 = y;
    return y;
}

// The soft clipper: tanh, with NaN as silence. |result| < 1, so result * 32767 fits an int16_t.
static inline float pad_soft(float x) { return x == x ? tanhf(x) : 0.0f; }
static inline int16_t pad_s16(float x) {
    float v = pad_soft(x) * 32767.0f;
    return (int16_t)(v > 32767.0f ? 32767.0f : v < -32767.0f ? -32767.0f : v);
}

// ---- the tactile band: 30-180 Hz (two high-passes at 30 Hz, two low-passes at 180 Hz: 24 dB per octave each side,
// so speech and music above it, which the actuators buzz on, stay out) with an envelope gate below about -50 dBFS
// (the music's hiss and quiet bed do not hum in the hand).
typedef struct { PadBiquad hp[2], lp[2]; float env; } PadTactile;
static inline void pad_tactile_init(PadTactile *t, float rate) {
    for (int i = 0; i < 2; i++) pad_bq_set(&t->hp[i], 1, 30, rate, 0.7071f), pad_bq_set(&t->lp[i], 0, 180, rate, 0.7071f);
    t->env = 0;
}
static inline float pad_tactile_run(PadTactile *t, float x) {
    float y = pad_bq_run(&t->lp[1], pad_bq_run(&t->lp[0], pad_bq_run(&t->hp[1], pad_bq_run(&t->hp[0], x))));
    float a = fabsf(y);
    t->env += (a > t->env ? 0.02f : 0.0004f) * (a - t->env);   // ~1 ms attack, ~50 ms release at 48 kHz
    float gate = t->env < 0.003f ? 0.0f : t->env < 0.006f ? (t->env - 0.003f) / 0.003f : 1.0f;
    return y * gate;
}

// ---- the speaker band: 400 Hz-8 kHz (24 dB per octave below: a DualSense's small driver distorts on bass)
typedef struct { PadBiquad hp[2], lp; } PadSpeakerBand;
static inline void pad_speaker_band_init(PadSpeakerBand *s, float rate) {
    pad_bq_set(&s->hp[0], 1, 400, rate, 0.7071f), pad_bq_set(&s->hp[1], 1, 400, rate, 0.7071f);
    pad_bq_set(&s->lp, 0, 8000, rate, 0.7071f);
}
static inline float pad_speaker_band_run(PadSpeakerBand *s, float x) {
    return pad_bq_run(&s->lp, pad_bq_run(&s->hp[1], pad_bq_run(&s->hp[0], x)));
}

// ---- the chime: a sine with its octave, 5 ms attack and an exponential decay over len frames
typedef struct { float hz, phase, amp; uint32_t at, len; } PadChime;
static inline void pad_chime_start(PadChime *c, float hz, uint32_t len, float amp) {
    *c = (PadChime){hz, 0, amp, 0, len};
}
// Adds the chime's next n frames into out. Returns 1 while it still plays.
static inline int pad_chime_mix(PadChime *c, float *out, uint32_t n, float rate) {
    if (c->at >= c->len) return 0;
    const float d = 6.28318530718f * c->hz / rate, attack = rate * 0.005f;
    for (uint32_t i = 0; i < n && c->at < c->len; i++, c->at++) {
        float t = (float)c->at, env = (t < attack ? t / attack : 1.0f) * expf(-5.0f * t / (float)c->len);
        out[i] += c->amp * env * (0.8f * sinf(c->phase) + 0.2f * sinf(2 * c->phase));
        c->phase += d;
        if (c->phase >= 6.28318530718f) c->phase -= 6.28318530718f;
    }
    return c->at < c->len;
}

// ---- which signed-in user plays as which player, as PS5_VulkanTemplate's pad_scan gives its players out (its
// platform.c, MIT): player 0 is the user who started the title and keeps it; a user who signed out frees their player;
// a new user takes the first free player, in the order of the console's login list. The template keeps that table to
// itself, so the haptic and speaker threads follow the same rule on the same list (each about once a second); the two
// tables can differ only if users sign in and out between their two scans.
#define PAD_SLOTS 4
typedef struct { int32_t user[PAD_SLOTS]; } PadSlots;
static inline void pad_slots_init(PadSlots *s, int32_t initial) {
    for (int i = 0; i < PAD_SLOTS; i++) s->user[i] = -1;
    s->user[0] = initial;
}
// One scan of the login list (users < 0 are empty entries). Returns a bit per player whose user changed.
static inline unsigned pad_slots_scan(PadSlots *s, const int32_t list[PAD_SLOTS]) {
    unsigned changed = 0;
    for (int p = 1; p < PAD_SLOTS; p++) {
        if (s->user[p] < 0) continue;
        int in = 0;
        for (int i = 0; i < PAD_SLOTS; i++) in |= list[i] >= 0 && list[i] == s->user[p];
        if (!in) s->user[p] = -1, changed |= 1u << p;
    }
    for (int i = 0; i < PAD_SLOTS; i++) {
        int known = list[i] < 0;
        for (int p = 0; p < PAD_SLOTS && !known; p++) known = s->user[p] == list[i];
        for (int p = 0; p < PAD_SLOTS && !known; p++)
            if (s->user[p] < 0) {
                s->user[p] = list[i], changed |= 1u << p;
                break;
            }
    }
    return changed;
}

// The value of a 0.0-1.0 knob (MKW_PS5_HAPTICS_AUDIO, MKW_PS5_PAD_SPEAKER_VOL): def when unset or not a number in range.
static inline float pad_knob01(const char *e, float def, int *bad) {
    if (bad) *bad = 0;
    if (!e || !*e) return def;
    char *end;
    float v = strtof(e, &end);
    if (end == e || *end || !(v >= 0.0f && v <= 1.0f)) {
        if (bad) *bad = 1;
        return def;
    }
    return v;
}
