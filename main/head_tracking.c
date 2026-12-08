#include "head_tracking.h"

#include <stdio.h>

#include "ble_hid.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "head_tracking_pose.h"
#include "nvs.h"

#define MAX_SAMPLE_GAP_MS 100U
#define REPORT_RETRY_MS 100U

static const struct {
    const char *label;
    uint8_t minimum;
    uint8_t maximum;
    uint8_t step;
    uint8_t initial;
} SETTINGS[HEAD_SETTING_COUNT] = {
    [HEAD_YAW_RANGE]     = {"Yaw", 5, 90, 1, 78},
    [HEAD_PITCH_RANGE]   = {"Pitch", 5, 90, 1, 65},
    [HEAD_YAW_REVERSE]   = {"Rx方向", 0, 1, 1, 0},
    [HEAD_PITCH_REVERSE] = {"Ry方向", 0, 1, 1, 0},
    [HEAD_DEADZONE]      = {"死区", 0, 30, 1, 5},
    [HEAD_FILTER]        = {"滤波", 0, 200, 10, 30},
};

static head_tracking_config_t s_config;
static head_tracking_config_t s_saved_config;
static StaticSemaphore_t s_config_mutex_storage;
static SemaphoreHandle_t s_config_mutex;
static portMUX_TYPE s_view_lock = portMUX_INITIALIZER_UNLOCKED;
static head_tracking_view_t s_published_view;
static head_tracking_pose_t s_pose;
static head_tracking_view_t s_view;
static uint32_t s_last_sample_ms;
static bool s_sample_seen;
static bool s_recenter;
static bool s_active;
static bool s_report_pending;
static bool s_last_connected;
static uint32_t s_last_failure_ms;
static bool s_waiting_to_retry;

head_tracking_config_t head_tracking_default_config(void)
{
    head_tracking_config_t config = {
        .yaw_curve = {14, 36, 64},
        .pitch_curve = {14, 36, 64},
    };
    for (unsigned i = 0; i < HEAD_SETTING_COUNT; ++i) config.values[i] = SETTINGS[i].initial;
    return config;
}

static bool valid_curve(const uint8_t points[HEAD_CURVE_POINTS])
{
    return points[0] <= points[1] && points[1] <= points[2] && points[2] <= 100;
}

static bool valid_config(const head_tracking_config_t *config)
{
    for (unsigned i = 0; i < HEAD_SETTING_COUNT; ++i) {
        if (config->values[i] < SETTINGS[i].minimum || config->values[i] > SETTINGS[i].maximum) return false;
    }
    return valid_curve(config->yaw_curve) && valid_curve(config->pitch_curve);
}

static esp_err_t save_settings(const head_tracking_config_t *config)
{
    nvs_handle_t nvs;
    esp_err_t ret = nvs_open("remote", NVS_READWRITE, &nvs);
    if (ret != ESP_OK) return ret;
    ret = nvs_set_blob(nvs, "ets2_head2", config, sizeof(*config));
    if (ret == ESP_OK) ret = nvs_commit(nvs);
    nvs_close(nvs);
    return ret;
}

head_tracking_config_t head_tracking_get_config(void)
{
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    head_tracking_config_t config = s_config;
    xSemaphoreGive(s_config_mutex);
    return config;
}

esp_err_t head_tracking_set_config(const head_tracking_config_t *config, bool save)
{
    if (!valid_config(config)) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    esp_err_t ret = save ? save_settings(config) : ESP_OK;
    if (ret == ESP_OK) {
        s_config = *config;
        if (save) s_saved_config = *config;
    }
    xSemaphoreGive(s_config_mutex);
    return ret;
}

