// Host test of runtime/platform/ps5_lifecycle.c (test_ps5_lifecycle.py builds it under ASan+UBSan, and mutated copies
// of the module as negative controls): the state machine's transitions (Home and back, the Control Center, a suspend
// and its resume, a double suspend, Home and a suspend overlapping, a refused declare, a drain that times out, no
// suspend after the declare, a resume without notice), the hooks' order (pause, flush, GPU quiesce, declare; GPU back,
// generation bumped, focus back), clock jumps of an hour and backwards with no spurious transition, the ABI blocks'
// sizes, and the console side with libSceSystemService stubbed (events drained until the call says none, bounded, an
// unknown event a suspend only with notices on, the MKW_PS5_SUSPEND values). SRC names the module to include.
// Prints "ok" or FAILED lines.
#define _GNU_SOURCE
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c, ...) do { if (!(c)) { printf("FAILED %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

#include "platform.h"

volatile int32_t plat_life_paused_v, plat_life_resume_gen_v;   // common.c's

// ---- the platform and runtime stubs the console side calls
static uint64_t s_now = 5000000000ull;
static PlatThreadFn s_spawned;
static const char *s_suspend_cfg;
static int s_enable_rc, s_enable_calls, s_declare_rc, s_declare_calls, s_quiesce_rc = 1;
static int s_sys_hold = -1, s_sys_hold_calls, s_cfg_drains, s_fs_flushes, s_quiesces, s_gpu_resumes;
static int s_status_rc, s_status_bg, s_status_overlay;
static int32_t s_events[64];
static int s_nev, s_ev_at, s_ev_calls, s_ev_endless;
static char s_last_log[512];

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void rt_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_last_log, sizeof s_last_log, fmt, ap);
    va_end(ap);
}
const char *cfg_get(const char *name) { return !strcmp(name, "MKW_PS5_SUSPEND") ? s_suspend_cfg : NULL; }
void cfg_save_drain(void) { s_cfg_drains++; }
void fs_save_flush(void) { s_fs_flushes++; }
void gfx_window_system_hold(int out) { s_sys_hold = out, s_sys_hold_calls++; }
int vk_lifecycle_quiesce(uint64_t t) { (void)t; s_quiesces++; return s_quiesce_rc; }
void vk_lifecycle_resume(void) { s_gpu_resumes++; }
uint64_t plat_now_ns(void) { return s_now; }
void plat_sleep_ms(uint32_t ms) { s_now += (uint64_t)ms * 1000000u; }
int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    (void)arg, (void)name, (void)stack;
    s_spawned = fn;   // not run: the test polls itself
    return 1;
}
int sceSystemServiceGetStatus(void *status) {
    if (s_status_rc < 0) return s_status_rc;
    uint8_t *b = status;
    memset(b, 0xa5, 136);   // the whole ABI block written, as the console does: ASan sees an overrun
    int32_t n = s_nev - s_ev_at;
    memcpy(b, &n, 4);
    b[4] = (uint8_t)s_status_overlay, b[5] = (uint8_t)s_status_bg;
    return 0;
}
int sceSystemServiceReceiveEvent(void *event) {
    s_ev_calls++;
    if (!s_ev_endless && s_ev_at >= s_nev) return (int)0x80a10003;   // no event
    uint8_t *b = event;
    memset(b, 0x5a, 8196);
    int32_t t = s_ev_endless ? 0x10000003 : s_events[s_ev_at++];
    memcpy(b, &t, 4);
    return 0;
}
int sceSystemServiceEnableSuspendNotification(void) { s_enable_calls++; return s_enable_rc; }
int sceSystemServiceDeclareReadyForSuspend(void) { s_declare_calls++; return s_declare_rc; }

#include SRC

// ---- the state machine with recording hooks
enum { EV_PAUSE = 1, EV_UNPAUSE, EV_FLUSH, EV_QUIESCE, EV_GPU_RESUME, EV_DECLARE };
static int order[64], norder;
static uint32_t gen_at_unpause;
static int paused_at_pause, paused_at_unpause, paused_at_declare;
static int r_quiesce = 1, r_declare;
static uint64_t r_work_ns;   // what the quiesce costs on the clock
static uint64_t r_clock;
static char r_log[16][256];
static int r_nlog;

