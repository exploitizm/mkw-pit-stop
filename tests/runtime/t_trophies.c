// Host test of runtime/trophies (test_trophies.py builds it with the engine's own files and nothing of the game, under
// ASan+UBSan and under TSan, and mutated copies as negative controls). argv[1]: an empty folder for the save files.
// Checks: an instant unlock notifies once and a second unlock (or a racing one) never again; progress adds, clamps at
// the target and unlocks there, set_progress never lowers; the auto-Platinum unlocks after the last other trophy and
// is notified last; the save round-trips (unlocks, times, progress); a newer file's unknown ids and keys are kept and
// written back; a corrupt, truncated or another game's file is moved to .bad and the engine starts clean; progress
// alone is written only after the debounce; notifications keep their spacing; 8 threads unlocking and counting at
// once give one notification per trophy; the PS5 request (stubbed libkernel call): 3120 bytes, the text, the icon URI
// forms, the fallback on a refusal; the badges are PNG files. Prints "ok" or FAILED lines.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ps5_trophy_notify.h"
#include "trophy_engine.h"
#include "trophy_icons.h"

static int failures;
#define CHECK(c, ...)                                                                                                  \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAILED %s:%d: ", __FILE__, __LINE__);                                                              \
            printf(__VA_ARGS__);                                                                                       \
            printf("\n");                                                                                              \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

static const char *dir;

// ---- the stubbed libkernel call (ps5_trophy_notify.c)
static pthread_mutex_t kernel_lock = PTHREAD_MUTEX_INITIALIZER;   // the engine's worker calls it too
static Ps5NotificationRequest last_req;
static size_t last_size;
static _Atomic int kernel_calls, kernel_rc;
int sceKernelSendNotificationRequest(int device, Ps5NotificationRequest *request, size_t size, int blocking) {
    (void)device, (void)blocking;
    pthread_mutex_lock(&kernel_lock);
    last_req = *request, last_size = size;
    pthread_mutex_unlock(&kernel_lock);
    kernel_calls++;
    return kernel_rc;
}

// ---- notifications seen
static pthread_mutex_t seen_lock = PTHREAD_MUTEX_INITIALIZER;
static char seen[256][64];
static uint64_t seen_ms[256];
static int n_seen;

static uint64_t ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void wait_ms(unsigned n) {
    struct timespec ts = {n / 1000, (long)(n % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static int record(void *ctx, const TrophySet *set, const TrophyDef *def, const TrophyState *state) {
    (void)ctx, (void)set;
    pthread_mutex_lock(&seen_lock);
    if (n_seen < 256) {
        snprintf(seen[n_seen], sizeof seen[n_seen], "%s", def->id);
        seen_ms[n_seen++] = ms();
    }
    pthread_mutex_unlock(&seen_lock);
    CHECK(state->unlocked, "%s notified while locked", def->id);
    return 0;
}

static int count_seen(const char *id) {
    int n = 0;
    pthread_mutex_lock(&seen_lock);
    for (int i = 0; i < n_seen; i++) n += !strcmp(seen[i], id);
    pthread_mutex_unlock(&seen_lock);
    return n;
}

static int seen_total(void) {
    pthread_mutex_lock(&seen_lock);
    int n = n_seen;
    pthread_mutex_unlock(&seen_lock);
    return n;
}

static void reset_seen(void) {
    pthread_mutex_lock(&seen_lock);
    n_seen = 0;
    pthread_mutex_unlock(&seen_lock);
}

// waits up to 3 s for n notifications in all
static void settle(int n) {
    for (int i = 0; i < 600 && seen_total() < n; i++) wait_ms(5);
    wait_ms(30);
}

static void quiet_log(const char *line) { (void)line; }
static const TrophyHost HOST = {NULL, quiet_log};

static const TrophyDef DEFS[] = {
    {"first", TROPHY_BRONZE, "First", "Do it once.", 1, 0, NULL},
    {"ten", TROPHY_SILVER, "Ten", "Do it ten times.", 10, 0, NULL},
    {"secret", TROPHY_GOLD, "Secret", "Find it.", 1, TROPHY_FLAG_HIDDEN, NULL},
    {"plat", TROPHY_PLATINUM, "All", "Everything.", 1, TROPHY_FLAG_PLATINUM, NULL},
};
static const TrophySet SET = {"TEST00001", "Test Game", DEFS, 4};

static void start(const char *file, unsigned spacing, unsigned debounce) {
    TrophyOptions o = {spacing, 0, debounce, 5};
    trophy_engine_configure(&o);
    trophy_engine_set_host(&HOST);
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, file);
    reset_seen();
    CHECK(trophy_engine_init(&SET, file ? path : NULL, record, NULL), "init %s", file ? file : "(no file)");
}

static int exists(const char *file) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, file);
    struct stat st;
    return stat(path, &st) == 0;
}

