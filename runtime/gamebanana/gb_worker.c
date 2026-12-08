// The GameBanana browser's worker thread (gb_worker.h).
#include "gb_worker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gb_http.h"
#include "platform/platform.h"

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int romfs_original_sha(const char *path, char hex[65]);   // sdk/fs/fs.h

enum { JOB_NONE, JOB_LIST, JOB_DETAIL, JOB_INSTALL, JOB_REMOVE };
enum { CACHE = 8, TTL_S = 600, PER_MINUTE = 60, ANSWER_MAX = 8 << 20 };

typedef struct {
    int kind;
    int sort, page;
    char query[128];
    int64_t id;
    GbMod mod;   // JOB_INSTALL: the page it came from
    int file, variant;
    char folder[GB_MOD_NAME];
    uint32_t ask;
} Job;

typedef struct {
    char url[512];
    uint64_t at;
    char *body;
    size_t n;
} Cached;

static struct {
    PlatMutex lock;
    PlatCond wake;
    int running;
    Job list, detail, op;   // the latest listing and mod page asked for (each replaces its own); an install or delete
    uint32_t list_ask, detail_ask;   // which ask a result answers: an older one is dropped
    GbWorkerView v;
    volatile int cancel;
    Cached cache[CACHE];
    uint64_t requests[PER_MINUTE];
    int nreq;
} W;

void gb_worker_mods_dir(char *out, size_t cap) { snprintf(out, cap, "%s/mods", cfg_game_dir()); }

// ---- fetching JSON, through the cache and the rate limit
static void throttle(void) {
    uint64_t now = plat_now_ns(), minute = 60ull * 1000000000ull;
    int keep = 0;
    for (int i = 0; i < W.nreq; i++)
        if (now - W.requests[i] < minute) W.requests[keep++] = W.requests[i];
    W.nreq = keep;
    if (W.nreq >= PER_MINUTE) {
        uint64_t wait = minute - (now - W.requests[0]) + 100000000ull;
        rt_log("gamebanana: 60 requests in a minute, waiting %.1f s", wait / 1e9);
        plat_mutex_lock(&W.lock);
        plat_cond_wait_ns(&W.wake, &W.lock, wait);
        plat_mutex_unlock(&W.lock);
        memmove(W.requests, W.requests + 1, sizeof W.requests[0] * (size_t)--W.nreq);
    }
    W.requests[W.nreq++] = plat_now_ns();
}

static int get_json(const char *url, char **body, size_t *n, char *err, size_t cap) {
    uint64_t now = plat_now_ns();
    for (int i = 0; i < CACHE; i++)
        if (W.cache[i].body && !strcmp(W.cache[i].url, url) && now - W.cache[i].at < TTL_S * 1000000000ull) {
            *body = malloc(W.cache[i].n + 1);
            if (!*body) break;
            memcpy(*body, W.cache[i].body, W.cache[i].n + 1);
            *n = W.cache[i].n;
            return GB_HTTP_OK;
        }
    throttle();
    int rc = gb_http_get_mem(url, ANSWER_MAX, body, n, NULL, err, cap);
    if (rc != GB_HTTP_OK) return rc;
    int slot = 0;   // the oldest entry goes
    for (int i = 1; i < CACHE; i++)
        if (W.cache[i].at < W.cache[slot].at) slot = i;
    free(W.cache[slot].body);
    W.cache[slot].body = malloc(*n + 1);
    if (W.cache[slot].body) {
        memcpy(W.cache[slot].body, *body, *n + 1);
        W.cache[slot].n = *n, W.cache[slot].at = now;
        snprintf(W.cache[slot].url, sizeof W.cache[slot].url, "%s", url);
    }
    return GB_HTTP_OK;
}

static void cache_free(void) {
    for (int i = 0; i < CACHE; i++) free(W.cache[i].body);
    memset(W.cache, 0, sizeof W.cache);
}