static void rec(int e) { if (norder < 64) order[norder++] = e; }
static void k_pause(void *u) { (void)u; rec(EV_PAUSE); paused_at_pause = plat_life_paused(); }
static void k_unpause(void *u) {
    (void)u;
    rec(EV_UNPAUSE);
    gen_at_unpause = plat_life_resume_gen();
    paused_at_unpause = plat_life_paused();
}
static void k_flush(void *u) { (void)u; rec(EV_FLUSH); }
static int k_quiesce(void *u, uint64_t t) { (void)u; (void)t; rec(EV_QUIESCE); r_clock += r_work_ns; return r_quiesce; }
static void k_gpu_resume(void *u) { (void)u; rec(EV_GPU_RESUME); }
static int k_declare(void *u) { (void)u; rec(EV_DECLARE); paused_at_declare = plat_life_paused(); return r_declare; }
static uint64_t k_now(void *u) { (void)u; return r_clock; }
static void k_log(void *u, const char *line) { (void)u; if (r_nlog < 16) snprintf(r_log[r_nlog++], 256, "%s", line); }

static Ps5Life L;
static void reset(uint64_t t0) {
    Ps5LifeHooks h = {k_pause, k_unpause, k_flush, k_quiesce, k_gpu_resume, k_declare, k_now, k_log, NULL};
    plat_life_paused_v = 0, plat_life_resume_gen_v = 0;
    norder = 0, r_nlog = 0, r_quiesce = 1, r_declare = 0, r_work_ns = 0, r_clock = t0;
    ps5_life_init(&L, &h, t0);
}
static void step(int bg, int ov, int sus, int res) {   // one poll, 33 ms after the last
    r_clock += 33000000ull;
    Ps5LifeInput in = {bg, ov, sus, res};
    ps5_life_step(&L, &in, r_clock);
}
static int s_count(int e) {
    int c = 0;
    for (int i = 0; i < norder; i++) c += order[i] == e;
    return c;
}
static int same(const int *want, int n) { return norder == n && !memcmp(order, want, sizeof(int) * (size_t)n); }
static int logged(const char *needle) {
    for (int i = 0; i < r_nlog; i++) if (strstr(r_log[i], needle)) return 1;
    return 0;
}

