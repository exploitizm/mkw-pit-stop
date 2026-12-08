// Trophy engine (trophy_engine.h): the state of each trophy in atomics, changed from any thread without a lock, and
// one worker thread that does everything slow.
//
// Callers (a game's event hooks, possibly on its critical threads) only compare and swap atomics: an unlock claims
// the trophy with one exchange, so a second call or a racing thread does nothing, and takes the next number of the
// unlock order; progress is a compare-and-swap loop clamped to the target. Nothing is queued, so nothing can
// overflow: each trophy unlocks once, and the worker delivers unlocks in the order of their numbers. The worker
// (every tick_ms) stamps the time of new unlocks, delivers at most one notification per spacing_ms, and writes the
// file when something changed: at once after an unlock, after save_debounce_ms of quiet for progress alone (a race
// counter bumped many times a minute writes once).
//
// The auto-Platinum: a counter of the trophies without the Platinum flag still locked; the unlock that takes it to 0
// unlocks every Platinum one, after itself in the order (so its notification comes last).
// SPDX-License-Identifier: MIT
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE)
#define _POSIX_C_SOURCE 200809L   // clock_gettime, nanosleep, fileno and fsync under a plain -std=c11
#endif
#include "trophy_engine.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "trophy_store.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

static struct {
    const TrophySet *set;
    char path[1024];          // "" when nothing is saved
    TrophyNotifyFn notify;
    void *notify_ctx;
    TrophyOptions opt;
    TrophyHost host;
    _Atomic int live;         // init done and not shut down: the calls act
    _Atomic int stop, exited, worker;
    _Atomic uint8_t unlocked[TROPHY_MAX];
    _Atomic uint32_t progress[TROPHY_MAX];
    _Atomic int64_t utc[TROPHY_MAX];
    _Atomic uint32_t order[TROPHY_MAX];   // 1.. in unlock order this session, 0: locked, or unlocked in an earlier one
    _Atomic uint32_t seq;                  // the last order number given
    _Atomic uint32_t changes;              // bumped by every change of state
    _Atomic uint32_t unlocks;              // bumped by every unlock (an unlock is saved at once)
    _Atomic int locked_left;               // trophies without the Platinum flag still locked
    TrophyStoreEntry *kept;                // unknown ids of the file, written back (worker and init only)
    int n_kept;
} E;

static const TrophyOptions DEFAULTS = {4000, 0, 3000, 100};

static void logf_(const char *fmt, ...) {
    if (!E.host.log) return;
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    E.host.log(line);
}

static uint64_t now_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

static void sleep_ms(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0) {}
#endif
}

#ifdef _WIN32
typedef struct { void (*fn)(void *); void *arg; } Start;
static DWORD WINAPI win_start(LPVOID p) {
    Start s = *(Start *)p;
    free(p);
    s.fn(s.arg);
    return 0;
}
static int default_spawn(void (*fn)(void *), void *arg, const char *name) {
    (void)name;
    Start *s = malloc(sizeof *s);
    if (!s) return 0;
    s->fn = fn, s->arg = arg;
    HANDLE h = CreateThread(NULL, 0, win_start, s, 0, NULL);
    if (!h) return free(s), 0;
    CloseHandle(h);
    return 1;
}
#else
typedef struct { void (*fn)(void *); void *arg; } Start;
static void *posix_start(void *p) {
    Start s = *(Start *)p;
    free(p);
    s.fn(s.arg);
    return NULL;
}
static int default_spawn(void (*fn)(void *), void *arg, const char *name) {
    (void)name;
    Start *s = malloc(sizeof *s);
    if (!s) return 0;
    s->fn = fn, s->arg = arg;
    pthread_t t;
    if (pthread_create(&t, NULL, posix_start, s)) return free(s), 0;
    pthread_detach(t);
    return 1;
}
#endif

static int is_platinum(const TrophyDef *d) { return d->grade == TROPHY_PLATINUM || (d->flags & TROPHY_FLAG_PLATINUM); }

void trophy_engine_configure(const TrophyOptions *options) {
    if (atomic_load(&E.live)) return;
    E.opt = options ? *options : DEFAULTS;
    if (!E.opt.tick_ms) E.opt.tick_ms = DEFAULTS.tick_ms;
}

void trophy_engine_set_host(const TrophyHost *host) {
    if (atomic_load(&E.live)) return;
    E.host = host ? *host : (TrophyHost){0};
}

int trophy_engine_running(void) { return atomic_load_explicit(&E.live, memory_order_acquire); }

const TrophySet *trophy_get_set(void) { return trophy_engine_running() ? E.set : NULL; }

