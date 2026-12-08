// The trophy save file (trophy_store.c), for trophy_engine.c: read into entries, written atomically. Internal.
// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "trophy_types.h"

#define TROPHY_STORE_ID_MAX 64      // bytes of an id, with its NUL
#define TROPHY_STORE_ENTRIES 512    // entries read from one file (known and unknown ids)
#define TROPHY_STORE_RAW_MAX 4096   // bytes of an unknown id's object kept to be written back

typedef struct {
    char id[TROPHY_STORE_ID_MAX];
    int unlocked;
    uint32_t progress;
    int64_t unlocked_utc;
    char *raw;   // the entry's JSON object as read (malloc'd), for an id the set does not have
} TrophyStoreEntry;

typedef struct {
    int schema;
    TrophyStoreEntry *entries;   // malloc'd
    int count;
} TrophyStoreFile;

// 1 read, 0 no file, -1 unreadable (not JSON, not this schema's shape, another game's: why says which). The caller
// frees with trophy_store_free on 1.
int trophy_store_load(const char *path, const char *game_id, TrophyStoreFile *out, char *why, size_t why_cap);
void trophy_store_free(TrophyStoreFile *file);

// One known trophy's state for the writer.
typedef struct { const char *id; int unlocked; uint32_t progress; int64_t unlocked_utc; } TrophyStoreState;

// Writes path.part, flushes it to the disk and renames it over path. kept: unknown entries to write back (raw set).
// 1 on success; why says what failed otherwise.
int trophy_store_save(const char *path, const char *game_id, const TrophyStoreState *states, int n,
                      const TrophyStoreEntry *kept, int n_kept, char *why, size_t why_cap);

// The text of a file for tests: what trophy_store_save would write (malloc'd, NUL-terminated).
char *trophy_store_format(const char *game_id, const TrophyStoreState *states, int n, const TrophyStoreEntry *kept,
                          int n_kept, size_t *len);
