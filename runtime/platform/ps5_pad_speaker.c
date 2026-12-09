// The DualSense's own speaker on the PS5. MKW_PS5_PAD_SPEAKER: 0 (default) off; 1 Pit Stop's chimes; tv the chimes and
// a copy of the TV's sound, filtered for the pad's small driver; probe as 1 after a 0.5 s 880 Hz chime on every pad at
// the start, so the speaker can be checked at once. MKW_PS5_PAD_SPEAKER_VOL (0.0-1.0, default 0.5, live) scales both.
// The TV copy is opt-in because it is the whole mix, music too (console test, 08/12/2026: "all audio came through the
// controller speaker as well as the TV"), not the effects alone.
//
// What tv plays: the renderer (audio_mixer.c) folds the game's submixes into one device mix, and which submix carries
// what is the game's own graph (ids it allocates; nothing marks effects from music), so there is no effects-only bus to
// send. The pad gets the TV mix's mid and centre (ps5_pad_dsp.h's pad_tap_mono: where effects, voices and menu sounds
// sit) through ps5_audio.c's lock-free tap, band-passed to 400 Hz-8 kHz (24 dB per octave below, as a DualSense's driver
// distorts on bass), scaled and soft-clipped (tanh). The chimes are synthesized here: Pit Stop opening (880 Hz with its
// octave) and closing (660 Hz), requested by menu.cpp with one atomic store.
//
// The port: sceAudioOutOpen(user, 4 = the PS4 SDK's SCE_AUDIO_OUT_PORT_TYPE_PADSPK, 0, 256, 48000, 0 = S16 mono), one per
// signed-in user's pad (ps5_pad_dsp.h's copy of the template's player table, as ps5_haptics.c). The payload SDK has no
// AudioOut header; the port and format values are the PS4 SDK's as shadPS4's audioout.h lists them (GPL-2.0, values
// only, no code: Main 0, Bgm 1, Voice 2, Personal 3, PadSpk 4; S16 mono 0, stereo 1). A mono port refused is tried as
// stereo with the same samples on both channels. A port refused, or one whose output keeps failing, is logged once and
// left closed; with no pad the thread waits and looks again each second. All of it on its own thread, at below-normal
// priority: nothing runs on the game, replay or sound output threads but the tap's push.
#ifdef MKW_PS5_NATIVE
#include "platform.h"
#include "ps5_audio.h"
#include "ps5_pad_dsp.h"
#include "ps5_pad_speaker.h"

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
int sceAudioOutInit(void);
int sceAudioOutOpen(int32_t user_id, int32_t type, int32_t index, uint32_t len, uint32_t freq, uint32_t param);
int sceAudioOutOutput(int32_t port, const void *ptr);
int sceAudioOutClose(int32_t port);

enum { PORT_PADSPK = 4, FMT_S16_MONO = 0, FMT_S16_STEREO = 1, GRAIN = 256, RATE = 48000 };
#define ALREADY_INIT 0x8026000e
#define SCAN_NS 1000000000ull

static _Atomic int state;                 // 0 not started, 1 runs, -1 off or failed
static _Atomic int chime_req;             // PS5_CHIME_* the menu asked for, 0 none
static int mode;                          // 1 chimes alone, 2 the TV's sound and chimes
static int probe;
static float vol = 0.5f;
static unsigned cfg_seen = ~0u;
static PadRing tap;

typedef struct { int32_t user, port, ch, refused, errors; } Spk;
static Spk spk[PAD_SLOTS];

static void spk_close(int p, const char *why, int rc) {
    if (spk[p].port >= 0) {
        if (why) rt_log("audio: pad speaker of player %d off (%s, 0x%08x)", p + 1, why, (unsigned)rc);
        sceAudioOutClose(spk[p].port);
    }
    spk[p].port = -1;
}

static void spk_try_open(int p) {
    Spk *s = &spk[p];
    if (s->user < 0 || s->port >= 0 || s->refused) return;
    if (scePadGetHandle(s->user, 0, 0) < 0) return;   // the template has not opened this user's pad yet
    int ch = 1, port = sceAudioOutOpen(s->user, PORT_PADSPK, 0, GRAIN, RATE, FMT_S16_MONO);
    if (port < 0) {
        int mono_rc = port;
        port = sceAudioOutOpen(s->user, PORT_PADSPK, 0, GRAIN, RATE, FMT_S16_STEREO), ch = 2;
        if (port < 0) {
            rt_log("audio: pad speaker of player %d refused (mono 0x%08x, stereo 0x%08x)", p + 1, (unsigned)mono_rc,
                   (unsigned)port);
            s->refused = 1;
            return;
        }
    }
    s->port = port, s->ch = ch, s->errors = 0;
    rt_log("audio: pad speaker of player %d: port %d (user %d, %s), volume %.2f, %s", p + 1, port, s->user,
           ch == 1 ? "mono" : "stereo", (double)vol, mode == 2 ? "TV sound and chimes" : "chimes");
}

static void scan(PadSlots *slots) {
    int32_t list[PAD_SLOTS] = {-1, -1, -1, -1};
    if (sceUserServiceGetLoginUserIdList(list) < 0) return;
    for (int i = 0; i < PAD_SLOTS; i++)
        if (list[i] >= 0 && scePadGetHandle(list[i], 0, 0) < 0) list[i] = -1;
    unsigned changed = pad_slots_scan(slots, list);
    for (int p = 0; p < PAD_SLOTS; p++) {
        if (changed & (1u << p)) spk_close(p, NULL, 0), spk[p].user = slots->user[p], spk[p].refused = 0;
        spk_try_open(p);
    }
}

