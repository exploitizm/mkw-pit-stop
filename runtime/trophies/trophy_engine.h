// Trophy engine: a declarative catalogue (trophy_types.h), unlocks and progress from any thread, the auto-Platinum, a
// JSON save written atomically and a notification backend called on a worker thread. Game-agnostic C11 with no
// dependency beyond libc and pthreads (Win32 threads on Windows); README.md says how a port embeds it.
//
// Cost on the caller's thread: trophy_unlock*, trophy_progress* and trophy_set_progress* are atomics only (no lock,
// no allocation, no system call, no I/O). An unlocked trophy is one relaxed load. The worker thread stamps the unlock
// time, delivers notifications and writes the file.
// SPDX-License-Identifier: MIT
#pragma once

#include "trophy_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TROPHY_MAX 128   // trophies in a set

typedef struct {
    unsigned spacing_ms;        // between two notifications (default 4000: a system banner's time on screen)
    unsigned first_delay_ms;    // before the first one after init (default 0)
    unsigned save_debounce_ms;  // progress without an unlock waits this long for more before the file is written
                                // (default 3000); an unlock is written at the next worker tick
    unsigned tick_ms;           // the worker's period (default 100)
} TrophyOptions;

// Optional host services, before trophy_engine_init. spawn: start fn(arg) on a detached thread named name, nonzero
// when it runs (default: pthread_create / CreateThread); a port with its own thread rules (priority, affinity) passes
// its own. log: one line without its newline (default: none).
typedef struct {
    int (*spawn)(void (*fn)(void *), void *arg, const char *name);
    void (*log)(const char *line);
} TrophyHost;

void trophy_engine_configure(const TrophyOptions *options);   // NULL: defaults; before init
void trophy_engine_set_host(const TrophyHost *host);          // NULL: defaults; before init

// Loads save_path (NULL: nothing is read or written) and starts the worker. notify_fn may be NULL (unlocks are saved
// only). The set must stay valid until shutdown. 1 on success; 0 for a set it cannot take (empty, more than
// TROPHY_MAX, a duplicate id, a target of 0) or a second init.
int trophy_engine_init(const TrophySet *set, const char *save_path, TrophyNotifyFn notify_fn, void *notify_ctx);
// Writes what changed and stops the worker (notifications not yet shown are dropped; their unlocks are saved).
void trophy_engine_shutdown(void);
int trophy_engine_running(void);

// Unlock / progress by id (a linear search of the ids) or by index in set->defs (none). Unknown ids and indexes are
// ignored. Progress only goes up and stops at the target, which unlocks the trophy; set_progress keeps the larger of
// the stored and the given value. Calls before init or after shutdown do nothing.
void trophy_unlock(const char *id);
void trophy_progress(const char *id, uint32_t delta);
void trophy_set_progress(const char *id, uint32_t value);
void trophy_unlock_index(int index);
void trophy_progress_index(int index, uint32_t delta);
void trophy_set_progress_index(int index, uint32_t value);
int trophy_find(const char *id);   // its index, or -1

// For a viewer, from any thread (a snapshot of atomics, no lock).
const TrophySet *trophy_get_set(void);   // NULL before init
void trophy_get_summary(TrophySummary *out);
int trophy_get_state(int index, const TrophyDef **def, TrophyState *state);   // 1 for a valid index

// Unknown ids the save file held (a newer catalogue's): kept and written back, for tests and logs.
int trophy_engine_preserved(void);

#ifdef __cplusplus
}
#endif
