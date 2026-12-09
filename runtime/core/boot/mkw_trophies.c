// Mario Kart World's trophies: the catalogue and its triggers, the only game-specific part of the trophy system
// (runtime/trophies is the engine, the PS5 banner and the badges; ui/menu/pit_trophies.cpp the viewer).
//
// Every trigger is an event the runtime already sees in every game version (1.0.0, 1.8.0, 1.9.0), with no address of
// the game's: race_scene.c's sequence nodes (a race's start, its finish under the standings, free roam's start), the
// files the game opens (fs_host.c: a cup's opening Movie/<Cup>Op.webm and ending Movie/EdEmblem_<Cup>_00.webm, a
// rally's opening Movie/<Rally>_OP.webm; presence.c and bench.c read the same names), the players on this machine
// (ov_split_players), Pit Stop opening and the mods enabled at start (MKW_MODS). A race that is quit never reaches
// ChatUIReady, so it does not count; a Knockout Tour rally is one race from its countdown to its finish (its legs run
// one into the next with no ChatUIReady between them: Green Light and the race counters move at the rally's end).
//
// Two look-alikes, both seen in a Knockout Tour bench on 1.9.0 (T-049, 09/12/2026), where Grand Prix Rookie and Open
// Road unlocked with no cup or free roam played:
// - a rally ends with an emblem movie too, named after the rally (EdEmblem_SV01_00 after SV01_OP), as a cup's after
//   the cup (EdEmblem_Kinoko_00 after KinokoOp): an emblem is a cup's only out of Knockout Tour and not the rally's;
// - after a rally (and a cup) the game builds the world scene under the title menu: ReadyFreeRun and ChatUIReady, as
//   free roam starts, then ReturnToTitleMenu a frame later. Free roam counts once it has lasted FREE_ROAM_NS with no
//   node taking it out of the world (checked at the next file the game opens, it streams the world, or as it ends).
//
// MKW_TROPHIES: 1 (the PS5's default) loads <profile>/trophies.json and shows each unlock (the system's banner on the
// PS5, the overlay's notice line elsewhere); 0: nothing starts, every hook returns at one load; probe (mkw.ini only):
// no file, four labelled toasts 2 s after start, 4 s apart, one per icon form through sceNotificationSend, then the
// kernel's debug toast for comparison (ps5_trophy_notify.h), each return code
// in the log, to see on a console which the system shows.
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "menu.h"
#include "mkw_trophies.h"
#include "platform/platform.h"
#include "trophy_engine.h"
#include "trophy_icons.h"
#ifdef MKW_PS5_NATIVE
#include "ps5_trophy_notify.h"
#define COMPANION_PORT 9032   // tools/ps5/trophy_companion.c
#define ICON_URL_DIR "/user/data/mkw_trophies"   // the same folder as the system UI names it (ps5_trophy_notify.h)
// the system UI cannot read /app0 (ps5_trophy_notify.c); /data/mkw_tmp's sibling
#define ICON_DIR "/data/mkw_trophies"
#endif

#define MARATHON_NS (2ull * 3600 * 1000000000ull)   // Marathon: a race finished 2 h after start
#define FREE_ROAM_NS (10ull * 1000000000ull)           // free roam this long is the player's (the title's: ~1 frame)
#define RALLY_MAX 32                                    // a rally's name ("SV01"), from its opening movie

enum {
    T_FIRST_RACE, T_GP_ROOKIE, T_KO_SURVIVOR, T_OPEN_ROAD, T_TIME_TRIAL, T_COUCH, T_FULL_HOUSE, T_PIT_CREW, T_MODS,
    T_RACES_10, T_RACES_25, T_RACES_50, T_RACES_100, T_GP_5, T_KO_5, T_WORLD_TOURER, T_MARATHON, T_PLATINUM, T_COUNT
};

