#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    float w, x, y, z;
} head_rotation_t;

typedef struct {
    head_rotation_t orientation;
    head_rotation_t reference;
    float gravity[3];
    float gyro_bias[3];
    float startup_accel[3];
    float startup_gyro[3];
    unsigned stationary_samples;
    bool ready;
} head_tracking_pose_t;

void head_tracking_pose_update(head_tracking_pose_t *pose, const int16_t accel[3],
                               const int16_t gyro[3], float dt);
void head_tracking_pose_angles(const head_tracking_pose_t *pose, float *yaw, float *pitch);
float head_tracking_smooth(float angle, float previous, float dt, float filter_ms);
#define HEAD_CURVE_POINTS 3
uint16_t head_tracking_axis(float angle, float range, float deadzone, bool reverse,
                            const uint8_t curve[HEAD_CURVE_POINTS]);
