// The DualSense's six-axis sensor on the PS5, the console-free part (tests/runtime/test_ps5_motion.py builds it on the
// host under ASan+UBSan): libScePad's reading to the Switch controller frame motion_fusion.c takes, the per-pad gyro
// rest bias, a tilt estimate and the direct gyro steering (MKW_PS5_GYRO_STEER) it gives. ps5_motion_pad.c is the
// console part: its thread reads the pads and calls these.
#pragma once

#include <stdint.h>

// libScePad's ScePadData (scePadRead and scePadReadState write the same 120 bytes; PS5_VulkanTemplate's platform.c
// reads buttons and sticks from it and asserts connected at 0x4c and the timestamp at 0x50): after the buttons (0x00),
// sticks and triggers (0x04-0x09) and two bytes of padding come the orientation quaternion (0x0c, 4 floats), the
// acceleration (0x1c, 3 floats, G) and the angular velocity (0x28, 3 floats, rad/s), then the touch data up to 0x4c.
// ABI offsets only; no SDK header is used.
enum {
    PS5_PAD_DATA_SIZE = 120,
    PS5_PAD_DATA_BUTTONS = 0x00,
    PS5_PAD_DATA_ACC = 0x1c,
    PS5_PAD_DATA_GYRO = 0x28,
    PS5_PAD_DATA_CONNECTED = 0x4c,
    PS5_PAD_DATA_TIMESTAMP = 0x50,   // u64, microseconds
};
#define PS5_PAD_DATA_INTERCEPTED 0x80000000u   // in the buttons while the system has the pad

// The DualSense's own axes as libScePad reports them, assumed to be the DualShock 4 sensor frame SDL documents
// (SDL_sensor.h): x to the right, y out of the face, z toward the player, the gyro right-handed in rad/s. Whether the
// accelerometer reads the push against gravity (lying flat: y = +1 G, as SDL's) or gravity itself (y = -1 G) is not
// documented outside the SDK: Ps5MotionCal finds it from the first still samples (a held pad is never face down) and
// MKW_PS5_GYRO_STEER=probe logs both frames to check every axis on the console.
//
// To the Switch frame (x right, y toward the top edge, z out of the face; gravity as it reads, lying face up
// z = -1 G): Switch x = x, Switch y = -z, Switch z = y, a rotation, so the gyro keeps its sense; the acceleration is
// also negated when it reads the push. acc_sign is +1 for push, -1 for gravity. Returns 0 (outputs untouched) for a
// sample that is not a reading: NaN or infinite, beyond the sensor's range (8 G, 35 rad/s = 2000 deg/s), or an
// accelerometer reading zero (sensors off or not reporting yet).
int ps5_motion_axes(const float acc_g[3], const float gyro_rad_s[3], int acc_sign, double acc[3], double gyro[3]);

// Per pad: the gyro rest bias, the accelerometer's sign and a tilt estimate. Zero it (ps5_motion_cal_reset) when the
// pad connects; a new pad starts over.
typedef struct {
    double bias[3];       // rad/s, Switch frame, subtracted from each sample
    double acc_lp[3];     // the acceleration low-passed (0.1 s): the stillness checks use it, not the noisy samples
    int have_lp;
    double anchor[3];     // the low-passed acceleration when the current still window began
    double still_s;       // how long the pad has been still in this window
    double sum[3];        // the gyro integrated over the window
    double down[3];       // gravity's direction in the controller frame (unit), as the accelerometer reads it
    int have_down;
    int acc_sign;         // 0 unknown, +1 push, -1 gravity
    double sign_vote;     // seconds of still samples whose out-of-face axis read positive minus negative
} Ps5MotionCal;

void ps5_motion_cal_reset(Ps5MotionCal *c);
// Find the accelerometer's sign from a raw (DualSense frame) sample. Returns the sign (+1, -1), or 0 while unknown:
// until then the sample is not used.
int ps5_motion_sign_vote(Ps5MotionCal *c, const float acc_g[3], const float gyro_rad_s[3], double dt);
// One converted sample, dt seconds after the last: the bias is learnt from whole seconds of stillness (gravity not
// moving) and subtracted from gyro (in place), and the tilt estimate advances (gyro, pulled toward the accelerometer while it reads about 1 G).
void ps5_motion_cal_step(Ps5MotionCal *c, const double acc[3], double gyro[3], double dt);
// The pad's roll, radians, positive with the right side down: how far its x axis dips below the horizon, whatever its
// pitch (held flat or raised toward the face). 0 until the first sample.
double ps5_motion_roll(const Ps5MotionCal *c);

// Direct gyro steering: the roll as a left-stick x value. 45 deg is full lock at sens 1; deadzone (a share of the
// range, 0-0.25) is taken out and the rest rescaled so steering starts from zero; clamped to +-32767, 0 for a NaN.
int32_t ps5_gyro_steer_value(double roll, double sens, double deadzone);
// The stick and the gyro together: the stick (already through its own dead zone) takes over as it moves, fully at
// half travel, so the player can always correct or override the tilt without a jump. Clamped to +-32767.
int32_t ps5_gyro_steer_mix(int32_t stick, int32_t gyro);

// MKW_PS5_GYRO_STEER: 0 off (unset, "0", anything else), 1 on, 2 probe.
int ps5_gyro_steer_mode(const char *s);
// A number setting in [lo, hi]; def when unset, not a number or out of range (*bad set then, when non-null).
double ps5_motion_knob(const char *s, double lo, double hi, double def, int *bad);

// ---- ps5_motion_pad.c (console only)
// Start the motion thread once (input.c, when the DualSense input starts). Callable from any thread.
void ps5_motion_start(void);
// Player p's (0-3) gyro steering as a left-stick x value: 0 unless MKW_PS5_GYRO_STEER=1 and the pad gave a reading in
// the last 100 ms. Two atomic loads: for the thread that polls the game's input.
int32_t ps5_motion_steer(int player, uint64_t now_ns);
// scePadRead for PS5_VulkanTemplate's pad poll (its platform.c is compiled with -DscePadRead=ps5_pad_read_tap): the
// reports go to the game unchanged, and their motion to this thread. The input thread only.
int ps5_pad_read_tap(int32_t handle, void *data, int32_t count);
