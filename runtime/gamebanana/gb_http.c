// The GameBanana browser's GETs over whichever back end gb_http.h names: limits, the URL check, the body into memory
// or into a file with its MD5 checked.
#include "gb_http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gb_api.h"
#include "gb_hash.h"
#include "platform/platform.h"

static const GbHttpBackend *g_override;

void gb_http_set_backend(const GbHttpBackend *b) { g_override = b; }

static const GbHttpBackend *backend(void) { return g_override ? g_override : gb_http_platform(); }

void gb_http_shutdown(void) {
    const GbHttpBackend *b = gb_http_platform();
    if (b && b->shutdown) b->shutdown();
}

static int fetch(const char *url, GbHttpSink sink, void *ctx, int64_t *length, const volatile int *cancel, char *err,
                 size_t cap) {
    if (!gb_api_url_allowed(url)) {
        snprintf(err, cap, "not a GameBanana URL: %.120s", url ? url : "");
        return GB_HTTP_ERR_URL;
    }
    const GbHttpBackend *b = backend();
    if (!b || !b->get) {
        snprintf(err, cap, "no HTTP library on this system");
        return GB_HTTP_ERR_UNAVAILABLE;
    }
    *length = -1;
    err[0] = 0;
    return b->get(url, sink, ctx, length, cancel, err, cap);
}

typedef struct {
    char *buf;
    size_t n, cap;
    uint64_t max;
    int big;
} Mem;

static int mem_sink(void *ctx, const void *data, size_t n) {
    Mem *m = ctx;
    if (m->n + n > m->max) {
        m->big = 1;
        return 0;
    }
    if (m->n + n + 1 > m->cap) {
        size_t cap = m->cap ? m->cap : 16384;
        while (cap < m->n + n + 1) cap *= 2;
        char *p = realloc(m->buf, cap);
        if (!p) return 0;
        m->buf = p, m->cap = cap;
    }
    memcpy(m->buf + m->n, data, n);
    m->n += n;
    m->buf[m->n] = 0;
    return 1;
}

int gb_http_get_mem(const char *url, uint64_t max, char **out, size_t *n, const volatile int *cancel, char *err,
                    size_t err_cap) {
    Mem m = {NULL, 0, 0, max, 0};
    int64_t length;
    *out = NULL, *n = 0;
    int rc = fetch(url, mem_sink, &m, &length, cancel, err, err_cap);
    if (rc == GB_HTTP_OK && !m.buf) mem_sink(&m, "", 0);   // an empty body is still a buffer
    if (m.big) {
        rc = GB_HTTP_ERR_BIG;
        snprintf(err, err_cap, "the answer is over %llu bytes", (unsigned long long)max);
    }
    if (rc != GB_HTTP_OK || !m.buf) {
        free(m.buf);
        return rc != GB_HTTP_OK ? rc : GB_HTTP_ERR_SINK;
    }
    *out = m.buf, *n = m.n;
    return GB_HTTP_OK;
}

typedef struct {
    PlatAppend *f;
    GbMd5 md5;
    uint64_t done, max, last;
    const int64_t *length;
    void (*progress)(void *ctx, uint64_t done, int64_t total);
    void *ctx;
    int big, failed;
} FileSink;

static int file_sink(void *ctx, const void *data, size_t n) {
    FileSink *s = ctx;
    if (s->done + n > s->max || (*s->length > 0 && (uint64_t)*s->length > s->max)) {
        s->big = 1;
        return 0;
    }
    if (!plat_append_write(s->f, data, n)) {
        s->failed = 1;
        return 0;
    }
    gb_md5_update(&s->md5, data, n);
    s->done += n;
    if (s->progress && s->done - s->last >= (64u << 10)) {
        s->last = s->done;
        s->progress(s->ctx, s->done, *s->length);
    }
    return 1;
}

int gb_http_download(const char *url, const char *path, uint64_t max, const char *md5,
                     void (*progress)(void *ctx, uint64_t done, int64_t total), void *ctx,
                     const volatile int *cancel, char *err, size_t err_cap) {
    char part[PLAT_PATH_MAX * 2];
    if (snprintf(part, sizeof part, "%s.part", path) >= (int)sizeof part) {
        snprintf(err, err_cap, "the download's path is too long");
        return GB_HTTP_ERR_SINK;
    }
    int64_t length = -1;
    FileSink s = {plat_append_open(part), {0}, 0, max, 0, &length, progress, ctx, 0, 0};
    if (!s.f) {
        snprintf(err, err_cap, "cannot write %s", part);
        return GB_HTTP_ERR_SINK;
    }
    gb_md5_init(&s.md5);
    int rc = fetch(url, file_sink, &s, &length, cancel, err, err_cap);
    if (!plat_append_close(s.f) && rc == GB_HTTP_OK) {
        rc = GB_HTTP_ERR_SINK;
        snprintf(err, err_cap, "cannot write %s", part);
    }
    if (s.big) {
        rc = GB_HTTP_ERR_BIG;
        snprintf(err, err_cap, "the file is over %llu MiB", (unsigned long long)(max >> 20));
    } else if (s.failed) {
        rc = GB_HTTP_ERR_SINK;
        snprintf(err, err_cap, "cannot write %s", part);
    }
    if (rc == GB_HTTP_OK && length >= 0 && (uint64_t)length != s.done) {
        rc = GB_HTTP_ERR_NET;
        snprintf(err, err_cap, "the download stopped at %llu of %lld bytes", (unsigned long long)s.done,
                 (long long)length);
    }
    if (rc == GB_HTTP_OK && md5 && *md5) {
        char got[33];
        gb_md5_hex(&s.md5, got);
        if (strcmp(got, md5)) {
            rc = GB_HTTP_ERR_NET;
            snprintf(err, err_cap, "MD5 %s, GameBanana says %s", got, md5);
        }
    }
    if (rc == GB_HTTP_OK) {
        if (progress) progress(ctx, s.done, length >= 0 ? length : (int64_t)s.done);
        plat_fs_unlink(path);
        if (plat_fs_rename(part, path, 1) != PLAT_FS_OK) {
            rc = GB_HTTP_ERR_SINK;
            snprintf(err, err_cap, "cannot rename the download");
        }
    }
    if (rc != GB_HTTP_OK) plat_fs_unlink(part);
    return rc;
}
