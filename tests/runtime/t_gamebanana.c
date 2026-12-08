// Host harness for runtime/gamebanana (test_gamebanana.py): the JSON reader, the API answers, the zip checks and
// layout, the installer, the MKW_MODS list, and the worker end to end over a mock HTTP back end. The platform layer's
// file, lock and thread calls are stubbed on POSIX here, so the sources build alone with -fsanitize=address,undefined.
//
// Usage: t_gamebanana json | modlist | api list|profile FILE | zip ZIP | install ZIP MODS VARIANT | e2e FIXTURES MODS
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "gb_api.h"
#include "gb_http.h"
#include "gb_install.h"
#include "gb_json.h"
#include "gb_modlist.h"
#include "gb_worker.h"
#include "gb_zip.h"
#include "platform/platform.h"

// ---- stubs of the platform layer, the config and the log
void rt_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "log: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static char g_game[1024] = ".";
const char *cfg_game_dir(void) { return g_game; }

struct PlatFile { int fd; };
PlatFile *plat_file_open(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    PlatFile *f = malloc(sizeof *f);
    f->fd = fd;
    return f;
}
void plat_file_close(PlatFile *f) {
    if (f) close(f->fd), free(f);
}
int64_t plat_file_pread(PlatFile *f, void *buf, uint32_t n, uint64_t off) {
    ssize_t k = pread(f->fd, buf, n, (off_t)off);
    return k < 0 ? -1 : k;
}
int64_t plat_file_size(const char *path) {
    struct stat st;
    return stat(path, &st) ? -1 : (int64_t)st.st_size;
}
int plat_dir_exists(const char *path) {
    struct stat st;
    return !stat(path, &st) && S_ISDIR(st.st_mode);
}
void plat_file_mkdir_p(const char *path) {
    char b[4096];
    snprintf(b, sizeof b, "%s", path);
    for (char *p = b + 1; *p; p++)
        if (*p == '/') *p = 0, mkdir(b, 0755), *p = '/';
    mkdir(b, 0755);
}
struct PlatAppend { int fd; };
PlatAppend *plat_append_open(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return NULL;
    PlatAppend *f = malloc(sizeof *f);
    f->fd = fd;
    return f;
}
int plat_append_write(PlatAppend *f, const void *data, size_t n) { return write(f->fd, data, n) == (ssize_t)n; }
int plat_append_close(PlatAppend *f) {
    int ok = !close(f->fd);
    free(f);
    return ok;
}
int plat_fs_kind(const char *path) {
    struct stat st;
    if (lstat(path, &st)) return PLAT_FS_MISSING;
    return S_ISLNK(st.st_mode) ? PLAT_FS_LINK : S_ISDIR(st.st_mode) ? PLAT_FS_DIR : PLAT_FS_FILE;
}
int plat_fs_unlink(const char *path) { return unlink(path) ? PLAT_FS_ERROR : PLAT_FS_OK; }
int plat_fs_rmdir(const char *path) { return rmdir(path) ? PLAT_FS_ERROR : PLAT_FS_OK; }
int plat_fs_rename(const char *from, const char *to, int durable) {
    (void)durable;
    if (!access(to, F_OK)) return PLAT_FS_EXISTS;
    return rename(from, to) ? PLAT_FS_ERROR : PLAT_FS_OK;
}
int plat_fs_list(const char *dir, int (*cb)(const char *, int, uint64_t, void *), void *ctx) {
    DIR *d = opendir(dir);
    if (!d) return PLAT_FS_NOT_FOUND;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char p[4096];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (!cb(e->d_name, plat_fs_kind(p), 0, ctx)) break;
    }
    closedir(d);
    return PLAT_FS_OK;
}
int plat_file_write_atomic(const char *path, const void *data, size_t n) {
    char tmp[4200];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return 0;
    int ok = fwrite(data, 1, n, f) == n;
    ok &= !fclose(f);
    return ok && !rename(tmp, path);
}
uint8_t *plat_file_read(const char *path, uint64_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)n + 1);
    if (fread(b, 1, (size_t)n, f) != (size_t)n) n = 0;
    b[n] = 0;
    fclose(f);
    *size = (uint64_t)n;
    return b;
}
uint64_t plat_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
void plat_mutex_lock(PlatMutex *m) { (void)m, pthread_mutex_lock(&g_mu); }   // one lock is all the worker has
void plat_mutex_unlock(PlatMutex *m) { (void)m, pthread_mutex_unlock(&g_mu); }
int plat_cond_wait_ns(PlatCond *c, PlatMutex *m, uint64_t ns) {
    (void)c, (void)m;
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    uint64_t at = (uint64_t)t.tv_nsec + ns % 1000000000ull;
    t.tv_sec += (time_t)(ns / 1000000000ull + at / 1000000000ull);
    t.tv_nsec = (long)(at % 1000000000ull);
    return pthread_cond_timedwait(&g_cv, &g_mu, &t) != ETIMEDOUT;
}
void plat_cond_signal(PlatCond *c) { (void)c, pthread_cond_signal(&g_cv); }
typedef struct { PlatThreadFn fn; void *arg; } Start;
static void *start(void *p) {
    Start s = *(Start *)p;
    free(p);
    s.fn(s.arg);
    return NULL;
}
int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    (void)name, (void)stack;
    Start *s = malloc(sizeof *s);
    s->fn = fn, s->arg = arg;
    pthread_t t;
    if (pthread_create(&t, NULL, start, s)) return 0;
    pthread_detach(t);
    return 1;
}
void plat_thread_priority(int prio) { (void)prio; }

