// Host test of the DualSense six-axis pieces (test_ps5_motion.py builds it under ASan+UBSan, and mutated copies of
// ps5_motion.c as negative controls):
//   PART 1: ps5_motion.c alone: the DualSense -> Switch frame (flat face up z = -1 G, tilts, pure rotations against a
//           rotation of the Switch frame itself, both accelerometer signs, NaN/Inf/out-of-range/zero samples refused),
//           the sign vote, the rest bias (a 1.5 deg/s bias learnt to ~0; a moving or slowly turning pad does not corrupt
//           it), the tilt estimate through a gyro-only turn, the steering value (dead zone, symmetry, clamp,
//           sensitivity, NaN) and the stick mix.
//   PART 2: ps5_motion_pad.c with its console calls stubbed: players 1-4 by the login list, the motion sensor enabled
//           per handle, the fusion fed per player, a disconnect and a changed handle resetting the bias, steering only
//           with MKW_PS5_GYRO_STEER=1, stale after 100 ms, the intercepted pad not fed.
// Prints "ok" and exits 0, or prints FAILED and exits 1.
#define _GNU_SOURCE
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c, ...) do { if (!(c)) { printf("FAILED %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)
#define NEAR(a, b, eps) (fabs((double)(a) - (double)(b)) <= (eps))
#define DEG (M_PI / 180)

#include "ps5_motion.h"

// A DualSense reading (push convention, as SDL's DS4 frame) of a pad at rest whose orientation is given in the Switch
// frame by its gravity vector g_sw (gravity convention, G): DualSense x = Switch x, y = Switch z, z = -Switch y; push
// = -gravity.
static void ds_from_switch_gravity(const double g_sw[3], float a[3], int push) {
    double s = push ? -1 : 1;
    a[0] = (float)(s * g_sw[0]);
    a[1] = (float)(s * g_sw[2]);
    a[2] = (float)(-s * g_sw[1]);
}

#if PART == 1
static void test_axes(void) {
    float g0[3] = {0, 0, 0};
    double acc[3], gyro[3];
    // flat face up: push reads +1 G out of the face (DualSense y)
    float flat[3] = {0, 1, 0};
    CHECK(ps5_motion_axes(flat, g0, 1, acc, gyro), "flat sample refused");
    CHECK(NEAR(acc[0], 0, 1e-9) && NEAR(acc[1], 0, 1e-9) && NEAR(acc[2], -1, 1e-9), "flat face up: %g %g %g, want 0 0 -1",
          acc[0], acc[1], acc[2]);
    // the gravity convention reads -1 G there: the same Switch value with sign -1
    float flat_g[3] = {0, -1, 0};
    CHECK(ps5_motion_axes(flat_g, g0, -1, acc, gyro) && NEAR(acc[2], -1, 1e-9), "gravity-convention flat: z %g", acc[2]);
    // right side down 45 deg (roll): gravity toward +x
    double r = 45 * DEG, sw[3] = {sin(r), 0, -cos(r)};
    float a[3];
    ds_from_switch_gravity(sw, a, 1);
    CHECK(ps5_motion_axes(a, g0, 1, acc, gyro) && NEAR(acc[0], sin(r), 1e-6) && NEAR(acc[2], -cos(r), 1e-6),
          "right down: %g %g %g", acc[0], acc[1], acc[2]);
    // left side down: -x
    sw[0] = -sin(r);
    ds_from_switch_gravity(sw, a, 1);
    CHECK(ps5_motion_axes(a, g0, 1, acc, gyro) && NEAR(acc[0], -sin(r), 1e-6), "left down: x %g", acc[0]);
    // top edge raised toward the face (pitch up 60 deg): gravity toward -y
    double p = 60 * DEG, up[3] = {0, -sin(p), -cos(p)};
    ds_from_switch_gravity(up, a, 1);
    CHECK(ps5_motion_axes(a, g0, 1, acc, gyro) && NEAR(acc[1], -sin(p), 1e-6) && NEAR(acc[2], -cos(p), 1e-6),
          "pitch up: %g %g %g", acc[0], acc[1], acc[2]);
    // pure rotations: SDL/DS frame rate about its own x, y (out of face), z (toward player) -> Switch x, z, -y
    float rx[3] = {1, 0, 0}, ry[3] = {0, 1, 0}, rz[3] = {0, 0, 1};
    CHECK(ps5_motion_axes(flat, rx, 1, acc, gyro) && gyro[0] == 1 && gyro[1] == 0 && gyro[2] == 0, "pitch rate");
    CHECK(ps5_motion_axes(flat, ry, 1, acc, gyro) && gyro[2] == 1 && gyro[0] == 0 && gyro[1] == 0, "yaw rate");
    CHECK(ps5_motion_axes(flat, rz, 1, acc, gyro) && gyro[1] == -1 && gyro[0] == 0 && gyro[2] == 0, "roll rate");
    // the mapping is a proper rotation: a right-handed cross product survives it
    {
        double ex[3], ey[3], ez[3], t[3];
        float fx[3] = {1, 0, 0}, fy[3] = {0, 1, 0}, fz[3] = {0, 0, 1};
        ps5_motion_axes(flat, fx, 1, t, ex), ps5_motion_axes(flat, fy, 1, t, ey), ps5_motion_axes(flat, fz, 1, t, ez);
        double c[3] = {ex[1] * ey[2] - ex[2] * ey[1], ex[2] * ey[0] - ex[0] * ey[2], ex[0] * ey[1] - ex[1] * ey[0]};
        CHECK(NEAR(c[0], ez[0], 1e-12) && NEAR(c[1], ez[1], 1e-12) && NEAR(c[2], ez[2], 1e-12), "gyro map not a rotation");
    }
    // refused: NaN, Inf, out of range, all zero, unknown sign; outputs untouched
    float nan3[3] = {NAN, 1, 0}, inf3[3] = {0, INFINITY, 0}, big[3] = {0, 9, 0}, fast[3] = {40, 0, 0};
    acc[0] = 123;
    CHECK(!ps5_motion_axes(nan3, g0, 1, acc, gyro) && acc[0] == 123, "NaN accepted");
    CHECK(!ps5_motion_axes(inf3, g0, 1, acc, gyro), "Inf accepted");
    CHECK(!ps5_motion_axes(flat, nan3, 1, acc, gyro), "NaN gyro accepted");
    CHECK(!ps5_motion_axes(big, g0, 1, acc, gyro), "9 G accepted");
    CHECK(!ps5_motion_axes(flat, fast, 1, acc, gyro), "40 rad/s accepted");
    CHECK(!ps5_motion_axes(g0, g0, 1, acc, gyro), "all-zero reading accepted");
    CHECK(!ps5_motion_axes(flat, g0, 0, acc, gyro), "unknown sign accepted");
}

static void test_sign_vote(void) {
    Ps5MotionCal c;
    float g0[3] = {0, 0, 0}, push[3] = {0, 1, 0}, grav[3] = {0, -1, 0}, side[3] = {1, 0, 0}, turn[3] = {1, 0, 0};
    ps5_motion_cal_reset(&c);
    int s = 0;
    for (int i = 0; i < 100 && !s; i++) s = ps5_motion_sign_vote(&c, push, g0, 0.004);
    CHECK(s == 1, "push convention: sign %d", s);
    ps5_motion_cal_reset(&c);
    s = 0;
    for (int i = 0; i < 100 && !s; i++) s = ps5_motion_sign_vote(&c, grav, g0, 0.004);
    CHECK(s == -1, "gravity convention: sign %d", s);
    ps5_motion_cal_reset(&c);
    for (int i = 0; i < 500; i++) s = ps5_motion_sign_vote(&c, side, g0, 0.004);   // on its side: no vote
    CHECK(s == 0, "a pad on its side decided the sign");
    for (int i = 0; i < 500; i++) s = ps5_motion_sign_vote(&c, push, turn, 0.004);   // turning: no vote
    CHECK(s == 0, "a turning pad decided the sign");
}

// A still pad, gravity sw (Switch frame), gyro bias b; n samples of 4 ms; returns the corrected gyro's last value.
static void run_still(Ps5MotionCal *c, const double sw[3], const double b[3], int n, double out[3]) {
    for (int i = 0; i < n; i++) {
        double acc[3] = {sw[0], sw[1], sw[2]}, gyro[3] = {b[0], b[1], b[2]};
        ps5_motion_cal_step(c, acc, gyro, 0.004);
        memcpy(out, gyro, sizeof gyro);
    }
}

static void test_bias(void) {
    Ps5MotionCal c;
    ps5_motion_cal_reset(&c);
    const double b = 1.5 * DEG, flat[3] = {0, 0, -1}, bias[3] = {b, -b, 0.5 * b};
    double out[3];
    run_still(&c, flat, bias, 1250, out);   // 5 s still
    CHECK(fabs(out[0]) < 0.05 * DEG && fabs(out[1]) < 0.05 * DEG && fabs(out[2]) < 0.05 * DEG,
          "1.5 deg/s bias after 5 s still: %g %g %g deg/s left", out[0] / DEG, out[1] / DEG, out[2] / DEG);
    CHECK(NEAR(c.bias[0], b, 0.05 * DEG), "bias x %g deg/s", c.bias[0] / DEG);
    // a pad turning at 30 deg/s about y (roll) for 3 s: the bias holds
    double held[3];
    memcpy(held, c.bias, sizeof held);
    double ang = 0;
    for (int i = 0; i < 750; i++) {
        ang += 30 * DEG * 0.004;
        double acc[3] = {sin(ang), 0, -cos(ang)}, gyro[3] = {bias[0], 30 * DEG + bias[1], bias[2]};
        ps5_motion_cal_step(&c, acc, gyro, 0.004);
    }
    CHECK(NEAR(c.bias[0], held[0], 1e-9) && NEAR(c.bias[1], held[1], 1e-9), "a turning pad moved the bias");
    // a slow turn (2 deg/s, inside the gyro window) for 10 s: the drift check keeps the bias near the true one
    ps5_motion_cal_reset(&c);
    ang = 0;
    for (int i = 0; i < 2500; i++) {
        ang += 2 * DEG * 0.004;
        double acc[3] = {sin(ang), 0, -cos(ang)}, gyro[3] = {0, 2 * DEG, 0};
        ps5_motion_cal_step(&c, acc, gyro, 0.004);
    }
    CHECK(fabs(c.bias[1]) < 1.0 * DEG, "a slow 2 deg/s turn learnt as %g deg/s of bias", c.bias[1] / DEG);
    // shaken (|a| far from 1 G) while the gyro reads only the bias: not still
    ps5_motion_cal_reset(&c);
    for (int i = 0; i < 1000; i++) {
        double acc[3] = {0, 0, i & 1 ? -1.6 : -0.4}, gyro[3] = {bias[0], bias[1], bias[2]};
        ps5_motion_cal_step(&c, acc, gyro, 0.004);
    }
    CHECK(c.bias[0] == 0 && c.bias[1] == 0, "a shaken pad learnt a bias");
    // a bias beyond the cap is not learnt past it
    ps5_motion_cal_reset(&c);
    const double huge[3] = {0.055, 0, 0};
    run_still(&c, flat, huge, 2500, out);
    CHECK(c.bias[0] <= 0.1 + 1e-12, "bias past its cap: %g", c.bias[0]);
    // reset: all gone
    ps5_motion_cal_reset(&c);
    CHECK(c.bias[0] == 0 && !c.have_down && !c.acc_sign && c.still_s == 0, "reset left state");
}

// The console's still pad (probe, 08/12/2026): gravity (0.015, 0.175, -0.98) G with +-0.035 G of noise per sample on
// each axis, gyro bias (0.0047, -0.0104, -0.0011) rad/s with +-0.002 of noise, and now and then a stray sample near
// (0, 0, -1). 10 s still must learn the bias to within 0.1 deg/s; the raw samples alone never let a window finish.
static uint32_t rng = 12345;
static double noise(double amp) {   // uniform in [-amp, amp], deterministic
    rng = rng * 1664525u + 1013904223u;
    return amp * (2.0 * (rng >> 8) / 16777215.0 - 1.0);
}
static void test_bias_noisy(void) {
    Ps5MotionCal c;
    ps5_motion_cal_reset(&c);
    double g[3] = {0.015, 0.175, -0.98}, n = sqrt(g[0] * g[0] + g[1] * g[1] + g[2] * g[2]);
    for (int i = 0; i < 3; i++) g[i] /= n;
    const double b[3] = {0.0047, -0.0104, -0.0011};
    for (int s = 0; s < 2500; s++) {   // 10 s at 250 Hz
        double acc[3], gyro[3];
        for (int i = 0; i < 3; i++) acc[i] = g[i] + noise(0.035), gyro[i] = b[i] + noise(0.002);
        if (s % 400 == 399) acc[0] = 0, acc[1] = 0, acc[2] = -1.008;   // the stray sample
        ps5_motion_cal_step(&c, acc, gyro, 0.004);
    }
    for (int i = 0; i < 3; i++)
        CHECK(fabs(c.bias[i] - b[i]) < 0.1 * DEG, "noisy still pad: bias %d %g deg/s, want %g", i, c.bias[i] / DEG,
              b[i] / DEG);
}

static void test_tilt(void) {
    Ps5MotionCal c;
    ps5_motion_cal_reset(&c);
    CHECK(ps5_motion_roll(&c) == 0, "roll before any sample");
    const double flat[3] = {0, 0, -1}, none[3] = {0, 0, 0};
    double out[3];
    run_still(&c, flat, none, 10, out);
    CHECK(NEAR(ps5_motion_roll(&c), 0, 1e-9), "flat roll %g", ps5_motion_roll(&c));
    // turn right side down by 30 deg at 120 deg/s; the accelerometer is held at the start (gyro alone carries it)
    for (int i = 0; i < 63; i++) {   // 0.25 s
        double acc[3] = {0, 0, -1.5}, gyro[3] = {0, 120 * DEG, 0};   // 1.5 G: not trusted
        ps5_motion_cal_step(&c, acc, gyro, 0.004);
    }
    double rr = ps5_motion_roll(&c) / DEG;
    CHECK(rr > 28 && rr < 32, "gyro-only right turn: roll %g deg, want ~30", rr);
    // then still at 30 deg: settles there
    double r30[3] = {sin(30 * DEG), 0, -cos(30 * DEG)};
    run_still(&c, r30, none, 500, out);
    CHECK(NEAR(ps5_motion_roll(&c) / DEG, 30, 0.5), "settled roll %g", ps5_motion_roll(&c) / DEG);
    // left 30 deg from the accelerometer alone: symmetric
    ps5_motion_cal_reset(&c);
    double l30[3] = {-sin(30 * DEG), 0, -cos(30 * DEG)};
    run_still(&c, l30, none, 10, out);
    CHECK(NEAR(ps5_motion_roll(&c) / DEG, -30, 1e-6), "left roll %g", ps5_motion_roll(&c) / DEG);
    // roll does not depend on pitch: 20 deg right, raised 50 deg toward the face
    ps5_motion_cal_reset(&c);
    double ph = 50 * DEG, rl = 20 * DEG, v[3] = {sin(rl), -cos(rl) * sin(ph), -cos(rl) * cos(ph)};
    run_still(&c, v, none, 10, out);
    CHECK(NEAR(ps5_motion_roll(&c) / DEG, 20, 1e-6), "pitched roll %g", ps5_motion_roll(&c) / DEG);
}

static void test_steer(void) {
    CHECK(ps5_gyro_steer_value(0, 1, 0.05) == 0, "level not 0");
    CHECK(ps5_gyro_steer_value(2 * DEG, 1, 0.05) == 0, "2 deg inside the 0.05 dead zone (2.25 deg) steered");
    CHECK(ps5_gyro_steer_value(3 * DEG, 1, 0.05) > 0, "3 deg past the dead zone did not steer");
    for (double d = 0; d <= 90; d += 0.5) {
        int32_t rgt = ps5_gyro_steer_value(d * DEG, 1, 0.05), lft = ps5_gyro_steer_value(-d * DEG, 1, 0.05);
        CHECK(rgt == -lft, "asymmetric at %g deg: %d %d", d, rgt, lft);
        CHECK(rgt >= 0 && rgt <= 32767, "out of range at %g: %d", d, rgt);
    }
    CHECK(ps5_gyro_steer_value(45 * DEG, 1, 0.05) == 32767, "45 deg not full lock");
    CHECK(ps5_gyro_steer_value(80 * DEG, 1, 0) == 32767 && ps5_gyro_steer_value(-80 * DEG, 1, 0) == -32767, "clamp");
    // just past the dead zone starts near zero: no jump
    CHECK(ps5_gyro_steer_value((0.05 * 45 + 0.01) * DEG, 1, 0.05) < 200, "jump at the dead zone's edge");
    // sensitivity: monotonic, 2 doubles at small angles
    int32_t a1 = ps5_gyro_steer_value(10 * DEG, 1, 0), a2 = ps5_gyro_steer_value(10 * DEG, 2, 0);
    CHECK(abs(a2 - 2 * a1) <= 1, "sens 2: %d vs 2 x %d", a2, a1);
    int32_t prev = -1;
    for (double s = 0.25; s <= 2.5; s += 0.05) {
        int32_t v = ps5_gyro_steer_value(15 * DEG, s, 0.05);
        CHECK(v >= prev, "not monotonic in sensitivity at %g", s);
        prev = v;
    }
    CHECK(ps5_gyro_steer_value(45 * DEG, 0.25, 0) < 32767 / 3, "sens 0.25 at 45 deg: %d",
          ps5_gyro_steer_value(45 * DEG, 0.25, 0));
    CHECK(ps5_gyro_steer_value(NAN, 1, 0.05) == 0 && ps5_gyro_steer_value(INFINITY, 1, 0.05) == 0 &&
          ps5_gyro_steer_value(10 * DEG, NAN, 0.05) == 0, "NaN or Inf steered");
    CHECK(ps5_gyro_steer_value(20 * DEG, 1, 5) == ps5_gyro_steer_value(20 * DEG, 1, 0.25), "dead zone not capped");
    // the mix
    CHECK(ps5_gyro_steer_mix(0, 20000) == 20000, "stick at rest: gyro alone");
    CHECK(ps5_gyro_steer_mix(-32767, 32767) == -32767, "full stick overrides");
    CHECK(ps5_gyro_steer_mix(16384, -32767) == 16384, "half stick overrides");
    CHECK(ps5_gyro_steer_mix(30000, 30000) == 30000, "past half travel the stick alone");
    for (int32_t s = -32767; s <= 32767; s += 97)   // never out of range, whatever the pair
        for (int32_t g = -32767; g <= 32767; g += 4093) {
            int32_t m = ps5_gyro_steer_mix(s, g);
            if (m < -32767 || m > 32767) { CHECK(0, "mix %d %d -> %d", s, g, m); break; }
        }
    int32_t last = ps5_gyro_steer_mix(0, 20000);
    for (int32_t s = 0; s <= 16384; s += 256) {   // sweep the stick against the gyro: no step bigger than the stick's
        int32_t m = ps5_gyro_steer_mix(-s, 20000);
        CHECK(abs(m - last) <= 600, "jump of %d at stick %d", abs(m - last), -s);
        last = m;
    }
    // knobs
    int bad;
    CHECK(ps5_gyro_steer_mode(NULL) == 0 && ps5_gyro_steer_mode("0") == 0 && ps5_gyro_steer_mode("1") == 1 &&
          ps5_gyro_steer_mode("probe") == 2 && ps5_gyro_steer_mode("yes") == 0, "mode parse");
    CHECK(ps5_motion_knob("1.5", 0.25, 2.5, 1, &bad) == 1.5 && !bad, "knob");
    CHECK(ps5_motion_knob("3", 0.25, 2.5, 1, &bad) == 1 && bad, "knob out of range");
    CHECK(ps5_motion_knob("x", 0, 0.25, 0.05, &bad) == 0.05 && bad, "knob not a number");
    CHECK(ps5_motion_knob("nan", 0, 0.25, 0.05, &bad) == 0.05 && bad, "knob NaN");
    CHECK(ps5_motion_knob(NULL, 0, 0.25, 0.05, &bad) == 0.05 && !bad, "knob unset");
}

int main(void) {
    test_axes();
    test_sign_vote();
    test_bias();
    test_bias_noisy();
    test_tilt();
    test_steer();
    if (failures) return 1;
    printf("ok\n");
    return 0;
}
#endif

#if PART == 2
// ---- the console, stubbed
typedef struct MotionFusion { int fed, restarts; double acc[3], gyro[3]; } MotionFusion;
static MotionFusion fusion[8];
static int s_motion_on = 1, s_race = 1;
static uint64_t s_now = 1000000000ull;
static const char *s_cfg[3];   // STEER, SENS, DEADZONE
static unsigned s_cfg_ver = 1;
static int32_t s_list[4] = {100, -1, -1, -1};
static int s_handle_ok[1000], s_handle_base = 10;
static int s_enabled[1000], s_read_fail[1000], s_disconnected[1000], s_intercepted[1000];
static float s_acc[1000][3], s_gyro[1000][3];

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void rt_log(const char *fmt, ...) { (void)fmt; }
const char *cfg_get(const char *n) {
    if (!strcmp(n, "MKW_PS5_GYRO_STEER")) return s_cfg[0];
    if (!strcmp(n, "MKW_PS5_GYRO_SENS")) return s_cfg[1];
    if (!strcmp(n, "MKW_PS5_GYRO_DEADZONE")) return s_cfg[2];
    return NULL;
}
unsigned cfg_version(void) { return s_cfg_ver; }
uint64_t kern_now_ns(void) { return s_now; }
int input_motion_enabled(void) { return s_motion_on; }
MotionFusion *motion_player(int p) { return &fusion[p]; }
void motion_restart(MotionFusion *m) { m->restarts++; }
static uint64_t s_fed_at[8][2];   // the last two times each player's fusion was fed
void motion_feed(MotionFusion *m, const double a[3], const double g[3], uint64_t now) {
    int p = (int)(m - fusion);
    s_fed_at[p][0] = s_fed_at[p][1], s_fed_at[p][1] = now;
    m->fed++;
    memcpy(m->acc, a, sizeof m->acc), memcpy(m->gyro, g, sizeof m->gyro);
}
int sceUserServiceGetInitialUser(int32_t *u) { *u = 100; return 0; }
int sceUserServiceGetLoginUserIdList(int32_t l[4]) { memcpy(l, s_list, sizeof s_list); return 0; }
int scePadGetHandle(int32_t u, int32_t t, int32_t i) { (void)t, (void)i; return u >= 0 && u < 1000 && s_handle_ok[u] ? s_handle_base + u : -1; }
int scePadSetMotionSensorState(int32_t h, bool on) { s_enabled[h - s_handle_base] += on; return 0; }
// scePadRead: s_batch reports per call, 4 ms apart by their timestamps, the newest at s_now. No scePadReadState stub:
// the thread must not read the pad itself (it took the game's reports, T-046), and a call would not link.
static int s_batch = 1, s_reads;
static uint8_t s_last[64 * PS5_PAD_DATA_SIZE];   // what the last scePadRead wrote, to check the tap passes it through
int scePadRead(int32_t h, void *data, int32_t count) {
    int u = h - s_handle_base;
    s_reads++;
    if (u < 0 || u >= 1000 || s_read_fail[u]) return -1;
    int n = s_batch < count ? s_batch : count;
    for (int i = 0; i < n; i++) {
        uint8_t *d = (uint8_t *)data + i * PS5_PAD_DATA_SIZE;
        memset(d, 0, PS5_PAD_DATA_SIZE);
        uint32_t b = s_intercepted[u] ? PS5_PAD_DATA_INTERCEPTED : 0x10u * (uint32_t)i;
        uint64_t ts = s_now / 1000 - 4000u * (uint64_t)(n - 1 - i);
        memcpy(d + PS5_PAD_DATA_BUTTONS, &b, 4);
        d[4] = (uint8_t)(100 + i);   // left stick x: the game's part of the report
        memcpy(d + PS5_PAD_DATA_ACC, s_acc[u], 12);
        memcpy(d + PS5_PAD_DATA_GYRO, s_gyro[u], 12);
        d[PS5_PAD_DATA_CONNECTED] = !s_disconnected[u];
        memcpy(d + PS5_PAD_DATA_TIMESTAMP, &ts, 8);
    }
    memcpy(s_last, data, (size_t)n * PS5_PAD_DATA_SIZE);
    return n;
}
typedef void (*PlatThreadFn)(void *);
static PlatThreadFn s_spawned;
int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) { (void)arg, (void)name, (void)stack; s_spawned = fn; return 1; }
void plat_wait_ns(uint64_t ns) { (void)ns; }
#define PLATFORM_H_STUBBED
#include "ps5_motion_pad.c"

// The template's pad poll: scePadRead through the tap for each signed-in user's pad; the game must get exactly what
// scePadRead gave.
static void game_poll(void) {
    static uint8_t buf[64 * PS5_PAD_DATA_SIZE];
    for (int i = 0; i < 4; i++) {
        int u = s_list[i];
        if (u < 0 || !s_handle_ok[u]) continue;
        memset(buf, 0xee, sizeof buf);
        int before = s_reads, n = ps5_pad_read_tap(s_handle_base + u, buf, 64);
        CHECK(s_reads == before + 1, "the tap read the pad %d times", s_reads - before);
        if (s_read_fail[u]) CHECK(n == -1, "failed read returned %d", n);
        else CHECK(n == s_batch && !memcmp(buf, s_last, (size_t)n * PS5_PAD_DATA_SIZE), "the game's reports changed");
    }
}
// One tick of the thread's loop (its body without the wait), 4 ms later, after the game's poll.
static PadSlots slots;
static uint64_t scanned;
static void tick(void) {
    s_now += 4000000;
    game_poll();
    if (!scanned || s_now - scanned >= SCAN_NS) knobs(), scan(&slots, s_now), scanned = s_now;
    const int m = atomic_load(&mode), feed = input_motion_enabled();
    atomic_store(&tap_wanted, feed || m);
    if (!feed && !m) {
        for (int p = 0; p < PAD_SLOTS; p++) mpads[p].tap = NULL;
        return;
    }
    for (int p = 0; p < PAD_SLOTS; p++) pad_drain(p, s_now, m, feed);
}
static void pad_at(int u, double roll_deg, const float gyro[3]) {
    double r = roll_deg * DEG, sw[3] = {sin(r), 0, -cos(r)};
    ds_from_switch_gravity(sw, s_acc[u], 1);
    memcpy(s_gyro[u], gyro, 12);
}

int main(void) {
    const float g0[3] = {0, 0, 0}, bias[3] = {(float)(1.5 * DEG), 0, 0};
    for (int u = 100; u <= 400; u += 100) s_handle_ok[u] = 1, pad_at(u, 0, g0);
    ps5_motion_start();
    CHECK(s_spawned == motion_pad_main, "no thread spawned");
    ps5_motion_start();   // once only
    // the thread's start without its loop
    pad_slots_init(&slots, 100);
    for (int p = 0; p < PAD_SLOTS; p++) mpads[p] = (MotionPad){.user = slots.user[p], .handle = -1};
    for (int i = 0; i < 100; i++) tick();
    CHECK(s_enabled[100] >= 1, "player 1's motion sensor not enabled");
    CHECK(fusion[0].fed > 30 && mpads[0].cal.acc_sign == 1, "player 1 not fed (%d) or sign %d", fusion[0].fed,
          mpads[0].cal.acc_sign);
    CHECK(NEAR(fusion[0].acc[2], -1, 1e-6), "player 1 flat: z %g", fusion[0].acc[2]);
    CHECK(fusion[1].fed == 0 && !mpads[1].live, "player 2 fed with nobody signed in");
    CHECK(ps5_motion_steer(0, s_now) == 0, "steering with MKW_PS5_GYRO_STEER unset");
    // users 200, 300, 400 sign in: players 2-4
    int32_t l4[4] = {100, 200, 300, 400};
    memcpy(s_list, l4, sizeof l4);
    for (int i = 0; i < 300; i++) tick();   // 1.2 s: one scan
    for (int p = 1; p < 4; p++) CHECK(fusion[p].fed > 30 && s_enabled[100 * (p + 1)] >= 1, "player %d not fed", p + 1);
    // the enable is repeated every 2 s
    int en = s_enabled[100];
    for (int i = 0; i < 800; i++) tick();
    CHECK(s_enabled[100] > en, "motion sensor not re-enabled");
    // a bias on player 1, still: learnt
    memcpy(s_gyro[100], bias, 12);
    for (int i = 0; i < 1500; i++) tick();
    CHECK(NEAR(mpads[0].cal.bias[0], 1.5 * DEG, 0.05 * DEG), "player 1 bias %g deg/s", mpads[0].cal.bias[0] / DEG);
    CHECK(fabs(fusion[0].gyro[0]) < 0.05 * DEG, "fed gyro keeps the bias: %g", fusion[0].gyro[0]);
    // disconnect: the calibration starts over, steering stops
    s_disconnected[100] = 1;
    tick();
    CHECK(!mpads[0].live && mpads[0].cal.bias[0] == 0 && !mpads[0].cal.acc_sign, "disconnect kept the calibration");
    int fed = fusion[0].fed;
    for (int i = 0; i < 10; i++) tick();
    CHECK(fusion[0].fed == fed, "fed while disconnected");
    s_disconnected[100] = 0;
    for (int i = 0; i < 100; i++) tick();
    CHECK(mpads[0].live && fusion[0].fed > fed, "not back after reconnecting");
    // a new handle for player 2 (the template reopened the pad): starts over, fusion restarted
    for (int i = 0; i < 1500; i++) tick();
    mpads[1].cal.bias[0] = 0.01;
    int rs = fusion[1].restarts;
    s_handle_base = 20;   // every handle moves
    for (int i = 0; i < 300; i++) tick();
    CHECK(fusion[1].restarts > rs && mpads[1].handle == 20 + 200, "changed handle not picked up");
    CHECK(fabs(mpads[1].cal.bias[0]) < 0.005, "changed handle kept the old bias");
    // a failed read: dropped
    s_read_fail[300] = 1;
    tick();
    CHECK(!mpads[2].live, "failed read left player 3 live");
    s_read_fail[300] = 0;
    // intercepted (the system has the pad): not fed
    s_intercepted[400] = 1;
    fed = fusion[3].fed;
    for (int i = 0; i < 20; i++) tick();
    CHECK(fusion[3].fed == fed, "fed while intercepted");
    s_intercepted[400] = 0;
    // MKW_MOTION=0: not fed
    s_motion_on = 0;
    fed = fusion[0].fed;
    for (int i = 0; i < 20; i++) tick();
    CHECK(fusion[0].fed == fed, "fed with MKW_MOTION=0");
    // gyro steering on: player 1 tilted right 20 deg
    s_cfg[0] = "1", s_cfg_ver++;
    for (int i = 0; i < 300; i++) tick();
    pad_at(100, 20, bias);   // the pad keeps its bias
    for (int i = 0; i < 1500; i++) tick();   // teleported without gyro: the 2/s pull settles it
    int32_t st = ps5_motion_steer(0, s_now);
    CHECK(st > 10000 && st < 20000, "20 deg right at sens 1: %d", st);
    CHECK(fusion[0].fed == fed, "steering fed the fusion with MKW_MOTION=0");
    pad_at(100, -20, bias);
    for (int i = 0; i < 1500; i++) tick();   // teleported without gyro: the 2/s pull settles it
    CHECK(abs(ps5_motion_steer(0, s_now) + st) < 50, "left not the mirror of right: %d vs %d", ps5_motion_steer(0, s_now), st);
    // sensitivity 2, live
    s_cfg[1] = "2", s_cfg_ver++;
    for (int i = 0; i < 500; i++) tick();
    CHECK(ps5_motion_steer(0, s_now) < -25000, "sens 2: %d", ps5_motion_steer(0, s_now));
    // out of range knobs fall back
    s_cfg[1] = "9", s_cfg[2] = "-1", s_cfg_ver++;
    for (int i = 0; i < 300; i++) tick();
    CHECK(sens == 1.0 && deadzone == 0.05, "bad knobs: %g %g", sens, deadzone);
    // stale: nothing read for 100 ms
    s_now += 200000000;
    CHECK(ps5_motion_steer(0, s_now) == 0, "stale steering");
    CHECK(ps5_motion_steer(-1, s_now) == 0 && ps5_motion_steer(4, s_now) == 0, "player out of range");
    // the game polls every 16 ms and gets 4 reports each time: every one feeds the fusion, 4 ms apart, in order
    s_cfg[0] = "0", s_cfg_ver++, s_motion_on = 1;
    for (int i = 0; i < 300; i++) tick();
    s_batch = 4;
    fed = fusion[0].fed;
    for (int i = 0; i < 50; i++) s_now += 12000000, tick();
    CHECK(fusion[0].fed - fed == 200, "4 reports a poll: fed %d of 200", fusion[0].fed - fed);
    CHECK(s_fed_at[0][1] - s_fed_at[0][0] == 4000000, "reports not 4 ms apart: %llu ns",
          (unsigned long long)(s_fed_at[0][1] - s_fed_at[0][0]));
    // the thread stalls for 100 polls: the ring keeps 64 reports and drops the rest, nothing overruns
    for (int i = 0; i < 100; i++) s_now += 16000000, game_poll();
    Tap *t0 = tap_find(mpads[0].handle);
    CHECK(t0 && atomic_load(&t0->head) - atomic_load(&t0->tail) == TAP_RING, "full ring holds %u",
          t0 ? atomic_load(&t0->head) - atomic_load(&t0->tail) : 0);
    fed = fusion[0].fed;
    tick();
    CHECK(fusion[0].fed - fed == TAP_RING + 4 - 4 || fusion[0].fed - fed == TAP_RING, "after the stall fed %d",
          fusion[0].fed - fed);
    s_batch = 1;
    // nothing wants the sensor: the tap only reads, the rings stay as they are
    s_motion_on = 0;
    tick();
    uint32_t head0 = atomic_load(&t0->head);
    for (int i = 0; i < 20; i++) tick();
    CHECK(atomic_load(&t0->head) == head0, "the tap copied reports nobody wanted");
    // probe: no steering value, still fed
    s_cfg[0] = "probe", s_cfg_ver++, s_motion_on = 1;
    for (int i = 0; i < 300; i++) tick();
    CHECK(ps5_motion_steer(0, s_now) == 0, "probe steered");
    (void)s_race;
    if (failures) return 1;
    printf("ok\n");
    return 0;
}
#endif
