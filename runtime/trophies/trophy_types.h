// Trophy catalogue and state types (trophy_engine.c). Game-agnostic: nothing here knows the game that defines a set.
// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { TROPHY_BRONZE, TROPHY_SILVER, TROPHY_GOLD, TROPHY_PLATINUM, TROPHY_GRADES } TrophyGrade;

enum {
    TROPHY_FLAG_HIDDEN = 1u,     // the viewer shows "Hidden trophy" until it unlocks
    TROPHY_FLAG_PLATINUM = 2u,   // unlocks by itself once every trophy without it has (a TROPHY_PLATINUM grade implies it)
};

// One trophy. id: a stable slug, the key in the save file (never renamed: a renamed id starts over). target: 1 for a
// trophy unlocked at once, N for a progressive one (N races). icon_name: a backend's icon for it, NULL for its grade's.
typedef struct {
    const char *id;
    TrophyGrade grade;
    const char *title, *description;
    uint32_t target;
    uint32_t flags;
    const char *icon_name;
} TrophyDef;

// A game's whole catalogue. game_id: what the save file is stamped with (a file of another game is not read).
typedef struct {
    const char *game_id, *game_title;
    const TrophyDef *defs;
    int count;
} TrophySet;

typedef struct {
    int unlocked;
    uint32_t progress;      // 0..target (target once unlocked)
    int64_t unlocked_utc;   // seconds since 1970 (UTC); 0 while locked, or unlocked less than a worker tick ago
} TrophyState;

typedef struct {
    int total, unlocked;
    int by_grade[TROPHY_GRADES], unlocked_by_grade[TROPHY_GRADES];
    int percent;            // 0..100, of the trophies (each counts once, whatever its grade)
} TrophySummary;

// Delivers an unlock (a pop-up, a toast): on the engine's worker thread, one at a time, the spacing apart that
// trophy_engine_configure sets. 0 when shown; anything else is logged, never retried.
typedef int (*TrophyNotifyFn)(void *ctx, const TrophySet *set, const TrophyDef *def, const TrophyState *state);

#ifdef __cplusplus
}
#endif
