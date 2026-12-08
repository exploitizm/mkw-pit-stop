// PS5 trophy notifications (ps5_trophy_notify.h). libkernel's sceKernelSendNotificationRequest(device 0, request,
// 3120, blocking 0) asks the system UI for the banner every PS5 shows in the top corner; the SDK's libkernel stub
// exports it (build/ps5-game/title/.deps/native/ps5-payload-sdk/target/lib/libkernel.so, checked 08/12/2026). The
// request's layout is written here from the publicly documented ABI (OrbisNotificationRequest; no code taken from any
// project). It runs on the trophy engine's worker thread, so the game never waits for the system UI; the engine
// spaces two banners trophy_engine_configure's spacing_ms apart (4 s: one banner's time on screen).
//
// The badge: the system UI is another process, which cannot see the title's /app0 mount (a ShadowMount of its
// folder), so the badges are written under /data, which it can read; which URI form it takes is the console's to
// say (MKW_TROPHIES=probe sends each one, labelled).
// SPDX-License-Identifier: MIT
#include "ps5_trophy_notify.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "trophy_icons.h"

int sceKernelSendNotificationRequest(int device, Ps5NotificationRequest *request, size_t size, int blocking);

#define SYSTEM_ICON "cxml://psnotification/tex_icon_system"
#define BADGE_PX 128

static Ps5TrophyNotifyConfig cfg;
static char icon_dir[512];
static int badges;   // 0: not written yet, 1 written, -1 failed (not tried again)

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
    badges = 0;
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
    else snprintf(out, cap, "%s%s/%s.png", style == PS5_TROPHY_ICON_FILE_URI ? "file://" : "", cfg.icon_dir,
                  trophy_grade_name(grade));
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

int ps5_trophy_notify(void *ctx, const TrophySet *set, const TrophyDef *def, const TrophyState *state) {
    (void)ctx;
    char text[1024], icon[640];
    Ps5TrophyIconStyle style = cfg.icon_style;
    int file_style = style == PS5_TROPHY_ICON_FILE_URI || style == PS5_TROPHY_ICON_PATH;
    // the first notification draws the badges (on the worker, not at boot); without them, the system's icon
    if (file_style && !ps5_trophy_badges()) style = PS5_TROPHY_ICON_SYSTEM, file_style = 0;
    ps5_trophy_format(def, text, sizeof text);
    char own[600];
    struct stat st;
    if (file_style && def->icon_name && def->icon_name[0] &&   // the set's own icon file in icon_dir, when it is there
        snprintf(own, sizeof own, "%s/%s", cfg.icon_dir, def->icon_name) < (int)sizeof own && stat(own, &st) == 0)
        snprintf(icon, sizeof icon, "%s%s", style == PS5_TROPHY_ICON_FILE_URI ? "file://" : "", own);
    else
        ps5_trophy_icon_uri(style, def->grade, icon, sizeof icon);
    int rc = ps5_trophy_notify_send(text, icon);
    if (rc != 0 && cfg.fallback) cfg.fallback(cfg.fallback_ctx, set, def, state);
    return rc;
}
