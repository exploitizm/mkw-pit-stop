// PS5 trophy notifications (ps5_trophy_notify.c): the system's toast through libSceNotification's sceNotificationSend
// (a JSON payload: title, sub-line, the grade's badge), falling back to libkernel's sceKernelSendNotificationRequest (a
// text-only "Debug:" toast on retail firmware) when the system refuses it. A TrophyNotifyFn for trophy_engine.c;
// game-agnostic. Built for the PS5 only (the desktop builds leave out every ps5_*.c).
// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "trophy_types.h"

#ifdef __cplusplus
extern "C" {
#endif

// The request libkernel takes (3120 bytes). The layout is the one public homebrew documents as
// OrbisNotificationRequest; the unk fields are left 0, target_id -1 (every user).
typedef struct {
    int32_t type;            // 0: a plain notification
    int32_t req_id;
    int32_t priority;
    int32_t msg_id;
    int32_t target_id;
    int32_t user_id;
    int32_t unk1, unk2;
    int32_t app_id;
    int32_t error_num;
    int32_t unk3;
    uint8_t use_icon_image_uri;
    char message[1024];
    char icon_uri[1024];
    char unk[1024];
} Ps5NotificationRequest;

_Static_assert(offsetof(Ps5NotificationRequest, use_icon_image_uri) == 44, "use_icon_image_uri at 44");
_Static_assert(offsetof(Ps5NotificationRequest, message) == 45, "message at 45");
_Static_assert(offsetof(Ps5NotificationRequest, icon_uri) == 1069, "icon_uri at 1069");
_Static_assert(offsetof(Ps5NotificationRequest, unk) == 2093, "unk at 2093");
_Static_assert(sizeof(Ps5NotificationRequest) == 3120, "libkernel takes 3120 bytes");

// How the icon is named. Which forms the system's toast shows is what MKW_TROPHIES=probe answers on a console (it
// sends one of each, labelled). The kernel's debug toast ignores every one (console, 08/12/2026).
typedef enum {
    PS5_TROPHY_ICON_FILE_URI,   // the badge as file:///data/.../gold.png
    PS5_TROPHY_ICON_PATH,       // the badge as /data/.../gold.png
    PS5_TROPHY_ICON_SYSTEM,     // no file: the system's own icon (libSceNotification: a "Predefined" one by name)
    PS5_TROPHY_ICON_NONE,
} Ps5TrophyIconStyle;

typedef enum {
    PS5_TROPHY_TOAST_RICH,     // sceNotificationSend (here with PS5_TROPHY_RICH, else through the companion
                               // payload), then the kernel's request when the system refuses it or nothing can take
                               // it (a title has no libSceNotification: console, 08/12/2026; no companion listening)
    PS5_TROPHY_TOAST_KERNEL,   // sceKernelSendNotificationRequest only
} Ps5TrophyToast;

// sceNotificationSend's template for an unlock
typedef enum {
    PS5_TROPHY_LOOK_TOAST,    // "InteractiveToastTemplateB": the system's general toast
    PS5_TROPHY_LOOK_TROPHY,   // "InteractiveToastTrophy": the system's trophy toast, its cup before the name (console,
                              // 09/12/2026, through the companion: shown as a trophy toast)
} Ps5TrophyLook;

typedef struct {
    const char *icon_dir;        // a folder the system's UI can read (under /data, not /app0); NULL: no badge files
    Ps5TrophyIconStyle icon_style;
    TrophyNotifyFn fallback;     // called when both system calls refuse (rc != 0); may be NULL
    void *fallback_ctx;
    Ps5TrophyToast toast;        // 0: RICH
    const char *predefined_icon; // PS5_TROPHY_ICON_SYSTEM's name for sceNotificationSend; NULL: "trophy"
    void (*log)(const char *line);   // the first refusal of sceNotificationSend, with its code; may be NULL
    uint16_t companion_port;     // the trophy companion payload on 127.0.0.1 (tools/ps5/trophy_companion.c); 0: none
    const char *icon_url_dir;    // icon_dir as the system UI names it in an icon's URL; NULL: icon_dir. A title sees
                                 // /data, the system UI the same folder as /user/data (console, 09/12/2026: a /data URL
                                 // showed the toast's broken-image placeholder)
    Ps5TrophyLook look;          // 0: PS5_TROPHY_LOOK_TOAST
} Ps5TrophyNotifyConfig;

// Keeps a copy of config (no I/O). Call before the engine starts; ps5_trophy_notify then uses this config.
void ps5_trophy_notify_setup(const Ps5TrophyNotifyConfig *config);
// Writes the four badges into icon_dir (created, kept when the same bytes are there): ps5_trophy_notify does it before
// its first banner, on the caller's thread (the engine's worker). 1 when every badge is there; a failure is not
// retried.
int ps5_trophy_badges(void);

// TrophyNotifyFn (ctx unused): the trophy's title, "Gold Trophy · description" under it and the grade's badge through
// sceNotificationSend; on its first refusal (logged once with the code) the kernel's request from then on, which has
// "[Gold Trophy] Title\nDescription"; the config's fallback only when that refuses too. One toast per call. The last
// system return code.
int ps5_trophy_notify(void *ctx, const TrophySet *set, const TrophyDef *def, const TrophyState *state);

// sceNotificationSend's payload for one toast (JSON, strings escaped): icon_type "Url" (icon = a path or URI),
// "Predefined" (icon = a system icon's name) or NULL (none). Its length, or -1 when it does not fit cap.
int ps5_trophy_rich_payload(const char *title, const char *sub, const char *icon_type, const char *icon, char *out,
                            size_t cap);
// The companion's answer to ping ("ok trophy-companion <version>") into answer: 1 when it runs
int ps5_trophy_companion_ping(char *answer, size_t cap);
// 1 when built with PS5_TROPHY_RICH (libSceNotification's sceNotificationSend linked in); a PS5 title is not (.c)
int ps5_trophy_rich_available(void);
// One sceNotificationSend toast with the grade's icon in that style: the system's return code (-1: payload too long).
int ps5_trophy_rich_send(const char *title, const char *sub, Ps5TrophyIconStyle style, TrophyGrade grade);

// MKW_TROPHIES=probe's toasts, one per icon form through sceNotificationSend: PS5_TROPHY_PROBES of them, i from 0.
// Writes what form it used into what; the system's return code.
#define PS5_TROPHY_PROBES 5
int ps5_trophy_probe(int i, char *what, size_t cap);

// The text of a notification, for tests and for a fallback that shows it another way.
void ps5_trophy_format(const TrophyDef *def, char *out, size_t cap);
// The icon_uri a style gives a grade ("" for NONE, or a file style without icon_dir).
void ps5_trophy_icon_uri(Ps5TrophyIconStyle style, TrophyGrade grade, char *out, size_t cap);
// One request as given: the system's return code (0 shown).
int ps5_trophy_notify_send(const char *message, const char *icon_uri);

#ifdef __cplusplus
}
#endif