// ---- jobs
static void do_list(const Job *j) {
    char url[640], err[160] = "";
    static GbList list;   // the worker's alone
    int ok = j->query[0] ? gb_api_search_url(url, sizeof url, j->query, j->page)
                         : gb_api_list_url(url, sizeof url, j->sort, j->page);
    char *body = NULL;
    size_t n = 0;
    if (!ok) snprintf(err, sizeof err, "the search is too long");
    else if (get_json(url, &body, &n, err, sizeof err) != GB_HTTP_OK) ok = 0;
    else ok = gb_api_parse_list(body, n, j->page, &list, err, sizeof err);
    free(body);
    if (!ok) rt_log("gamebanana: listing failed: %s", err);
    plat_mutex_lock(&W.lock);
    if (j->ask == W.list_ask) {   // nothing newer asked meanwhile
        W.v.list_state = ok ? GB_ST_DONE : GB_ST_ERROR;
        if (ok) W.v.list = list;
        snprintf(W.v.list_err, sizeof W.v.list_err, "%s", err);
    }
    plat_mutex_unlock(&W.lock);
}

static void do_detail(const Job *j) {
    char url[128], err[160] = "";
    static GbMod mod;
    char *body = NULL;
    size_t n = 0;
    int ok = gb_api_profile_url(url, sizeof url, j->id) && get_json(url, &body, &n, err, sizeof err) == GB_HTTP_OK &&
             gb_api_parse_profile(body, n, &mod, err, sizeof err);
    free(body);
    if (!ok) rt_log("gamebanana: mod %lld's page failed: %s", (long long)j->id, err);
    plat_mutex_lock(&W.lock);
    if (j->ask == W.detail_ask) {
        W.v.detail_state = ok ? GB_ST_DONE : GB_ST_ERROR;
        if (ok) W.v.detail = mod;
        snprintf(W.v.detail_err, sizeof W.v.detail_err, "%s", err);
    }
    plat_mutex_unlock(&W.lock);
}

static void on_download(void *ctx, uint64_t done, int64_t total) {
    (void)ctx;
    plat_mutex_lock(&W.lock);
    W.v.inst_done = done, W.v.inst_total = total;
    plat_mutex_unlock(&W.lock);
}

static void on_extract(void *ctx, uint64_t done, uint64_t total) {
    (void)ctx;
    plat_mutex_lock(&W.lock);
    W.v.inst_phase = GB_PHASE_EXTRACT;
    W.v.inst_done = done, W.v.inst_total = (int64_t)total;
    plat_mutex_unlock(&W.lock);
}

