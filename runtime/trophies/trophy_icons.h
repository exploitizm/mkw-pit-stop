// Grade badges as PNG files (trophy_icons.c): a cup on a disc of the grade's colour, drawn in code, for backends whose
// notifications take an icon file (ps5_trophy_notify.c). Game-agnostic, no asset shipped.
// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "trophy_types.h"

#ifdef __cplusplus
extern "C" {
#endif

const char *trophy_grade_name(TrophyGrade grade);   // "bronze", "silver", "gold", "platinum"; "trophy" otherwise
const char *trophy_grade_label(TrophyGrade grade);  // "Bronze", "Silver", "Gold", "Platinum"

// The badge, size x size RGBA, encoded as a PNG into a malloc'd buffer (stored deflate: no compressor needed).
uint8_t *trophy_icon_png(TrophyGrade grade, int size, size_t *len);
// Writes it to path unless the same bytes are there. 1 when the file is there afterwards.
int trophy_icon_write(const char *path, TrophyGrade grade, int size);

#ifdef __cplusplus
}
#endif
