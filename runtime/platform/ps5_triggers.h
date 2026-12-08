// DualSense adaptive triggers on the PS5 (ps5_triggers.c; MKW_PS5_TRIGGERS, MKW_PS5_TRIGGERS_STRENGTH).
#pragma once

#include <stdint.h>

// A player's (0-3) latest pad reading, from input.c's pad poll: raw 0-255 triggers, the left stick's x (0-255, 128
// centre) and whether the pad is connected. A few atomic stores; the first call starts the triggers' thread. Any thread.
void ps5_triggers_feed(int player, int connected, uint8_t l2, uint8_t r2, uint8_t lx);
// Both triggers of every pad back to no resistance, at once (plat_exit). Any thread.
void ps5_triggers_shutdown(void);
