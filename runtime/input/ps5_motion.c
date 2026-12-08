// The DualSense's six-axis sensor on the PS5, console-free (ps5_motion.h): axes, rest bias, tilt and gyro steering.
#include "ps5_motion.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define ACC_MAX_G 8.0       // the DualSense's accelerometer range is +-8 G
#define GYRO_MAX 35.0       // +-2000 deg/s = 34.9 rad/s
// Still: the gyro within 0.06 rad/s (3.4 deg/s) of the bias, and the low-passed acceleration within 5 % of 1 G and
// within 0.02 G of where the window began. The DualSense's rest bias is a few tenths of a degree per second to about
// 1.5 deg/s, inside the gyro window (console 08/12/2026: about 0.6 deg/s). A slow turn inside it is told apart by
// gravity moving: the gyro's mean is committed only after a whole still second, so a turn faster than 1.2 deg/s (0.02 G
// in 1 s) is never learnt; learning sample by sample took a 2 deg/s turn in as 1.5 deg/s of bias (test_ps5_motion.py).
// The acceleration is low-passed (0.1 s) because a DualSense lying still reads +-0.02-0.04 G from one sample to the next
// (console probe, 08/12/2026): compared raw against a 0.01 G limit, that noise broke the window 10-50 times per half
// second and the bias was never learnt. A turn about gravity itself (yaw) cannot be told apart and is learnt like a bias;
// yaw does not steer (ps5_motion_roll) and the game's fusion has no yaw reference anyway.
#define STILL_GYRO 0.06
#define STILL_ACC 0.05
#define STILL_DRIFT 0.02
#define ACC_LP_S 0.1        // the low pass's time constant: ~25 samples at 250 Hz, noise down about 5x
#define WINDOW_S 1.0        // a whole still second commits its mean: a hand's pause between moves is shorter
#define BIAS_STEP 0.6       // the bias moves this share of the way to each window's mean (1.5 deg/s -> 0.02 in 5 s)
#define BIAS_MAX 0.1        // 5.7 deg/s: more than a sensor's bias
// The tilt: the gyro carries it, the accelerometer pulls it back while it reads about 1 G (a held pad is hardly
// accelerated), at 2/s: about 0.5 s, quick enough that the gyro's leftover bias cannot walk the steering.
#define TILT_GAIN 2.0
#define TILT_ACC 0.15
#define SIGN_VOTE_S 0.25    // still seconds that decide the accelerometer's sign

// The builtin, not <math.h>'s isfinite: the PS5 SDK's is a _Generic macro that clang's -Wextra flags at every use.
static int finite1(double v) { return __builtin_isfinite(v); }
static int finite3f(const float v[3]) { return finite1(v[0]) && finite1(v[1]) && finite1(v[2]); }
static double norm3(const double v[3]) { return sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }

int ps5_motion_axes(const float a[3], const float g[3], int acc_sign, double acc[3], double gyro[3]) {
    if (!finite3f(a) || !finite3f(g) || (acc_sign != 1 && acc_sign != -1)) return 0;
    double an = 0;
    for (int i = 0; i < 3; i++) {
        if (fabsf(a[i]) > ACC_MAX_G || fabsf(g[i]) > GYRO_MAX) return 0;
        an += (double)a[i] * a[i];
    }
    if (an < 0.05 * 0.05) return 0;   // all zero: not a reading
    const double s = -(double)acc_sign;   // push -> gravity
    acc[0] = s * a[0];
    acc[1] = -s * a[2];
    acc[2] = s * a[1];
    gyro[0] = g[0];
    gyro[1] = -(double)g[2];
    gyro[2] = g[1];
    return 1;
}

void ps5_motion_cal_reset(Ps5MotionCal *c) { memset(c, 0, sizeof *c); }

int ps5_motion_sign_vote(Ps5MotionCal *c, const float a[3], const float g[3], double dt) {
    if (c->acc_sign) return c->acc_sign;
    if (!finite3f(a) || !finite3f(g) || !(dt > 0 && dt < 0.1)) return 0;
    double an = sqrt((double)a[0] * a[0] + (double)a[1] * a[1] + (double)a[2] * a[2]);
    double gn = sqrt((double)g[0] * g[0] + (double)g[1] * g[1] + (double)g[2] * g[2]);
    if (gn > 2 * STILL_GYRO || fabs(an - 1) > 2 * STILL_ACC || fabs((double)a[1]) < 0.5) return 0;
    c->sign_vote += a[1] > 0 ? dt : -dt;
    if (c->sign_vote >= SIGN_VOTE_S) c->acc_sign = 1;
    else if (c->sign_vote <= -SIGN_VOTE_S) c->acc_sign = -1;
    return c->acc_sign;
}

