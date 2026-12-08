#include "head_tracking_pose.h"

#include <math.h>
#include <string.h>

// Match the existing BMI220 driver configuration: +/-16 g and +/-1000 dps.
#define ACCEL_LSB_PER_G 2048.0f
#define GYRO_RAD_PER_LSB (0.01745329252f / 32.768f)
#define RAD_TO_DEG 57.29577951f
#define CALIBRATION_SAMPLES 50
#define GRAVITY_GAIN 2.0f

static float norm(const float v[3])
{
    return sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
}

static head_rotation_t multiply(head_rotation_t a, head_rotation_t b)
{
    return (head_rotation_t){
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
    };
}

static head_rotation_t conjugate(head_rotation_t q)
{
    return (head_rotation_t){q.w, -q.x, -q.y, -q.z};
}

static void calibrate(head_tracking_pose_t *pose, const float accel[3], const float gyro[3],
                      bool accel_near_gravity)
{
    if (!accel_near_gravity || norm(gyro) > 2.0f / RAD_TO_DEG) {
        pose->stationary_samples = 0;
        memset(pose->startup_accel, 0, sizeof(pose->startup_accel));
        memset(pose->startup_gyro, 0, sizeof(pose->startup_gyro));
        return;
    }

    for (unsigned i = 0; i < 3; ++i) {
        pose->startup_accel[i] += accel[i];
        pose->startup_gyro[i] += gyro[i];
    }
    if (++pose->stationary_samples < CALIBRATION_SAMPLES) return;

    float gravity_norm = norm(pose->startup_accel);
    for (unsigned i = 0; i < 3; ++i) {
        pose->gravity[i] = pose->startup_accel[i] / gravity_norm;
        pose->gyro_bias[i] = pose->startup_gyro[i] / CALIBRATION_SAMPLES;
    }
    // The world frame is the sensor frame at startup, with measured gravity fixed in it.
    pose->reference = pose->orientation = (head_rotation_t){.w = 1.0f};
    pose->ready = true;
}

void head_tracking_pose_update(head_tracking_pose_t *pose, const int16_t accel[3],
                               const int16_t gyro[3], float dt)
{
    float a[3], omega[3];
    for (unsigned i = 0; i < 3; ++i) {
        a[i] = accel[i];
        omega[i] = gyro[i] * GYRO_RAD_PER_LSB;
    }
    float accel_norm = norm(a);
    bool trust_accel = accel_norm >= 0.85f * ACCEL_LSB_PER_G &&
                       accel_norm <= 1.15f * ACCEL_LSB_PER_G;
    if (!pose->ready) {
        calibrate(pose, a, omega, trust_accel);
        return;
    }
    if (dt <= 0.0f) return;

    for (unsigned i = 0; i < 3; ++i) omega[i] -= pose->gyro_bias[i];

    // Mahony-style proportional feedback from the measured and predicted gravity vectors.
    head_rotation_t q = pose->orientation;
    if (trust_accel) {
        head_rotation_t g = {0, pose->gravity[0], pose->gravity[1], pose->gravity[2]};
        head_rotation_t expected = multiply(multiply(conjugate(q), g), q);
        float gain = GRAVITY_GAIN / accel_norm;
        omega[0] += gain * (a[1] * expected.z - a[2] * expected.y);
        omega[1] += gain * (a[2] * expected.x - a[0] * expected.z);
        omega[2] += gain * (a[0] * expected.y - a[1] * expected.x);
    }

    // Apply the body-frame rotation to the current attitude.
    float speed = norm(omega);
    if (speed > 1e-6f) {
        float half_angle = 0.5f * speed * dt;
        float scale = sinf(half_angle) / speed;
        head_rotation_t step = {cosf(half_angle), omega[0] * scale, omega[1] * scale, omega[2] * scale};
        q = multiply(q, step);
    }
    float inv_length = 1.0f / sqrtf(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
    pose->orientation = (head_rotation_t){q.w * inv_length, q.x * inv_length,
                                          q.y * inv_length, q.z * inv_length};
}

void head_tracking_pose_angles(const head_tracking_pose_t *pose, float *yaw, float *pitch)
{
    head_rotation_t relative = multiply(conjugate(pose->reference), pose->orientation);
    // The existing air-mouse frame defines +X as pointing forward. Rotating that
    // vector makes head roll invisible to both axes. The mount should keep +Z up.
    float x = 1.0f - 2.0f * (relative.y * relative.y + relative.z * relative.z);
    float y = 2.0f * (relative.x * relative.y + relative.w * relative.z);
    float z = 2.0f * (relative.x * relative.z - relative.w * relative.y);
    float horizontal = hypotf(x, y);
    if (horizontal > 0.02f) *yaw = atan2f(y, x) * RAD_TO_DEG;
    *pitch = atan2f(z, horizontal) * RAD_TO_DEG;
}

float head_tracking_smooth(float angle, float previous, float dt, float filter_ms)
{
    float delta = remainderf(angle - previous, 360.0f);
    float alpha = dt / (dt + filter_ms * 0.001f);
    return remainderf(previous + delta * alpha, 360.0f);
}

static float curve_slope(float left, float right)
{
    return (left == 0 || right == 0) ? 0 : 2 * left * right / (left + right);
}

static float apply_curve(float fraction, const uint8_t curve[HEAD_CURVE_POINTS])
{
    const float y[] = {0, curve[0], curve[1], curve[2], 100};
    float position = fraction * 4;
    unsigned i = (unsigned)fminf(position, 3);
    float t = position - i;
    float d = y[i + 1] - y[i];
    float m0 = i == 0 ? d : curve_slope(y[i] - y[i - 1], d);
    float m1 = i == 3 ? d : curve_slope(d, y[i + 2] - y[i + 1]);
    return (y[i] + t * (m0 + t * (3 * d - 2 * m0 - m1 + t * (m0 + m1 - 2 * d)))) / 100;
}

uint16_t head_tracking_axis(float angle, float range, float deadzone, bool reverse,
                            const uint8_t curve[HEAD_CURVE_POINTS])
{
    float fraction = (fabsf(angle) - deadzone) / (range - deadzone);
    fraction = fminf(fmaxf(fraction, 0.0f), 1.0f);
    fraction = apply_curve(fraction, curve);
    bool negative = (angle < 0) != reverse;
    return (uint16_t)(32768 + lroundf(fraction * (negative ? -32768.0f : 32767.0f)));
}
