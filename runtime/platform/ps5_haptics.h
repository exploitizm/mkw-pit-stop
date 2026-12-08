// DualSense haptics from the game's HD rumble on the PS5, for players 1-4 (ps5_haptics.c; MKW_PS5_HAPTICS,
// MKW_PS5_HAPTICS_GAIN, MKW_PS5_HAPTICS_AUDIO).
#pragma once

// 1 while the haptic path plays that player's (0-3) rumble; the first call starts the pads' thread unless
// MKW_PS5_HAPTICS=0. 0: switched off, not opened yet, or failed for that pad, and the two-motor rumble (input_rumble)
// goes on as before. One atomic load after the first call: no lock, no system call.
int ps5_haptics_active(int player);
// One side's HD rumble value (side 0 left, 1 right) of a player, amplitudes already scaled by the player's rumble
// settings; scale is what that scaling makes of a full amplitude, 0 while the game does not permit vibration (the
// share of the game's sound in the texture, MKW_PS5_HAPTICS_AUDIO, follows it). One writer at a time (ov_input.c's
// vib_lock); lock-free.
void ps5_haptics_set(int player, int side, float amp_low, float freq_low, float amp_high, float freq_high, float scale);