// The game's own RomFS for the manifest: System/Resource/a.bin exists (its SHA-256 is "aa..."), nothing else does.
int romfs_original_sha(const char *rel, char hex[65]) {
    if (strcmp(rel, "System/Resource/a.bin")) return 0;
    memset(hex, 'a', 64);
    hex[64] = 0;
    return 1;
}

// ---- the mock HTTP back end: URLs to files of the fixtures folder
static char g_fix[1024];
static int g_requests;
static int mock_get(const char *url, GbHttpSink sink, void *ctx, int64_t *length, const volatile int *cancel,
                    char *err, size_t cap) {
    (void)cancel;
    g_requests++;
    const char *name = strstr(url, "/Mod/Index?") ? "list.json"
                     : strstr(url, "/Util/Search/") ? "search.json"
                     : strstr(url, "/ProfilePage") ? "profile.json"
                     : strstr(url, "/dl/") ? "mod.zip" : NULL;
    if (!name) {
        snprintf(err, cap, "HTTP 404");
        return GB_HTTP_ERR_STATUS;
    }
    char path[2048];
    snprintf(path, sizeof path, "%s/%s", g_fix, name);
    uint64_t n = 0;
    uint8_t *b = plat_file_read(path, &n);
    if (!b) {
        snprintf(err, cap, "no fixture %s", name);
        return GB_HTTP_ERR_NET;
    }
    *length = (int64_t)n;
    int ok = 1;
    for (uint64_t at = 0; at < n && ok; at += 1000) ok = sink(ctx, b + at, n - at < 1000 ? n - at : 1000);
    free(b);
    return ok ? GB_HTTP_OK : GB_HTTP_ERR_SINK;
}
static const GbHttpBackend mock = {mock_get, NULL};
#ifndef GB_LIVE
const GbHttpBackend *gb_http_platform(void) { return NULL; }   // the harness never uses a real network
#endif

// ---- tests
#define CHECK(c)                                                                     \
    do {                                                                             \
        if (!(c)) {                                                                  \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c);   \
            exit(1);                                                                 \
        }                                                                            \
    } while (0)