static const TrophyDef DEFS[] = {
    [T_FIRST_RACE] = {"first_race", TROPHY_BRONZE, "Green Light", "Finish your first race.", 1, 0, NULL},
    [T_GP_ROOKIE] = {"gp_cup", TROPHY_BRONZE, "Grand Prix Rookie", "Finish a Grand Prix cup.", 1, 0, NULL},
    [T_KO_SURVIVOR] = {"ko_rally", TROPHY_BRONZE, "Knockout Survivor", "Finish a Knockout Tour rally.", 1, 0, NULL},
    [T_OPEN_ROAD] = {"free_roam", TROPHY_BRONZE, "Open Road", "Explore the world in Free Roam.", 1, 0, NULL},
    [T_TIME_TRIAL] = {"time_trial", TROPHY_BRONZE, "Against the Clock", "Start a Time Trial race.", 1, 0, NULL},
    [T_COUCH] = {"split_2p", TROPHY_BRONZE, "Couch Rival", "Finish a race with two or more players on one console.",
                 1, 0, NULL},
    [T_FULL_HOUSE] = {"split_4p", TROPHY_SILVER, "Full House", "Finish a race with four players on one console.", 1,
                      0, NULL},
    [T_PIT_CREW] = {"pit_stop", TROPHY_BRONZE, "Pit Crew", "Open the Pit Stop menu.", 1, 0, NULL},
    [T_MODS] = {"mod_race", TROPHY_BRONZE, "Custom Garage", "Finish a race with a mod enabled.", 1, 0, NULL},
    [T_RACES_10] = {"races_10", TROPHY_BRONZE, "Weekend Driver", "Finish 10 races.", 10, 0, NULL},
    [T_RACES_25] = {"races_25", TROPHY_SILVER, "Track Regular", "Finish 25 races.", 25, 0, NULL},
    [T_RACES_50] = {"races_50", TROPHY_SILVER, "Road Warrior", "Finish 50 races.", 50, 0, NULL},
    [T_RACES_100] = {"races_100", TROPHY_GOLD, "Century Club", "Finish 100 races.", 100, 0, NULL},
    [T_GP_5] = {"gp_cups_5", TROPHY_SILVER, "Grand Prix Circuit", "Finish 5 Grand Prix cups.", 5, 0, NULL},
    [T_KO_5] = {"ko_rallies_5", TROPHY_GOLD, "Knockout Veteran", "Finish 5 Knockout Tour rallies.", 5, 0, NULL},
    [T_WORLD_TOURER] = {"world_tourer", TROPHY_SILVER, "World Tourer",
                        "Finish a cup and a rally, explore Free Roam and race the clock.", 4, 0, NULL},
    [T_MARATHON] = {"marathon", TROPHY_BRONZE, "Marathon Session", "Finish a race two hours into a session.", 1,
                    TROPHY_FLAG_HIDDEN, NULL},
    [T_PLATINUM] = {"platinum", TROPHY_PLATINUM, "Mario Kart World Champion", "Earn every other trophy.", 1,
                    TROPHY_FLAG_PLATINUM, NULL},
};
_Static_assert(sizeof DEFS / sizeof *DEFS == T_COUNT, "one definition per trophy");

static const TrophySet SET = {"PPSA99193", "Mario Kart World: Pit Stop", DEFS, T_COUNT};

enum { MODE_NONE, MODE_GP, MODE_KO, MODE_TT };
static _Atomic int on;     // the engine runs: the hooks act
static _Atomic int mode;   // what the files say the player chose (MODE_*)
static int mods_on;        // MKW_MODS named a mod at start (read once: a restart setting)
static uint64_t start_ns;
static _Atomic uint64_t free_since;   // free roam began then (plat_now_ns, never 0); 0: not in free roam
// the last rally's name, written and read on the thread that opens the game's files (fs_host.c)
static char rally[RALLY_MAX];

// World Tourer: how many of the four ways to play have their trophy (progress only goes up, so a recount is safe)
static void tourer(void) {
    static const int ways[] = {T_GP_ROOKIE, T_KO_SURVIVOR, T_OPEN_ROAD, T_TIME_TRIAL};
    uint32_t n = 0;
    for (int i = 0; i < 4; i++) {
        TrophyState s;
        if (trophy_get_state(ways[i], NULL, &s) && s.unlocked) n++;
    }
    if (n) trophy_set_progress_index(T_WORLD_TOURER, n);
}

static void unlock_way(int t) {
    trophy_unlock_index(t);
    tourer();
}

static int active(void) { return atomic_load_explicit(&on, memory_order_relaxed); }

void mkw_trophies_race_start(int time_trial) {
    if (active() && time_trial) unlock_way(T_TIME_TRIAL);
}

