#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "air_mouse_scroll.h"

static int32_t tilt_rate_at(air_mouse_scroll_tilt_t *tilt, float degrees)
{
    float angle = degrees * 0.01745329252f;
    float gravity[] = {0.6f, -0.8f * sinf(angle), 0.8f * cosf(angle)};
    return air_mouse_scroll_tilt_rate(tilt, gravity);
}

static void test_held_tilt(void)
{
    air_mouse_scroll_tilt_t tilt = {0};
    air_mouse_scroll_t scroll = {0};
    assert(tilt_rate_at(&tilt, 15.0f) == 0); // Button pressed in a tilted grip.
    assert(tilt_rate_at(&tilt, 44.9f) == 0); // 29.9 degrees from neutral.
    assert(tilt_rate_at(&tilt, -14.9f) == 0); // Same dead zone in reverse.
    assert(tilt_rate_at(&tilt, 45.5f) > 0);
    int32_t mild = tilt_rate_at(&tilt, 50.0f);
    int32_t steep = tilt_rate_at(&tilt, 70.0f);
    assert(mild == 225 && steep == 1126);
    assert(tilt_rate_at(&tilt, 75.0f) == steep);

    int mild_total = 0;
    int steep_total = 0;
    for (int i = 0; i < 100; ++i) {
        mild_total += air_mouse_scroll_update(&scroll, tilt_rate_at(&tilt, 50.0f), 10, 1);
    }
    for (int i = 0; i < 100; ++i) {
        steep_total += air_mouse_scroll_update(&scroll, tilt_rate_at(&tilt, 70.0f), 10, 1);
    }
    assert(mild_total > 0 && steep_total > mild_total);
    assert(air_mouse_scroll_update(&scroll, tilt_rate_at(&tilt, 15.0f), 10, 120) == 0);
    assert(air_mouse_scroll_update(&scroll, tilt_rate_at(&tilt, -20.0f), 10, 120) < 0);

    const float vertical_x[] = {1.0f, 0.0f, 0.0f};
    assert(air_mouse_scroll_tilt_rate(&tilt, vertical_x) == 0);
    assert(tilt_rate_at(&tilt, -40.0f) == 0); // Reacquire without a jump.
}

int main(void)
{
    test_held_tilt();
    air_mouse_scroll_t scroll;
    air_mouse_scroll_reset(&scroll);
    int total = 0;
    // A small movement must produce sub-detent reports instead of waiting
    // for a complete wheel notch. 10 units per settled 10 ms sample.
    for (int i = 0; i < 100; ++i) {
        int step = air_mouse_scroll_update(&scroll, 147, 10, 120);
        assert(step >= 0 && step <= 11);
        if (i == 0) assert(step > 0);
        total += step;
    }
    assert(total > 960 && total < 1010);
    assert(air_mouse_scroll_update(&scroll, 0, 10, 120) == 0);
    assert(air_mouse_scroll_update(&scroll, -147, 10, 120) < 0);
    air_mouse_scroll_reset(&scroll);
    total = 0;
    for (int i = 0; i < 100; ++i) total += air_mouse_scroll_update(&scroll, 147, 10, 1);
    assert(total >= 7 && total <= 8); // Unsupported host retains normal speed.
    assert(air_mouse_scroll_update(&scroll, 147, 10, 120) < 11); // No accumulated jump.
    assert(air_mouse_scroll_update(&scroll, 30000, 10, 120) == 127);
    assert(air_mouse_scroll_update(&scroll, 0, 10, 120) == 0); // No queued tail.
    assert(air_mouse_scroll_update(&scroll, 30000, 200, 120) == 0);
    assert(air_mouse_scroll_update(&scroll, 30000, 0, 120) == 0);
    assert(air_mouse_scroll_update(&scroll, 30000, 10, 1) == 4);
    // Equal wall-clock duration at 10 and 20 ms sampling has similar distance.
    air_mouse_scroll_t fast, slow;
    air_mouse_scroll_reset(&fast);
    air_mouse_scroll_reset(&slow);
    int fast_total = 0, slow_total = 0;
    for (int i = 0; i < 100; ++i) fast_total += air_mouse_scroll_update(&fast, 147, 10, 120);
    for (int i = 0; i < 50; ++i) slow_total += air_mouse_scroll_update(&slow, 147, 20, 120);
    assert(fast_total - slow_total >= -2 && fast_total - slow_total <= 2);
    puts("PASS: held X tilt, angle-dependent speed, fractional scroll, stop, reverse, legacy host, mode switch, saturation, gaps and sample timing");
    return 0;
}
