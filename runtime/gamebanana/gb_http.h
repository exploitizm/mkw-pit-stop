// HTTPS GETs for the GameBanana browser (gb_http.c), on the browser's worker thread only (gb_worker.c). One back end
// per platform, chosen at build time; nothing of it runs (no pool, socket or TLS context) until the first request:
//   PS5        ps5_gb_http.c: the system's libSceHttp + libSceSsl (TLS checked against the console's root
//              certificates), linked like the title's other system libraries, pools made on the first request
//   Linux/mac  gb_http_curl.c: the system's libcurl, opened with dlopen (no build dependency)
//   Windows    gb_http_win.c: WinHTTP
// Tests swap in their own back end (gb_http_set_backend). Every URL is checked against gb_api_url_allowed first, and
// redirects only follow to GameBanana's own hosts.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    GB_HTTP_OK = 0,
    GB_HTTP_ERR_UNAVAILABLE = -1,   // no HTTP library on this system
    GB_HTTP_ERR_NET = -2,           // DNS, connection, TLS or a read failed
    GB_HTTP_ERR_STATUS = -3,        // the server answered other than 200
    GB_HTTP_ERR_URL = -4,           // not a GameBanana URL
    GB_HTTP_ERR_BIG = -5,           // over the caller's limit
    GB_HTTP_ERR_CANCEL = -6,
    GB_HTTP_ERR_SINK = -7,          // the caller's sink refused the data (a write failed)
};

// Receives the body as it arrives; returns 0 to stop the transfer.
typedef int (*GbHttpSink)(void *ctx, const void *data, size_t n);

typedef struct {
    // GET url, following redirects (to GameBanana's hosts only); the body goes to sink. *length: the announced
    // Content-Length, -1 unknown, set before the first sink call when known. cancel polled at least every second.
    // GB_HTTP_OK, or a GB_HTTP_ERR_* with a detail for the log in err.
    int (*get)(const char *url, GbHttpSink sink, void *ctx, int64_t *length, const volatile int *cancel, char *err,
               size_t err_cap);
    void (*shutdown)(void);   // unloads what get loaded; may be NULL
} GbHttpBackend;

// The platform's back end (one of the three files defines it).
const GbHttpBackend *gb_http_platform(void);
// Tests: use b instead (NULL: back to the platform's).
void gb_http_set_backend(const GbHttpBackend *b);

// The whole body into a malloc'd buffer with a NUL after it, at most max bytes.
int gb_http_get_mem(const char *url, uint64_t max, char **out, size_t *n, const volatile int *cancel, char *err,
                    size_t err_cap);
// The body into path (written as path.part, renamed when complete and, when md5 is given, matching it), at most max
// bytes. progress(ctx, done, total) about every 64 KiB; total -1 when unknown.
int gb_http_download(const char *url, const char *path, uint64_t max, const char *md5,
                     void (*progress)(void *ctx, uint64_t done, int64_t total), void *ctx,
                     const volatile int *cancel, char *err, size_t err_cap);
// Unloads the platform's library (the worker, as it exits).
void gb_http_shutdown(void);

#ifdef __cplusplus
}
#endif