static void do_install(const Job *j) {
    const GbFile *f = &j->mod.files[j->file];
    char mods[PLAT_PATH_MAX], dl[PLAT_PATH_MAX + 32], zip[PLAT_PATH_MAX + 64], err[256] = "";
    gb_worker_mods_dir(mods, sizeof mods);
    snprintf(dl, sizeof dl, "%s/.downloads", mods);
    snprintf(zip, sizeof zip, "%s/gb_%lld.zip", dl, (long long)f->id);
    GbInstallResult res;
    memset(&res, 0, sizeof res);
    int rc = GB_HTTP_OK;
    if (strcmp(f->scan, "clean")) {
        rc = GB_HTTP_ERR_URL;
        snprintf(err, sizeof err, "GameBanana's virus scan says %s", f->scan[0] ? f->scan : "nothing");
    } else if (f->archive != GB_ARCH_ZIP) {
        rc = GB_HTTP_ERR_URL;
        snprintf(err, sizeof err, "%s is not a zip", f->name);
    } else if (j->variant < 0 || plat_fs_kind(zip) != PLAT_FS_FILE) {   // a variant pick reuses the zip
        plat_file_mkdir_p(dl);
        throttle();
        rt_log("gamebanana: downloading %s (mod %lld, file %lld, %lld bytes)", f->name, (long long)j->mod.id,
               (long long)f->id, (long long)f->size);
        rc = gb_http_download(f->url, zip, GB_DOWNLOAD_MAX, f->md5, on_download, NULL, &W.cancel, err, sizeof err);
    }
    if (rc == GB_HTTP_OK) {
        GbInstallEnv env = {mods, romfs_original_sha, &W.cancel, on_extract, NULL};
        GbInstallMeta meta;
        memset(&meta, 0, sizeof meta);
        meta.mod_id = j->mod.id, meta.file_id = f->id;
        snprintf(meta.name, sizeof meta.name, "%s", j->mod.name);
        snprintf(meta.author, sizeof meta.author, "%s", j->mod.author);
        snprintf(meta.version, sizeof meta.version, "%s", j->mod.version);
        snprintf(meta.file_name, sizeof meta.file_name, "%s", f->name);
        gb_install_zip(&env, zip, &meta, j->variant, &res);
        snprintf(err, sizeof err, "%s", res.why);
        if (res.rc != GB_INST_VARIANTS) plat_fs_unlink(zip);   // installed or refused: the zip is not needed again
        rt_log("gamebanana: install of %s: %s%s%s", f->name, res.rc == GB_INST_OK ? "done, " : "failed: ",
               res.rc == GB_INST_OK ? res.folder : res.why, res.compat == GB_COMPAT_MIXED ? " (RomFS part only)" : "");
    } else {
        res.rc = rc == GB_HTTP_ERR_CANCEL ? GB_ZIP_ERR_CANCEL : GB_ZIP_ERR_IO;
        rt_log("gamebanana: download of %s failed: %s", f->name, err);
    }
    plat_mutex_lock(&W.lock);
    W.v.inst = res;
    snprintf(W.v.inst_err, sizeof W.v.inst_err, "%s", err);
    W.v.inst_state = res.rc == GB_INST_OK || res.rc == GB_INST_VARIANTS ? GB_ST_DONE : GB_ST_ERROR;
    if (res.rc == GB_INST_OK) W.v.mods_gen++;
    plat_mutex_unlock(&W.lock);
}

static void do_remove(const Job *j) {
    char mods[PLAT_PATH_MAX];
    gb_worker_mods_dir(mods, sizeof mods);
    int ok = gb_install_remove(mods, j->folder);
    rt_log("gamebanana: delete of mods/%s %s", j->folder, ok ? "done" : "failed");
    plat_mutex_lock(&W.lock);
    W.v.remove_state = ok ? GB_ST_DONE : GB_ST_ERROR;
    W.v.mods_gen++;
    plat_mutex_unlock(&W.lock);
}

static void worker(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    rt_log("gamebanana: worker started");
    plat_mutex_lock(&W.lock);
    for (;;) {
        Job j;
        if (W.op.kind != JOB_NONE) {
            j = W.op;
            W.op.kind = JOB_NONE;
        } else if (W.detail.kind != JOB_NONE) {
            j = W.detail;
            W.detail.kind = JOB_NONE;
        } else if (W.list.kind != JOB_NONE) {
            j = W.list;
            W.list.kind = JOB_NONE;
        } else {
            if (!plat_cond_wait_ns(&W.wake, &W.lock, GB_WORKER_IDLE_S * 1000000000ull) && W.op.kind == JOB_NONE &&
                W.detail.kind == JOB_NONE && W.list.kind == JOB_NONE)
                break;   // idle: the thread goes, and the library with it
            continue;
        }
        plat_mutex_unlock(&W.lock);
        switch (j.kind) {
        case JOB_LIST: do_list(&j); break;
        case JOB_DETAIL: do_detail(&j); break;
        case JOB_INSTALL: do_install(&j); break;
        case JOB_REMOVE: do_remove(&j); break;
        }
        plat_mutex_lock(&W.lock);
    }
    W.running = W.v.running = 0;
    plat_mutex_unlock(&W.lock);
    // the HTTP library and the cached answers go (a new request starts a new thread)
    gb_http_shutdown();
    cache_free();
    rt_log("gamebanana: worker stopped after %d s idle", GB_WORKER_IDLE_S);
}

