// Host test of Mario Kart World's trophy triggers (runtime/core/boot/mkw_trophies.c) on the real trophy engine:
// test_trophies.py builds it with stub cfg.h, host.h, menu.h and platform/platform.h (a clock the test moves) and runs
// one scenario per process, as the adapter's state lives for the whole session. argv[1]: an empty profile folder;
// argv[2]: the scenario. The event orders are the game's, from race_scene.c's nodes and fs_host.c's opened files, the
// Knockout Tour one as logged in T-049 (09/12/2026, 1.9.0): rally opening, legs with no finish between them, the finish,
// the rally's emblem movie, then the title's world scene (free roam's nodes and ReturnToTitleMenu a frame later).
// Prints "ok" or FAILED lines.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mkw_trophies.h"
#include "trophy_engine.h"

// ---- the stubs (declared in the test's own cfg.h, host.h, menu.h and platform/platform.h)
#include "cfg.h"
#include "host.h"
#include "menu.h"
#include "platform/platform.h"

static const char *trophies_value = "1";
static RtConfig config;
static uint64_t now_ns = 1000000000ull;

const char *cfg_value(const char *name) { return !strcmp(name, "MKW_TROPHIES") ? trophies_value : ""; }
const char *cfg_get(const char *name) {
    (void)name;
    return NULL;
}
void rt_log(const char *fmt, ...) { (void)fmt; }
const RtConfig *rt_config(void) { return &config; }
int ov_split_players(void) { return 1; }
void menu_notice(const char *text, int seconds) { (void)text, (void)seconds; }
uint64_t plat_now_ns(void) { return __atomic_load_n(&now_ns, __ATOMIC_RELAXED); }
void plat_sleep_ms(uint32_t ms) { (void)ms; }

typedef struct {
    PlatThreadFn fn;
    void *arg;
} Start;
static void *thread_main(void *p) {
    Start s = *(Start *)p;
    free(p);
    s.fn(s.arg);
    return NULL;
}
int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    (void)name, (void)stack;
    Start *s = malloc(sizeof *s);
    if (!s) return 0;
    *s = (Start){fn, arg};
    pthread_t t;
    if (pthread_create(&t, NULL, thread_main, s)) return free(s), 0;
    pthread_detach(t);
    return 1;
}

// ---- checks

static int failures;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAILED %s:%d: ", __FILE__, __LINE__);                                                             \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

static TrophyState state(const char *id) {
    TrophyState s = {0};
    const TrophyDef *d;
    for (int i = 0; trophy_get_state(i, &d, &s); i++)
        if (!strcmp(d->id, id)) return s;
    printf("FAILED: no trophy %s\n", id);
    failures++;
    return (TrophyState){0};
}
#define UNLOCKED(id) CHECK(state(id).unlocked, "%s should be unlocked", id)
#define LOCKED(id) CHECK(!state(id).unlocked, "%s unlocked with no reason", id)
#define PROGRESS(id, n) CHECK(state(id).progress == (n), "%s progress %u, not %u", id, state(id).progress, (unsigned)(n))

static void wait_s(double s) { __atomic_add_fetch(&now_ns, (uint64_t)(s * 1e9), __ATOMIC_RELAXED); }
static void opened(const char *movie_or_path) { mkw_trophies_file_opened(movie_or_path); }

// a race: countdown to the finish under the standings, then ChatUIReady leaves it
static void race(void) {
    mkw_trophies_race_start(0);
    wait_s(90);
    opened("content:/Course/streamed.bfres");
    mkw_trophies_race_finish();
    mkw_trophies_scene_left();
}

// after a rally or a cup: the world scene under the title menu (ReadyFreeRun, ChatUIReady), ReturnToTitleMenu a
// frame later
static void title_scene(void) {
    mkw_trophies_free_roam();
    wait_s(0.017);
    mkw_trophies_scene_left();
    wait_s(30);   // the title menu
    opened("content:/Layout/TitleMenu.bflyt");
}

// a Knockout Tour rally: its opening, six legs with no finish between them, the finish, the rally's emblem movie
static void ko_rally(void) {
    opened("content:/Movie/SV01_OP.webm");
    mkw_trophies_race_start(0);
    for (int leg = 0; leg < 6; leg++) wait_s(100), opened("content:/Course/streamed.bfres");
    mkw_trophies_race_finish();
    mkw_trophies_scene_left();
    opened("content:/Movie/EdEmblem_SV01_00.webm");
    title_scene();
}

// a Grand Prix: the cup menu, its opening, four races, its emblem movie
static void gp_cup(int menu) {
    if (menu) opened("content:/Layout/MenuCupSelect_00.bflyt");
    opened("content:/Movie/KinokoOp.webm");
    for (int r = 0; r < 4; r++) race();
    opened("content:/Movie/EdEmblem_Kinoko_00.webm");
    title_scene();
}

