#include "head_tracking_pose.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

static head_tracking_pose_t start_pose(void)
{
    head_tracking_pose_t pose = {0};
    const int16_t accel[3] = {0, 0, 2048};
    const int16_t gyro[3] = {3, 5, 7};
    const int16_t moving[3] = {0, 0, 500};
    for (int i = 0; i < 30; ++i) head_tracking_pose_update(&pose, accel, gyro, 0.01f);
    head_tracking_pose_update(&pose, accel, moving, 0.01f);
    for (int i = 0; i < 49; ++i) head_tracking_pose_update(&pose, accel, gyro, 0.01f);
    assert(!pose.ready);
    head_tracking_pose_update(&pose, accel, gyro, 0.01f);
    assert(pose.ready);
    return pose;
}

static void assert_angles(const head_tracking_pose_t *pose, float expected_yaw, float expected_pitch)
{
    float yaw = 0;
    float pitch = 0;
    head_tracking_pose_angles(pose, &yaw, &pitch);
    assert(fabsf(yaw - expected_yaw) < 0.1f);
    assert(fabsf(pitch - expected_pitch) < 0.1f);
}

static head_rotation_t yaw_pitch_roll(float yaw, float pitch, float roll)
{
    const float half_rad = 0.00872664626f;
    float cy = cosf(yaw * half_rad), sy = sinf(yaw * half_rad);
    float cp = cosf(pitch * half_rad), sp = sinf(pitch * half_rad);
    float cr = cosf(roll * half_rad), sr = sinf(roll * half_rad);
    return (head_rotation_t){
        cy * cp * cr + sy * sp * sr,
        cy * cp * sr - sy * sp * cr,
        cy * sp * cr + sy * cp * sr,
        sy * cp * cr - cy * sp * sr,
    };
}

int main(void)
{
    head_tracking_pose_t pose = start_pose();
    const int16_t gravity[3] = {0, 0, 2048};
    const int16_t gyro_bias[3] = {3, 5, 7};
    const int16_t turn_left[3] = {3, 5, 990};
    const int16_t turn_right[3] = {3, 5, -976};
    for (int i = 0; i < 100; ++i) head_tracking_pose_update(&pose, gravity, turn_left, 0.01f);
    assert_angles(&pose, 30, 0);
    for (int i = 0; i < 500; ++i) head_tracking_pose_update(&pose, gravity, gyro_bias, 0.01f);
    assert_angles(&pose, 30, 0);
    for (int i = 0; i < 100; ++i) head_tracking_pose_update(&pose, gravity, turn_right, 0.01f);
    assert_angles(&pose, 0, 0);

    pose.orientation = yaw_pitch_roll(20, -15, 40);
    assert_angles(&pose, 20, 15);
    pose.orientation = yaw_pitch_roll(20, -15, -25);
    assert_angles(&pose, 20, 15);
    pose.reference = pose.orientation;
    assert_angles(&pose, 0, 0);
    pose = start_pose();
    pose.orientation = yaw_pitch_roll(0, 0, 40);
    assert_angles(&pose, 0, 0);
    pose.orientation = yaw_pitch_roll(0, -12, 0);
    for (int i = 0; i < 500; ++i) head_tracking_pose_update(&pose, gravity, gyro_bias, 0.01f);
    assert_angles(&pose, 0, 0);

    const uint8_t linear[] = {25, 50, 75};
    const uint8_t softened[] = {14, 36, 64};
    assert(head_tracking_axis(5, 78, 0.5f, false, softened) <
           head_tracking_axis(5, 78, 0.5f, false, linear));
    assert(head_tracking_axis(78, 78, 0.5f, false, softened) == UINT16_MAX);
    uint16_t previous = 32768;
    for (int i = 0; i <= 780; ++i) {
        uint16_t value = head_tracking_axis(i / 10.0f, 78, 0.5f, false, softened);
        assert(value >= previous);
        previous = value;
    }
    assert(head_tracking_axis(0.49f, 30, 0.5f, false, linear) == 32768);
    assert(head_tracking_axis(-0.5f, 30, 0.5f, false, linear) == 32768);
    assert(head_tracking_axis(100, 30, 0.5f, false, linear) == UINT16_MAX);
    assert(head_tracking_axis(30, 30, 0.5f, true, linear) == 0);
    assert(head_tracking_axis(-25, 25, 0.5f, true, linear) == UINT16_MAX);
    assert(head_tracking_axis(-25, 25, 0.5f, false, linear) == 0);
    assert(head_tracking_axis(15, 30, 0.5f, false, linear) == 48874);
    assert(head_tracking_axis(1.00f, 78, 0.5f, false, linear) <
           head_tracking_axis(1.01f, 78, 0.5f, false, linear));
    float wrapped = head_tracking_smooth(-179, 179, 0.01f, 30);
    assert(fabsf(wrapped - 179.5f) < 0.001f);
    assert(fabsf(head_tracking_smooth(-179, 179.5f, 0.01f, 0) + 179) < 0.001f);
    puts("PASS: head tracking stationary bias, yaw return, gravity correction, relative recenter, roll rejection, axis mapping and wrap");
    return 0;
}