// Called with the lock held.
static void kick(void) {
    if (!W.running) {
        if (plat_thread_spawn(worker, NULL, "gamebanana", 1u << 20)) W.running = W.v.running = 1;
        else rt_log("gamebanana: cannot start the worker thread");
    }
    plat_cond_signal(&W.wake);
}

void gb_worker_list(int sort, int page, const char *query) {
    plat_mutex_lock(&W.lock);
    Job j = {JOB_LIST, sort, page < 1 ? 1 : page, "", 0, {0}, 0, 0, "", ++W.list_ask};
    snprintf(j.query, sizeof j.query, "%s", query ? query : "");
    W.list = j;
    W.v.list_state = GB_ST_BUSY;
    W.v.list_sort = sort, W.v.list_page = j.page;
    snprintf(W.v.list_query, sizeof W.v.list_query, "%s", j.query);
    W.v.list_err[0] = 0;
    kick();
    plat_mutex_unlock(&W.lock);
}

void gb_worker_detail(int64_t mod_id) {
    plat_mutex_lock(&W.lock);
    memset(&W.detail, 0, sizeof W.detail);
    W.detail.kind = JOB_DETAIL, W.detail.id = mod_id, W.detail.ask = ++W.detail_ask;
    W.v.detail_state = GB_ST_BUSY, W.v.detail_id = mod_id;
    W.v.detail_err[0] = 0;
    kick();
    plat_mutex_unlock(&W.lock);
}

void gb_worker_install(const GbMod *mod, int file_index, int variant) {
    if (!mod || file_index < 0 || file_index >= mod->nfiles) return;
    plat_mutex_lock(&W.lock);
    if (W.v.inst_state == GB_ST_BUSY) {   // one at a time
        plat_mutex_unlock(&W.lock);
        return;
    }
    memset(&W.op, 0, sizeof W.op);
    W.op.kind = JOB_INSTALL, W.op.mod = *mod, W.op.file = file_index, W.op.variant = variant;
    W.cancel = 0;
    W.v.inst_state = GB_ST_BUSY, W.v.inst_phase = GB_PHASE_DOWNLOAD;
    W.v.inst_mod_id = mod->id, W.v.inst_file_id = mod->files[file_index].id;
    W.v.inst_done = 0, W.v.inst_total = mod->files[file_index].size > 0 ? mod->files[file_index].size : -1;
    memset(&W.v.inst, 0, sizeof W.v.inst);
    W.v.inst_err[0] = 0;
    kick();
    plat_mutex_unlock(&W.lock);
}

void gb_worker_remove(const char *folder) {
    plat_mutex_lock(&W.lock);
    if (W.v.remove_state == GB_ST_BUSY || W.op.kind != JOB_NONE) {
        plat_mutex_unlock(&W.lock);
        return;
    }
    memset(&W.op, 0, sizeof W.op);
    W.op.kind = JOB_REMOVE;
    snprintf(W.op.folder, sizeof W.op.folder, "%s", folder);
    W.v.remove_state = GB_ST_BUSY;
    snprintf(W.v.remove_folder, sizeof W.v.remove_folder, "%s", folder);
    kick();
    plat_mutex_unlock(&W.lock);
}

void gb_worker_cancel(void) { W.cancel = 1; }

void gb_worker_view(GbWorkerView *out) {
    plat_mutex_lock(&W.lock);
    *out = W.v;
    plat_mutex_unlock(&W.lock);
}

void gb_worker_reset(void) {
    plat_mutex_lock(&W.lock);
    if (W.v.inst_state != GB_ST_BUSY) W.v.inst_state = GB_ST_IDLE;
    if (W.v.remove_state != GB_ST_BUSY) W.v.remove_state = GB_ST_IDLE;
    plat_mutex_unlock(&W.lock);
}