static void test_json(void) {
    GbJson j;
    const char *t = "{\"a\": [1, -2.5e3, \"x\\u00e9\\ud83d\\ude00\\n\"], \"b\": {\"c\": true, \"d\": null},"
                    " \"k\\u0065y\": 7}";
    CHECK(gb_json_parse(&j, t, strlen(t), 0));
    char s[64];
    CHECK(gb_json_int(&j, gb_json_at(&j, gb_json_get(&j, 0, "a"), 0), 0) == 1);
    CHECK(gb_json_str(&j, gb_json_at(&j, gb_json_get(&j, 0, "a"), 2), s, sizeof s) == 8);
    CHECK(!strcmp(s, "x\xc3\xa9\xf0\x9f\x98\x80\n"));
    CHECK(gb_json_bool(&j, gb_json_path(&j, 0, "b", "c", NULL), 0) == 1);
    CHECK(gb_json_type(&j, gb_json_path(&j, 0, "b", "d", NULL)) == GB_JNULL);
    CHECK(gb_json_int(&j, gb_json_get(&j, 0, "key"), 0) == 7);   // an escaped key
    CHECK(gb_json_get(&j, 0, "missing") < 0 && gb_json_at(&j, gb_json_get(&j, 0, "a"), 3) < 0);
    // a cut string never ends inside a character
    CHECK(gb_json_str(&j, gb_json_at(&j, gb_json_get(&j, 0, "a"), 2), s, 3) == 1 && !strcmp(s, "x"));
    gb_json_free(&j);
    const char *bad[] = {"", "{", "{\"a\":}", "[1,]", "{\"a\" 1}", "[01]", "\"\\x\"", "\"a\nb\"", "[1] 2", "tru",
                         "{\"a\":1,}", "-", "1.", "\"\\u12\"", "[\"\x01\"]"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) CHECK(!gb_json_parse(&j, bad[i], strlen(bad[i]), 0));
    // nesting past the limit fails cleanly, inside it parses
    char deep[400];
    memset(deep, '[', 200);
    memset(deep + 200, ']', 200);
    CHECK(!gb_json_parse(&j, deep, 400, 0));
    CHECK(gb_json_parse(&j, deep + 150, 100, 0));
    gb_json_free(&j);
    // the node limit
    CHECK(!gb_json_parse(&j, "[1,2,3,4]", 9, 3));
    // a huge string is read and cut
    size_t big = 1 << 20;
    char *h = malloc(big + 3);
    h[0] = '"';
    memset(h + 1, 'z', big);
    h[big + 1] = '"';
    h[big + 2] = 0;
    CHECK(gb_json_parse(&j, h, big + 2, 0));
    CHECK(gb_json_str(&j, 0, s, sizeof s) == sizeof s - 1);
    gb_json_free(&j);
    free(h);
    printf("json ok\n");
}

static void test_modlist(void) {
    char out[4096];
    CHECK(gb_mods_set("Manual A, gb_1_x ,,Manual A", "gb_2_y", 1, out, sizeof out));
    CHECK(!strcmp(out, "Manual A,gb_1_x,gb_2_y"));   // trimmed, repeats once, appended last
    CHECK(gb_mods_set(out, "gb_1_x", 0, out, sizeof out) && !strcmp(out, "Manual A,gb_2_y"));
    CHECK(gb_mods_set(out, "gb_2_y", 1, out, sizeof out) && !strcmp(out, "Manual A,gb_2_y"));   // already on
    CHECK(gb_mods_move(out, "gb_2_y", -1, out, sizeof out) && !strcmp(out, "gb_2_y,Manual A"));
    CHECK(gb_mods_move(out, "gb_2_y", -1, out, sizeof out) && !strcmp(out, "gb_2_y,Manual A"));   // at the top
    CHECK(gb_mods_move(out, "gb_2_y", 1, out, sizeof out) && !strcmp(out, "Manual A,gb_2_y"));
    CHECK(!gb_mods_move(out, "nope", 1, out, sizeof out));
    CHECK(gb_mods_position(out, "gb_2_y") == 2 && gb_mods_position(out, "x") == 0 && gb_mods_has(out, "Manual A"));
    CHECK(!gb_mods_set(out, "bad,name", 1, out, sizeof out) && !gb_mods_set(out, ".hidden", 1, out, sizeof out));
    CHECK(gb_mods_set("odd(name),b", "odd(name)", 0, out, sizeof out) && !strcmp(out, "b"));   // off still works
    // the 64-mod cap
    char list[8192] = "";
    for (int i = 0; i < 64; i++) {
        char n[16];
        snprintf(n, sizeof n, "%sm%d", i ? "," : "", i);
        strcat(list, n);
    }
    CHECK(!gb_mods_set(list, "m64", 1, out, sizeof out));
    CHECK(gb_mods_set(list, "m3", 0, out, sizeof out) && gb_mods_set(out, "m64", 1, out, sizeof out));
    CHECK(gb_mods_position(out, "m64") == 64);
    CHECK(!gb_mods_set("a", "b", 1, out, 3));   // out too small
    printf("modlist ok\n");
}