static char *slurp(const char *file) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, file);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    static char buf[65536];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    return buf;
}

static void spit(const char *file, const char *text) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, file);
    FILE *f = fopen(path, "wb");
    fputs(text, f);
    fclose(f);
}

static TrophyState state(const char *id) {
    TrophyState s = {0, 0, 0};
    CHECK(trophy_get_state(trophy_find(id), NULL, &s), "state of %s", id);
    return s;
}

static void test_unlock(void) {
    start(NULL, 0, 1000);
    trophy_unlock("first");
    trophy_unlock("first");
    trophy_unlock_index(0);
    trophy_unlock("nope");      // unknown: ignored
    trophy_unlock_index(99);    // out of range: ignored
    settle(1);
    CHECK(count_seen("first") == 1, "first notified %d times", count_seen("first"));
    CHECK(state("first").unlocked && state("first").progress == 1, "first unlocked, progress 1");
    CHECK(state("first").unlocked_utc > 1000000000, "first has its time (%lld)", (long long)state("first").unlocked_utc);
    TrophySummary s;
    trophy_get_summary(&s);
    CHECK(s.total == 4 && s.unlocked == 1 && s.percent == 25 && s.by_grade[TROPHY_SILVER] == 1 &&
              s.unlocked_by_grade[TROPHY_BRONZE] == 1, "summary %d/%d %d%%", s.unlocked, s.total, s.percent);
    trophy_engine_shutdown();
    trophy_unlock("ten");   // after shutdown: nothing
    CHECK(!trophy_engine_running() && trophy_get_set() == NULL, "stopped");
    CHECK(seen_total() == 1, "%d notifications in all", seen_total());
}

static void test_progress(void) {
    start(NULL, 0, 1000);
    trophy_progress("ten", 3);
    trophy_progress("ten", 3);
    trophy_progress("ten", 3);
    CHECK(state("ten").progress == 9 && !state("ten").unlocked, "9 of 10 (%u)", state("ten").progress);
    trophy_set_progress("ten", 4);   // never lowers
    CHECK(state("ten").progress == 9, "set_progress lowered it to %u", state("ten").progress);
    trophy_progress("ten", UINT32_MAX);   // clamps: 9 + 2^32 - 1 must not wrap below the target
    CHECK(state("ten").progress == 10 && state("ten").unlocked, "clamped at 10 and unlocked (%u)", state("ten").progress);
    trophy_progress("ten", UINT32_MAX);
    CHECK(state("ten").progress == 10, "stays at 10 (%u)", state("ten").progress);
    trophy_set_progress("first", 7);   // a target of 1: unlocks
    settle(2);
    CHECK(count_seen("ten") == 1 && count_seen("first") == 1, "ten %d, first %d", count_seen("ten"),
          count_seen("first"));
    trophy_engine_shutdown();
}

static void test_platinum(void) {
    start(NULL, 0, 1000);
    trophy_unlock("first");
    trophy_unlock("secret");
    CHECK(!state("plat").unlocked, "platinum before the last");
    trophy_unlock("plat");   // a Platinum asked for directly still unlocks (a game may); reset by a new engine below
    trophy_engine_shutdown();

    start(NULL, 0, 1000);
    trophy_unlock("first");
    trophy_unlock("secret");
    trophy_progress("ten", 10);
    settle(4);
    CHECK(state("plat").unlocked, "platinum after every other");
    CHECK(seen_total() == 4 && !strcmp(seen[3], "plat"), "platinum notified last (%d, last %s)", seen_total(),
          n_seen ? seen[n_seen - 1] : "-");
    trophy_engine_shutdown();
}

static void test_persist(void) {
    start("persist.json", 0, 0);
    trophy_unlock("secret");
    trophy_progress("ten", 4);
    settle(1);
    trophy_engine_shutdown();
    CHECK(exists("persist.json") && !exists("persist.json.part"), "saved, no .part left");
    int64_t t = 0;
    start("persist.json", 0, 0);
    CHECK(state("secret").unlocked && (t = state("secret").unlocked_utc) > 1000000000, "secret read back");
    CHECK(state("ten").progress == 4 && !state("ten").unlocked, "progress read back (%u)", state("ten").progress);
    CHECK(!state("first").unlocked, "first still locked");
    trophy_progress("ten", 1);
    settle(0);
    CHECK(seen_total() == 0, "no notification for what the file had");
    trophy_engine_shutdown();
    start("persist.json", 0, 0);
    CHECK(state("ten").progress == 5 && state("secret").unlocked_utc == t, "second round (%u)", state("ten").progress);
    trophy_engine_shutdown();
}

