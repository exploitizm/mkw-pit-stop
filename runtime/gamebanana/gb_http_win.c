// The GameBanana browser's HTTPS on Windows (gb_http.h): WinHTTP, loaded with LoadLibrary the first time a request is
// made (no link-time dependency). TLS is WinHTTP's default: the certificate and host name checked against the
// Windows certificate store. Redirects are followed by WinHTTP; the final URL is checked against GameBanana's hosts
// before the body is read.
#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <string.h>

#include "gb_api.h"
#include "gb_http.h"

static struct {
    HMODULE lib;
    HINTERNET(WINAPI *Open)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
    HINTERNET(WINAPI *Connect)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD);
    HINTERNET(WINAPI *OpenRequest)(HINTERNET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR *, DWORD);
    BOOL(WINAPI *SendRequest)(HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
    BOOL(WINAPI *ReceiveResponse)(HINTERNET, LPVOID);
    BOOL(WINAPI *QueryHeaders)(HINTERNET, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD);
    BOOL(WINAPI *QueryOption)(HINTERNET, DWORD, LPVOID, LPDWORD);
    BOOL(WINAPI *ReadData)(HINTERNET, LPVOID, DWORD, LPDWORD);
    BOOL(WINAPI *SetTimeouts)(HINTERNET, int, int, int, int);
    BOOL(WINAPI *CloseHandle)(HINTERNET);
    BOOL(WINAPI *CrackUrl)(LPCWSTR, DWORD, DWORD, LPURL_COMPONENTS);
} W;

static int load(void) {
    if (W.lib) return 1;
    W.lib = LoadLibraryW(L"winhttp.dll");
    if (!W.lib) return 0;
#define SYM(field, name) *(FARPROC *)&W.field = GetProcAddress(W.lib, name)
    SYM(Open, "WinHttpOpen");
    SYM(Connect, "WinHttpConnect");
    SYM(OpenRequest, "WinHttpOpenRequest");
    SYM(SendRequest, "WinHttpSendRequest");
    SYM(ReceiveResponse, "WinHttpReceiveResponse");
    SYM(QueryHeaders, "WinHttpQueryHeaders");
    SYM(QueryOption, "WinHttpQueryOption");
    SYM(ReadData, "WinHttpReadData");
    SYM(SetTimeouts, "WinHttpSetTimeouts");
    SYM(CloseHandle, "WinHttpCloseHandle");
    SYM(CrackUrl, "WinHttpCrackUrl");
#undef SYM
    if (!W.Open || !W.Connect || !W.OpenRequest || !W.SendRequest || !W.ReceiveResponse || !W.QueryHeaders ||
        !W.QueryOption || !W.ReadData || !W.SetTimeouts || !W.CloseHandle || !W.CrackUrl) {
        FreeLibrary(W.lib);
        memset(&W, 0, sizeof W);
        return 0;
    }
    return 1;
}

static int win_get(const char *url, GbHttpSink sink, void *ctx, int64_t *length, const volatile int *cancel,
                   char *err, size_t cap) {
    if (!load()) {
        snprintf(err, cap, "WinHTTP is not available");
        return GB_HTTP_ERR_UNAVAILABLE;
    }
    wchar_t wurl[1024], host[128], path[1024];
    if (!MultiByteToWideChar(CP_UTF8, 0, url, -1, wurl, 1024)) {
        snprintf(err, cap, "the URL is too long");
        return GB_HTTP_ERR_URL;
    }
    URL_COMPONENTS uc = {sizeof uc};
    uc.lpszHostName = host, uc.dwHostNameLength = 128;
    uc.lpszUrlPath = path, uc.dwUrlPathLength = 1024;
    wchar_t extra[1024];
    uc.lpszExtraInfo = extra, uc.dwExtraInfoLength = 1024;
    if (!W.CrackUrl(wurl, 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) {
        snprintf(err, cap, "not an https URL");
        return GB_HTTP_ERR_URL;
    }
    if (wcslen(path) + wcslen(extra) + 1 > 1024) {
        snprintf(err, cap, "the URL is too long");
        return GB_HTTP_ERR_URL;
    }
    wcscat(path, extra);
    int rc = GB_HTTP_ERR_NET;
    HINTERNET s = NULL, c = NULL, r = NULL;
    s = W.Open(GB_USER_AGENT_W, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, NULL, NULL, 0);
    if (!s) goto fail;
    W.SetTimeouts(s, 15000, 15000, 30000, 30000);
    c = W.Connect(s, host, uc.nPort, 0);
    if (!c) goto fail;
    r = W.OpenRequest(c, L"GET", path, NULL, NULL, NULL, WINHTTP_FLAG_SECURE);
    if (!r || !W.SendRequest(r, NULL, 0, NULL, 0, 0, 0) || !W.ReceiveResponse(r, NULL)) goto fail;
    {
        wchar_t eff[1024];
        DWORD n = sizeof eff;
        char eff8[1024];
        if (!W.QueryOption(r, WINHTTP_OPTION_URL, eff, &n) ||
            !WideCharToMultiByte(CP_UTF8, 0, eff, -1, eff8, sizeof eff8, NULL, NULL) || !gb_api_url_allowed(eff8)) {
            rc = GB_HTTP_ERR_URL;
            snprintf(err, cap, "redirected away from GameBanana");
            goto done;
        }
    }
    DWORD status = 0, n = sizeof status;
    W.QueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &status, &n, NULL);
    if (status != 200) {
        rc = GB_HTTP_ERR_STATUS;
        snprintf(err, cap, "HTTP %lu", (unsigned long)status);
        goto done;
    }
    wchar_t len[32];
    n = sizeof len;
    if (W.QueryHeaders(r, WINHTTP_QUERY_CONTENT_LENGTH, NULL, len, &n, NULL)) *length = _wtoi64(len);
    for (;;) {
        if (cancel && *cancel) {
            rc = GB_HTTP_ERR_CANCEL;
            snprintf(err, cap, "cancelled");
            goto done;
        }
        char buf[65536];
        DWORD got = 0;
        if (!W.ReadData(r, buf, sizeof buf, &got)) goto fail;
        if (!got) break;
        if (!sink(ctx, buf, got)) {
            rc = GB_HTTP_ERR_SINK;
            snprintf(err, cap, "the data could not be stored");
            goto done;
        }
    }
    rc = GB_HTTP_OK;
    goto done;
fail:
    snprintf(err, cap, "WinHTTP error %lu", (unsigned long)GetLastError());
done:
    if (r) W.CloseHandle(r);
    if (c) W.CloseHandle(c);
    if (s) W.CloseHandle(s);
    return rc;
}

static void win_shutdown(void) {
    if (W.lib) FreeLibrary(W.lib);
    memset(&W, 0, sizeof W);
}

static const GbHttpBackend backend = {win_get, win_shutdown};

const GbHttpBackend *gb_http_platform(void) { return &backend; }
#else
typedef int gb_http_win_unused;   // not this platform's back end (ISO C wants a declaration)
#endif