static char *slurp(const char *path, size_t *n) {
    uint64_t sz = 0;
    char *b = (char *)plat_file_read(path, &sz);
    *n = (size_t)sz;
    return b;
}

static void test_api(const char *kind, const char *file) {
    size_t n;
    char *b = slurp(file, &n), why[160] = "";
    CHECK(b);
    if (!strcmp(kind, "list")) {
        static GbList l;
        int ok = gb_api_parse_list(b, n, 2, &l, why, sizeof why);
        printf("ok=%d n=%d page=%d pages=%d total=%lld why=%s\n", ok, l.n, l.page, l.pages, (long long)l.total, why);
        for (int i = 0; i < l.n; i++)
            printf("row %lld|%s|%s|%s|%lld|%s|%d|%s\n", (long long)l.rows[i].id, l.rows[i].name, l.rows[i].author,
                   l.rows[i].category, (long long)l.rows[i].likes, l.rows[i].thumb, l.rows[i].rated, l.rows[i].vis);
    } else {
        static GbMod m;
        int ok = gb_api_parse_profile(b, n, &m, why, sizeof why);
        printf("ok=%d id=%lld name=%s author=%s version=%s license=%s ratings=%s why=%s\n", ok, (long long)m.id,
               m.name, m.author, m.version, m.license, m.ratings, why);
        printf("text=%s\n", m.text);
        for (int i = 0; i < m.nfiles; i++)
            printf("file %lld|%s|%lld|%s|%s|%d|%s\n", (long long)m.files[i].id, m.files[i].name,
                   (long long)m.files[i].size, m.files[i].md5, m.files[i].scan, m.files[i].archive, m.files[i].url);
    }
    free(b);
    char url[640];
    CHECK(gb_api_list_url(url, sizeof url, GB_SORT_NEW, 3) && strstr(url, "_sSort=Generic_Newest") &&
          strstr(url, "_nPage=3") && strstr(url, "%5BGeneric_Game%5D=22152"));
    CHECK(gb_api_search_url(url, sizeof url, "Toad kart&x=1", 1) && strstr(url, "Toad%20kart%26x%3D1"));
    CHECK(!gb_api_search_url(url, sizeof url, "", 1));
    CHECK(gb_api_url_allowed("https://gamebanana.com/dl/1") && gb_api_url_allowed("https://files.gamebanana.com/x"));
    CHECK(!gb_api_url_allowed("http://gamebanana.com/") && !gb_api_url_allowed("https://evil.com/gamebanana.com"));
    CHECK(!gb_api_url_allowed("https://gamebanana.com.evil.com/") && !gb_api_url_allowed("https://u@gamebanana.com/"));
    CHECK(!gb_api_url_allowed("https://gamebanana.com:444/") && !gb_api_url_allowed("https://xgamebanana.com/"));
    CHECK(gb_api_url_allowed("https://filecache44.gamebanana.com/mods/a.zip"));
    CHECK(!gb_api_url_allowed("https://.gamebanana.com/") && !gb_api_url_allowed("https://a..gamebanana.com/"));
    CHECK(!gb_api_url_allowed("https://gamebanana.com.evil.com/x") && !gb_api_url_allowed("https://a_b.gamebanana.com/"));
}

