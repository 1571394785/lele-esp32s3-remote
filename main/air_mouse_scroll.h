#pragma once

#include <stdbool.h>
#include <stdint.h>

#define AIR_MOUSE_WHEEL_RESOLUTION 120
#define AIR_MOUSE_SCROLL_MAX_SAMPLE_GAP_MS 100U

typedef struct {
    float velocity;
    float remainder;
    uint16_t resolution;
} air_mouse_scroll_t;

typedef struct {
    float neutral_y;
    float neutral_z;
    bool calibrated;
} air_mouse_scroll_tilt_t;

// Uses the gravity projection perpendicular to the device's X axis.
// The first usable sample defines the neutral position for this gesture.
int32_t air_mouse_scroll_tilt_rate(air_mouse_scroll_tilt_t *tilt, const float gravity[3]);

void air_mouse_scroll_reset(air_mouse_scroll_t *scroll);
// Convert a signed rate (1760 = 100 detents/s) to HID wheel units.
int8_t air_mouse_scroll_update(air_mouse_scroll_t *scroll, int32_t rate,
                              uint32_t elapsed_ms, uint16_t resolution);
