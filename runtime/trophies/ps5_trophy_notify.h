// PS5 trophy notifications (ps5_trophy_notify.c): the system's own banner through libkernel's
// sceKernelSendNotificationRequest, with a grade badge as its icon. A TrophyNotifyFn for trophy_engine.c; game-agnostic.
// Built for the PS5 only (the desktop builds leave out every ps5_*.c).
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

// How the icon is named in icon_uri. Which forms the system's banner shows is what MKW_TROPHIES=probe answers on a
// console (it sends one of each); until then FILE_URI is the default.
typedef enum {
    PS5_TROPHY_ICON_FILE_URI,   // file:///data/.../gold.png
    PS5_TROPHY_ICON_PATH,       // /data/.../gold.png
    PS5_TROPHY_ICON_SYSTEM,     // the system's own notification icon (no file)
    PS5_TROPHY_ICON_NONE,       // use_icon_image_uri 0
} Ps5TrophyIconStyle;

typedef struct {
    const char *icon_dir;        // a folder the system's UI can read (under /data, not /app0); NULL: no badge files
    Ps5TrophyIconStyle icon_style;
    TrophyNotifyFn fallback;     // called when the system refuses the request (rc != 0); may be NULL
    void *fallback_ctx;
} Ps5TrophyNotifyConfig;

// Keeps a copy of config (no I/O). Call before the engine starts; ps5_trophy_notify then uses this config.
void ps5_trophy_notify_setup(const Ps5TrophyNotifyConfig *config);
// Writes the four badges into icon_dir (created, kept when the same bytes are there): ps5_trophy_notify does it before
// its first banner, on the caller's thread (the engine's worker). 1 when every badge is there; a failure is not
// retried.
int ps5_trophy_badges(void);

// TrophyNotifyFn (ctx unused): "[Gold Trophy] Title\nDescription" with the grade's badge. The system's return code.
int ps5_trophy_notify(void *ctx, const TrophySet *set, const TrophyDef *def, const TrophyState *state);

// The text of a notification, for tests and for a fallback that shows it another way.
void ps5_trophy_format(const TrophyDef *def, char *out, size_t cap);
// The icon_uri a style gives a grade ("" for NONE, or a file style without icon_dir).
void ps5_trophy_icon_uri(Ps5TrophyIconStyle style, TrophyGrade grade, char *out, size_t cap);
// One request as given: the system's return code (0 shown).
int ps5_trophy_notify_send(const char *message, const char *icon_uri);

#ifdef __cplusplus
}
#endif
