// The GameBanana browser's HTTPS on Linux and macOS (gb_http.h): the system's libcurl, opened with dlopen the first time
// a request is made, so the runtime has no build or start-up dependency on it; without one the browser says so. The
// option numbers are curl's public ABI (curl/curl.h, stable since 7.x), declared here instead of including the header.
// TLS is curl's default: the peer and host name verified against the system's certificates.
#if !defined(__PROSPERO__) && !defined(_WIN32)
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#include "gb_api.h"
#include "gb_http.h"
#include "platform/platform.h"

typedef void CURL;
enum {
    OPT_WRITEDATA = 10001, OPT_URL = 10002, OPT_USERAGENT = 10018, OPT_WRITEFUNCTION = 20011, OPT_NOPROGRESS = 43,
    OPT_FAILONERROR = 45, OPT_FOLLOWLOCATION = 52, OPT_XFERINFODATA = 10057, OPT_MAXREDIRS = 68,
    OPT_CONNECTTIMEOUT = 78, OPT_LOW_SPEED_LIMIT = 19, OPT_LOW_SPEED_TIME = 20, OPT_NOSIGNAL = 99,
    OPT_PROTOCOLS = 181, OPT_REDIR_PROTOCOLS = 182, OPT_XFERINFOFUNCTION = 20219, OPT_ERRORBUFFER = 10010,
    PROTO_HTTPS = 2, INFO_RESPONSE_CODE = 0x200002, INFO_EFFECTIVE_URL = 0x100001,
    INFO_CONTENT_LENGTH_DOWNLOAD_T = 0x600000 + 15,
};

static struct {
    void *lib;
    int tried;
    CURL *(*easy_init)(void);
    int (*easy_setopt)(CURL *, int, ...);
    int (*easy_perform)(CURL *);
    int (*easy_getinfo)(CURL *, int, ...);
    void (*easy_cleanup)(CURL *);
    const char *(*easy_strerror)(int);
} C;

static int load(void) {
    if (C.lib) return 1;
    static const char *const names[] = {"libcurl.so.4", "libcurl-gnutls.so.4", "libcurl.so", "libcurl.4.dylib",
                                        "/usr/lib/libcurl.4.dylib"};
    for (size_t i = 0; i < sizeof names / sizeof *names && !C.lib; i++) C.lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!C.lib) return 0;
    *(void **)&C.easy_init = dlsym(C.lib, "curl_easy_init");
    *(void **)&C.easy_setopt = dlsym(C.lib, "curl_easy_setopt");
    *(void **)&C.easy_perform = dlsym(C.lib, "curl_easy_perform");
    *(void **)&C.easy_getinfo = dlsym(C.lib, "curl_easy_getinfo");
    *(void **)&C.easy_cleanup = dlsym(C.lib, "curl_easy_cleanup");
    *(void **)&C.easy_strerror = dlsym(C.lib, "curl_easy_strerror");
    if (!C.easy_init || !C.easy_setopt || !C.easy_perform || !C.easy_getinfo || !C.easy_cleanup) {
        dlclose(C.lib);
        memset(&C, 0, sizeof C);
        return 0;
    }
    return 1;
}

typedef struct {
    CURL *h;
    GbHttpSink sink;
    void *ctx;
    int64_t *length;
    const volatile int *cancel;
    int refused, cancelled, checked;
} Xfer;

static size_t on_write(char *data, size_t size, size_t n, void *user) {
    Xfer *x = user;
    if (!x->checked) {   // the first byte comes after the last redirect: where it comes from is now known
        x->checked = 1;
        const char *eff = NULL;
        if (!C.easy_getinfo(x->h, INFO_EFFECTIVE_URL, &eff) && eff && !gb_api_url_allowed(eff)) {
            x->refused = 1;
            return 0;
        }
        int64_t len = -1;   // curl_off_t
        if (!C.easy_getinfo(x->h, INFO_CONTENT_LENGTH_DOWNLOAD_T, &len) && len >= 0) *x->length = len;
    }
    if (x->cancel && *x->cancel) {
        x->cancelled = 1;
        return 0;
    }
    return x->sink(x->ctx, data, size * n) ? size * n : 0;
}