void mkw_trophies_race_finish(void) {
    if (!active()) return;
    trophy_unlock_index(T_FIRST_RACE);
    for (int t = T_RACES_10; t <= T_RACES_100; t++) trophy_progress_index(t, 1);
    int players = ov_split_players();
    if (players >= 2) trophy_unlock_index(T_COUCH);
    if (players >= 4) trophy_unlock_index(T_FULL_HOUSE);
    if (mods_on) trophy_unlock_index(T_MODS);
    if (atomic_load_explicit(&mode, memory_order_relaxed) == MODE_KO) {
        unlock_way(T_KO_SURVIVOR);
        trophy_progress_index(T_KO_5, 1);
    }
    if (plat_now_ns() - start_ns >= MARATHON_NS) trophy_unlock_index(T_MARATHON);
}

void mkw_trophies_free_roam(void) {
    if (!active()) return;
    uint64_t now = plat_now_ns();
    atomic_store_explicit(&free_since, now ? now : 1, memory_order_relaxed);
}

// Open Road once free roam has lasted FREE_ROAM_NS; leaving: free roam is over, whether it counted or not
static void free_roam_check(int leaving) {
    uint64_t since = atomic_load_explicit(&free_since, memory_order_relaxed);
    if (!since) return;
    int long_enough = plat_now_ns() - since >= FREE_ROAM_NS;
    if (!long_enough && !leaving) return;
    if (!atomic_compare_exchange_strong_explicit(&free_since, &since, 0, memory_order_relaxed, memory_order_relaxed))
        return;   // another thread checked it first
    if (long_enough) unlock_way(T_OPEN_ROAD);
}

void mkw_trophies_scene_left(void) {
    if (active()) free_roam_check(1);
}

void mkw_trophies_pit_stop(void) {
    if (active()) trophy_unlock_index(T_PIT_CREW);
}

static int ends_with(const char *s, size_t n, const char *tail) {
    size_t t = strlen(tail);
    return n >= t && !memcmp(s + n - t, tail, t);
}

// Called for every file the game opens: one load when off; the names compared only under Movie/, Layout/ and AI/
void mkw_trophies_file_opened(const char *path) {
    if (!active()) return;
    free_roam_check(0);   // free roam's time (one load when not in it)
    const char *dir = strstr(path, ":/");   // "content:/Movie/..." -> "Movie/..."
    dir = dir ? dir + 2 : path;
    while (*dir == '/') dir++;
    if (!strncmp(dir, "Layout/MenuCupSelect_", 21)) {   // the menus again: the next choice says the mode
        atomic_store_explicit(&mode, MODE_NONE, memory_order_relaxed);
    } else if (!strncmp(dir, "AI/RaceTimeAttack", 17)) {
        atomic_store_explicit(&mode, MODE_TT, memory_order_relaxed);
    } else if (!strncmp(dir, "Movie/", 6)) {
        const char *name = dir + 6;
        size_t n = strlen(name);
        if (ends_with(name, n, "_OP.webm")) {   // a rally's opening ("<Rally>_OP"); a cup's is "<Cup>Op"
            atomic_store_explicit(&mode, MODE_KO, memory_order_relaxed);
            snprintf(rally, sizeof rally, "%.*s", (int)(n - 8), name);
        } else if (!strncmp(name, "EdEmblem_", 9)) {   // "EdEmblem_<Cup or Rally>_00": a cup's or a rally's end
            const char *who = name + 9;
            size_t len = strcspn(who, "_.");
            int rally_end = atomic_load_explicit(&mode, memory_order_relaxed) == MODE_KO ||
                            (rally[0] && strlen(rally) == len && !memcmp(who, rally, len));
            if (!rally_end) {   // Knockout Survivor counts at the rally's finish (mkw_trophies_race_finish)
                unlock_way(T_GP_ROOKIE);
                trophy_progress_index(T_GP_5, 1);
            }
        } else if (ends_with(name, n, "Op.webm")) {
            atomic_store_explicit(&mode, MODE_GP, memory_order_relaxed);
        }
    }
}

// ---- notifications

// The overlay's notice line: the desktop's, and the PS5's when the system refuses a banner
static int notice(void *ctx, const TrophySet *set, const TrophyDef *def, const TrophyState *state) {
    (void)ctx, (void)set, (void)state;
    char text[256];
    snprintf(text, sizeof text, "Trophy unlocked: [%s] %s", trophy_grade_label(def->grade), def->title);
    menu_notice(text, 6);
    return 0;
}

