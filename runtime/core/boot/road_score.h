// The road score of main+0x2183410 (1.9.0; 1.8.0: main+0x2155ef0) in host code, with the same result to the bit: road_score.c.
#pragma once
#include <stdint.h>

// a: the step's start and end (x, y, z each). list: the game's list of roads (int count at +0x10, pointers at +0x18).
// pow15(ctx, t): the game's own powf(t, 1.5f). mode 0 takes no shortcut (for the test), 1 is the normal one.
float road_score(const float a[6], uint64_t list, float (*pow15)(void *ctx, float t), void *ctx, int mode);