void head_tracking_init(void)
{
    s_config_mutex = xSemaphoreCreateMutexStatic(&s_config_mutex_storage);
    s_config = head_tracking_default_config();
    nvs_handle_t nvs;
    if (nvs_open("remote", NVS_READONLY, &nvs) == ESP_OK) {
        head_tracking_config_t saved;
        size_t size = sizeof(saved);
        if (nvs_get_blob(nvs, "ets2_head2", &saved, &size) == ESP_OK &&
            size == sizeof(saved) && valid_config(&saved)) {
            s_config = saved;
        } else {
            uint8_t legacy[HEAD_SETTING_COUNT];
            size = sizeof(legacy);
            if (nvs_get_blob(nvs, "ets2_head", legacy, &size) == ESP_OK && size == sizeof(legacy)) {
                for (unsigned i = 0; i < HEAD_SETTING_COUNT; ++i) {
                    if (legacy[i] >= SETTINGS[i].minimum && legacy[i] <= SETTINGS[i].maximum) {
                        s_config.values[i] = legacy[i];
                    }
                }
            }
        }
        nvs_close(nvs);
    }
    s_saved_config = s_config;
    s_view.rx = s_view.ry = BLE_HID_HEAD_AXIS_CENTER;
    s_published_view = s_view;
}

esp_err_t head_tracking_reset_settings(void)
{
    head_tracking_config_t defaults = head_tracking_default_config();
    return head_tracking_set_config(&defaults, true);
}

void head_tracking_setting_text(unsigned setting, char *text, size_t size)
{
    unsigned value = head_tracking_get_config().values[setting];
    const char *label = SETTINGS[setting].label;
    switch (setting) {
    case HEAD_YAW_REVERSE:
    case HEAD_PITCH_REVERSE:
        snprintf(text, size, "%s %s", label, value ? "反向" : "正向");
        break;
    case HEAD_DEADZONE:
        snprintf(text, size, "%s %u.%u deg", label, value / 10, value % 10);
        break;
    case HEAD_FILTER:
        snprintf(text, size, "%s %u ms", label, value);
        break;
    default:
        snprintf(text, size, "%s +/-%u deg", label, value);
        break;
    }
}

void head_tracking_adjust(unsigned setting, int direction)
{
    xSemaphoreTake(s_config_mutex, portMAX_DELAY);
    int next = s_config.values[setting] + direction * SETTINGS[setting].step;
    if (next >= SETTINGS[setting].minimum && next <= SETTINGS[setting].maximum) {
        head_tracking_config_t updated = s_saved_config;
        updated.values[setting] = (uint8_t)next;
        esp_err_t ret = save_settings(&updated);
        if (ret == ESP_OK) {
            s_config.values[setting] = (uint8_t)next;
            s_saved_config = updated;
        } else {
            ESP_LOGW("head_tracking", "Settings save failed: %s", esp_err_to_name(ret));
        }
    }
    xSemaphoreGive(s_config_mutex);
}

void head_tracking_key(button_key_t key)
{
    switch (key) {
    case BUTTON_KEY_LEFT:
        head_tracking_adjust(HEAD_YAW_RANGE, 1);
        break;
    case BUTTON_KEY_RIGHT:
        head_tracking_adjust(HEAD_YAW_RANGE, -1);
        break;
    case BUTTON_KEY_DOWN:
        head_tracking_adjust(HEAD_PITCH_RANGE, 1);
        break;
    case BUTTON_KEY_UP:
        head_tracking_adjust(HEAD_PITCH_RANGE, -1);
        break;
    case BUTTON_KEY_FUNC2:
        s_recenter = true;
        break;
    case BUTTON_KEY_FUNC3:
        s_view.paused = !s_view.paused;
        break;
    default:
        break;
    }
}

void head_tracking_release_report(void)
{
    s_report_pending = false;
    s_waiting_to_retry = false;
}

static void set_axes(uint16_t rx, uint16_t ry)
{
    if (s_view.rx != rx || s_view.ry != ry) s_report_pending = true;
    s_view.rx = rx;
    s_view.ry = ry;
}

static void reset_pose(void)
{
    s_pose = (head_tracking_pose_t){0};
    s_sample_seen = false;
    s_view.ready = false;
    s_view.yaw = s_view.pitch = 0;
}

