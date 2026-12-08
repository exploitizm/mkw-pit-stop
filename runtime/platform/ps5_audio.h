// PS5 sound output (ps5_audio.c): an AudioOut port fed by a thread of its own.
#pragma once

#include <stdint.h>

// Fills frames of out_ch interleaved s16 channels (2, or 8 for 7.1 in the system's order FL FR FC LFE BL BR SL SR).
typedef void (*Ps5AudioPull)(int16_t *out, uint32_t frames, int out_ch, void *user);

// Opens the port at 48 kHz with out_ch channels (8 or 2; 8 falls back to 2 when refused) and starts its thread.
// Returns the channels opened, 0 when there is no sound.
int ps5_audio_open(int out_ch, Ps5AudioPull pull, void *user);
void ps5_audio_close(void);

// The pads' taps (ps5_pad_dsp.h's ring): while one is set, the output thread pushes every grain it plays, as one mono
// channel, into it without waiting (a full ring drops the grain). NULL stops it. Any thread.
typedef struct PadRing PadRing;
enum { PS5_TAP_HAPTICS, PS5_TAP_SPEAKER, PS5_TAPS };
void ps5_audio_tap_set(int which, PadRing *ring);
