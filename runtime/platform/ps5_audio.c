// PS5 sound output: one AudioOut port of the main type, s16 at 48 kHz, stereo or 8 channels, fed by a thread that
// asks the mixer (audio_mixer.c) for 256 frames at a time; sceAudioOutOutput blocks for the grain and so paces it.
// The 8-channel port takes 5.1 as 7.1 with the side pair silent. The system maps it to the HDMI output the console's
// Audio Format setting chooses (Linear PCM, Dolby, DTS or Atmos), as other homebrew players do with the same plain
// port (5.1 played clean with Dolby Atmos selected, PS5, 29/11/2026; a stereo output has not been tried with it).
// Each grain also goes to the pads' taps when they are set (ps5_audio_tap_set): a mono copy pushed into a lock-free
// ring, after the grain is handed to the port, so the TV's sound never waits on the pads (ps5_haptics.c,
// ps5_pad_speaker.c). Unset, a tap costs one atomic load per grain.
#ifdef MKW_PS5_NATIVE
#include "ps5_audio.h"
#include "ps5_pad_dsp.h"

#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

extern void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

int sceAudioOutInit(void);
int sceAudioOutOpen(int32_t user_id, int32_t type, int32_t index, uint32_t len, uint32_t freq, uint32_t param);
int sceAudioOutOutput(int32_t port, const void *ptr);
int sceAudioOutClose(int32_t port);
int sceKernelUsleep(uint32_t usec);

enum { USER_SYSTEM = 0xff, PORT_MAIN = 0, GRAIN = 256, RATE = 48000, FMT_S16_STEREO = 1, FMT_S16_8CH = 2 };
#define ALREADY_INIT 0x8026000e   // sceAudioOutInit when the SDK's start-up already did it

static int port = -1, channels;
static atomic_int running;
static pthread_t thread;
static Ps5AudioPull pull_fn;
static void *pull_user;
static int16_t grain[GRAIN * 8] __attribute__((aligned(64)));   // as the template's port had it
static PadRing *_Atomic taps[PS5_TAPS];

void ps5_audio_tap_set(int which, PadRing *ring) {
    if (which >= 0 && which < PS5_TAPS) atomic_store_explicit(&taps[which], ring, memory_order_release);
}

static void tap_feed(void) {
    float mono[GRAIN];
    for (int t = 0; t < PS5_TAPS; t++) {
        PadRing *r = atomic_load_explicit(&taps[t], memory_order_acquire);
        if (!r) continue;
        pad_tap_mono(grain, GRAIN, channels, t == PS5_TAP_HAPTICS, mono);
        pad_ring_try_push(r, mono, GRAIN);
    }
}

// A port that keeps failing (100 ms of errors: after a Rest Mode resume the system may have closed it) is opened again
// with the same format; the mixer's ring is not touched, so the sound picks up where the game is.
static void reopen(void) {
    sceAudioOutClose(port);
    int p = sceAudioOutOpen(USER_SYSTEM, PORT_MAIN, 0, GRAIN, RATE, channels == 8 ? FMT_S16_8CH : FMT_S16_STEREO);
    rt_log("audio: PS5 AudioOut port reopened: %s 0x%08x", p >= 0 ? "ok" : "failed", (unsigned)p);
    port = p;
}

static void *feed(void *arg) {
    (void)arg;
    int errors = 0;
    while (atomic_load_explicit(&running, memory_order_acquire)) {
        pull_fn(grain, GRAIN, channels, pull_user);
        int rc = port >= 0 ? sceAudioOutOutput(port, grain) : -1;
        tap_feed();   // after the port has the grain: the copy for the pads never delays it
        if (rc >= 0) {
            if (errors) rt_log("audio: PS5 sound output back after %d failed grains", errors);
            errors = 0;
            continue;
        }
        if (!errors++) rt_log("audio: PS5 sceAudioOutOutput failed 0x%08x", (unsigned)rc);
        if (errors % 20 == 0) reopen();   // every 100 ms while it fails
        sceKernelUsleep(5000);
    }
    if (port >= 0) sceAudioOutOutput(port, NULL);   // waits for what was queued
    return NULL;
}

int ps5_audio_open(int out_ch, Ps5AudioPull pull, void *user) {
    if (!pull || atomic_load(&running)) return 0;
    int rc = sceAudioOutInit();
    if (rc < 0 && rc != (int)ALREADY_INIT) {
        rt_log("audio: PS5 sceAudioOutInit failed 0x%08x", (unsigned)rc);
        return 0;
    }
    int ch = out_ch == 8 ? 8 : 2;
    int p = sceAudioOutOpen(USER_SYSTEM, PORT_MAIN, 0, GRAIN, RATE, ch == 8 ? FMT_S16_8CH : FMT_S16_STEREO);
    if (p < 0 && ch == 8) {
        rt_log("audio: PS5 8-channel AudioOut refused (0x%08x): stereo", (unsigned)p);
        ch = 2;
        p = sceAudioOutOpen(USER_SYSTEM, PORT_MAIN, 0, GRAIN, RATE, FMT_S16_STEREO);
    }
    if (p < 0) {
        rt_log("audio: PS5 sceAudioOutOpen failed 0x%08x", (unsigned)p);
        return 0;
    }
    port = p, channels = ch, pull_fn = pull, pull_user = user;
    memset(grain, 0, sizeof grain);
    atomic_store_explicit(&running, 1, memory_order_release);
    if ((rc = pthread_create(&thread, NULL, feed, NULL)) != 0) {
        rt_log("audio: PS5 audio thread not started (%d)", rc);
        atomic_store(&running, 0);
        sceAudioOutClose(port);
        port = -1;
        return 0;
    }
    return ch;
}

void ps5_audio_close(void) {
    if (!atomic_load(&running)) return;   // the port may be -1 after a reopen that failed: the thread still runs
    atomic_store_explicit(&running, 0, memory_order_release);
    pthread_join(thread, NULL);
    if (port >= 0) sceAudioOutClose(port);
    port = -1;
}
#endif