static void machine(void) {
    // Home and back
    reset(1000000000ull);
    step(0, 0, 0, 0);
    CHECK(L.state == PS5_LIFE_ACTIVE && norder == 0 && !plat_life_paused(), "idle: nothing");
    step(1, 0, 0, 0);
    CHECK(L.state == PS5_LIFE_BACKGROUND && plat_life_paused() && same((int[]){EV_PAUSE}, 1), "Home: paused once");
    CHECK(paused_at_pause, "the flag is up before the pause hook");
    step(1, 0, 0, 0);
    CHECK(norder == 1, "Home held: no second pause");
    step(0, 0, 0, 0);
    CHECK(L.state == PS5_LIFE_ACTIVE && !plat_life_paused() && same((int[]){EV_PAUSE, EV_UNPAUSE}, 2), "back in front");
    CHECK(gen_at_unpause == 1 && paused_at_unpause, "generation bumped before unpause, flag dropped after");
    CHECK(logged("back in focus after 0.0 s") || logged("back in focus after 0.1 s"), "back-in-focus line");

    // the Control Center alone
    reset(1000000000ull);
    step(0, 1, 0, 0);
    CHECK(L.state == PS5_LIFE_BACKGROUND && same((int[]){EV_PAUSE}, 1) && logged("system overlay"), "overlay holds");
    step(0, 0, 0, 0);
    CHECK(L.state == PS5_LIFE_ACTIVE && !plat_life_paused(), "overlay closed");

    // a suspend, Rest Mode for an hour, the resume event
    reset(1000000000ull);
    r_work_ns = 12300000ull;   // the drain takes 12.3 ms
    step(0, 0, 1, 0);
    CHECK(L.state == PS5_LIFE_SUSPENDED, "declared: suspended, got %s", ps5_life_state_name(L.state));
    CHECK(same((int[]){EV_PAUSE, EV_FLUSH, EV_QUIESCE, EV_DECLARE}, 4), "suspend order (%d hooks)", norder);
    CHECK(paused_at_declare && plat_life_paused(), "paused through the declare");
    CHECK(logged("ready in 12.3 ms (GPU drained)"), "ready line: %s", r_nlog ? r_log[r_nlog - 1] : "");
    r_clock += 3600000000000ull;   // an hour stopped
    step(0, 0, 0, 1);
    CHECK(L.state == PS5_LIFE_ACTIVE && !plat_life_paused(), "resumed: active");
    CHECK(same((int[]){EV_PAUSE, EV_FLUSH, EV_QUIESCE, EV_DECLARE, EV_GPU_RESUME, EV_UNPAUSE}, 6), "resume order");
    CHECK(plat_life_resume_gen() == 1 && gen_at_unpause == 1, "one generation");
    CHECK(logged("resumed after 3600.0 s (resume event)"), "resume line");
    CHECK(L.suspends == 1 && L.resumes == 1 && !L.false_suspends, "counters");

    // the same with no resume event: the hour gap is the resume
    reset(1000000000ull);
    step(0, 0, 1, 0);
    r_clock += 3600000000000ull;
    step(0, 0, 0, 0);
    CHECK(L.state == PS5_LIFE_ACTIVE && logged("the process was stopped") && plat_life_resume_gen() == 1, "gap resume");

    // a double suspend: one quiesce, declared twice
    reset(1000000000ull);
    step(0, 0, 1, 0);
    step(0, 0, 1, 0);
    CHECK(s_count(EV_QUIESCE) == 1 && s_count(EV_PAUSE) == 1 && s_count(EV_DECLARE) == 2, "double suspend");
    CHECK(L.state == PS5_LIFE_SUSPENDED, "still suspended");
    step(0, 0, 0, 1);
    CHECK(s_count(EV_GPU_RESUME) == 1 && s_count(EV_UNPAUSE) == 1 && L.state == PS5_LIFE_ACTIVE, "one resume");

    // Home, then a suspend over it, resumed with Home still in front, then back
    reset(1000000000ull);
    step(1, 0, 0, 0);
    step(1, 0, 1, 0);
    CHECK(s_count(EV_PAUSE) == 1 && L.state == PS5_LIFE_SUSPENDED, "suspend over Home: no second pause");
    step(1, 0, 0, 1);
    CHECK(L.state == PS5_LIFE_BACKGROUND && plat_life_paused() && s_count(EV_UNPAUSE) == 0 &&
              s_count(EV_GPU_RESUME) == 1 && plat_life_resume_gen() == 1, "resumed behind Home: GPU back, held");
    step(0, 0, 0, 0);
    CHECK(L.state == PS5_LIFE_ACTIVE && !plat_life_paused() && s_count(EV_UNPAUSE) == 1 && plat_life_resume_gen() == 2,
          "then back in front");

    // the declare refused: no suspend pending, everything back at once
    reset(1000000000ull);
    r_declare = (int)0x80a10001;
    step(0, 0, 1, 0);
    CHECK(L.state == PS5_LIFE_ACTIVE && !plat_life_paused() && L.declare_failures == 1, "refused declare: active");
    CHECK(same((int[]){EV_PAUSE, EV_FLUSH, EV_QUIESCE, EV_DECLARE, EV_GPU_RESUME, EV_UNPAUSE}, 6), "refused order");

    // the drain times out: declared anyway, the GPU given back on the resume
    reset(1000000000ull);
    r_quiesce = 0;
    step(0, 0, 1, 0);
    CHECK(L.state == PS5_LIFE_SUSPENDED && L.drain_timeouts == 1 && logged("drain timed out"), "drain timeout");
    step(0, 0, 0, 1);
    CHECK(s_count(EV_GPU_RESUME) == 1, "GPU given back after a timed-out drain");

    // declared, but the process keeps running and nothing comes: back after PS5_LIFE_FALSE_NS
    reset(1000000000ull);
    step(0, 0, 1, 0);
    int n = 0;
    while (L.state == PS5_LIFE_SUSPENDED && n < 1000) step(0, 0, 0, 0), n++;
    CHECK(L.state == PS5_LIFE_ACTIVE && L.false_suspends == 1 && logged("no suspend came"), "false suspend");
    CHECK(n >= (int)(PS5_LIFE_FALSE_NS / 33000000ull) - 1 && n <= (int)(PS5_LIFE_FALSE_NS / 33000000ull) + 1,
          "false suspend after %d polls", n);

    // no suspend notices: the system stops the process unasked; the gap bumps the generation, nothing else
    reset(1000000000ull);
    r_clock += 3600000000000ull;
    step(0, 0, 0, 0);
    CHECK(L.state == PS5_LIFE_ACTIVE && norder == 0 && plat_life_resume_gen() == 1 && L.gaps == 1 &&
              logged("resumed after 3600.0 s (the process was stopped, no suspend notice)"), "silent stop");
    // a resume event with no suspend before it: a new generation, no hook
    step(0, 0, 0, 1);
    CHECK(norder == 0 && plat_life_resume_gen() == 2 && L.state == PS5_LIFE_ACTIVE, "lone resume event");

    // clocks: backwards and near the top of the range give no gap and no wrap
    reset(UINT64_MAX - 10000000000ull);
    r_clock -= 500000000ull;   // 0.5 s backwards
    step(0, 0, 0, 0);
    CHECK(norder == 0 && plat_life_resume_gen() == 0 && L.state == PS5_LIFE_ACTIVE, "clock backwards: nothing");
    step(0, 0, 1, 0);
    for (int i = 0; i < 10; i++) step(0, 0, 0, 0);
    CHECK(L.state == PS5_LIFE_SUSPENDED, "near the top of the clock, 0.3 s on: still suspended");
    reset(1000000000ull);
    step(0, 0, 1, 0);
    r_clock = L.ready_at - 1000000ull;   // the clock read back 1 ms behind the declare
    Ps5LifeInput none = {0};
    ps5_life_step(&L, &none, r_clock);
    CHECK(L.state == PS5_LIFE_SUSPENDED, "a clock behind the declare: no false wake (underflow)");

    CHECK(ps5_life_event_kind(PS5_EV_ON_RESUME) == 1 && ps5_life_event_kind(0x10000003) == 0 &&
              ps5_life_event_kind(PS5_EV_OPEN_SHARE_MENU) == 0 && ps5_life_event_kind(0x10000100) == 2,
          "event kinds");
    CHECK(!strcmp(ps5_life_state_name(PS5_LIFE_RESUMING), "resuming") && !strcmp(ps5_life_state_name(9), "?"), "names");
}