static void test_forward(void) {
    spit("newer.json", "{\"schema\": 7, \"game_id\": \"TEST00001\", \"future_top\": [1, {\"a\": null}],\n"
                       " \"trophies\": {\"first\": {\"unlocked\": true, \"progress\": 1, \"unlocked_utc\": 1765000000,"
                       " \"rarity\": 2.5e1},\n \"from_v2\": {\"unlocked\": true, \"progress\": 3, \"x\": \"q\\\"\\u00e9\"},"
                       " \"ten\": {\"progress\": 99}}}\n");
    start("newer.json", 0, 0);
    CHECK(state("first").unlocked && state("first").unlocked_utc == 1765000000, "known id read (%lld)",
          (long long)state("first").unlocked_utc);
    CHECK(state("ten").progress == 10 || state("ten").unlocked, "progress over the target clamps");
    CHECK(trophy_engine_preserved() == 1, "unknown id kept (%d)", trophy_engine_preserved());
    trophy_unlock("secret");
    settle(2);
    trophy_engine_shutdown();
    char *text = slurp("newer.json");
    CHECK(text && strstr(text, "\"from_v2\": {\"unlocked\": true, \"progress\": 3, \"x\": \"q\\\"\\u00e9\"}"),
          "unknown entry written back as it was:\n%s", text ? text : "(none)");
    CHECK(text && strstr(text, "\"schema\": 1"), "written as schema 1");
    start("newer.json", 0, 0);   // and read again
    CHECK(trophy_engine_preserved() == 1 && state("secret").unlocked, "second read keeps it");
    trophy_engine_shutdown();
}

static void test_corrupt(void) {
    static const char *const bad[] = {
        "{\"schema\": 1, \"game_id\": \"TEST00001\", \"trophies\": {\"first\": {\"unlocked\": tru",   // truncated
        "garbage \x01\xff",
        "{\"schema\": 1, \"game_id\": \"OTHER\", \"trophies\": {\"first\": {\"unlocked\": true}}}",
        "{\"schema\": 1, \"trophies\": {\"first\": {\"unlocked\": true}}} trailing",
        "",
        "[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[",
        "{\"schema\": 1, \"trophies\": {\"first\": {\"unlocked\": true, \"deep\": "
        "[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]"
        "]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]}}}",
    };
    for (size_t k = 0; k < sizeof bad / sizeof *bad; k++) {
        unlink("bad.json.bad");
        spit("bad.json", bad[k]);
        start("bad.json", 0, 0);
        CHECK(!state("first").unlocked, "case %zu: nothing read from a bad file", k);
        CHECK(exists("bad.json.bad"), "case %zu: kept as .bad", k);
        trophy_unlock("first");
        settle(1);
        trophy_engine_shutdown();
        char *text = slurp("bad.json");
        CHECK(text && strstr(text, "\"first\": { \"unlocked\": true"), "case %zu: a fresh file written", k);
    }
}

static void test_debounce(void) {
    char path[512];
    snprintf(path, sizeof path, "%s/deb.json", dir);
    unlink(path);
    start("deb.json", 0, 400);
    trophy_progress("ten", 1);
    wait_ms(150);
    CHECK(!exists("deb.json"), "progress alone written before the debounce");
    wait_ms(500);
    CHECK(exists("deb.json"), "progress written after the debounce");
    unlink(path);
    trophy_unlock("first");
    wait_ms(100);
    CHECK(exists("deb.json"), "an unlock written at once");
    trophy_engine_shutdown();
}

static void test_spacing(void) {
    start(NULL, 120, 1000);
    trophy_unlock("first");
    trophy_unlock("secret");
    trophy_progress("ten", 10);   // and the Platinum: 4
    settle(4);
    CHECK(seen_total() == 4, "4 notifications (%d)", seen_total());
    for (int i = 1; i < seen_total(); i++)
        CHECK(seen_ms[i] - seen_ms[i - 1] >= 115, "notifications %d and %d %llu ms apart", i - 1, i,
              (unsigned long long)(seen_ms[i] - seen_ms[i - 1]));
    trophy_engine_shutdown();
}