int trophy_find(const char *id) {
    const TrophySet *set = trophy_get_set();
    if (!set || !id) return -1;
    for (int i = 0; i < set->count; i++)
        if (!strcmp(set->defs[i].id, id)) return i;
    return -1;
}

static int valid(int i) { return trophy_engine_running() && i >= 0 && i < E.set->count; }

// ---- the calls (any thread, atomics only)

static void unlock(int i);

static void unlock_platinums(void) {
    for (int k = 0; k < E.set->count; k++)
        if (is_platinum(&E.set->defs[k])) unlock(k);
}

static void unlock(int i) {
    if (atomic_load_explicit(&E.unlocked[i], memory_order_relaxed)) return;   // the fast path: already unlocked
    if (atomic_exchange_explicit(&E.unlocked[i], 1, memory_order_acq_rel)) return;   // another caller won
    const TrophyDef *d = &E.set->defs[i];
    atomic_store_explicit(&E.progress[i], d->target, memory_order_relaxed);
    uint32_t n = atomic_fetch_add_explicit(&E.seq, 1, memory_order_relaxed) + 1;
    atomic_store_explicit(&E.order[i], n, memory_order_release);
    atomic_fetch_add_explicit(&E.unlocks, 1, memory_order_release);
    atomic_fetch_add_explicit(&E.changes, 1, memory_order_release);
    if (!is_platinum(d) && atomic_fetch_sub_explicit(&E.locked_left, 1, memory_order_acq_rel) == 1) unlock_platinums();
}

void trophy_unlock_index(int index) {
    if (valid(index)) unlock(index);
}

static void raise_to(int i, uint32_t value) {
    const TrophyDef *d = &E.set->defs[i];
    if (value > d->target) value = d->target;
    uint32_t old = atomic_load_explicit(&E.progress[i], memory_order_relaxed);
    while (old < value && !atomic_load_explicit(&E.unlocked[i], memory_order_relaxed)) {
        if (atomic_compare_exchange_weak_explicit(&E.progress[i], &old, value, memory_order_acq_rel,
                                                  memory_order_relaxed)) {
            atomic_fetch_add_explicit(&E.changes, 1, memory_order_release);
            break;
        }
    }
    if (value >= d->target) unlock(i);
}

void trophy_progress_index(int index, uint32_t delta) {
    if (!valid(index) || !delta || atomic_load_explicit(&E.unlocked[index], memory_order_relaxed)) return;
    const TrophyDef *d = &E.set->defs[index];
    uint32_t old = atomic_load_explicit(&E.progress[index], memory_order_relaxed), next;
    do {
        next = old >= d->target || delta >= d->target - old ? d->target : old + delta;
    } while (!atomic_compare_exchange_weak_explicit(&E.progress[index], &old, next, memory_order_acq_rel,
                                                    memory_order_relaxed));
    atomic_fetch_add_explicit(&E.changes, 1, memory_order_release);
    if (next >= d->target) unlock(index);
}

void trophy_set_progress_index(int index, uint32_t value) {
    if (valid(index) && !atomic_load_explicit(&E.unlocked[index], memory_order_relaxed)) raise_to(index, value);
}

void trophy_unlock(const char *id) { trophy_unlock_index(trophy_find(id)); }
void trophy_progress(const char *id, uint32_t delta) { trophy_progress_index(trophy_find(id), delta); }
void trophy_set_progress(const char *id, uint32_t value) { trophy_set_progress_index(trophy_find(id), value); }

// ---- queries

int trophy_get_state(int index, const TrophyDef **def, TrophyState *state) {
    if (!valid(index)) return 0;
    if (def) *def = &E.set->defs[index];
    if (state) {
        state->unlocked = atomic_load_explicit(&E.unlocked[index], memory_order_acquire);
        state->progress = atomic_load_explicit(&E.progress[index], memory_order_relaxed);
        state->unlocked_utc = state->unlocked ? atomic_load_explicit(&E.utc[index], memory_order_relaxed) : 0;
    }
    return 1;
}

void trophy_get_summary(TrophySummary *out) {
    memset(out, 0, sizeof *out);
    if (!trophy_engine_running()) return;
    for (int i = 0; i < E.set->count; i++) {
        TrophyGrade g = E.set->defs[i].grade;
        int on = atomic_load_explicit(&E.unlocked[i], memory_order_relaxed);
        out->total++, out->unlocked += on;
        if ((unsigned)g < TROPHY_GRADES) out->by_grade[g]++, out->unlocked_by_grade[g] += on;
    }
    out->percent = out->total ? out->unlocked * 100 / out->total : 0;
}

