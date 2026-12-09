// The PS5 title's lifecycle: the PS button's Home, the Control Center and Rest Mode (MKW_PS5_SUSPEND).
//
// Before this module the title ignored them: behind Home the race went on, the triggers kept the drift's resistance
// and the light bar its race colours, and the system stopped the process for Rest Mode in the middle of whatever the
// GPU, the sound and the save were doing. Now a thread of its own polls libSceSystemService every 33 ms (never the game
// or replay threads; the hot paths read one relaxed flag, platform.h's plat_life_paused):
//
// - Home or the Control Center in front (SceSystemServiceStatus.isInBackgroundExecution, isSystemUiOverlaid): the
//   game hears out of focus as the Switch's HOME menu tells it (gfx_window_system_hold -> ov_system.c oe_hold_focus):
//   a race against the computer stops behind it and an online one runs on, by the game's own focus handling mode; the
//   output is silent (audio_mixer.c), the triggers go OFF, the light bar shows the player's colour, the haptics fall
//   quiet, the hang watch does not count the held game. Back in front, the game hears in focus again.
// - A suspend announced (sceSystemServiceEnableSuspendNotification at the start; the event that is not ON_RESUME or
//   one of the informational ones): the same pause, then mkw.ini and the save written, the GPU queues quiesced (the
//   queue lock taken, so nothing new is submitted, and a fence waited on every queue, at most PS5_LIFE_DRAIN_NS), and
//   sceSystemServiceDeclareReadyForSuspend. A declare the system refuses was no suspend: everything comes back at
//   once. Declared, the process is stopped by the system; on ON_RESUME, or a step 2 s late (the process was
//   stopped), or 3 s still running with neither (no suspend came), the queue lock is given back, the resume
//   generation bumped (pacers, the hang watch and the pads' ports restart from now: one long frame is not a hitch)
//   and the focus returned unless Home is still in front.
// - Without the suspend notices (refused, or MKW_PS5_SUSPEND=passive) the system stops the process unasked, as it did
//   before; the 2 s gap is still seen and handled as a resume.
//
// Each transition is logged ("lifecycle: active -> background", "suspending -> ready in 12.3 ms", "resumed after
// 3600.0 s"), so a console log shows what happened. The struct layouts and event values are the PS4 SDK's public ABI
// facts (sizes and offsets checked by _Static_assert in ps5_lifecycle.h); no code from elsewhere.
#include "ps5_lifecycle.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

const char *ps5_life_state_name(Ps5LifeState s) {
    static const char *const names[] = {"active", "background", "suspending", "suspended", "resuming"};
    return (unsigned)s < sizeof names / sizeof *names ? names[s] : "?";
}

int ps5_life_event_kind(int32_t type) {
    if (type == PS5_EV_ON_RESUME) return 1;
    if ((type >= PS5_EV_INFO_FIRST && type <= PS5_EV_INFO_LAST) || type == PS5_EV_OPEN_SHARE_MENU) return 0;
    return 2;
}

