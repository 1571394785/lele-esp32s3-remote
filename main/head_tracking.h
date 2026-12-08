#pragma once

#include "attitude_history.h"
#include "buttons.h"
#include "head_tracking_pose.h"

enum {
    HEAD_YAW_RANGE,
    HEAD_PITCH_RANGE,
    HEAD_YAW_REVERSE,
    HEAD_PITCH_REVERSE,
    HEAD_DEADZONE,
    HEAD_FILTER,
    HEAD_SETTING_COUNT,
};

typedef struct {
    uint8_t values[HEAD_SETTING_COUNT];
    uint8_t yaw_curve[HEAD_CURVE_POINTS];
    uint8_t pitch_curve[HEAD_CURVE_POINTS];
} head_tracking_config_t;

typedef struct {
    float yaw;
    float pitch;
    uint16_t rx;
    uint16_t ry;
    uint8_t yaw_range_deg;
    uint8_t pitch_range_deg;
    bool active;
    bool ready;
    bool paused;
} head_tracking_view_t;

void head_tracking_init(void);
head_tracking_config_t head_tracking_get_config(void);
head_tracking_config_t head_tracking_default_config(void);
esp_err_t head_tracking_set_config(const head_tracking_config_t *config, bool save);
esp_err_t head_tracking_reset_settings(void);
void head_tracking_setting_text(unsigned setting, char *text, size_t size);
void head_tracking_adjust(unsigned setting, int direction);
void head_tracking_update(bool active, uint32_t now_ms, const attitude_sample_t *sample);
void head_tracking_key(button_key_t key);
void head_tracking_release_report(void);
head_tracking_view_t head_tracking_view(void);