static void test_zip(const char *zip) {
    GbZip z;
    char why[256] = "";
    int rc = gb_zip_open(&z, zip, why, sizeof why);
    printf("open=%d why=%s\n", rc, why);
    if (rc) return;
    GbZipRoot roots[GB_ZIP_ROOTS];
    int n = gb_zip_layout(&z, roots, GB_ZIP_ROOTS);
    printf("roots=%d loose_code=%u\n", n, z.loose_code);
    for (int i = 0; i < n; i++)
        printf("root %s|bare=%d|romfs=%u|exefs=%u|plugin=%u|compat=%d\n", roots[i].prefix, roots[i].bare,
               roots[i].romfs_files, roots[i].exefs_files, roots[i].plugin_files, gb_zip_compat(&z, &roots[i]));
    if (!n) printf("compat=%d\n", gb_zip_compat(&z, NULL));
    gb_zip_close(&z);
}

static void test_install(const char *zip, const char *mods, int variant) {
    GbInstallEnv env = {mods, romfs_original_sha, NULL, NULL, NULL};
    GbInstallMeta meta = {1234, 99, "Fancy Kart: Deluxe!", "someone", "1.2", "fancy.zip"};
    GbInstallResult res;
    gb_install_zip(&env, zip, &meta, variant, &res);
    printf("rc=%d compat=%d folder=%s files=%u variants=%d why=%s\n", res.rc, res.compat, res.folder, res.files,
           res.nvariants, res.why);
    for (int i = 0; i < res.nvariants; i++) printf("variant %s|%d\n", res.variants[i], res.variant_compat[i]);
    static GbInstalled list[16];
    int n = gb_install_scan(mods, list, 16);
    for (int i = 0; i < n; i++)
        printf("installed %s|%s|%lld|%d|%d\n", list[i].folder, list[i].title, (long long)list[i].gb_id,
               list[i].has_romfs, list[i].compat);
}

static void wait_for(int (*done)(const GbWorkerView *), GbWorkerView *v) {
    for (int i = 0; i < 2000; i++) {
        gb_worker_view(v);
        if (done(v)) return;
        usleep(5000);
    }
    fprintf(stderr, "timed out\n");
    exit(1);
}
static int list_done(const GbWorkerView *v) { return v->list_state == GB_ST_DONE || v->list_state == GB_ST_ERROR; }
static int detail_done(const GbWorkerView *v) {
    return v->detail_state == GB_ST_DONE || v->detail_state == GB_ST_ERROR;
}
static int inst_done(const GbWorkerView *v) { return v->inst_state == GB_ST_DONE || v->inst_state == GB_ST_ERROR; }