static void learn_bias(Ps5MotionCal *c, const double acc[3], const double gyro[3], double dt) {
    if (!c->have_lp) memcpy(c->acc_lp, acc, sizeof c->acc_lp), c->have_lp = 1;
    const double k = dt / ACC_LP_S > 1 ? 1 : dt / ACC_LP_S;
    double dev[3], drift[3];
    for (int i = 0; i < 3; i++) {
        c->acc_lp[i] += k * (acc[i] - c->acc_lp[i]);
        dev[i] = gyro[i] - c->bias[i], drift[i] = c->acc_lp[i] - c->anchor[i];
    }
    const int still = norm3(dev) < STILL_GYRO && fabs(norm3(c->acc_lp) - 1) < STILL_ACC &&
                      (c->still_s == 0 || norm3(drift) < STILL_DRIFT);
    if (!still) {
        c->still_s = 0;
        return;
    }
    if (c->still_s == 0) memcpy(c->anchor, c->acc_lp, sizeof c->anchor), memset(c->sum, 0, sizeof c->sum);
    c->still_s += dt;
    for (int i = 0; i < 3; i++) c->sum[i] += gyro[i] * dt;
    if (c->still_s < WINDOW_S) return;
    for (int i = 0; i < 3; i++) {
        double b = c->bias[i] + BIAS_STEP * (c->sum[i] / c->still_s - c->bias[i]);
        c->bias[i] = b > BIAS_MAX ? BIAS_MAX : b < -BIAS_MAX ? -BIAS_MAX : b;
    }
    c->still_s = 0;   // the next window starts at the next sample, from where gravity is then
}

void ps5_motion_cal_step(Ps5MotionCal *c, const double acc[3], double gyro[3], double dt) {
    if (!(dt > 0)) dt = 0;
    learn_bias(c, acc, gyro, dt);
    for (int i = 0; i < 3; i++) gyro[i] -= c->bias[i];
    const double an = norm3(acc);
    if (!c->have_down) {
        if (an < 0.5) return;
        for (int i = 0; i < 3; i++) c->down[i] = acc[i] / an;
        c->have_down = 1;
        return;
    }
    // A direction fixed in the room, seen from the turning pad: d' = -w x d = d x w
    double *d = c->down, x[3] = {d[1] * gyro[2] - d[2] * gyro[1], d[2] * gyro[0] - d[0] * gyro[2],
                                 d[0] * gyro[1] - d[1] * gyro[0]};
    for (int i = 0; i < 3; i++) d[i] += x[i] * dt;
    if (fabs(an - 1) < TILT_ACC) {
        const double k = TILT_GAIN * dt > 1 ? 1 : TILT_GAIN * dt;
        for (int i = 0; i < 3; i++) d[i] += k * (acc[i] / an - d[i]);
    }
    const double n = norm3(d);
    if (n > 1e-6 && finite1(n))
        for (int i = 0; i < 3; i++) d[i] /= n;
    else c->have_down = 0;   // degenerate: the next sample starts the estimate over
}

double ps5_motion_roll(const Ps5MotionCal *c) {
    if (!c->have_down) return 0;
    double x = c->down[0] > 1 ? 1 : c->down[0] < -1 ? -1 : c->down[0];
    return asin(x);
}

int32_t ps5_gyro_steer_value(double roll, double sens, double deadzone) {
    if (!finite1(roll) || !finite1(sens) || !finite1(deadzone)) return 0;
    if (deadzone < 0) deadzone = 0;
    if (deadzone > 0.25) deadzone = 0.25;
    double n = roll / (M_PI / 4) * sens, m = fabs(n);
    if (m <= deadzone) return 0;
    m = (m - deadzone) / (1 - deadzone);
    if (m > 1) m = 1;
    return (int32_t)lrint((n < 0 ? -m : m) * 32767);
}

int32_t ps5_gyro_steer_mix(int32_t stick, int32_t gyro) {
    const double take = abs(stick) >= 16384 ? 1 : abs(stick) / 16384.0;
    double v = stick + (1 - take) * gyro;
    if (v > 32767) v = 32767;
    if (v < -32767) v = -32767;
    return (int32_t)lrint(v);
}

int ps5_gyro_steer_mode(const char *s) {
    if (!s) return 0;
    if (!strcmp(s, "1")) return 1;
    if (!strcmp(s, "probe")) return 2;
    return 0;
}

double ps5_motion_knob(const char *s, double lo, double hi, double def, int *bad) {
    if (bad) *bad = 0;
    if (!s || !*s) return def;
    char *end;
    double v = strtod(s, &end);
    if (end == s || *end || !(v >= lo && v <= hi)) {
        if (bad) *bad = 1;
        return def;
    }
    return v;
}