static void say(Ps5Life *L, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say(Ps5Life *L, const char *fmt, ...) {
    if (!L->h.log) return;
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    L->h.log(L->h.user, line);
}

static uint64_t clock_of(Ps5Life *L, uint64_t fallback) { return L->h.now ? L->h.now(L->h.user) : fallback; }

static void set_state(Ps5Life *L, Ps5LifeState to) {
    if (L->state != to) say(L, "lifecycle: %s -> %s", ps5_life_state_name(L->state), ps5_life_state_name(to));
    L->state = to;
}

void ps5_life_init(Ps5Life *L, const Ps5LifeHooks *hooks, uint64_t now) {
    memset(L, 0, sizeof *L);
    if (hooks) L->h = *hooks;
    L->state = PS5_LIFE_ACTIVE;
    L->last_step = now;
    L->gap_ns = PS5_LIFE_GAP_NS;
    L->false_ns = PS5_LIFE_FALSE_NS;
    L->drain_ns = PS5_LIFE_DRAIN_NS;
}

// The pause: the flag first (the pads' threads see it on their next tick), then the focus.
static void hold(Ps5Life *L) {
    __atomic_store_n(&plat_life_paused_v, 1, __ATOMIC_RELEASE);
    if (L->held) return;
    L->held = 1;
    if (L->h.pause) L->h.pause(L->h.user);
}

// Back in front: a new generation before the flag drops, so whoever sees the flag at 0 also sees the new generation.
static void release(Ps5Life *L) {
    __atomic_add_fetch(&plat_life_resume_gen_v, 1, __ATOMIC_RELEASE);
    if (L->held && L->h.unpause) L->h.unpause(L->h.user);
    L->held = 0;
    __atomic_store_n(&plat_life_paused_v, 0, __ATOMIC_RELEASE);
}

static void bump_gen(void) { __atomic_add_fetch(&plat_life_resume_gen_v, 1, __ATOMIC_RELEASE); }

// Out of SUSPENDED: the GPU back, the clocks restarted, the focus back unless the system UI is still in front.
static void wake(Ps5Life *L, uint64_t now, int away, const char *why) {
    set_state(L, PS5_LIFE_RESUMING);
    if (L->gpu_held && L->h.gpu_resume) L->h.gpu_resume(L->h.user);
    L->gpu_held = 0;
    double s = now > L->ready_at ? (double)(now - L->ready_at) / 1e9 : 0;
    if (away) {
        bump_gen();
        L->away_at = now;
        set_state(L, PS5_LIFE_BACKGROUND);
    } else {
        release(L);
        set_state(L, PS5_LIFE_ACTIVE);
    }
    L->resumes++;
    say(L, "lifecycle: resumed after %.1f s (%s)%s", s, why, away ? ", the system UI still in front" : "");
}

static void suspend(Ps5Life *L, uint64_t now, int away) {
    L->suspends++;
    L->suspend_at = now;
    set_state(L, PS5_LIFE_SUSPENDING);
    hold(L);
    if (L->h.flush) L->h.flush(L->h.user);
    int drained = 1;
    if (L->h.gpu_quiesce) {
        drained = L->h.gpu_quiesce(L->h.user, L->drain_ns);
        L->gpu_held = 1;
        if (!drained) L->drain_timeouts++;
    }
    int rc = L->h.declare_ready ? L->h.declare_ready(L->h.user) : 0;
    L->declares++;
    uint64_t t = clock_of(L, now);
    L->ready_at = t;
    L->last_step = t;   // the work above is not a gap
    double ms = t > now ? (double)(t - now) / 1e6 : 0;
    if (rc < 0) {   // the system asked for nothing: whatever the event was, no suspend follows
        L->declare_failures++;
        say(L, "lifecycle: suspending -> declare refused 0x%08x in %.1f ms: no suspend pending", (unsigned)rc, ms);
        wake(L, t, away, "declare refused");
        return;
    }
    set_state(L, PS5_LIFE_SUSPENDED);
    say(L, "lifecycle: suspending -> ready in %.1f ms (GPU %s)", ms, drained ? "drained" : "drain timed out");
}

void ps5_life_step(Ps5Life *L, const Ps5LifeInput *in, uint64_t now) {
    uint64_t gap = L->last_step && now > L->last_step ? now - L->last_step : 0;
    int stopped = gap >= L->gap_ns;
    L->last_step = now;
    int away = in->background || in->overlay;
    switch (L->state) {
    case PS5_LIFE_SUSPENDED:
        if (in->suspend) {   // announced again while declared: say ready again, nothing more to quiesce
            int rc = L->h.declare_ready ? L->h.declare_ready(L->h.user) : 0;
            L->declares++;
            say(L, "lifecycle: suspend announced again while suspended: ready again (0x%08x)", (unsigned)rc);
        }
        if (in->resume) wake(L, now, away, "resume event");
        else if (stopped) wake(L, now, away, "the process was stopped");
        else if (now > L->ready_at && now - L->ready_at >= L->false_ns) {   // a clock behind the declare: no wrap
            L->false_suspends++;
            wake(L, now, away, "no suspend came");
        }
        return;
    case PS5_LIFE_SUSPENDING:   // only inside suspend(); a step never starts here
    case PS5_LIFE_RESUMING:     // only inside wake()
        return;
    case PS5_LIFE_ACTIVE:
    case PS5_LIFE_BACKGROUND:
        break;
    }
    if (in->suspend) {
        suspend(L, now, away);
        return;
    }
    if (stopped || in->resume) {   // stopped and resumed without notice (no suspend notices, or the system's choice)
        L->gaps += stopped;
        bump_gen();
        say(L, "lifecycle: resumed after %.1f s (%s, no suspend notice)", (double)gap / 1e9,
            in->resume ? "resume event" : "the process was stopped");
    }
    if (away && L->state == PS5_LIFE_ACTIVE) {
        L->backgrounds++;
        L->away_at = now;
        hold(L);
        set_state(L, PS5_LIFE_BACKGROUND);
        say(L, "lifecycle: out of focus (%s)", in->background ? "Home or another app in front" : "system overlay");
    } else if (!away && L->state == PS5_LIFE_BACKGROUND) {
        double s = now > L->away_at ? (double)(now - L->away_at) / 1e9 : 0;
        release(L);
        set_state(L, PS5_LIFE_ACTIVE);
        say(L, "lifecycle: back in focus after %.1f s", s);
    }
}

#ifdef MKW_PS5_NATIVE
// ---- the console side
#include <stdlib.h>

extern void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern const char *cfg_get(const char *name);
extern void cfg_save_drain(void);
extern void fs_save_flush(void);
extern void gfx_window_system_hold(int out);                  // gfx_present.c: the HOME-style hold
extern int vk_lifecycle_quiesce(uint64_t timeout_ns);         // gfx_present.c
extern void vk_lifecycle_resume(void);                        // gfx_present.c

int sceSystemServiceGetStatus(void *status);
int sceSystemServiceReceiveEvent(void *event);
int sceSystemServiceEnableSuspendNotification(void);
int sceSystemServiceDeclareReadyForSuspend(void);

enum { POLL_MS = 33, MAX_EVENTS = 16 };

static Ps5Life life;
static int probe, have_events;

// Whether the loader bound an import: a title's import the console's module does not give it stays 0 and the first
// call jumps there (T-048's first console run, 09/12/2026: "executing address 0" right after the display came up). The
// packaging refuses weak imports and a title's sceKernelDlsym finds nothing here (tools/ps5/ampr_stub.c), so the
// bound address is read through a volatile, which the compiler cannot assume non-null, before the first call.
static int bound(const char *name, void *fn) {
    void *volatile p = fn;
    if (!p) rt_log("lifecycle: %s is not given to this title", name);
    return p != NULL;
}
static volatile int32_t started;

static void h_pause(void *u) { (void)u; gfx_window_system_hold(1); }
static void h_unpause(void *u) { (void)u; gfx_window_system_hold(0); }
static void h_flush(void *u) {
    (void)u;
    cfg_save_drain();   // mkw.ini
    fs_save_flush();    // a save Commit still running
}
static int h_quiesce(void *u, uint64_t t) { (void)u; return vk_lifecycle_quiesce(t); }
static void h_gpu_resume(void *u) { (void)u; vk_lifecycle_resume(); }
static int h_declare(void *u) { (void)u; return sceSystemServiceDeclareReadyForSuspend(); }
static uint64_t h_now(void *u) { (void)u; return plat_now_ns(); }
static void h_log(void *u, const char *line) { (void)u; rt_log("%s", line); }

// The calls get blocks larger than the ABI's, zeroed: a firmware with a longer block writes into the slack.
static union { Ps5SysStatus s; uint8_t room[1024]; } st_buf __attribute__((aligned(16)));
static union { Ps5SysEvent e; uint8_t room[16384]; } ev_buf __attribute__((aligned(16)));

static void poll_once(int notify) {
    Ps5LifeInput in = {0};
    memset(&st_buf, 0, sizeof st_buf);
    int rc = sceSystemServiceGetStatus(&st_buf);
    static int status_failed;
    if (rc < 0) {
        if (!status_failed++) rt_log("lifecycle: sceSystemServiceGetStatus failed 0x%08x", (unsigned)rc);
    } else {
        in.background = st_buf.s.is_in_background_execution != 0;
        in.overlay = st_buf.s.is_system_ui_overlaid != 0;
    }
    // Drained until the call says none is left (its "no event" error), not by event_num: a firmware whose status block
    // differs could leave a suspend notice unread for ever. Events are rare; every one is logged with its first bytes.
    for (int i = 0; i < MAX_EVENTS; i++) {
        memset(&ev_buf.e, 0, sizeof ev_buf.e);
        if (!have_events || sceSystemServiceReceiveEvent(&ev_buf) < 0) break;
        int32_t type = ev_buf.e.event_type;
        int kind = ps5_life_event_kind(type);
        if (kind == 2 && !notify) kind = 0;   // no notices asked: an unknown event is only logged
        const uint8_t *d = ev_buf.e.data;
        rt_log("lifecycle: event 0x%08x (%s) data %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
               (unsigned)type, kind == 1 ? "resume" : kind == 2 ? "suspend" : "info", d[0], d[1], d[2], d[3], d[4], d[5],
               d[6], d[7], d[8], d[9], d[10], d[11], d[12], d[13], d[14], d[15]);
        in.resume += kind == 1;
        in.suspend += kind == 2;
    }
    if (probe && rc >= 0 && (st_buf.s.event_num || in.background || in.overlay)) {
        static uint8_t seen[16];
        if (memcmp(seen, &st_buf, sizeof seen)) {   // the status block's head, logged when it changes
            memcpy(seen, &st_buf, sizeof seen);
            rt_log("lifecycle: probe: status events %d overlay %d background %d", (int)st_buf.s.event_num, in.overlay,
                   in.background);
        }
    }
    ps5_life_step(&life, &in, plat_now_ns());
}

static void thread_main(void *arg) {
    int notify = (int)(intptr_t)arg;
    for (;;) {
        poll_once(notify);
        plat_sleep_ms(POLL_MS);
    }
}

void ps5_lifecycle_start(void) {
    if (plat_cas32(&started, 1, 0)) return;
    const char *e = cfg_get("MKW_PS5_SUSPEND");
    if (e && (!strcmp(e, "0") || !strcmp(e, "off"))) {
        rt_log("lifecycle: off (MKW_PS5_SUSPEND=0): the system stops and resumes the title unasked");
        return;
    }
    int passive = e && !strcmp(e, "passive");
    probe = e && !strcmp(e, "probe");
    if (e && *e && !passive && !probe && strcmp(e, "1") && strcmp(e, "on"))
        rt_log("lifecycle: MKW_PS5_SUSPEND=%s is not 0, passive, 1 or probe: 1", e);
    if (!bound("sceSystemServiceGetStatus", (void *)sceSystemServiceGetStatus)) {
        rt_log("lifecycle: no status to poll: the system stops and resumes the title unasked");
        return;
    }
    have_events = bound("sceSystemServiceReceiveEvent", (void *)sceSystemServiceReceiveEvent);
    // notices need both ends: asking for them, and the answer the system then waits for
    int can_notify = have_events && bound("sceSystemServiceEnableSuspendNotification",
                                          (void *)sceSystemServiceEnableSuspendNotification) &&
                     bound("sceSystemServiceDeclareReadyForSuspend", (void *)sceSystemServiceDeclareReadyForSuspend);
    if (!passive && !can_notify) {
        rt_log("lifecycle: suspend notices unavailable: passive");
        passive = 1;
    }
    int notify = 0;
    if (!passive) {
        int rc = sceSystemServiceEnableSuspendNotification();
        notify = rc >= 0;
        rt_log("lifecycle: suspend notices %s (0x%08x)%s", notify ? "on" : "refused", (unsigned)rc,
               notify ? "" : ": Home and the Control Center still handled, a suspend seen on the way back");
    }
    Ps5LifeHooks h = {h_pause, h_unpause, h_flush, h_quiesce, h_gpu_resume, h_declare, h_now, h_log, NULL};
    ps5_life_init(&life, &h, plat_now_ns());
    if (!plat_thread_spawn(thread_main, (void *)(intptr_t)notify, "lifecycle", 0)) {
        rt_log("lifecycle: no thread: Home and Rest Mode not handled");
        return;
    }
    rt_log("lifecycle: watching Home, the Control Center and Rest Mode every %d ms%s", POLL_MS,
           probe ? " (probe: every event logged)" : "");
}
#endif