static void test_e2e(const char *fixtures, const char *game) {
    snprintf(g_fix, sizeof g_fix, "%s", fixtures);
    snprintf(g_game, sizeof g_game, "%s", game);
    gb_http_set_backend(&mock);
    static GbWorkerView v;
    gb_worker_list(GB_SORT_LIKES, 1, NULL);
    wait_for(list_done, &v);
    CHECK(v.list_state == GB_ST_DONE && v.list.n >= 1 && v.running);
    int64_t id = v.list.rows[0].id;
    int before = g_requests;
    gb_worker_list(GB_SORT_LIKES, 1, "");   // the same listing again: from the cache
    wait_for(list_done, &v);
    CHECK(g_requests == before);
    gb_worker_list(GB_SORT_NEW, 1, "kart");   // a search
    wait_for(list_done, &v);
    CHECK(v.list_state == GB_ST_DONE && !strcmp(v.list_query, "kart"));
    gb_worker_detail(id);
    wait_for(detail_done, &v);
    CHECK(v.detail_state == GB_ST_DONE && v.detail.nfiles >= 1);
    static GbMod mod;
    mod = v.detail;
    gb_worker_install(&mod, 0, -1);
    wait_for(inst_done, &v);
    printf("install state=%d rc=%d folder=%s err=%s done=%llu\n", v.inst_state, v.inst.rc, v.inst.folder, v.inst_err,
           (unsigned long long)v.inst_done);
    CHECK(v.inst_state == GB_ST_DONE && v.inst.rc == GB_INST_OK && v.mods_gen == 1);
    char out[4096];
    CHECK(gb_mods_set("Manual", v.inst.folder, 1, out, sizeof out));
    printf("MODS=%s\n", out);
    // a damaged download: the MD5 stops it and nothing is installed
    mod.files[0].md5[0] = mod.files[0].md5[0] == '0' ? '1' : '0';
    gb_worker_install(&mod, 0, -1);
    wait_for(inst_done, &v);
    CHECK(v.inst_state == GB_ST_ERROR && strstr(v.inst_err, "MD5"));
    printf("md5 refused: %s\n", v.inst_err);
    // uninstall
    gb_worker_remove(v.inst.folder[0] ? v.inst.folder : "gb_4242_Test_Mod");
    for (int i = 0; i < 1000; i++) {
        gb_worker_view(&v);
        if (v.remove_state == GB_ST_DONE || v.remove_state == GB_ST_ERROR) break;
        usleep(5000);
    }
    CHECK(v.remove_state == GB_ST_DONE);
    printf("e2e ok\n");
}

#ifdef GB_LIVE
// By hand only (never in CI): the real back end against GameBanana. Built with gb_http_curl.c and -DGB_LIVE.
static void test_live(const char *game) {
    snprintf(g_game, sizeof g_game, "%s", game);
    static GbWorkerView v;
    gb_worker_list(GB_SORT_DOWNLOADS, 1, NULL);
    wait_for(list_done, &v);
    printf("list state=%d n=%d pages=%d total=%lld err=%s\n", v.list_state, v.list.n, v.list.pages,
           (long long)v.list.total, v.list_err);
    CHECK(v.list_state == GB_ST_DONE);
    for (int i = 0; i < v.list.n; i++) {
        gb_worker_detail(v.list.rows[i].id);
        wait_for(detail_done, &v);
        int small = -1;
        for (int f = 0; f < v.detail.nfiles; f++)
            if (v.detail.files[f].archive == GB_ARCH_ZIP && v.detail.files[f].size < (8 << 20) &&
                !strcmp(v.detail.files[f].scan, "clean"))
                small = f;
        printf("mod %lld %s: %d files, small zip %d\n", (long long)v.detail.id, v.detail.name, v.detail.nfiles, small);
        if (small < 0) continue;
        static GbMod mod;
        mod = v.detail;
        gb_worker_install(&mod, small, -1);
        wait_for(inst_done, &v);
        printf("install state=%d rc=%d compat=%d folder=%s files=%u err=%s\n", v.inst_state, v.inst.rc,
               v.inst.compat, v.inst.folder, v.inst.files, v.inst_err);
        return;
    }
}
#endif

int main(int argc, char **argv) {
#ifdef GB_LIVE
    if (argc >= 3 && !strcmp(argv[1], "live")) {
        test_live(argv[2]);
        return 0;
    }
#endif
    if (argc >= 2 && !strcmp(argv[1], "json")) test_json();
    else if (argc >= 2 && !strcmp(argv[1], "modlist")) test_modlist();
    else if (argc >= 4 && !strcmp(argv[1], "api")) test_api(argv[2], argv[3]);
    else if (argc >= 3 && !strcmp(argv[1], "zip")) test_zip(argv[2]);
    else if (argc >= 5 && !strcmp(argv[1], "install")) test_install(argv[2], argv[3], atoi(argv[4]));
    else if (argc >= 4 && !strcmp(argv[1], "e2e")) test_e2e(argv[2], argv[3]);
    else return 2;
    return 0;
}