static int on_progress(void *user, int64_t a, int64_t b, int64_t c, int64_t d) {
    (void)a, (void)b, (void)c, (void)d;
    Xfer *x = user;
    if (x->cancel && *x->cancel) x->cancelled = 1;
    return x->cancelled;
}

static int curl_get(const char *url, GbHttpSink sink, void *ctx, int64_t *length, const volatile int *cancel,
                    char *err, size_t cap) {
    if (!load()) {
        snprintf(err, cap, "libcurl is not installed");
        return GB_HTTP_ERR_UNAVAILABLE;
    }
    CURL *h = C.easy_init();
    if (!h) {
        snprintf(err, cap, "curl_easy_init failed");
        return GB_HTTP_ERR_UNAVAILABLE;
    }
    Xfer x = {h, sink, ctx, length, cancel, 0, 0, 0};
    char ebuf[256] = "";
    C.easy_setopt(h, OPT_URL, url);
    C.easy_setopt(h, OPT_USERAGENT, GB_USER_AGENT);
    C.easy_setopt(h, OPT_ERRORBUFFER, ebuf);
    C.easy_setopt(h, OPT_WRITEFUNCTION, on_write);
    C.easy_setopt(h, OPT_WRITEDATA, &x);
    C.easy_setopt(h, OPT_NOPROGRESS, 0L);
    C.easy_setopt(h, OPT_XFERINFOFUNCTION, on_progress);
    C.easy_setopt(h, OPT_XFERINFODATA, &x);
    C.easy_setopt(h, OPT_FOLLOWLOCATION, 1L);
    C.easy_setopt(h, OPT_MAXREDIRS, 5L);
    C.easy_setopt(h, OPT_PROTOCOLS, (long)PROTO_HTTPS);
    C.easy_setopt(h, OPT_REDIR_PROTOCOLS, (long)PROTO_HTTPS);
    C.easy_setopt(h, OPT_CONNECTTIMEOUT, 15L);
    C.easy_setopt(h, OPT_LOW_SPEED_LIMIT, 1L);   // under a byte a second for 30 s: the connection is gone
    C.easy_setopt(h, OPT_LOW_SPEED_TIME, 30L);
    C.easy_setopt(h, OPT_NOSIGNAL, 1L);
    int res = C.easy_perform(h);
    long code = 0;
    C.easy_getinfo(h, INFO_RESPONSE_CODE, &code);
    C.easy_cleanup(h);
    if (x.refused) {
        snprintf(err, cap, "redirected away from GameBanana");
        return GB_HTTP_ERR_URL;
    }
    if (x.cancelled) {
        snprintf(err, cap, "cancelled");
        return GB_HTTP_ERR_CANCEL;
    }
    if (res == 23) {   // CURLE_WRITE_ERROR: our sink stopped it
        snprintf(err, cap, "the data could not be stored");
        return GB_HTTP_ERR_SINK;
    }
    if (res) {
        snprintf(err, cap, "%s", ebuf[0] ? ebuf : C.easy_strerror ? C.easy_strerror(res) : "curl failed");
        return GB_HTTP_ERR_NET;
    }
    if (code != 200) {
        snprintf(err, cap, "HTTP %ld", code);
        return GB_HTTP_ERR_STATUS;
    }
    return GB_HTTP_OK;
}

static void curl_shutdown(void) {
    if (C.lib) dlclose(C.lib);
    memset(&C, 0, sizeof C);
}

static const GbHttpBackend backend = {curl_get, curl_shutdown};

const GbHttpBackend *gb_http_platform(void) { return &backend; }
#else
typedef int gb_http_curl_unused;   // not this platform's back end (ISO C wants a declaration)
#endif