static void console(void) {
    CHECK(sizeof(Ps5SysStatus) == 136 && offsetof(Ps5SysStatus, is_in_background_execution) == 5, "status ABI");
    CHECK(sizeof(Ps5SysEvent) == 8196 && offsetof(Ps5SysEvent, data) == 4, "event ABI");
    CHECK(sizeof st_buf >= sizeof(Ps5SysStatus) + 512 && sizeof ev_buf >= sizeof(Ps5SysEvent) + 4096, "slack");

    // off: no thread, no notices asked
    s_suspend_cfg = "0", s_spawned = NULL;
    ps5_lifecycle_start();
    CHECK(!s_spawned && !s_enable_calls, "MKW_PS5_SUSPEND=0 started");
    // passive: a thread, no notices
    started = 0, s_suspend_cfg = "passive";
    ps5_lifecycle_start();
    CHECK(s_spawned == thread_main && !s_enable_calls, "passive asked for notices");
    // the default: notices asked
    started = 0, s_suspend_cfg = NULL, s_spawned = NULL;
    ps5_lifecycle_start();
    CHECK(s_spawned == thread_main && s_enable_calls == 1 && strstr(s_last_log, "every 33 ms"), "default start");
    ps5_lifecycle_start();
    CHECK(s_enable_calls == 1, "started twice");
    plat_life_paused_v = 0, plat_life_resume_gen_v = 0;

    // Home through the status block: the system hold taken and given back
    s_status_bg = 1;
    poll_once(1);
    CHECK(life.state == PS5_LIFE_BACKGROUND && s_sys_hold == 1 && plat_life_paused(), "status: background");
    s_status_bg = 0;
    poll_once(1);
    CHECK(life.state == PS5_LIFE_ACTIVE && s_sys_hold == 0 && !plat_life_paused(), "status: back");

    // a suspend notice (an unknown type) between informational ones; the resume event
    s_events[0] = 0x10000003, s_events[1] = 0x10000050, s_events[2] = 0x10000004, s_nev = 3, s_ev_at = 0;
    poll_once(1);
    CHECK(s_ev_at == 3 && life.state == PS5_LIFE_SUSPENDED, "notice drained and handled, got %s",
          ps5_life_state_name(life.state));
    CHECK(s_cfg_drains == 1 && s_fs_flushes == 1 && s_quiesces == 1 && s_declare_calls == 1 && s_sys_hold == 1,
          "suspend hooks: cfg %d fs %d gpu %d declare %d", s_cfg_drains, s_fs_flushes, s_quiesces, s_declare_calls);
    s_events[3] = PS5_EV_ON_RESUME, s_nev = 4;
    poll_once(1);
    CHECK(life.state == PS5_LIFE_ACTIVE && s_gpu_resumes == 1 && s_sys_hold == 0, "resume event handled");

    // without notices an unknown event is only logged
    s_events[4] = 0x10000050, s_nev = 5;
    poll_once(0);
    CHECK(life.state == PS5_LIFE_ACTIVE && s_quiesces == 1 && strstr(s_last_log, "(info)"), "no notices: info");

    // a call that never says "none left": bounded
    s_ev_endless = 1, s_ev_calls = 0;
    poll_once(1);
    CHECK(s_ev_calls == MAX_EVENTS, "endless events: %d calls", s_ev_calls);
    s_ev_endless = 0;

    // no status (the call fails): events still drained, logged once
    s_status_rc = (int)0x80a10002;
    s_events[5] = PS5_EV_ON_RESUME, s_nev = 6, s_ev_calls = 0;
    poll_once(1);
    CHECK(s_ev_at == 6 && life.state == PS5_LIFE_ACTIVE, "events read without a status");
    s_status_rc = 0;
}

int main(void) {
    machine();
    console();
    if (failures) return 1;
    printf("ok\n");
    return 0;
}
