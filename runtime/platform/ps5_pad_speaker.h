// The DualSense speaker on the PS5 (ps5_pad_speaker.c; MKW_PS5_PAD_SPEAKER, MKW_PS5_PAD_SPEAKER_VOL).
#pragma once

enum { PS5_CHIME_OPEN = 1, PS5_CHIME_CLOSE = 2 };

// Starts the pads' speaker thread unless MKW_PS5_PAD_SPEAKER is 0 or unset; once, any thread (the sound output's open).
void ps5_pad_speaker_start(void);
// A Pit Stop chime (PS5_CHIME_*) on the pads' speakers when they play; one atomic store, any thread.
void ps5_pad_speaker_chime(int kind);