int trophy_engine_preserved(void) { return E.n_kept; }

// ---- the worker

static void save(void) {
    if (!E.path[0]) return;
    TrophyStoreState st[TROPHY_MAX];
    int n = E.set->count;
    for (int i = 0; i < n; i++) {
        st[i].id = E.set->defs[i].id;
        st[i].unlocked = atomic_load_explicit(&E.unlocked[i], memory_order_acquire);
        st[i].progress = atomic_load_explicit(&E.progress[i], memory_order_relaxed);
        st[i].unlocked_utc = st[i].unlocked ? atomic_load_explicit(&E.utc[i], memory_order_relaxed) : 0;
    }
    char why[256] = "";
    if (!trophy_store_save(E.path, E.set->game_id, st, n, E.kept, E.n_kept, why, sizeof why))
        logf_("trophies: cannot save %s: %s", E.path, why);
}

// Unlocks of this session get their time here, not in the caller (time() can be a system call)
static void stamp(void) {
    int64_t now = 0;
    for (int i = 0; i < E.set->count; i++) {
        if (!atomic_load_explicit(&E.unlocked[i], memory_order_acquire) ||
            atomic_load_explicit(&E.utc[i], memory_order_relaxed))
            continue;
        if (!now) now = (int64_t)time(NULL);
        atomic_store_explicit(&E.utc[i], now > 0 ? now : 1, memory_order_relaxed);
    }
}

// The trophy with order number n, or -1 while its unlock has taken the number but not stored it yet
static int by_order(uint32_t n) {
    for (int i = 0; i < E.set->count; i++)
        if (atomic_load_explicit(&E.order[i], memory_order_acquire) == n) return i;
    return -1;
}

static void worker(void *arg) {
    (void)arg;
    uint32_t delivered = 0, saved_changes = 0, saved_unlocks = 0;
    uint64_t next_notify = now_ms() + E.opt.first_delay_ms, changed_at = 0;
    while (!atomic_load_explicit(&E.stop, memory_order_acquire)) {
        sleep_ms(E.opt.tick_ms);
        stamp();
        uint64_t now = now_ms();
        if (delivered < atomic_load_explicit(&E.seq, memory_order_acquire) && now >= next_notify) {
            int i = by_order(delivered + 1);
            if (i >= 0) {
                delivered++;
                if (E.notify) {
                    TrophyState s;
                    trophy_get_state(i, NULL, &s);
                    int rc = E.notify(E.notify_ctx, E.set, &E.set->defs[i], &s);
                    logf_("trophies: unlocked %s (%s), notification %d", E.set->defs[i].id, E.set->defs[i].title, rc);
                }
                next_notify = now + E.opt.spacing_ms;
            }
        }
        uint32_t changes = atomic_load_explicit(&E.changes, memory_order_acquire);
        uint32_t unlocks = atomic_load_explicit(&E.unlocks, memory_order_acquire);
        if (changes != saved_changes) {
            if (!changed_at) changed_at = now;
            if (unlocks != saved_unlocks || now - changed_at >= E.opt.save_debounce_ms) {
                stamp();   // an unlock between the stamp above and here
                save();
                saved_changes = changes, saved_unlocks = unlocks, changed_at = 0;
            }
        }
    }
    stamp();
    if (atomic_load(&E.changes) != saved_changes) save();
    atomic_store_explicit(&E.exited, 1, memory_order_release);
}

// ---- init and shutdown

static int check_set(const TrophySet *set) {
    if (!set || !set->defs || set->count <= 0 || set->count > TROPHY_MAX) return 0;
    for (int i = 0; i < set->count; i++) {
        const TrophyDef *d = &set->defs[i];
        if (!d->id || !d->id[0] || strlen(d->id) >= TROPHY_STORE_ID_MAX || !d->title || !d->target) return 0;
        if ((unsigned)d->grade >= TROPHY_GRADES) return 0;
        for (int k = 0; k < i; k++)
            if (!strcmp(set->defs[k].id, d->id)) return 0;
    }
    return 1;
}

