#include "air_mouse_scroll.h"

#include <math.h>
#include <string.h>

#define TILT_MIN_PROJECTION_SQUARED (0.2f * 0.2f)
#define TILT_DEADZONE_DEGREES 30.0f
#define TILT_FULL_SPEED_DEGREES 55.0f
#define TILT_FULL_SPEED_RATE 1126.4f  // 64 detents/s at 100% sensitivity

int32_t air_mouse_scroll_tilt_rate(air_mouse_scroll_tilt_t *tilt, const float gravity[3])
{
    float y = gravity[1];
    float z = gravity[2];
    if (y * y + z * z < TILT_MIN_PROJECTION_SQUARED) {
        tilt->calibrated = false;
        return 0;
    }
    if (!tilt->calibrated) {
        tilt->neutral_y = y;
        tilt->neutral_z = z;
        tilt->calibrated = true;
        return 0;
    }

    float angle = atan2f(tilt->neutral_y * z - tilt->neutral_z * y,
                         tilt->neutral_y * y + tilt->neutral_z * z) * 57.29577951f;
    float deflection = fabsf(angle) - TILT_DEADZONE_DEGREES;
    if (deflection <= 0.0f) return 0;

    float fraction = fminf(deflection / (TILT_FULL_SPEED_DEGREES - TILT_DEADZONE_DEGREES), 1.0f);
    return (int32_t)lroundf(copysignf(fraction * TILT_FULL_SPEED_RATE, angle));
}

void air_mouse_scroll_reset(air_mouse_scroll_t *scroll)
{
    memset(scroll, 0, sizeof(*scroll));
}

int8_t air_mouse_scroll_update(air_mouse_scroll_t *scroll, int32_t rate,
                              uint32_t elapsed_ms, uint16_t resolution)
{
    if (resolution != AIR_MOUSE_WHEEL_RESOLUTION) resolution = 1;
    if (scroll->resolution != resolution || elapsed_ms > AIR_MOUSE_SCROLL_MAX_SAMPLE_GAP_MS) {
        air_mouse_scroll_reset(scroll);
        scroll->resolution = resolution;
        if (elapsed_ms > AIR_MOUSE_SCROLL_MAX_SAMPLE_GAP_MS) return 0;
    }
    if (elapsed_ms == 0) return 0;
    if (rate == 0) {
        scroll->velocity = 0; // Stop immediately: no scroll after the hand stops.
        return 0;
    }
    if (scroll->velocity * rate < 0 || scroll->remainder * rate < 0) {
        scroll->velocity = 0;
        scroll->remainder = 0; // Reversal must not fight the preceding gesture.
    }
    // Preserve the existing 1760 LSB / detent at 10 ms baseline speed.
    // Smooth velocity over 25 ms; retain fractions below one HID unit.
    float blend = elapsed_ms / (25.0f + elapsed_ms);
    scroll->velocity += blend * (rate / 1760.0f - scroll->velocity);
    scroll->remainder += scroll->velocity * elapsed_ms / 10.0f * resolution;
    float whole = truncf(scroll->remainder);
    scroll->remainder -= whole;
    int limit = resolution == 1 ? 12 : 127;
    // Discard excess speed rather than queueing delayed scroll after release.
    if (whole > limit) whole = limit;
    if (whole < -limit) whole = -limit;
    return (int8_t)whole;
}