static TrophyDef many_defs[64];
static char many_ids[64][16];
static _Atomic int go;

static void *hammer(void *arg) {
    int me = (int)(intptr_t)arg;
    while (!atomic_load(&go)) {}
    for (int round = 0; round < 2000; round++) {
        int i = (round * 5 + me * 11) % 63;   // 5 is prime to 63: every trophy
        if (many_defs[i].target > 1) trophy_progress_index(i, 1);
        else trophy_unlock_index(i);
        if (round % 50 == 0) {
            TrophySummary s;
            trophy_get_summary(&s);
            trophy_set_progress(many_ids[(round + me) % 63], (uint32_t)round);
        }
    }
    return NULL;
}

static void test_threads(void) {
    for (int i = 0; i < 64; i++) {
        snprintf(many_ids[i], sizeof many_ids[i], "t%02d", i);
        many_defs[i] = (TrophyDef){many_ids[i], i == 63 ? TROPHY_PLATINUM : (TrophyGrade)(i % 3), many_ids[i], "",
                                   i % 4 == 0 ? 50 : 1, i == 63 ? TROPHY_FLAG_PLATINUM : 0, NULL};
    }
    static const TrophySet many = {"TEST00001", "Test", many_defs, 64};
    TrophyOptions o = {0, 0, 20, 2};
    trophy_engine_configure(&o);
    trophy_engine_set_host(&HOST);
    char path[512];
    snprintf(path, sizeof path, "%s/threads.json", dir);
    reset_seen();
    CHECK(trophy_engine_init(&many, path, record, NULL), "init many");
    pthread_t th[8];
    for (int i = 0; i < 8; i++) pthread_create(&th[i], NULL, hammer, (void *)(intptr_t)i);
    atomic_store(&go, 1);
    for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);
    settle(64);
    CHECK(seen_total() == 64, "one notification per trophy: %d", seen_total());
    for (int i = 0; i < 64; i++) {
        CHECK(count_seen(many_ids[i]) == 1, "%s notified %d times", many_ids[i], count_seen(many_ids[i]));
        TrophyState s;
        trophy_get_state(i, NULL, &s);
        CHECK(s.unlocked && s.progress == many_defs[i].target, "%s: %d %u", many_ids[i], s.unlocked, s.progress);
    }
    CHECK(n_seen && !strcmp(seen[n_seen - 1], "t63"), "platinum last");
    trophy_engine_shutdown();
}

static void test_invalid_sets(void) {
    trophy_engine_set_host(&HOST);
    static const TrophyDef dup[] = {{"a", TROPHY_BRONZE, "A", "", 1, 0, NULL}, {"a", TROPHY_BRONZE, "A", "", 1, 0, NULL}};
    static const TrophyDef zero[] = {{"a", TROPHY_BRONZE, "A", "", 0, 0, NULL}};
    static const TrophySet s1 = {"X", "X", dup, 2}, s2 = {"X", "X", zero, 1}, s3 = {"X", "X", dup, 0};
    CHECK(!trophy_engine_init(&s1, NULL, NULL, NULL), "duplicate ids refused");
    CHECK(!trophy_engine_init(&s2, NULL, NULL, NULL), "target 0 refused");
    CHECK(!trophy_engine_init(&s3, NULL, NULL, NULL), "empty set refused");
    CHECK(!trophy_engine_init(NULL, NULL, NULL, NULL), "no set refused");
    start(NULL, 0, 0);
    CHECK(!trophy_engine_init(&SET, NULL, NULL, NULL), "second init refused");
    trophy_engine_shutdown();
}

static int fallback_calls;
static int fallback(void *ctx, const TrophySet *set, const TrophyDef *def, const TrophyState *st) {
    (void)ctx, (void)set, (void)def, (void)st;
    fallback_calls++;
    return 0;
}

