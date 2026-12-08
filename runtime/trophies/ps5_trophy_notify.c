// PS5 trophy notifications (ps5_trophy_notify.h). Everything here runs on the trophy engine's worker thread (or the
// probe's), never on a game thread; the engine spaces two toasts spacing_ms apart (4 s: one toast's time on screen).
//
// Two system calls, both exported by the SDK's stubs (build/ps5-game/title/.deps/native/ps5-payload-sdk/target/lib,
// checked 08/12/2026) and linked --as-needed by the title's link (link-title.sh), so a call makes the library NEEDED:
// - libSceNotification's sceNotificationSend(user id, logged, JSON payload): the toast with a title, a sub-line and
//   an icon that the system's own features show. The ABI facts (the prototype, 0xFE as the system's user id, the
//   payload's keys: rawData.viewTemplateType "InteractiveToastTemplateB", viewData.icon {type Url|Predefined},
//   message.body, subMessage.body, platformViews.previewDisabled, localNotificationId) are from two public callers:
//   the payload SDK's samples/notify (GPL-3: facts only) and PS5-Lapy-JB-Daemon 57fcc19 source/main.cpp (MIT); the
//   payload below is written here. Whether a title process may call it is the console's to say: its first refusal is
//   logged once with the code and the kernel's request is used from then on.
// - libkernel's sceKernelSendNotificationRequest(device 0, request, 3120, blocking 0), the request's layout written
//   from the publicly documented ABI (OrbisNotificationRequest). Retail firmware shows it as a text-only "Debug:" toast
//   and ignores its icon (console, 08/12/2026, every URI form): the fallback.
//
// The badge: the system UI is another process, which cannot see the title's /app0 mount (a ShadowMount of its
// folder), so the badges are written under /data, which it can read; which form it takes is the console's to say
// (MKW_TROPHIES=probe sends each one, labelled).
// SPDX-License-Identifier: MIT
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE)
#define _POSIX_C_SOURCE 200809L   // gmtime_r under a plain -std=c11
#endif
#include "ps5_trophy_notify.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "trophy_icons.h"

int sceKernelSendNotificationRequest(int device, Ps5NotificationRequest *request, size_t size, int blocking);
// Only with PS5_TROPHY_RICH: a title process does not get libSceNotification loaded (console, 08/12/2026, eboot
// 2ecb1ade: the import stayed 0 and the first call jumped to address 0, exit 71), and the SDK's packaging refuses an
// undefined import (a weak one too), so a title is built without the call and uses the kernel's toast. A process that
// has the library (a payload, a later firmware) defines PS5_TROPHY_RICH.
#ifdef PS5_TROPHY_RICH
int sceNotificationSend(int user_id, bool logged, const char *payload);
#endif

#define SYSTEM_USER 0xFE        // the system's user id: the toast is not one user's
#define PAYLOAD_MAX 4096        // two copies of the texts (the toast and its preview-disabled view) and the icon
#define RICH_MISSING ((int)0x80020002)   // returned when the import did not resolve (SCE's ENOENT, not the system's)

#define COMPANION_MS 1500       // the companion answers at once; a stuck one costs the worker this, not the game

#ifdef PS5_TROPHY_RICH
int ps5_trophy_rich_available(void) { return 1; }
#else
int ps5_trophy_rich_available(void) { return 0; }
static int sceNotificationSend(int user_id, bool logged, const char *payload) {   // never called: deliver checks
    (void)user_id, (void)logged, (void)payload;
    return RICH_MISSING;
}
#endif

#define SYSTEM_ICON "cxml://psnotification/tex_icon_system"
#define BADGE_PX 128

static Ps5TrophyNotifyConfig cfg;
static char icon_dir[512], icon_url_dir[512];
static int badges;   // 0: not written yet, 1 written, -1 failed (not tried again)
static int rich_off;  // sceNotificationSend refused once: the kernel's request from then on
static int companion_up = -1;   // the companion's state at the last try (-1 never tried), logged when it changes
static unsigned sent; // toasts sent, for localNotificationId