static void load(void) {
    TrophyStoreFile file;
    char why[256] = "";
    int r = trophy_store_load(E.path, E.set->game_id, &file, why, sizeof why);
    if (r < 0) {
        // kept beside it for a look, and a fresh file started: an unreadable save must not stop the game
        char bad[1100];
        snprintf(bad, sizeof bad, "%s.bad", E.path);
        remove(bad);
        int moved = rename(E.path, bad) == 0;
        logf_("trophies: %s unreadable (%s): %s, starting over", E.path, why, moved ? "kept as .bad" : "left");
        return;
    }
    if (r == 0) return;
    int known = 0;
    E.kept = calloc((size_t)file.count, sizeof *E.kept);
    for (int k = 0; k < file.count; k++) {
        TrophyStoreEntry *e = &file.entries[k];
        int i = -1;
        for (int j = 0; j < E.set->count; j++)
            if (!strcmp(E.set->defs[j].id, e->id)) i = j;
        if (i < 0) {   // a newer catalogue's: written back as it was
            int dup = 0;
            for (int j = 0; j < E.n_kept; j++) dup |= !strcmp(E.kept[j].id, e->id);
            if (E.kept && e->raw && !dup) E.kept[E.n_kept++] = *e, e->raw = NULL;
            continue;
        }
        known++;
        const TrophyDef *d = &E.set->defs[i];
        uint32_t p = e->progress > d->target ? d->target : e->progress;
        if (p > atomic_load(&E.progress[i])) atomic_store(&E.progress[i], p);
        if (e->unlocked && !atomic_load(&E.unlocked[i])) {
            atomic_store(&E.unlocked[i], 1);
            atomic_store(&E.progress[i], d->target);
            atomic_store(&E.utc[i], e->unlocked_utc > 0 ? e->unlocked_utc : 1);
        }
    }
    logf_("trophies: read %s: %d known, %d kept for another version (schema %d)", E.path, known, E.n_kept,
          file.schema);
    trophy_store_free(&file);
}

int trophy_engine_init(const TrophySet *set, const char *save_path, TrophyNotifyFn notify_fn, void *notify_ctx) {
    if (atomic_load(&E.live) || atomic_load(&E.worker)) return 0;
    if (!check_set(set)) {
        logf_("trophies: the trophy set is invalid (empty, over %d, a duplicate id or a target of 0)", TROPHY_MAX);
        return 0;
    }
    TrophyOptions opt = E.opt.tick_ms ? E.opt : DEFAULTS;
    TrophyHost host = E.host;
    memset(&E, 0, sizeof E);   // a second init after a shutdown starts clean (shutdown waited for the worker)
    E.opt = opt, E.host = host;
    E.set = set, E.notify = notify_fn, E.notify_ctx = notify_ctx;
    if (save_path && snprintf(E.path, sizeof E.path, "%s", save_path) >= (int)sizeof E.path) {
        logf_("trophies: save path too long");
        return 0;
    }
    if (E.path[0]) load();
    int left = 0;
    for (int i = 0; i < set->count; i++)
        if (!is_platinum(&set->defs[i]) && !atomic_load(&E.unlocked[i])) left++;
    atomic_store(&E.locked_left, left);
    atomic_store_explicit(&E.live, 1, memory_order_release);
    // progress the file holds at the target without the unlock (a target lowered in a newer catalogue): unlocked now
    for (int i = 0; i < set->count; i++)
        if (!atomic_load(&E.unlocked[i]) && atomic_load(&E.progress[i]) >= set->defs[i].target) unlock(i);
    // a file from before a trophy existed, or one saved between an unlock and its Platinum: catch the Platinum up
    int has_other = 0;
    for (int i = 0; i < set->count; i++) has_other |= !is_platinum(&set->defs[i]);
    if (!left && has_other) unlock_platinums();
    int (*spawn)(void (*)(void *), void *, const char *) = E.host.spawn ? E.host.spawn : default_spawn;
    atomic_store(&E.worker, 1);
    if (!spawn(worker, NULL, "trophies")) {
        atomic_store(&E.worker, 0);
        logf_("trophies: no worker thread: unlocks are saved at shutdown only, without notifications");
    }
    return 1;
}

void trophy_engine_shutdown(void) {
    if (!atomic_exchange(&E.live, 0)) return;
    if (atomic_load(&E.worker)) {
        atomic_store_explicit(&E.stop, 1, memory_order_release);
        // the worker sleeps tick_ms at most, then writes; a stuck disk is not worth hanging the exit for
        for (int waited = 0; !atomic_load_explicit(&E.exited, memory_order_acquire) && waited < 5000; waited += 5)
            sleep_ms(5);
        if (!atomic_load(&E.exited)) logf_("trophies: the worker did not stop within 5 s");
    } else {
        stamp();
        save();
    }
    if (atomic_load(&E.exited) || !atomic_load(&E.worker)) {
        for (int i = 0; i < E.n_kept; i++) free(E.kept[i].raw);
        free(E.kept);
        E.kept = NULL, E.n_kept = 0;
        atomic_store(&E.worker, 0);
    }
}
