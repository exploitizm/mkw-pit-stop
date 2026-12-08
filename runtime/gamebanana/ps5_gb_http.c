// The GameBanana browser's HTTPS on the PS5 (gb_http.h): the console's own libSceHttp over libSceSsl and libSceNet,
// linked like the title's other system libraries (libSceNet is already one: ps5_recv.c). Nothing of them runs until
// the browser makes its first request: the pools (libnet, SSL, HTTP) are made then and freed when the worker exits.
// TLS is libSceHttp's default: the server's certificate verified against the console's root certificates
// (SCE_HTTPS_FLAG_SERVER_VERIFY, on unless disabled; never disabled here). Redirects are followed by libSceHttp and
// checked in its redirect callback: only to GameBanana's own hosts.
//
// Why linked and not loaded by hand: the first console run (08/12/2026, eboot b78f434c) loaded the modules with
// sceKernelLoadStartModule, where sceKernelDlsym found no sceNetPoolCreate, and the failure path's
// sceKernelStopUnloadModule then pulled libSceSsl / libSceHttp out from under the process: a few seconds later the
// menu crashed on a corrupted ImGui draw list. System modules are never unloaded here.
//
// The prototypes are libSceHttp's public ones (the PS4 SDK's, which the PS5 keeps; the payload SDK's sce_stubs name
// every call used). Pool sizes are the PS4 samples': 16 KiB for libnet, 304 KiB for SSL, 256 KiB for HTTP.
#include <stdio.h>
#include <string.h>

#include "gb_api.h"
#include "gb_http.h"

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

typedef int (*RedirectFn)(int request, int32_t status, int32_t *method, const char *location, void *user);

int sceNetPoolCreate(const char *name, int size, int flags);
int sceNetPoolDestroy(int memid);
int sceSslInit(size_t pool_size);
int sceSslTerm(int ctx);
int sceHttpInit(int net_mem, int ssl_ctx, size_t pool_size);
int sceHttpTerm(int ctx);
int sceHttpCreateTemplate(int ctx, const char *user_agent, int http_ver, int auto_proxy);
int sceHttpDeleteTemplate(int tmpl);
int sceHttpCreateConnectionWithURL(int tmpl, const char *url, int keep_alive);
int sceHttpDeleteConnection(int conn);
int sceHttpCreateRequestWithURL(int conn, int32_t method, const char *url, uint64_t content_length);
int sceHttpDeleteRequest(int req);
int sceHttpSendRequest(int req, const void *data, size_t size);
int sceHttpGetStatusCode(int req, int *status);
int sceHttpGetResponseContentLength(int req, int *result, uint64_t *length);
int sceHttpReadData(int req, void *data, size_t size);
int sceHttpSetConnectTimeOut(int id, uint32_t usec);
int sceHttpSetRecvTimeOut(int id, uint32_t usec);
int sceHttpSetResolveTimeOut(int id, uint32_t usec);
int sceHttpSetAutoRedirect(int id, int enable);
int sceHttpSetRedirectCallback(int id, RedirectFn fn, void *user);

static struct {
    int pool, ssl, http, tmpl;   // ids, -1 none
} H = {-1, -1, -1, -1};

static void term(void) {
    if (H.tmpl >= 0) sceHttpDeleteTemplate(H.tmpl);
    if (H.http >= 0) sceHttpTerm(H.http);
    if (H.ssl >= 0) sceSslTerm(H.ssl);
    if (H.pool >= 0) sceNetPoolDestroy(H.pool);
    H.pool = H.ssl = H.http = H.tmpl = -1;
}