// mkdir -p; 1 when the folder is there
static int make_dirs(const char *path) {
    char p[512];
    if (snprintf(p, sizeof p, "%s", path) >= (int)sizeof p) return 0;
    for (char *s = p + 1; *s; s++)
        if (*s == '/') {
            *s = 0;
            mkdir(p, 0755);
            *s = '/';
        }
    struct stat st;
    return (mkdir(p, 0755) == 0 || errno == EEXIST) && stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

void ps5_trophy_notify_setup(const Ps5TrophyNotifyConfig *config) {
    cfg = *config;
    icon_dir[0] = 0;
    if (config->icon_dir) snprintf(icon_dir, sizeof icon_dir, "%s", config->icon_dir);
    cfg.icon_dir = icon_dir[0] ? icon_dir : NULL;
    icon_url_dir[0] = 0;
    if (config->icon_url_dir) snprintf(icon_url_dir, sizeof icon_url_dir, "%s", config->icon_url_dir);
    cfg.icon_url_dir = icon_url_dir[0] ? icon_url_dir : NULL;
    badges = 0, rich_off = 0, companion_up = -1;
}

int ps5_trophy_badges(void) {
    if (badges) return badges > 0;
    if (!cfg.icon_dir || !make_dirs(cfg.icon_dir)) return badges = -1, 0;
    int ok = 1;
    for (int g = 0; g < TROPHY_GRADES; g++) {
        char path[600];
        snprintf(path, sizeof path, "%s/%s.png", cfg.icon_dir, trophy_grade_name((TrophyGrade)g));
        ok &= trophy_icon_write(path, (TrophyGrade)g, BADGE_PX);
    }
    badges = ok ? 1 : -1;
    return ok;
}

void ps5_trophy_format(const TrophyDef *def, char *out, size_t cap) {
    snprintf(out, cap, "[%s Trophy] %s%s%s", trophy_grade_label(def->grade), def->title,
             def->description && def->description[0] ? "\n" : "", def->description ? def->description : "");
}

void ps5_trophy_icon_uri(Ps5TrophyIconStyle style, TrophyGrade grade, char *out, size_t cap) {
    out[0] = 0;
    if (style == PS5_TROPHY_ICON_SYSTEM) snprintf(out, cap, "%s", SYSTEM_ICON);
    else if (style == PS5_TROPHY_ICON_NONE || !cfg.icon_dir) return;
    else snprintf(out, cap, "%s%s/%s.png", style == PS5_TROPHY_ICON_FILE_URI ? "file://" : "",
                  cfg.icon_url_dir ? cfg.icon_url_dir : cfg.icon_dir, trophy_grade_name(grade));
}

int ps5_trophy_notify_send(const char *message, const char *icon_uri) {
    static Ps5NotificationRequest req;   // 3 KB: off the worker's stack; one sender (the engine's worker, or the probe)
    memset(&req, 0, sizeof req);
    req.target_id = -1;
    snprintf(req.message, sizeof req.message, "%s", message);
    if (icon_uri && icon_uri[0]) {
        req.use_icon_image_uri = 1;
        snprintf(req.icon_uri, sizeof req.icon_uri, "%s", icon_uri);
    }
    return sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
}

// ---- sceNotificationSend

typedef struct { char *p; size_t n, cap; int over; } Out;

static void put(Out *o, const char *s) {
    size_t n = strlen(s);
    if (o->n + n >= o->cap) o->over = 1;
    if (o->over) return;
    memcpy(o->p + o->n, s, n + 1);
    o->n += n;
}

// A JSON string: quotes, backslashes and control characters escaped; UTF-8 passes through
static void put_string(Out *o, const char *s) {
    put(o, "\"");
    for (; s && *s; s++) {
        unsigned char ch = (unsigned char)*s;
        char e[8];
        if (ch == '"' || ch == '\\') e[0] = '\\', e[1] = (char)ch, e[2] = 0;
        else if (ch < 0x20) snprintf(e, sizeof e, "\\u%04x", ch);
        else e[0] = (char)ch, e[1] = 0;
        put(o, e);
    }
    put(o, "\"");
}

static void put_view(Out *o, const char *title, const char *sub, const char *icon_type, const char *icon) {
    put(o, "{");
    if (icon_type && icon && icon[0]) {
        int url = !strcmp(icon_type, "Url");
        put(o, "\"icon\":{\"type\":");
        put_string(o, icon_type);
        put(o, url ? ",\"parameters\":{\"url\":" : ",\"parameters\":{\"icon\":");
        put_string(o, icon);
        put(o, "}},");
    }
    put(o, "\"message\":{\"body\":");
    put_string(o, title);
    put(o, "}");
    if (sub && sub[0]) {
        put(o, ",\"subMessage\":{\"body\":");
        put_string(o, sub);
        put(o, "}");
    }
    put(o, "}");
}

int ps5_trophy_rich_payload(const char *title, const char *sub, const char *icon_type, const char *icon, char *out,
                            size_t cap) {
    Out o = {out, 0, cap, cap == 0};
    if (cap) out[0] = 0;
    char id[32], when[40] = "";
    time_t now = time(NULL);
    struct tm tm;
    if (gmtime_r(&now, &tm)) strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%S.000Z", &tm);
    snprintf(id, sizeof id, "%u", (unsigned)now * 16u + (sent++ & 15u));   // unique per toast: one per 4 s at most
    put(&o, "{\"rawData\":{\"viewTemplateType\":\"InteractiveToastTemplateB\",\"channelType\":\"Downloads\","
            "\"useCaseId\":\"IDC\",\"toastOverwriteType\":\"No\",\"isImmediate\":true,\"priority\":100,"
            "\"viewData\":");
    put_view(&o, title, sub, icon_type, icon);
    put(&o, ",\"platformViews\":{\"previewDisabled\":{\"viewData\":");
    put_view(&o, title, NULL, icon_type, icon);
    put(&o, "}}}");
    if (when[0]) {
        put(&o, ",\"createdDateTime\":");
        put_string(&o, when);
    }
    put(&o, ",\"localNotificationId\":");
    put_string(&o, id);
    put(&o, "}");
    if (o.over) {
        if (cap) out[0] = 0;
        return -1;
    }
    return (int)o.n;
}

// ---- the companion payload (tools/ps5/trophy_companion.c): sceNotificationSend in a process that has it

#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL   // a companion gone mid-line must not raise SIGPIPE in the title
#else
#define SEND_FLAGS 0
#endif

// One command line to the companion on 127.0.0.1:port and its one-line answer into out. 1 when it answered.
static int companion_call(const char *head, const char *body, char *out, size_t cap) {
    out[0] = 0;
    if (!cfg.companion_port) return 0;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return 0;
    struct timeval tv = {COMPANION_MS / 1000, (COMPANION_MS % 1000) * 1000};
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(cfg.companion_port);
    a.sin_addr.s_addr = htonl(0x7f000001u);   // 127.0.0.1: the companion listens there only
    int ok = connect(s, (struct sockaddr *)&a, sizeof a) == 0;   // refused at once when nothing listens
    const char *parts[3] = {head, body ? body : "", "\n"};
    for (int i = 0; ok && i < 3; i++)
        for (size_t off = 0, n = strlen(parts[i]); ok && off < n;) {
            ssize_t w = send(s, parts[i] + off, n - off, SEND_FLAGS);
            ok = w > 0, off += w > 0 ? (size_t)w : 0;
        }
    size_t n = 0;
    while (ok && n + 1 < cap) {
        ssize_t r = recv(s, out + n, cap - 1 - n, 0);
        if (r <= 0) break;
        n += (size_t)r;
        out[n] = 0;
        if (memchr(out, '\n', n)) break;
    }
    close(s);
    char *nl = strchr(out, '\n');
    if (nl) *nl = 0;
    return ok && nl != NULL;
}

int ps5_trophy_companion_ping(char *answer, size_t cap) {
    return companion_call("ping", NULL, answer, cap) && !strncmp(answer, "ok trophy-companion", 19);
}

static void log_companion(int up) {
    if (up == companion_up) return;
    companion_up = up;
    if (!cfg.log) return;
    char line[160];
    snprintf(line, sizeof line, up ? "trophies: the trophy companion on 127.0.0.1:%u shows the toasts"
                                    : "trophies: no trophy companion on 127.0.0.1:%u: the kernel's debug toast",
             (unsigned)cfg.companion_port);
    cfg.log(line);
}

// A payload to sceNotificationSend: in this process with PS5_TROPHY_RICH, else through the companion. The system's
// return code; *answered 0 when nothing could take it (no library here, no companion listening)
static int deliver(const char *payload, int *answered) {
    if (ps5_trophy_rich_available()) {
        *answered = 1;
        return sceNotificationSend(SYSTEM_USER, true, payload);
    }
    char reply[96];
    *answered = companion_call("toast ", payload, reply, sizeof reply);
    if (cfg.companion_port) log_companion(*answered);
    if (!*answered) return RICH_MISSING;
    unsigned rc = 0;
    if (sscanf(reply, "rc 0x%x", &rc) != 1) return RICH_MISSING;   // "err ...": refused by the companion
    return (int)rc;
}

// The icon a style gives a grade, as sceNotificationSend's type and value; *type NULL for none
static void rich_icon(Ps5TrophyIconStyle style, TrophyGrade grade, const char **type, char *icon, size_t cap) {
    *type = NULL, icon[0] = 0;
    if (style == PS5_TROPHY_ICON_SYSTEM) {
        *type = "Predefined";
        snprintf(icon, cap, "%s", cfg.predefined_icon && cfg.predefined_icon[0] ? cfg.predefined_icon : "trophy");
        return;
    }
    ps5_trophy_icon_uri(style, grade, icon, cap);
    if (icon[0]) *type = "Url";
}

enum { RICH_SKIPPED, RICH_ANSWERED, RICH_NO_ROUTE };

// The toast through sceNotificationSend: its return code, and in *state RICH_ANSWERED (the system's answer),
// RICH_NO_ROUTE (no library in this process and no companion: not a refusal, tried again next time) or RICH_SKIPPED
// (the payload did not fit: our limit; that trophy alone goes the kernel's way)
static int trophy_payload(const char *title, const char *sub, const char *type, const char *icon, char *out,
                          size_t cap);

static int rich_send_look(Ps5TrophyLook look, const char *title, const char *sub, const char *type, const char *icon,
                          int *state) {
    static char payload[PAYLOAD_MAX];   // off the worker's stack; one sender (the engine's worker, or the probe)
    int n = look == PS5_TROPHY_LOOK_TROPHY ? trophy_payload(title, sub, type, icon, payload, sizeof payload)
                                           : ps5_trophy_rich_payload(title, sub, type, icon, payload, sizeof payload);
    if (n < 0) return *state = RICH_SKIPPED, -1;
    int answered, rc = deliver(payload, &answered);
    *state = answered ? RICH_ANSWERED : RICH_NO_ROUTE;
    return rc;
}

static int rich_send(const char *title, const char *sub, const char *type, const char *icon, int *state) {
    return rich_send_look(cfg.look, title, sub, type, icon, state);
}

int ps5_trophy_rich_send(const char *title, const char *sub, Ps5TrophyIconStyle style, TrophyGrade grade) {
    const char *type;
    char icon[640];
    if (style == PS5_TROPHY_ICON_FILE_URI || style == PS5_TROPHY_ICON_PATH) ps5_trophy_badges();
    rich_icon(style, grade, &type, icon, sizeof icon);
    int state;
    return rich_send(title, sub, type, icon, &state);
}

// The system's trophy toast as homebrew describes it: viewTemplateType "InteractiveToastTrophy", channel "Trophies",
// use case "NUC55", bundle "local:Trophy", U+F8E1 (the system font's cup) before the name. Its icons there were the
// installed trophy set's (trp2://), which a homebrew title has none of: here the badge or a system icon. Shown by the
// console as a trophy toast (09/12/2026, through the companion).
static int trophy_payload(const char *title, const char *sub, const char *type, const char *icon, char *out,
                          size_t cap) {
    char name[400];
    snprintf(name, sizeof name, "\xef\xa3\xa1%s", title);
    Out o = {out, 0, cap, cap == 0};
    put(&o, "{\"rawData\":{\"bundleName\":\"local:Trophy\",\"viewTemplateType\":\"InteractiveToastTrophy\","
            "\"channelType\":\"Trophies\",\"useCaseId\":\"NUC55\",\"toastOverwriteType\":\"No\","
            "\"isImmediate\":true,\"priority\":1,\"viewData\":");
    put_view(&o, name, sub, type, icon);
    put(&o, "},\"localNotificationId\":");
    char id[32];
    snprintf(id, sizeof id, "%u", (unsigned)time(NULL) * 16u + (sent++ & 15u));
    put_string(&o, id);
    put(&o, "}");
    return o.over ? -1 : (int)o.n;
}

int ps5_trophy_probe(int i, char *what, size_t cap) {
    // url: the badge named by icon_url_dir (as the system UI sees the folder) rather than icon_dir (as the title does)
    static const struct {
        Ps5TrophyLook look;
        Ps5TrophyIconStyle style;
        TrophyGrade grade;
        int url;
        const char *predefined, *form;
    } forms[] = {
        {PS5_TROPHY_LOOK_TROPHY, PS5_TROPHY_ICON_PATH, TROPHY_BRONZE, 1, NULL, "trophy toast, badge path (url dir)"},
        {PS5_TROPHY_LOOK_TROPHY, PS5_TROPHY_ICON_FILE_URI, TROPHY_SILVER, 1, NULL,
         "trophy toast, badge file:// (url dir)"},
        {PS5_TROPHY_LOOK_TOAST, PS5_TROPHY_ICON_PATH, TROPHY_GOLD, 1, NULL, "plain toast, badge path (url dir)"},
        {PS5_TROPHY_LOOK_TROPHY, PS5_TROPHY_ICON_SYSTEM, TROPHY_PLATINUM, 1, "trophy",
         "trophy toast, system icon trophy"},
        {PS5_TROPHY_LOOK_TROPHY, PS5_TROPHY_ICON_PATH, TROPHY_GOLD, 0, NULL, "trophy toast, badge path (title's dir)"},
    };
    _Static_assert(sizeof forms / sizeof *forms == PS5_TROPHY_PROBES, "one form per probe");
    if (i < 0 || i >= PS5_TROPHY_PROBES) return -1;
    const char *keep_pre = cfg.predefined_icon, *keep_url = cfg.icon_url_dir;
    char title[96], sub[160], icon[640];
    const char *type;
    snprintf(title, sizeof title, "Trophy probe %d/%d", i + 1, PS5_TROPHY_PROBES);
    snprintf(sub, sizeof sub, "%s Trophy - %s", trophy_grade_label(forms[i].grade), forms[i].form);
    snprintf(what, cap, "%s", forms[i].form);
    cfg.predefined_icon = forms[i].predefined;
    if (!forms[i].url) cfg.icon_url_dir = NULL;
    if (forms[i].style == PS5_TROPHY_ICON_FILE_URI || forms[i].style == PS5_TROPHY_ICON_PATH) ps5_trophy_badges();
    rich_icon(forms[i].style, forms[i].grade, &type, icon, sizeof icon);
    int state, rc = rich_send_look(forms[i].look, title, sub, type, icon, &state);
    cfg.predefined_icon = keep_pre, cfg.icon_url_dir = keep_url;
    return rc;
}

// ---- the TrophyNotifyFn

// The icon for a trophy in the config's style: the set's own file in icon_dir when it is there, else the grade's
// badge; the system's icon when the badges cannot be written
static Ps5TrophyIconStyle trophy_icon(const TrophyDef *def, char *icon, size_t cap) {
    Ps5TrophyIconStyle style = cfg.icon_style;
    int file_style = style == PS5_TROPHY_ICON_FILE_URI || style == PS5_TROPHY_ICON_PATH;
    if (file_style && !ps5_trophy_badges()) style = PS5_TROPHY_ICON_SYSTEM, file_style = 0;
    char own[600];
    struct stat st;
    if (file_style && def->icon_name && def->icon_name[0] &&
        snprintf(own, sizeof own, "%s/%s", cfg.icon_dir, def->icon_name) < (int)sizeof own && stat(own, &st) == 0)
        snprintf(icon, cap, "%s%s/%s", style == PS5_TROPHY_ICON_FILE_URI ? "file://" : "",
                 cfg.icon_url_dir ? cfg.icon_url_dir : cfg.icon_dir, def->icon_name);
    else
        ps5_trophy_icon_uri(style, def->grade, icon, cap);
    return style;
}

int ps5_trophy_notify(void *ctx, const TrophySet *set, const TrophyDef *def, const TrophyState *state) {
    (void)ctx;
    char icon[640];
    Ps5TrophyIconStyle style = trophy_icon(def, icon, sizeof icon);
    if (cfg.toast == PS5_TROPHY_TOAST_RICH && !rich_off) {
        char sub[1200];
        snprintf(sub, sizeof sub, "%s Trophy%s%s", trophy_grade_label(def->grade),
                 def->description && def->description[0] ? " \xc2\xb7 " : "", def->description ? def->description : "");
        const char *type = NULL;
        char named[640];
        if (style == PS5_TROPHY_ICON_SYSTEM) rich_icon(style, def->grade, &type, named, sizeof named);
        else if (icon[0]) type = "Url";
        int how, rc = rich_send(def->title, sub, type, style == PS5_TROPHY_ICON_SYSTEM ? named : icon, &how);
        if (how == RICH_ANSWERED && rc == 0) return 0;
        if (how == RICH_ANSWERED) rich_off = 1;   // once: what the system refuses it refuses every time
        if (how == RICH_ANSWERED && cfg.log) {
            char line[160];
            snprintf(line, sizeof line,
                     "trophies: sceNotificationSend refused (0x%08x): the kernel's debug toast from now on",
                     (unsigned)rc);
            cfg.log(line);
        }
    }
    char text[1024];
    ps5_trophy_format(def, text, sizeof text);
    if (style == PS5_TROPHY_ICON_SYSTEM) ps5_trophy_icon_uri(style, def->grade, icon, sizeof icon);
    int rc = ps5_trophy_notify_send(text, icon);
    if (rc != 0 && cfg.fallback) cfg.fallback(cfg.fallback_ctx, set, def, state);
    return rc;
}