static void log_line(const char *line) { rt_log("%s", line); }

static int spawn(void (*fn)(void *), void *arg, const char *name) { return plat_thread_spawn(fn, arg, name, 0); }

// MKW_TROPHIES=probe: one banner per icon form, labelled, with its return code in the log
static void probe(void *arg) {
    (void)arg;
    plat_sleep_ms(2000);
#ifdef MKW_PS5_NATIVE
    if (!ps5_trophy_badges()) rt_log("trophies: cannot write the badges in %s", ICON_DIR);
    char ping[64] = "";
    int companion = ps5_trophy_companion_ping(ping, sizeof ping);
    rt_log("trophies: probe: trophy companion on 127.0.0.1:%d: %s", COMPANION_PORT,
           companion ? ping : "none (send tools/ps5/trophy_companion.py): its probes are skipped");
    // the companion's sceNotificationSend, one look and icon form each (ps5_trophy_notify.c)
    for (int i = 0; companion && i < PS5_TROPHY_PROBES; i++) {
        char form[64];
        int rc = ps5_trophy_probe(i, form, sizeof form);
        rt_log("trophies: probe %d/%d (companion's sceNotificationSend, %s): rc %d (0x%08x)", i + 1, PS5_TROPHY_PROBES,
               form, rc, (unsigned)rc);
        plat_sleep_ms(4000);
    }
    char text[] = "[Bronze Trophy] Trophy probe: kernel debug toast\nThe fallback when the system refuses the others";
    rt_log("trophies: probe kernel request: rc 0x%08x", (unsigned)ps5_trophy_notify_send(text, ""));
#else
    static const TrophyDef samples[] = {
        {"probe_bronze", TROPHY_BRONZE, "Trophy probe 1/2", "", 1, 0, NULL},
        {"probe_silver", TROPHY_SILVER, "Trophy probe 2/2", "", 1, 0, NULL},
    };
    for (int i = 0; i < 2; i++) {
        notice(NULL, NULL, &samples[i], NULL);
        rt_log("trophies: probe %d/2 shown in the overlay", i + 1);
        plat_sleep_ms(4000);
    }
#endif
}

void mkw_trophies_start(void) {
    const char *v = cfg_value("MKW_TROPHIES");
    int is_probe = !strcmp(v, "probe");
    if (!is_probe && strcmp(v, "1")) {
        if (strcmp(v, "0")) rt_log("trophies: MKW_TROPHIES=%s is not 0, 1 or probe: off", v);
        return;
    }
    TrophyNotifyFn notify = notice;
#ifdef MKW_PS5_NATIVE
    // The system's toast through the trophy companion payload when it runs (a title gets no libSceNotification of its
    // own: console run T-045, 08/12/2026), else the kernel's debug toast; the overlay's notice line if that is refused
    Ps5TrophyNotifyConfig pc = {ICON_DIR, PS5_TROPHY_ICON_PATH, notice, NULL, PS5_TROPHY_TOAST_RICH, NULL, log_line,
                                COMPANION_PORT, ICON_URL_DIR, PS5_TROPHY_LOOK_TROPHY};
    ps5_trophy_notify_setup(&pc);   // the badges are drawn before the first banner, on the worker
    notify = ps5_trophy_notify;
#endif
    if (is_probe) {
        if (!plat_thread_spawn(probe, NULL, "trophy probe", 0)) rt_log("trophies: no probe thread");
        return;
    }
    const char *mods = cfg_get("MKW_MODS");
    mods_on = mods && strspn(mods, " ,") < strlen(mods);
    start_ns = plat_now_ns();
    char path[1200];
    snprintf(path, sizeof path, "%s/trophies.json", rt_config()->profile);
    TrophyHost host = {spawn, log_line};
    trophy_engine_set_host(&host);
    trophy_engine_configure(NULL);
    if (!trophy_engine_init(&SET, path, notify, NULL)) return;
    atomic_store(&on, 1);
    tourer();   // a file from before World Tourer existed
    TrophySummary s;
    trophy_get_summary(&s);
    rt_log("trophies: %d of %d unlocked (%d %%), saved in %s", s.unlocked, s.total, s.percent, path);
}

void mkw_trophies_shutdown(void) {
    if (!atomic_exchange(&on, 0)) return;
    trophy_engine_shutdown();
}