void head_tracking_update(bool active, uint32_t now_ms, const attitude_sample_t *sample)
{
    head_tracking_config_t config = head_tracking_get_config();
    const uint8_t *settings = config.values;
    bool connected = ble_hid_is_connected() && ble_hid_is_full_mode();
    if (active != s_active) {
        reset_pose();
        s_recenter = false;
        s_view.paused = false;
        s_active = active;
        s_report_pending = true;
        s_waiting_to_retry = false;
    }

    if (active && (sample == NULL || !sample->imu.present ||
                   now_ms - sample->timestamp_ms > MAX_SAMPLE_GAP_MS)) {
        reset_pose();
    } else if (active && (!s_sample_seen || sample->timestamp_ms != s_last_sample_ms)) {
        uint32_t elapsed = s_sample_seen ? sample->timestamp_ms - s_last_sample_ms : 0;
        if (elapsed > MAX_SAMPLE_GAP_MS) {
            reset_pose();
            elapsed = 0;
        }
        s_last_sample_ms = sample->timestamp_ms;
        s_sample_seen = true;
        const bmi270_sample_t *imu = &sample->imu;
        const int16_t accel[3] = {imu->acc_x, imu->acc_y, imu->acc_z};
        const int16_t gyro[3] = {imu->gyr_x, imu->gyr_y, imu->gyr_z};
        float dt = elapsed * 0.001f;
        head_tracking_pose_update(&s_pose, accel, gyro, dt);
        s_view.ready = s_pose.ready;
        if (s_pose.ready && elapsed != 0) {
            float yaw = s_view.yaw;
            float pitch;
            head_tracking_pose_angles(&s_pose, &yaw, &pitch);
            s_view.yaw = head_tracking_smooth(yaw, s_view.yaw, dt, settings[HEAD_FILTER]);
            s_view.pitch = head_tracking_smooth(pitch, s_view.pitch, dt, settings[HEAD_FILTER]);
        }
    }

    if (active && s_recenter && s_pose.ready) {
        s_pose.reference = s_pose.orientation;
        s_view.yaw = s_view.pitch = 0;
        s_report_pending = true;
        s_waiting_to_retry = false;
        s_recenter = false;
    }

    if (active && s_view.ready && !s_view.paused) {
        float deadzone = settings[HEAD_DEADZONE] * 0.1f;
        set_axes(head_tracking_axis(-s_view.yaw, settings[HEAD_YAW_RANGE], deadzone,
                                   settings[HEAD_YAW_REVERSE], config.yaw_curve),
                 head_tracking_axis(s_view.pitch, settings[HEAD_PITCH_RANGE], deadzone,
                                   settings[HEAD_PITCH_REVERSE], config.pitch_curve));
    } else {
        set_axes(BLE_HID_HEAD_AXIS_CENTER, BLE_HID_HEAD_AXIS_CENTER);
    }

    if (!connected) head_tracking_release_report();
    if (connected && active && !s_last_connected) s_report_pending = true;
    s_last_connected = connected;
    if (connected && s_report_pending &&
        (!s_waiting_to_retry || now_ms - s_last_failure_ms >= REPORT_RETRY_MS)) {
        if (ble_hid_send_head_axes(s_view.rx, s_view.ry) == ESP_OK) {
            head_tracking_release_report();
        } else {
            // The host may still be subscribing to Game Pad notifications.
            s_last_failure_ms = now_ms;
            s_waiting_to_retry = true;
        }
    }
    s_view.yaw_range_deg = settings[HEAD_YAW_RANGE];
    s_view.pitch_range_deg = settings[HEAD_PITCH_RANGE];
    s_view.active = active;
    portENTER_CRITICAL(&s_view_lock);
    s_published_view = s_view;
    portEXIT_CRITICAL(&s_view_lock);
}

head_tracking_view_t head_tracking_view(void)
{
    portENTER_CRITICAL(&s_view_lock);
    head_tracking_view_t view = s_published_view;
    portEXIT_CRITICAL(&s_view_lock);
    return view;
}