static void test_ps5(void) {
    char icons[512];
    snprintf(icons, sizeof icons, "%s/icons/sub", dir);
    Ps5TrophyNotifyConfig cfg = {icons, PS5_TROPHY_ICON_FILE_URI, fallback, NULL};
    ps5_trophy_notify_setup(&cfg);
    char p[600];
    snprintf(p, sizeof p, "%s/gold.png", icons);
    struct stat none;
    CHECK(stat(p, &none) != 0, "setup alone draws nothing");
    TrophyState st = {1, 1, 1765000000};
    kernel_rc = 0, kernel_calls = 0, fallback_calls = 0;
    int rc = ps5_trophy_notify(NULL, &SET, &DEFS[2], &st);   // the first banner writes the badges
    CHECK(ps5_trophy_badges(), "badges written");
    for (int g = 0; g < TROPHY_GRADES; g++) {
        snprintf(p, sizeof p, "%s/%s.png", icons, trophy_grade_name((TrophyGrade)g));
        struct stat sb;
        CHECK(stat(p, &sb) == 0 && sb.st_size > 60000, "%s (%lld bytes)", p, (long long)sb.st_size);
    }
    CHECK(rc == 0 && kernel_calls == 1 && fallback_calls == 0, "sent once (rc %d, calls %d)", rc, (int)kernel_calls);
    CHECK(last_size == 3120, "size %zu", last_size);
    CHECK(!strcmp(last_req.message, "[Gold Trophy] Secret\nFind it."), "text: %s", last_req.message);
    snprintf(p, sizeof p, "file://%s/gold.png", icons);
    CHECK(last_req.use_icon_image_uri == 1 && !strcmp(last_req.icon_uri, p), "icon %s", last_req.icon_uri);
    CHECK(last_req.target_id == -1 && last_req.type == 0, "target %d type %d", last_req.target_id, last_req.type);
    kernel_rc = (int)0x80020003;
    rc = ps5_trophy_notify(NULL, &SET, &DEFS[0], &st);
    CHECK(rc == (int)0x80020003 && fallback_calls == 1, "a refusal falls back (%d)", fallback_calls);
    char uri[640];
    ps5_trophy_icon_uri(PS5_TROPHY_ICON_PATH, TROPHY_SILVER, uri, sizeof uri);
    snprintf(p, sizeof p, "%s/silver.png", icons);
    CHECK(!strcmp(uri, p), "plain path %s", uri);
    ps5_trophy_icon_uri(PS5_TROPHY_ICON_SYSTEM, TROPHY_SILVER, uri, sizeof uri);
    CHECK(!strncmp(uri, "cxml://", 7), "system %s", uri);
    ps5_trophy_icon_uri(PS5_TROPHY_ICON_NONE, TROPHY_SILVER, uri, sizeof uri);
    CHECK(!uri[0], "none");
    kernel_rc = 0;
    ps5_trophy_notify_send("x", "");
    CHECK(last_req.use_icon_image_uri == 0, "no icon: flag 0");
    // a badge folder that cannot be made: the system's icon instead of a path to nothing
    snprintf(p, sizeof p, "%s/persist.json/icons", dir);   // under a file
    Ps5TrophyNotifyConfig nowhere = {p, PS5_TROPHY_ICON_FILE_URI, NULL, NULL};
    ps5_trophy_notify_setup(&nowhere);
    ps5_trophy_notify(NULL, &SET, &DEFS[0], &st);
    CHECK(!ps5_trophy_badges() && !strncmp(last_req.icon_uri, "cxml://", 7), "no badges: system icon (%s)",
          last_req.icon_uri);
    // a set's own icon that is missing: the grade's badge
    static const TrophyDef own = {"own", TROPHY_SILVER, "Own", "", 1, 0, "missing.png"};
    ps5_trophy_notify_setup(&cfg);
    ps5_trophy_notify(NULL, &SET, &own, &st);
    snprintf(p, sizeof p, "file://%s/silver.png", icons);
    CHECK(!strcmp(last_req.icon_uri, p), "missing own icon: the badge (%s)", last_req.icon_uri);
    // the engine driving the backend
    TrophyOptions o = {0, 0, 0, 5};
    trophy_engine_configure(&o);
    kernel_calls = 0;
    CHECK(trophy_engine_init(&SET, NULL, ps5_trophy_notify, NULL), "init with the PS5 backend");
    trophy_unlock("first");
    for (int i = 0; i < 200 && kernel_calls < 1; i++) wait_ms(5);
    pthread_mutex_lock(&kernel_lock);
    int from_engine = strstr(last_req.message, "[Bronze Trophy] First") != NULL;
    pthread_mutex_unlock(&kernel_lock);
    CHECK(kernel_calls == 1 && from_engine, "engine -> PS5 banner (%d)", (int)kernel_calls);
    trophy_engine_shutdown();
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    dir = argv[1];
    test_invalid_sets();
    test_unlock();
    test_progress();
    test_platinum();
    test_persist();
    test_forward();
    test_corrupt();
    test_debounce();
    test_spacing();
    test_threads();
    test_ps5();
    if (failures) return 1;
    printf("ok\n");
    return 0;
}
