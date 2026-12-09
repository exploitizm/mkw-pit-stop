// The PS5 title's lifecycle (ps5_lifecycle.c; MKW_PS5_SUSPEND): the PS button's Home, the Control Center and Rest
// Mode. The state machine is pure C (host-tested by tests/runtime/test_ps5_lifecycle.py); its console side polls
// libSceSystemService on a thread of its own and drives the runtime through the hooks below.
#pragma once

#include <stdint.h>

#include "platform.h"

typedef enum {
    PS5_LIFE_ACTIVE,       // the game has the screen and the pads
    PS5_LIFE_BACKGROUND,   // Home or the Control Center in front: out of focus, pads calm, the game held as by HOME
    PS5_LIFE_SUSPENDING,   // a suspend was announced: quiescing before sceSystemServiceDeclareReadyForSuspend
    PS5_LIFE_SUSPENDED,    // declared ready: the system stops the process from here until it resumes it
    PS5_LIFE_RESUMING,     // the GPU given back and the clocks restarted, on the way to ACTIVE or BACKGROUND
} Ps5LifeState;

// What the machine does to the runtime, in this order on a suspend: pause (the paused flag is already 1), flush,
// gpu_quiesce, declare_ready; on the resume: gpu_resume, resume_gen bumped, unpause (the flag 0 after it). Any may be
// NULL. gpu_resume is called after every gpu_quiesce, also one that timed out (it gives back what it took).
typedef struct {
    void (*pause)(void *user);                              // out of focus: the game held as by HOME, the pads calm
    void (*unpause)(void *user);                            // back in focus
    void (*flush)(void *user);                              // settings and saves still to write, written now
    int (*gpu_quiesce)(void *user, uint64_t timeout_ns);    // no new submission, in-flight work done: 1; 0 timed out
    void (*gpu_resume)(void *user);                         // submissions allowed again
    int (*declare_ready)(void *user);                       // sceSystemServiceDeclareReadyForSuspend's result
    uint64_t (*now)(void *user);                            // the clock the step's `now` comes from (ns)
    void (*log)(void *user, const char *line);
    void *user;
} Ps5LifeHooks;

// One poll's findings.
typedef struct {
    int background;   // SceSystemServiceStatus.isInBackgroundExecution
    int overlay;      // SceSystemServiceStatus.isSystemUiOverlaid
    int suspend;      // suspend notifications received since the last step
    int resume;       // ON_RESUME events received since the last step
} Ps5LifeInput;

typedef struct {
    Ps5LifeHooks h;
    Ps5LifeState state;
    int held;       // pause applied
    int gpu_held;   // gpu_quiesce called, gpu_resume owed
    uint64_t last_step, away_at, suspend_at, ready_at;
    uint64_t gap_ns;     // a step this long after the last one: the process was stopped (a resume without notice)
    uint64_t false_ns;   // declared ready, still running this long without a resume: no suspend came after all
    uint64_t drain_ns;   // gpu_quiesce's bound: a suspend never waits longer on the GPU
    unsigned suspends, resumes, gaps, false_suspends, declares, declare_failures, drain_timeouts, backgrounds;
} Ps5Life;

#define PS5_LIFE_GAP_NS 2000000000ull     // the poll thread runs every 33 ms: 2 s late is a stop, not a slow tick
#define PS5_LIFE_FALSE_NS 3000000000ull   // a real suspend stops the process within a frame or two of the declare
#define PS5_LIFE_DRAIN_NS 1500000000ull   // longest frame seen on the console ~1 s (T-029); the system waits longer

void ps5_life_init(Ps5Life *L, const Ps5LifeHooks *hooks, uint64_t now);
void ps5_life_step(Ps5Life *L, const Ps5LifeInput *in, uint64_t now);
const char *ps5_life_state_name(Ps5LifeState s);

// The PS5's one hot-path question (platform.h's plat_life_paused): a relaxed load.
static inline int ps5_lifecycle_paused(void) { return plat_life_paused(); }

// The console side (MKW_PS5_NATIVE): started once the display is up (ps5_window.c); MKW_PS5_SUSPEND=0 leaves the
// title as before (the system stops and resumes it unasked), passive polls without asking for suspend notices, 1 (the
// default) asks for them, probe also logs every event's first bytes.
void ps5_lifecycle_start(void);

// The libSceSystemService blocks this module reads, as the console's ABI has them (offsets checked at compile time;
// the calls get a larger zeroed buffer, so a firmware with a longer block cannot write past ours).
typedef struct {
    int32_t event_num;                     // events waiting for sceSystemServiceReceiveEvent
    uint8_t is_system_ui_overlaid;         // the Control Center or another system overlay is over the title
    uint8_t is_in_background_execution;    // Home or another app in front
    uint8_t is_cpu_mode7_cpu_normal;
    uint8_t is_game_live_streaming_on_air;
    uint8_t is_out_of_vr_play_area;
    uint8_t reserved[127];
} Ps5SysStatus;

typedef struct {
    int32_t event_type;
    uint8_t data[8192];
} Ps5SysEvent;

_Static_assert(sizeof(Ps5SysStatus) == 136, "SceSystemServiceStatus is 136 bytes");
_Static_assert(__builtin_offsetof(Ps5SysStatus, is_system_ui_overlaid) == 4, "isSystemUiOverlaid at 4");
_Static_assert(__builtin_offsetof(Ps5SysStatus, is_in_background_execution) == 5, "isInBackgroundExecution at 5");
_Static_assert(sizeof(Ps5SysEvent) == 8196, "SceSystemServiceEvent is 8196 bytes");
_Static_assert(__builtin_offsetof(Ps5SysEvent, data) == 4, "SceSystemServiceEvent data at 4");

// Event types (the PS4 SDK's public values, which the PS5 keeps for these): ON_RESUME, and those that say nothing
// about the title's life. Any other type, with suspend notices on, is taken as the announcement of a suspend (the
// PS5 adds its own; a wrong guess costs one quiesce and comes back after PS5_LIFE_FALSE_NS, logged with its bytes).
enum { PS5_EV_ON_RESUME = 0x10000000, PS5_EV_INFO_FIRST = 0x10000001, PS5_EV_INFO_LAST = 0x10000014,
       PS5_EV_OPEN_SHARE_MENU = 0x30000000 };
// 1 resume, 2 suspend, 0 neither.
int ps5_life_event_kind(int32_t type);
