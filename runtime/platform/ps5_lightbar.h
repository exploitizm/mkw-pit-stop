// DualSense light bar on the PS5 (ps5_lightbar.c; MKW_PS5_LIGHTBAR dynamic|player|off|probe).
#pragma once

#include <stdint.h>

// A player's (0-3) latest pad reading, from input.c's pad poll: whether the pad is connected, raw 0-255 triggers, the
// left stick's x (0-255, 128 centre) and the player's colour (0xRRGGBB, input.c's player_colour). Two atomic stores;
// the first call starts the light bar's thread. Any thread.
void ps5_lightbar_feed(int player, int connected, uint8_t l2, uint8_t r2, uint8_t lx, uint32_t player_rgb);
// The strongest amplitude (0-1) of a player's HD rumble since the thread last looked, from ov_input.c's vibration
// path: one compare-and-swap, no lock. Any thread.
void ps5_lightbar_rumble(int player, float amp);
// 1 once the light bar's thread runs: input.c then leaves every light bar call to it.
int ps5_lightbar_owns(void);
// Each connected pad back to its player's colour ((0, 0, 0) with MKW_PS5_LIGHTBAR=off), at once (plat_exit).
void ps5_lightbar_shutdown(void);