static void scenario(const char *name) {
    if (!strcmp(name, "ko")) {   // T-049: Green Light and Knockout Survivor only
        ko_rally();
        UNLOCKED("first_race"); UNLOCKED("ko_rally");
        LOCKED("gp_cup"); LOCKED("free_roam");
        PROGRESS("races_10", 1); PROGRESS("ko_rallies_5", 1); PROGRESS("gp_cups_5", 0); PROGRESS("world_tourer", 1);
    } else if (!strcmp(name, "ko_twice")) {   // a second rally: counters move, still no cup or free roam
        ko_rally(), ko_rally();
        LOCKED("gp_cup"); LOCKED("free_roam");
        PROGRESS("ko_rallies_5", 2); PROGRESS("races_10", 2);
    } else if (!strcmp(name, "gp")) {   // a cup: Grand Prix Rookie, no Knockout Survivor or Open Road
        gp_cup(1);
        UNLOCKED("first_race"); UNLOCKED("gp_cup");
        LOCKED("ko_rally"); LOCKED("free_roam");
        PROGRESS("races_10", 4); PROGRESS("gp_cups_5", 1); PROGRESS("ko_rallies_5", 0);
    } else if (!strcmp(name, "ko_then_gp")) {   // a cup after a rally, with or without the cup menu between them
        ko_rally(), gp_cup(0);
        UNLOCKED("gp_cup"); PROGRESS("gp_cups_5", 1); PROGRESS("ko_rallies_5", 1);
        gp_cup(1);
        PROGRESS("gp_cups_5", 2); PROGRESS("ko_rallies_5", 1);
        LOCKED("free_roam");
    } else if (!strcmp(name, "gp_then_ko")) {   // a rally after a cup: its emblem is still the rally's
        gp_cup(1), ko_rally();
        PROGRESS("gp_cups_5", 1); PROGRESS("ko_rallies_5", 1);
    } else if (!strcmp(name, "rally_emblem_by_name")) {   // the mode reset by a menu: the name still says rally
        opened("content:/Movie/SV02_OP.webm");
        opened("content:/Layout/MenuCupSelect_00.bflyt");
        opened("content:/Movie/EdEmblem_SV02_00.webm");
        LOCKED("gp_cup"); PROGRESS("gp_cups_5", 0);
        opened("content:/Movie/EdEmblem_SV0_00.webm");   // another name (a prefix of it): a cup's
        UNLOCKED("gp_cup");
    } else if (!strcmp(name, "free_roam")) {   // the player's free roam: Open Road while still in it
        mkw_trophies_free_roam();
        wait_s(5), opened("content:/Map/streamed.bfres");
        LOCKED("free_roam");
        wait_s(6), opened("content:/Map/streamed.bfres");
        UNLOCKED("free_roam"); LOCKED("first_race");
        mkw_trophies_scene_left();
        PROGRESS("races_10", 0);
    } else if (!strcmp(name, "free_roam_left")) {   // lasted, then left before any file opened: counted as it ends
        mkw_trophies_free_roam();
        wait_s(12);
        mkw_trophies_scene_left();
        UNLOCKED("free_roam");
    } else if (!strcmp(name, "free_roam_short")) {   // left within the time: never counted, not even later
        mkw_trophies_free_roam();
        wait_s(2);
        mkw_trophies_scene_left();
        wait_s(60), opened("content:/Map/streamed.bfres");
        mkw_trophies_scene_left();
        LOCKED("free_roam");
        mkw_trophies_free_roam();   // then the real one
        wait_s(10), opened("content:/Map/streamed.bfres");
        UNLOCKED("free_roam");
    } else if (!strcmp(name, "off")) {   // MKW_TROPHIES=0: nothing starts and every hook returns
        ko_rally(), gp_cup(1);
        mkw_trophies_free_roam(), wait_s(20), mkw_trophies_scene_left();
    } else {
        printf("FAILED: no scenario %s\n", name);
        failures++;
    }
}

int main(int argc, char **argv) {
    if (argc < 3) return fprintf(stderr, "usage: %s <profile folder> <scenario>\n", argv[0]), 2;
    config.profile = argv[1];
    int off = !strcmp(argv[2], "off");
    if (off) trophies_value = "0";
    mkw_trophies_start();
    TrophySummary s;
    if (!off) {
        trophy_get_summary(&s);
        CHECK(s.unlocked == 0 && s.total == 18, "a fresh profile: %d of %d unlocked", s.unlocked, s.total);
    }
    scenario(argv[2]);
    mkw_trophies_shutdown();
    if (off) {   // no trophies.json written in the profile
        char path[1200];
        snprintf(path, sizeof path, "%s/trophies.json", argv[1]);
        FILE *j = fopen(path, "r");
        CHECK(!j, "MKW_TROPHIES=0 wrote %s", path);
        if (j) fclose(j);
    }
    if (failures) return 1;
    printf("ok\n");
    return 0;
}