static void knobs(void) {
    unsigned v = cfg_version();
    if (v == cfg_seen) return;
    cfg_seen = v;
    int bad;
    const char *e = cfg_get("MKW_PS5_PAD_SPEAKER_VOL");
    float nv = pad_knob01(e, 0.5f, &bad);
    if (bad) rt_log("audio: MKW_PS5_PAD_SPEAKER_VOL=%s is not 0.0-1.0: 0.5", e);
    if (nv != vol) rt_log("audio: pad speaker volume %.2f", (double)nv);
    vol = nv;
}

static void speaker(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    static float mono[GRAIN], mix[GRAIN];
    static int16_t out[GRAIN * 2];
    static PadSpeakerBand band;
    static PadSlots slots;
    static PadChime chime;
    int32_t initial = -1;
    if (sceUserServiceGetInitialUser(&initial) < 0) initial = -1;
    pad_slots_init(&slots, initial);
    for (int p = 0; p < PAD_SLOTS; p++) spk[p] = (Spk){.user = slots.user[p], .port = -1};
    pad_speaker_band_init(&band, RATE);
    knobs();
    scan(&slots);
    if (probe) {
        if (spk[0].port < 0) plat_sleep_ms(1000), scan(&slots);
        pad_chime_start(&chime, 880, RATE / 2, 0.6f);
        rt_log("audio: pad speaker probe: 0.5 s at 880 Hz on %s", spk[0].port >= 0 ? "every open pad" : "no pad (none open)");
    }
    if (mode == 2) ps5_audio_tap_set(PS5_TAP_SPEAKER, &tap);
    uint64_t scanned = plat_now_ns(), resumed = 0;
    uint32_t gen = plat_life_resume_gen();
    for (;;) {
        uint64_t now = plat_now_ns();
        if (plat_life_resume_gen() != gen) {   // back from Home or a suspend (ps5_lifecycle.c): ports the system
            gen = plat_life_resume_gen();      // closed meanwhile are opened again
            resumed = now, scanned = 0;
            for (int p = 0; p < PAD_SLOTS; p++) spk[p].refused = 0, spk[p].errors = 0;
        }
        if (now - scanned >= SCAN_NS) knobs(), scan(&slots), scanned = now;
        int any = 0;
        for (int p = 0; p < PAD_SLOTS; p++) any |= spk[p].port >= 0;
        if (!any) { plat_sleep_ms(200); continue; }
        int req = atomic_exchange_explicit(&chime_req, 0, memory_order_acquire);
        if (req == PS5_CHIME_OPEN) pad_chime_start(&chime, 880, RATE / 4, 0.5f);
        else if (req == PS5_CHIME_CLOSE) pad_chime_start(&chime, 660, RATE / 5, 0.4f);
        if (mode == 2) {
            pad_ring_pop(&tap, mono, GRAIN, GRAIN * 2);
            for (int i = 0; i < GRAIN; i++) mix[i] = pad_speaker_band_run(&band, mono[i]);
        } else {
            memset(mix, 0, sizeof mix);
        }
        pad_chime_mix(&chime, mix, GRAIN, RATE);
        for (int p = 0; p < PAD_SLOTS; p++) {
            Spk *s = &spk[p];
            if (s->port < 0) continue;
            for (int i = 0; i < GRAIN; i++) {
                int16_t v = pad_s16(vol * mix[i]);
                if (s->ch == 1) out[i] = v;
                else out[2 * i] = out[2 * i + 1] = v;
            }
            int rc = sceAudioOutOutput(s->port, out);   // blocks until the port has room: paces the thread
            if (rc >= 0) { s->errors = 0; continue; }
            if (++s->errors == 1) rt_log("audio: pad speaker of player %d: output failed 0x%08x", p + 1, (unsigned)rc);
            if (s->errors >= 50) spk_close(p, "output keeps failing", rc), s->refused = now - resumed > 10000000000ull;
            else plat_sleep_ms(5);
        }
    }
}

static int start(void) {
    const char *e = cfg_get("MKW_PS5_PAD_SPEAKER");
    if (!e || !*e || !strcmp(e, "0")) return 0;
    mode = !strcmp(e, "tv") ? 2 : 1;
    probe = !strcmp(e, "probe");
    if (strcmp(e, "1") && strcmp(e, "tv") && !probe) {
        rt_log("audio: MKW_PS5_PAD_SPEAKER=%s is not 0, 1, tv or probe: off", e);
        return 0;
    }
    int rc = sceAudioOutInit();
    if (rc < 0 && rc != (int)ALREADY_INIT) { rt_log("audio: pad speaker: sceAudioOutInit 0x%08x", (unsigned)rc); return 0; }
    if (!plat_thread_spawn(speaker, NULL, "pad speaker", 0)) { rt_log("audio: pad speaker: no thread"); return 0; }
    rt_log("audio: pad speaker on (MKW_PS5_PAD_SPEAKER=%s): the pads' ports open on their thread", e);
    return 1;
}

void ps5_pad_speaker_start(void) {
    int was = 0;
    if (atomic_compare_exchange_strong(&state, &was, 2)) atomic_store(&state, start() ? 1 : -1);
}

void ps5_pad_speaker_chime(int kind) {
    if (atomic_load_explicit(&state, memory_order_relaxed) == 1) atomic_store_explicit(&chime_req, kind, memory_order_release);
}
#endif