static int init(char *err, size_t cap) {
    if (H.tmpl >= 0) return 1;
    H.pool = sceNetPoolCreate("mkw-gamebanana", 16 << 10, 0);
    if (H.pool < 0) {
        snprintf(err, cap, "sceNetPoolCreate 0x%08x", (unsigned)H.pool);
        goto fail;
    }
    H.ssl = sceSslInit(304 << 10);
    if (H.ssl < 0) {
        snprintf(err, cap, "sceSslInit 0x%08x", (unsigned)H.ssl);
        goto fail;
    }
    H.http = sceHttpInit(H.pool, H.ssl, 256 << 10);
    if (H.http < 0) {
        snprintf(err, cap, "sceHttpInit 0x%08x", (unsigned)H.http);
        goto fail;
    }
    H.tmpl = sceHttpCreateTemplate(H.http, GB_USER_AGENT, 2 /* SCE_HTTP_VERSION_1_1 */, 1);
    if (H.tmpl < 0) {
        snprintf(err, cap, "sceHttpCreateTemplate 0x%08x", (unsigned)H.tmpl);
        goto fail;
    }
    sceHttpSetResolveTimeOut(H.tmpl, 10u * 1000000);
    sceHttpSetConnectTimeOut(H.tmpl, 15u * 1000000);
    sceHttpSetRecvTimeOut(H.tmpl, 30u * 1000000);
    sceHttpSetAutoRedirect(H.tmpl, 1);
    rt_log("gamebanana: libSceHttp ready (pool %d, ssl %d, http %d, template %d)", H.pool, H.ssl, H.http, H.tmpl);
    return 1;
fail:
    rt_log("gamebanana: HTTP setup failed: %s", err);
    term();
    return 0;
}

static int on_redirect(int request, int32_t status, int32_t *method, const char *location, void *user) {
    (void)request, (void)status, (void)method;
    int *refused = user;
    if (gb_api_url_allowed(location)) return 0;
    *refused = 1;
    return -1;   // refuse it: the request fails
}

static int ps5_get(const char *url, GbHttpSink sink, void *ctx, int64_t *length, const volatile int *cancel,
                   char *err, size_t cap) {
    if (!init(err, cap)) return GB_HTTP_ERR_UNAVAILABLE;
    int rc = GB_HTTP_ERR_NET, refused = 0;
    int conn = sceHttpCreateConnectionWithURL(H.tmpl, url, 1);
    int req = conn >= 0 ? sceHttpCreateRequestWithURL(conn, 0 /* GET */, url, 0) : -1;
    if (req < 0) {
        snprintf(err, cap, "cannot make the request (0x%08x)", (unsigned)(conn < 0 ? conn : req));
        goto done;
    }
    sceHttpSetRedirectCallback(req, on_redirect, &refused);
    int r = sceHttpSendRequest(req, NULL, 0);
    if (r < 0) {
        if (refused) {
            rc = GB_HTTP_ERR_URL;
            snprintf(err, cap, "redirected away from GameBanana");
        } else {
            snprintf(err, cap, "no answer from GameBanana (0x%08x): is the console online?", (unsigned)r);
        }
        goto done;
    }
    int status = 0;
    sceHttpGetStatusCode(req, &status);
    if (status != 200) {
        rc = GB_HTTP_ERR_STATUS;
        snprintf(err, cap, "HTTP %d", status);
        goto done;
    }
    int has = 0;
    uint64_t len = 0;
    if (sceHttpGetResponseContentLength(req, &has, &len) >= 0 && has == 0) *length = (int64_t)len;   // 0: known
    for (;;) {
        if (cancel && *cancel) {
            rc = GB_HTTP_ERR_CANCEL;
            snprintf(err, cap, "cancelled");
            goto done;
        }
        static char buf[64 << 10];   // the worker is the only caller
        int got = sceHttpReadData(req, buf, sizeof buf);
        if (got < 0) {
            snprintf(err, cap, "the download broke off (0x%08x)", (unsigned)got);
            goto done;
        }
        if (!got) break;
        if (!sink(ctx, buf, (size_t)got)) {
            rc = GB_HTTP_ERR_SINK;
            snprintf(err, cap, "the data could not be stored");
            goto done;
        }
    }
    rc = GB_HTTP_OK;
done:
    if (req >= 0) sceHttpDeleteRequest(req);
    if (conn >= 0) sceHttpDeleteConnection(conn);
    return rc;
}

// The worker's exit: the pools go, the libraries stay mapped (system modules are never unloaded, see the top).
static void ps5_shutdown(void) { term(); }

static const GbHttpBackend backend = {ps5_get, ps5_shutdown};

const GbHttpBackend *gb_http_platform(void) { return &backend; }
