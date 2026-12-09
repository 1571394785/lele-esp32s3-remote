#include "device_names.h"
#include "mode_manager.h"
#include "web_control.h"

#include <stdatomic.h>
#include <stdio.h>

#include "app_mouse.h"
#include "ble_hid.h"
#include "custom_mode.h"
#include "data_collector.h"
#include "gesture_inference.h"
#include "head_tracking.h"
#include "temperature_alert.h"
#include "ssd1306.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "nvs.h"

#define NVS_NAMESPACE "remote"
#define NVS_KEY_MODE  "mode"
#define NVS_KEY_VISIBLE_MODES "visible_modes"

typedef enum {
    APP_MODE_DOUYIN_PC = 0,
    APP_MODE_DOUYIN_IOS,
    APP_MODE_DOUYIN_ANDROID,
    APP_MODE_MEDIA_CTRL,
    APP_MODE_CUSTOM,
    APP_MODE_GAMEPAD,
    APP_MODE_MOUSE,
    APP_MODE_DOUYIN_CLASS,
    APP_MODE_ETS2_HEAD,
} app_mode_t;

typedef enum {
    MENU_PAGE_ROOT = 0,
    MENU_PAGE_MODES,
    MENU_PAGE_DEVICES,
    MENU_PAGE_SETTINGS,
    MENU_PAGE_GAMES,
    MENU_PAGE_STATUS,
    MENU_PAGE_ABOUT,
    MENU_PAGE_WEB_CONTROL,
    MENU_PAGE_NETWORK_UPDATE,
    MENU_PAGE_BRIGHTNESS,
    MENU_PAGE_TEMPERATURE_ALERT_CONFIG,
    MENU_PAGE_HID_CONFIRM,
    MENU_PAGE_AIR_MOUSE_CONFIG,
    MENU_PAGE_AIR_WHEEL_CONFIG,
    MENU_PAGE_DATA_COLLECTION,
    MENU_PAGE_GESTURE_INFERENCE,
    MENU_PAGE_HEAD_SETTINGS,
} menu_page_t;

static const char * const MODE_NAMES[MODE_COUNT + 1] = {
    "抖音电脑版",
    "抖音IOS",
    "抖音安卓",
    "多媒体控制",
    "自定义模式",
    "手柄模式",
    "鼠标模式",
    "抖音上课摸鱼",
    [APP_MODE_ETS2_HEAD] = "ETS2头瞄",
};

#define ALL_MODES_MASK ((1U << MODE_COUNT) - 1)
#define DEFAULT_VISIBLE_MODES (ALL_MODES_MASK & ~((1U << APP_MODE_DOUYIN_IOS) | (1U << APP_MODE_DOUYIN_ANDROID)))

static atomic_uchar s_visible_modes = DEFAULT_VISIBLE_MODES;
static uint8_t s_menu_mode_mask;
static app_mode_t s_menu_modes[MODE_COUNT + 1];
static uint8_t s_menu_mode_count;

static uint8_t mode_menu_index(app_mode_t mode)
{
    for (uint8_t i = 0; i < s_menu_mode_count; i++) {
        if (s_menu_modes[i] == mode) return i;
    }
    return 0;
}

static void rebuild_mode_menu(uint8_t mask)
{
    s_menu_mode_count = 0;
    for (uint8_t mode = 0; mode < MODE_COUNT; mode++) {
        if (mask & (1U << mode)) s_menu_modes[s_menu_mode_count++] = (app_mode_t)mode;
    }
    // Keep ETS2 available on the device while retaining the existing 8-bit visibility mask.
    s_menu_modes[s_menu_mode_count++] = APP_MODE_ETS2_HEAD;
    s_menu_mode_mask = mask;
}

const char *mode_manager_name(uint8_t mode)
{
    return MODE_NAMES[mode];
}

uint8_t mode_manager_get_visible_modes(void)
{
    return atomic_load(&s_visible_modes);
}

esp_err_t mode_manager_set_visible_modes(uint8_t mask)
{
    if (mask == 0 || (mask & ~ALL_MODES_MASK)) return ESP_ERR_INVALID_ARG;
    if (mask == mode_manager_get_visible_modes()) return ESP_OK;

    nvs_handle_t h;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (ret != ESP_OK) return ret;
    ret = nvs_set_u8(h, NVS_KEY_VISIBLE_MODES, mask);
    if (ret == ESP_OK) ret = nvs_commit(h);
    nvs_close(h);
    if (ret == ESP_OK) atomic_store(&s_visible_modes, mask);
    return ret;
}

static const char * const MODE_ACTIONS[MODE_COUNT][4] = {
    [APP_MODE_DOUYIN_PC]     = {"方向上", "方向下", "待机", "右键锁定"},
    [APP_MODE_DOUYIN_IOS]    = {"上拖动", "下拖动", "待机", "空"},
    [APP_MODE_DOUYIN_ANDROID]= {"上拖动", "下拖动", "待机", "空"},
    [APP_MODE_MEDIA_CTRL]    = {"音量+", "音量-", "待机", "媒体键"},
    [APP_MODE_CUSTOM]        = {"自定义", "自定义", "待机", "自定义"},
    [APP_MODE_GAMEPAD]       = {"十字上", "十字下", "待机", "ABXY"},
    [APP_MODE_MOUSE]         = {"向上移动", "向下移动", "待机", "左右移动"},
};

static const char * const ROOT_MENU_ITEMS[] = {
    "模式切换",
    "设置",
    "游戏",
    "状态",
    "关于",
    "设备切换",
};

static char s_device_labels[BLE_HID_DEVICE_SLOT_COUNT][DEVICE_NAME_BYTES + 1];

static const char * const GAME_MENU_ITEMS[] = {
    "俄罗斯方块",
    "雷霆战机",
    "弹砖块",
    "贪吃蛇",
};

enum {
    SETTING_PAIR,
    SETTING_NETWORK_UPDATE,
    SETTING_BRIGHTNESS,
    SETTING_DISCONNECT,
    SETTING_CLEAR_BONDS,
    SETTING_WEB,
    SETTING_TEMPERATURE,
    SETTING_HID,
    SETTING_AIR_MOUSE,
    SETTING_AIR_WHEEL,
    SETTING_DATA_COLLECTION,
    SETTING_GESTURE,
};

static const char * const SETTINGS_MENU_ITEMS[] = {
    [SETTING_PAIR] = "配对模式",
    [SETTING_NETWORK_UPDATE] = "联网更新",
    [SETTING_BRIGHTNESS] = "屏幕亮度",
    [SETTING_DISCONNECT] = "断开连接",
    [SETTING_CLEAR_BONDS] = "恢复出厂设置",
    [SETTING_WEB] = "网页控制",
    [SETTING_TEMPERATURE] = "温度提醒",
    [SETTING_HID] = "兼容模式",
    [SETTING_AIR_MOUSE] = "飞鼠灵敏度",
    [SETTING_AIR_WHEEL] = "滚轮灵敏度",
    [SETTING_DATA_COLLECTION] = "数据采集",
    [SETTING_GESTURE] = "手势识别",
};

static app_mode_t s_mode;
static bool s_update_confirm;
static app_screen_t s_screen;
static menu_page_t s_menu_page;
static button_key_t s_last_key;
static uint8_t s_menu_sel;
static const char *s_last_action;
static bool s_pc_right_held;
static bool s_pc_right_down;
static bool s_pc_right_repeating;
static uint32_t s_pc_right_last_ms;
static app_mode_t s_temporary_return_mode;
static bool s_temporary_mouse;
static bool s_web_head_testing;
static char s_air_line1[24];
static char s_air_line2[24];
static char s_wheel_line1[24];
static char s_wheel_line2[24];
static char s_temperature_line1[24];
static char s_temperature_line2[24];
static char s_collect_line1[24];
static char s_collect_line2[24];
static char s_gesture_line1[24];
static char s_gesture_line2[24];
static uint32_t s_air_adjust_last_ms;

static void nvs_save_mode(uint8_t mode)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, NVS_KEY_MODE, mode);
        nvs_commit(h);
        nvs_close(h);
    }
}

static uint8_t nvs_load_mode(void)
{
    uint8_t mode = 0;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, NVS_KEY_MODE, &mode);
        nvs_close(h);
    }
    return mode;
}

static uint16_t step_u16(uint16_t value, int16_t delta, uint16_t min_value, uint16_t max_value)
{
    int32_t next = (int32_t)value + delta;
    if (next < min_value) {
        return min_value;
    }
    if (next > max_value) {
        return max_value;
    }
    return (uint16_t)next;
}

static bool uses_douyin_pc_controls(app_mode_t mode)
{
    return mode == APP_MODE_DOUYIN_PC || mode == APP_MODE_DOUYIN_CLASS;
}

static const char *action_text(app_mode_t mode, button_key_t key)
{
    int idx;
    switch (key) {
    case BUTTON_KEY_UP:    idx = 0; break;
    case BUTTON_KEY_DOWN:  idx = 1; break;
    case BUTTON_KEY_NONE:  idx = 2; break;
    case BUTTON_KEY_LEFT:
    case BUTTON_KEY_RIGHT: idx = 3; break;
    default:               idx = 3; break;
    }
    return MODE_ACTIONS[uses_douyin_pc_controls(mode) ? APP_MODE_DOUYIN_PC : mode][idx];
}

static mode_action_t make_action(app_mode_t mode, button_key_t key)
{
    mode_action_t a = {MODE_ACTION_NONE, 0, 0, BUTTON_KEY_NONE};

    if (key == BUTTON_KEY_NONE) {
        return a;
    }

    switch (mode) {
    case APP_MODE_DOUYIN_PC:
    case APP_MODE_DOUYIN_CLASS:
        if (s_pc_right_held && key != BUTTON_KEY_RIGHT) {
            s_pc_right_held = false;
        }
        if (key == BUTTON_KEY_UP) {
            a.type = MODE_ACTION_KEYBOARD_KEY;
            a.value = 0x52;
        } else if (key == BUTTON_KEY_DOWN) {
            a.type = MODE_ACTION_KEYBOARD_KEY;
            a.value = 0x51;
        } else if (key == BUTTON_KEY_LEFT) {
            a.type = MODE_ACTION_KEYBOARD_KEY;
            a.value = 0x1B; // Keyboard X
        } else if (key == BUTTON_KEY_FUNC2) {
            a.type = MODE_ACTION_KEYBOARD_KEY;
            a.value = 0x0B; // Keyboard H
        } else if (key == BUTTON_KEY_FUNC3) {
            a.type = MODE_ACTION_KEYBOARD_KEY;
            a.value = 0x2C; // Keyboard Space
        } else if (mode == APP_MODE_DOUYIN_CLASS && key == BUTTON_KEY_FUNC4) {
            a.type = MODE_ACTION_KEYBOARD_KEY;
            a.modifier = 0x08; // Left GUI / Command
            a.value = 0x2B; // Tab
        } else if (key == BUTTON_KEY_RIGHT) {
            s_pc_right_held = !s_pc_right_held;
            a.type = s_pc_right_held ? MODE_ACTION_KEYBOARD_PRESS : MODE_ACTION_KEYBOARD_RELEASE;
            a.value = 0x4F; // Keyboard Right Arrow
        }
        break;

    case APP_MODE_DOUYIN_IOS:
        if (key == BUTTON_KEY_UP) {
            a.type = MODE_ACTION_ABS_MOUSE_DRAG; a.value = 1;
        } else if (key == BUTTON_KEY_DOWN) {
            a.type = MODE_ACTION_ABS_MOUSE_DRAG; a.value = -1;
        }
        break;

    case APP_MODE_DOUYIN_ANDROID:
        if (key == BUTTON_KEY_UP) {
            a.type = MODE_ACTION_ABS_MOUSE_DRAG; a.value = -1;
        } else if (key == BUTTON_KEY_DOWN) {
            a.type = MODE_ACTION_ABS_MOUSE_DRAG; a.value = 1;
        }
        break;

    case APP_MODE_MEDIA_CTRL:
        if (key == BUTTON_KEY_UP) {
            a.type = MODE_ACTION_MEDIA; a.value = 0x00E9; // Volume Increment
        } else if (key == BUTTON_KEY_DOWN) {
            a.type = MODE_ACTION_MEDIA; a.value = 0x00EA; // Volume Decrement
        } else if (key == BUTTON_KEY_LEFT) {
            a.type = MODE_ACTION_MEDIA; a.value = 0x00B6; // Scan Previous Track
        } else if (key == BUTTON_KEY_RIGHT) {
            a.type = MODE_ACTION_MEDIA; a.value = 0x00B5; // Scan Next Track
        } else if (key == BUTTON_KEY_FUNC2) {
            a.type = MODE_ACTION_MEDIA; a.value = 0x00CD; // Play/Pause
        } else if (key == BUTTON_KEY_FUNC3) {
            a.type = MODE_ACTION_MEDIA; a.value = 0x00E2; // Mute
        }
        break;

    case APP_MODE_CUSTOM: {
        a.type = MODE_ACTION_CUSTOM_SHORTCUT_PRESS;
        a.key = key;
        break;
    }

    case APP_MODE_GAMEPAD:
    case APP_MODE_MOUSE:
        break;

    default:
        break;
    }
    return a;
}

static bool handle_douyin_pc_right(button_key_t key, uint32_t now_ms, mode_action_t *action)
{
    const uint32_t hold_ms = 350;
    const uint32_t repeat_ms = 200;

    if (key == BUTTON_KEY_RIGHT) {
        if (!s_pc_right_down) {
            s_pc_right_down = true;
            s_pc_right_repeating = false;
            s_pc_right_last_ms = now_ms;
        } else if (now_ms - s_pc_right_last_ms >= (s_pc_right_repeating ? repeat_ms : hold_ms)) {
            s_pc_right_repeating = true;
            s_pc_right_last_ms = now_ms;
            action->value = 0x4F; // Keyboard Right Arrow
            action->type = MODE_ACTION_KEYBOARD_KEY;
            if (s_pc_right_held) {
                // Release the locked key before sending the first discrete tap.
                s_pc_right_held = false;
                s_pc_right_last_ms -= repeat_ms;
                action->type = MODE_ACTION_KEYBOARD_RELEASE;
            }
        }
        return true;
    }

    if (!s_pc_right_down) return false;
    s_pc_right_down = false;
    if (key != BUTTON_KEY_NONE) return false;

    if (!s_pc_right_repeating && now_ms - s_pc_right_last_ms < hold_ms) {
        *action = make_action(APP_MODE_DOUYIN_PC, BUTTON_KEY_RIGHT);
        s_last_action = s_pc_right_held ? "右键已锁定" : "右键已解除";
    }
    return true;
}

static void fill_view(mode_view_t *view)
{
    if (view == NULL) return;

    if (s_screen == APP_SCREEN_MENU) {
        view->screen = APP_SCREEN_MENU;
        view->line1 = NULL;
        view->line2 = NULL;
        view->show_addr = false;
        view->show_status = s_menu_page == MENU_PAGE_STATUS;
        view->show_web_control = s_menu_page == MENU_PAGE_WEB_CONTROL;
        view->show_temperature_alert_config = s_menu_page == MENU_PAGE_TEMPERATURE_ALERT_CONFIG;
        view->show_about = s_menu_page == MENU_PAGE_ABOUT;
        view->show_hid_confirm = s_menu_page == MENU_PAGE_HID_CONFIRM;
        view->show_air_mouse_config = s_menu_page == MENU_PAGE_AIR_MOUSE_CONFIG;
        view->show_air_wheel_config = s_menu_page == MENU_PAGE_AIR_WHEEL_CONFIG;
        view->show_data_collection = s_menu_page == MENU_PAGE_DATA_COLLECTION;
        view->show_gesture_inference = s_menu_page == MENU_PAGE_GESTURE_INFERENCE;
        view->show_update_progress = false;
        view->show_brightness = s_menu_page == MENU_PAGE_BRIGHTNESS;
        view->settings_version = NULL;
        view->show_network_update = s_menu_page == MENU_PAGE_NETWORK_UPDATE;
        view->show_devices = s_menu_page == MENU_PAGE_DEVICES;
        view->blink_selected = false;
        view->is_head_tracking_mode = view->show_web_control && s_web_head_testing;
        view->is_gamepad_mode = false;
        view->is_mouse_mode = false;
        view->is_temporary_mouse = false;
        view->show_scrollbar = false;
        view->selected = s_menu_sel;

        switch (s_menu_page) {
        case MENU_PAGE_ROOT:
            view->title = "菜单";
            view->item_count = sizeof(ROOT_MENU_ITEMS) / sizeof(ROOT_MENU_ITEMS[0]);
            view->show_scrollbar = view->item_count > 3;
            for (uint8_t i = 0; i < view->item_count; i++) {
                view->items[i] = ROOT_MENU_ITEMS[i];
            }
            break;

        case MENU_PAGE_DEVICES:
            view->blink_selected = !ble_hid_is_connected();
            view->active_device = ble_hid_get_selected_device_slot();
            view->item_count = BLE_HID_DEVICE_SLOT_COUNT;
            view->show_scrollbar = view->item_count > 3;
            for (uint8_t i = 0; i < BLE_HID_DEVICE_SLOT_COUNT; ++i) {
                device_names_get(i, s_device_labels[i], sizeof(s_device_labels[i]));
                view->items[i] = s_device_labels[i];
            }
            view->title = "设备 F3模式";
            break;

        case MENU_PAGE_HEAD_SETTINGS: {
            static char labels[HEAD_SETTING_COUNT][24];
            view->title = "头瞄设置";
            view->item_count = HEAD_SETTING_COUNT;
            view->show_scrollbar = true;
            for (unsigned i = 0; i < HEAD_SETTING_COUNT; ++i) {
                head_tracking_setting_text(i, labels[i], sizeof(labels[i]));
                view->items[i] = labels[i];
            }
            break;
        }

        case MENU_PAGE_MODES:
            view->title = "模式切换";
            view->item_count = s_menu_mode_count;
            view->show_scrollbar = view->item_count > 3;
            for (uint8_t i = 0; i < view->item_count; i++) {
                view->items[i] = MODE_NAMES[s_menu_modes[i]];
            }
            break;

        case MENU_PAGE_GAMES:
            view->title = "游戏";
            view->item_count = sizeof(GAME_MENU_ITEMS) / sizeof(GAME_MENU_ITEMS[0]);
            view->show_scrollbar = view->item_count > 3;
            for (uint8_t i = 0; i < view->item_count; i++) {
                view->items[i] = GAME_MENU_ITEMS[i];
            }
            break;

        case MENU_PAGE_NETWORK_UPDATE: {
            view->title = "联网更新";
            view->item_count = 0;
            network_update_state_t state = web_control_update_state();
            const firmware_catalog_t *catalog = web_control_update_catalog();
            if (state == NETWORK_UPDATE_LIST_READY && catalog->count != 0) {
                if (s_update_confirm) {
                    bool downloadable = s_menu_sel != 0 || catalog->current_downloadable;
                    view->title = downloadable ? "确认安装" : "当前版本";
                    view->line1 = catalog->labels[s_menu_sel];
                    view->line2 = downloadable ? "安装后重启" : "尚未发布";
                } else {
                    view->item_count = catalog->count;
                    view->show_scrollbar = view->item_count > 3;
                    for (uint8_t i = 0; i < catalog->count; ++i) {
                        view->items[i] = catalog->labels[i];
                    }
                }
            } else if (state == NETWORK_UPDATE_IDLE || state == NETWORK_UPDATE_FETCHING) {
                view->line1 = "获取版本中";
            } else if (state == NETWORK_UPDATE_INSTALLING) {
                uint8_t written = web_control_update_progress();
                view->show_update_progress = true;
                view->update_progress = written < 100 ? written : 99;
                view->line1 = written == 100 ? "校验固件中" : "联网下载中";
            } else if (state == NETWORK_UPDATE_RESTARTING) {
                view->show_update_progress = true;
                view->update_progress = 100;
                view->line1 = "完成 即将重启";
            } else {
                view->line1 = state == NETWORK_UPDATE_NO_WIFI ? "未保存无线网" :
                              state == NETWORK_UPDATE_WIFI_FAILED ? "无线网连接失败" :
                              state == NETWORK_UPDATE_LIST_READY ? "暂无可选版本" : "联网更新失败";
                view->line2 = "F1重试 F2返回";
            }
            break;
        }

        case MENU_PAGE_BRIGHTNESS:
            view->title = "屏幕亮度";
            view->item_count = 0;
            view->brightness = ssd1306_get_brightness();
            if (view->brightness == OLED_BRIGHTNESS_MIN) view->brightness = 0;
            break;

        case MENU_PAGE_SETTINGS:
            view->title = "设置";
            view->settings_version = firmware_update_current_version();
            view->settings_version_row = SETTING_NETWORK_UPDATE;
            view->item_count = sizeof(SETTINGS_MENU_ITEMS) / sizeof(SETTINGS_MENU_ITEMS[0]);
            view->show_scrollbar = view->item_count > 3;
            for (uint8_t i = 0; i < view->item_count; i++) {
                if (i == SETTING_TEMPERATURE) {
                    view->items[i] = temperature_alert_is_enabled() ?
                                     "温度提醒 开" : "温度提醒 关";
                } else if (i == SETTING_HID) {
                    view->items[i] = ble_hid_is_full_mode() ?
                                     "当前是完全模式" : "当前是兼容模式";
                } else {
                    view->items[i] = SETTINGS_MENU_ITEMS[i];
                }
            }
            break;

        case MENU_PAGE_STATUS:
            view->title = "状态";
            view->item_count = 0;
            break;

        case MENU_PAGE_ABOUT:
            view->title = "关于";
            view->item_count = 0;
            break;

        case MENU_PAGE_WEB_CONTROL:
            view->title = "网页控制";
            view->item_count = 0;
            break;

        case MENU_PAGE_TEMPERATURE_ALERT_CONFIG: {
            int16_t threshold = temperature_alert_get_threshold_c10();
            view->title = "温度提醒";
            snprintf(s_temperature_line1, sizeof(s_temperature_line1), "提醒 %s",
                     temperature_alert_is_temporarily_disabled() ? "临时关" :
                     temperature_alert_is_enabled() ? "开启" : "关闭");
            snprintf(s_temperature_line2, sizeof(s_temperature_line2), "阈值 %d.%dC",
                     threshold / 10, threshold % 10);
            view->line1 = s_temperature_line1;
            view->line2 = s_temperature_line2;
            view->temperature_alert_enabled = temperature_alert_is_enabled();
            view->temperature_alert_temporarily_disabled =
                temperature_alert_is_temporarily_disabled();
            view->temperature_alert_threshold_c10 = threshold;
            view->item_count = 0;
            break;
        }

        case MENU_PAGE_HID_CONFIRM:
            view->title = ble_hid_device_slot_is_full_mode(s_menu_sel) ? "改为兼容模式" : "改为完全模式";
            view->line1 = s_menu_sel == ble_hid_get_selected_device_slot() ? "当前设备会重启" : "下次连接生效";
            view->line2 = "F1确认 F2取消";
            view->item_count = 0;
            break;

        case MENU_PAGE_AIR_MOUSE_CONFIG:
            view->title = "飞鼠灵敏度";
            snprintf(s_air_line1, sizeof(s_air_line1), "X%u Y%u",
                     app_mouse_get_air_x_sensitivity(),
                     app_mouse_get_air_y_sensitivity());
            snprintf(s_air_line2, sizeof(s_air_line2), "A%u F3- F4+",
                     app_mouse_get_air_accel());
            view->line1 = s_air_line1;
            view->line2 = s_air_line2;
            view->item_count = 0;
            break;

        case MENU_PAGE_AIR_WHEEL_CONFIG:
            view->title = "滚轮灵敏度";
            snprintf(s_wheel_line1, sizeof(s_wheel_line1), "Wheel %u",
                     app_mouse_get_air_wheel_sensitivity());
            snprintf(s_wheel_line2, sizeof(s_wheel_line2), "Up/Down +/-5");
            view->line1 = s_wheel_line1;
            view->line2 = s_wheel_line2;
            view->item_count = 0;
            break;

        case MENU_PAGE_DATA_COLLECTION:
            view->title = "数据采集";
            snprintf(s_collect_line1, sizeof(s_collect_line1), "%s %ums",
                     data_collector_is_running() ? "Running" : "Stopped",
                     (unsigned)data_collector_sample_period_ms());
            snprintf(s_collect_line2, sizeof(s_collect_line2), "Label %s",
                     data_collector_label());
            view->line1 = s_collect_line1;
            view->line2 = s_collect_line2;
            view->item_count = 0;
            break;

        case MENU_PAGE_GESTURE_INFERENCE:
            view->title = "手势识别";
            snprintf(s_gesture_line1, sizeof(s_gesture_line1), "%s W%d",
                     gesture_inference_is_running() ? "Running" : "Stopped",
                     gesture_inference_sample_count());
            snprintf(s_gesture_line2, sizeof(s_gesture_line2), "L%d P%.2f D%.1f",
                     gesture_inference_last_label(),
                     gesture_inference_last_probability(),
                     gesture_inference_last_distance());
            view->line1 = s_gesture_line1;
            view->line2 = s_gesture_line2;
            view->item_count = 0;
            break;
        }
        return;
    }

    view->screen = APP_SCREEN_MODE;
    view->title = MODE_NAMES[s_mode];
    if (uses_douyin_pc_controls(s_mode)) {
        snprintf(s_gesture_line1, sizeof(s_gesture_line1), "G W%d L%d P%.2f",
                 gesture_inference_sample_count(),
                 gesture_inference_last_label(),
                 gesture_inference_last_probability());
        view->line1 = s_gesture_line1;
    } else {
        view->line1 = s_last_action;
    }
    view->line2 = (s_mode == APP_MODE_GAMEPAD) ? "BX菜单" :
                  (s_mode == APP_MODE_MOUSE && s_temporary_mouse) ? "F2返回" : "F1菜单";
    view->show_addr = false;
    view->show_status = false;
    view->show_web_control = false;
    view->show_temperature_alert_config = false;
    view->show_about = false;
    view->show_hid_confirm = false;
    view->show_air_mouse_config = false;
    view->show_air_wheel_config = false;
    view->show_data_collection = false;
    view->show_gesture_inference = false;
    view->settings_version = NULL;
    view->show_network_update = false;
    view->show_brightness = false;
    view->show_update_progress = false;
    view->show_devices = false;
    view->blink_selected = false;
    view->is_head_tracking_mode = s_mode == APP_MODE_ETS2_HEAD;
    view->is_gamepad_mode = s_mode == APP_MODE_GAMEPAD;
    view->is_mouse_mode = s_mode == APP_MODE_MOUSE;
    view->is_temporary_mouse = s_mode == APP_MODE_MOUSE && s_temporary_mouse;
    view->show_scrollbar = false;
    view->temperature_alert_enabled = false;
    view->temperature_alert_temporarily_disabled = false;
    view->temperature_alert_threshold_c10 = 0;
    view->selected = 0;
    view->item_count = 0;
}

static void load_visible_modes(void)
{
    uint8_t mask = DEFAULT_VISIBLE_MODES;
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        (void)nvs_get_u8(h, NVS_KEY_VISIBLE_MODES, &mask);
        nvs_close(h);
    }
    if (mask == 0 || (mask & ~ALL_MODES_MASK)) mask = DEFAULT_VISIBLE_MODES;
    atomic_store(&s_visible_modes, mask);
    rebuild_mode_menu(mask);
}

void mode_manager_init(void)
{
    load_visible_modes();
    uint8_t saved = nvs_load_mode();
    if (saved < MODE_COUNT || saved == APP_MODE_ETS2_HEAD) {
        s_mode = (app_mode_t)saved;
    } else {
        s_mode = APP_MODE_DOUYIN_PC;
    }
    s_screen = APP_SCREEN_MODE;
    s_menu_page = MENU_PAGE_ROOT;
    s_last_key = BUTTON_KEY_NONE;
    s_menu_sel = 0;
    s_last_action = "待机";
    s_pc_right_held = false;
    s_pc_right_down = false;
    s_temporary_return_mode = APP_MODE_DOUYIN_PC;
    s_temporary_mouse = false;
    s_air_adjust_last_ms = 0;
}

bool mode_manager_set_web_head_test(mode_view_t *view, bool testing)
{
    if (s_screen != APP_SCREEN_MENU || s_menu_page != MENU_PAGE_WEB_CONTROL ||
        s_web_head_testing == testing) return false;

    s_web_head_testing = testing;
    fill_view(view);
    return true;
}

void mode_manager_enter_menu(mode_view_t *view)
{
    s_menu_page = MENU_PAGE_ROOT;
    s_menu_sel = 0;
    s_screen = APP_SCREEN_MENU;
    s_last_key = BUTTON_KEY_NONE;
    fill_view(view);
}

bool mode_manager_uses_douyin_pc_controls(void)
{
    return s_screen == APP_SCREEN_MODE && uses_douyin_pc_controls(s_mode);
}

bool mode_manager_update(button_key_t key, uint32_t now_ms, mode_view_t *view, mode_action_t *action)
{
    bool changed = key != s_last_key;
    uint8_t mask = mode_manager_get_visible_modes();
    if (mask != s_menu_mode_mask) {
        if (s_screen == APP_SCREEN_MENU && s_menu_page == MENU_PAGE_MODES) {
            app_mode_t highlighted = s_menu_modes[s_menu_sel];
            rebuild_mode_menu(mask);
            s_menu_sel = mode_menu_index(highlighted);
            changed = true;
        } else {
            rebuild_mode_menu(mask);
        }
    }

    if (action != NULL) {
        action->type = MODE_ACTION_NONE;
        action->value = 0;
        action->modifier = 0;
        action->key = BUTTON_KEY_NONE;
    }

    /* ── Menu mode ── */
    if (s_screen == APP_SCREEN_MENU) {
        if (s_menu_page == MENU_PAGE_HEAD_SETTINGS) {
            if (changed) {
                if (key == BUTTON_KEY_FUNC2) {
                    s_screen = APP_SCREEN_MODE;
                    s_menu_page = MENU_PAGE_ROOT;
                } else if (key == BUTTON_KEY_UP && s_menu_sel > 0) {
                    --s_menu_sel;
                } else if (key == BUTTON_KEY_DOWN && s_menu_sel + 1 < HEAD_SETTING_COUNT) {
                    ++s_menu_sel;
                } else if (key == BUTTON_KEY_LEFT || key == BUTTON_KEY_RIGHT) {
                    head_tracking_adjust(s_menu_sel, key == BUTTON_KEY_RIGHT ? 1 : -1);
                }
            }
            s_last_key = key;
            fill_view(view);
            return changed;
        }
        if (s_menu_page == MENU_PAGE_NETWORK_UPDATE) {
            network_update_state_t state = web_control_update_state();
            const firmware_catalog_t *catalog = web_control_update_catalog();
            bool listing = state == NETWORK_UPDATE_LIST_READY && catalog->count != 0;
            if (changed && state != NETWORK_UPDATE_FETCHING &&
                state != NETWORK_UPDATE_INSTALLING && state != NETWORK_UPDATE_RESTARTING) {
                if (key == BUTTON_KEY_FUNC2) {
                    if (s_update_confirm) {
                        s_update_confirm = false;
                    } else {
                        s_menu_page = MENU_PAGE_SETTINGS;
                        s_menu_sel = SETTING_NETWORK_UPDATE;
                    }
                } else if (key == BUTTON_KEY_FUNC1) {
                    if (listing && !s_update_confirm) {
                        s_update_confirm = true;
                    } else if (listing && s_menu_sel == 0 && !catalog->current_downloadable) {
                        s_update_confirm = false;
                    } else if (action != NULL) {
                        action->type = listing ? MODE_ACTION_UPDATE_INSTALL : MODE_ACTION_UPDATE_FETCH;
                        action->value = s_menu_sel;
                        s_update_confirm = false;
                        if (!listing) s_menu_sel = 0;
                    }
                } else if (listing && !s_update_confirm) {
                    if (key == BUTTON_KEY_UP && s_menu_sel > 0) --s_menu_sel;
                    if (key == BUTTON_KEY_DOWN && s_menu_sel + 1 < catalog->count) ++s_menu_sel;
                }
            }
            s_last_key = key;
            fill_view(view);
            return changed;
        }
        if (s_menu_page == MENU_PAGE_BRIGHTNESS) {
            if (key == BUTTON_KEY_FUNC2 && key != s_last_key) {
                s_menu_page = MENU_PAGE_SETTINGS;
                s_menu_sel = SETTING_BRIGHTNESS;
            } else if ((key == BUTTON_KEY_UP || key == BUTTON_KEY_DOWN) &&
                       (key != s_last_key || now_ms - s_air_adjust_last_ms >= 150)) {
                int delta = key == BUTTON_KEY_UP ? 5 : -5;
                uint8_t old = ssd1306_get_brightness();
                int displayed = old == OLED_BRIGHTNESS_MIN ? 0 : old;
                esp_err_t ret = ssd1306_set_brightness(displayed + delta);
                s_air_adjust_last_ms = now_ms;
                if (ret != ESP_OK) ESP_LOGW("mode_manager", "OLED brightness update failed: %s",
                                            esp_err_to_name(ret));
                changed |= ssd1306_get_brightness() != old;
            }
            s_last_key = key;
            fill_view(view);
            return changed;
        }
        if (s_menu_page == MENU_PAGE_TEMPERATURE_ALERT_CONFIG) {
            if (key != s_last_key) {
                if (key == BUTTON_KEY_FUNC1) {
                    if (temperature_alert_is_temporarily_disabled()) {
                        temperature_alert_clear_temporary_disable();
                    } else {
                        (void)temperature_alert_set_enabled(
                            !temperature_alert_is_configured_enabled());
                    }
                    changed = true;
                } else if (key == BUTTON_KEY_UP) {
                    (void)temperature_alert_set_threshold_c10(
                        temperature_alert_get_threshold_c10() + 10);
                    changed = true;
                } else if (key == BUTTON_KEY_DOWN) {
                    (void)temperature_alert_set_threshold_c10(
                        temperature_alert_get_threshold_c10() - 10);
                    changed = true;
                } else if (key == BUTTON_KEY_FUNC2) {
                    s_menu_page = MENU_PAGE_SETTINGS;
                    s_menu_sel = SETTING_TEMPERATURE;
                    changed = true;
                }
            }
            s_last_key = key;
            fill_view(view);
            return changed;
        }

        if (s_menu_page == MENU_PAGE_AIR_MOUSE_CONFIG) {
            bool adjust_due = key != s_last_key || now_ms - s_air_adjust_last_ms >= 120;
            if (adjust_due) {
                if (key == BUTTON_KEY_LEFT) {
                    app_mouse_set_air_x_sensitivity(step_u16(app_mouse_get_air_x_sensitivity(), -5, 10, 500));
                    s_air_adjust_last_ms = now_ms;
                    changed = true;
                } else if (key == BUTTON_KEY_RIGHT) {
                    app_mouse_set_air_x_sensitivity(step_u16(app_mouse_get_air_x_sensitivity(), 5, 10, 500));
                    s_air_adjust_last_ms = now_ms;
                    changed = true;
                } else if (key == BUTTON_KEY_DOWN) {
                    app_mouse_set_air_y_sensitivity(step_u16(app_mouse_get_air_y_sensitivity(), -5, 10, 500));
                    s_air_adjust_last_ms = now_ms;
                    changed = true;
                } else if (key == BUTTON_KEY_UP) {
                    app_mouse_set_air_y_sensitivity(step_u16(app_mouse_get_air_y_sensitivity(), 5, 10, 500));
                    s_air_adjust_last_ms = now_ms;
                    changed = true;
                } else if (key == BUTTON_KEY_FUNC3) {
                    app_mouse_set_air_accel(step_u16(app_mouse_get_air_accel(), -10, 0, 500));
                    s_air_adjust_last_ms = now_ms;
                    changed = true;
                } else if (key == BUTTON_KEY_FUNC4) {
                    app_mouse_set_air_accel(step_u16(app_mouse_get_air_accel(), 10, 0, 500));
                    s_air_adjust_last_ms = now_ms;
                    changed = true;
                } else if (key == BUTTON_KEY_FUNC2) {
                    s_menu_page = MENU_PAGE_SETTINGS;
                    s_menu_sel = SETTING_AIR_MOUSE;
                    changed = true;
                }
            }
            s_last_key = key;
            fill_view(view);
            return changed;
        }

        if (s_menu_page == MENU_PAGE_AIR_WHEEL_CONFIG) {
            bool adjust_due = key != s_last_key || now_ms - s_air_adjust_last_ms >= 120;
            if (adjust_due) {
                if (key == BUTTON_KEY_DOWN || key == BUTTON_KEY_LEFT) {
                    app_mouse_set_air_wheel_sensitivity(
                        step_u16(app_mouse_get_air_wheel_sensitivity(), -5, 10, 500));
                    s_air_adjust_last_ms = now_ms;
                    changed = true;
                } else if (key == BUTTON_KEY_UP || key == BUTTON_KEY_RIGHT) {
                    app_mouse_set_air_wheel_sensitivity(
                        step_u16(app_mouse_get_air_wheel_sensitivity(), 5, 10, 500));
                    s_air_adjust_last_ms = now_ms;
                    changed = true;
                } else if (key == BUTTON_KEY_FUNC2) {
                    s_menu_page = MENU_PAGE_SETTINGS;
                    s_menu_sel = SETTING_AIR_WHEEL;
                    changed = true;
                }
            }
            s_last_key = key;
            fill_view(view);
            return changed;
        }

        if (s_menu_page == MENU_PAGE_DATA_COLLECTION) {
            if (key == BUTTON_KEY_FUNC1 && key != s_last_key) {
                data_collector_toggle();
                changed = true;
            } else if (key == BUTTON_KEY_FUNC2 && key != s_last_key) {
                s_menu_page = MENU_PAGE_SETTINGS;
                s_menu_sel = SETTING_DATA_COLLECTION;
                changed = true;
            }
            s_last_key = key;
            fill_view(view);
            return changed;
        }

        if (s_menu_page == MENU_PAGE_GESTURE_INFERENCE) {
            if (key == BUTTON_KEY_FUNC1 && key != s_last_key) {
                gesture_inference_toggle();
                changed = true;
            } else if (key == BUTTON_KEY_FUNC2 && key != s_last_key) {
                s_menu_page = MENU_PAGE_SETTINGS;
                s_menu_sel = SETTING_GESTURE;
                changed = true;
            }
            s_last_key = key;
            fill_view(view);
            return changed;
        }

        if (key == BUTTON_KEY_FUNC1 && key != s_last_key) {
            if (s_menu_page == MENU_PAGE_ROOT) {
                if (s_menu_sel == 0) {
                    s_menu_page = MENU_PAGE_MODES;
                } else if (s_menu_sel == 1) {
                    s_menu_page = MENU_PAGE_SETTINGS;
                } else if (s_menu_sel == 2) {
                    s_menu_page = MENU_PAGE_GAMES;
                } else if (s_menu_sel == 3) {
                    s_menu_page = MENU_PAGE_STATUS;
                } else if (s_menu_sel == 4) {
                    s_menu_page = MENU_PAGE_ABOUT;
                } else {
                    s_menu_page = MENU_PAGE_DEVICES;
                }
                s_menu_sel = (s_menu_page == MENU_PAGE_MODES) ? mode_menu_index(s_mode) :
                             (s_menu_page == MENU_PAGE_DEVICES) ? ble_hid_get_selected_device_slot() : 0;
            } else if (s_menu_page == MENU_PAGE_DEVICES) {
                if (action != NULL) {
                    action->type = MODE_ACTION_DEVICE_SWITCH;
                    action->value = s_menu_sel;
                }
            } else if (s_menu_page == MENU_PAGE_MODES) {
                s_mode = s_menu_modes[s_menu_sel];
                s_temporary_mouse = false;
                nvs_save_mode((uint8_t)s_mode);
                s_screen = APP_SCREEN_MODE;
                s_menu_page = MENU_PAGE_ROOT;
                s_last_action = "待机";
            } else if (s_menu_page == MENU_PAGE_GAMES) {
                if (action != NULL) {
                    if (s_menu_sel == 0) {
                        action->type = MODE_ACTION_GAME_TETRIS;
                    } else if (s_menu_sel == 1) {
                        action->type = MODE_ACTION_GAME_SHOOTER;
                    } else if (s_menu_sel == 2) {
                        action->type = MODE_ACTION_GAME_BREAKOUT;
                    } else {
                        action->type = MODE_ACTION_GAME_SNAKE;
                    }
                }
                s_screen = APP_SCREEN_MODE;
                s_menu_page = MENU_PAGE_ROOT;
                s_last_action = GAME_MENU_ITEMS[s_menu_sel];
            } else if (s_menu_page == MENU_PAGE_SETTINGS) {
                if (action != NULL) {
                    if (s_menu_sel == SETTING_DISCONNECT) {
                        action->type = MODE_ACTION_DISCONNECT;
                    } else if (s_menu_sel == SETTING_PAIR) {
                        action->type = MODE_ACTION_PAIRING_MODE;
                    } else if (s_menu_sel == SETTING_CLEAR_BONDS) {
                        action->type = MODE_ACTION_CLEAR_BONDS;
                    } else if (s_menu_sel == SETTING_WEB) {
                        action->type = MODE_ACTION_WEB_START;
                    } else if (s_menu_sel == SETTING_NETWORK_UPDATE) {
                        action->type = MODE_ACTION_UPDATE_FETCH;
                    }
                }
                if (s_menu_sel == SETTING_DISCONNECT) {
                    s_screen = APP_SCREEN_MODE;
                    s_menu_page = MENU_PAGE_ROOT;
                    s_last_action = "已断开";
                } else if (s_menu_sel == SETTING_PAIR) {
                    s_screen = APP_SCREEN_MODE;
                    s_menu_page = MENU_PAGE_ROOT;
                    s_last_action = "配对模式";
                } else if (s_menu_sel == SETTING_CLEAR_BONDS) {
                    s_screen = APP_SCREEN_MODE;
                    s_menu_page = MENU_PAGE_ROOT;
                    s_mode = APP_MODE_DOUYIN_PC;
                    nvs_save_mode((uint8_t)s_mode);
                    app_mouse_set_air_x_sensitivity(100);
                    app_mouse_set_air_y_sensitivity(100);
                    app_mouse_set_air_accel(0);
                    app_mouse_set_air_wheel_sensitivity(100);
                    (void)ssd1306_set_brightness(OLED_BRIGHTNESS_DEFAULT);
                    s_last_action = "恢复出厂";
                } else if (s_menu_sel == SETTING_WEB) {
                    s_web_head_testing = false;
                    s_menu_page = MENU_PAGE_WEB_CONTROL;
                    s_menu_sel = 0;
                } else if (s_menu_sel == SETTING_BRIGHTNESS) {
                    s_menu_page = MENU_PAGE_BRIGHTNESS;
                    s_menu_sel = 0;
                } else if (s_menu_sel == SETTING_TEMPERATURE) {
                    s_menu_page = MENU_PAGE_TEMPERATURE_ALERT_CONFIG;
                    s_menu_sel = 0;
                } else if (s_menu_sel == SETTING_HID) {
                    s_menu_page = MENU_PAGE_DEVICES;
                    s_menu_sel = ble_hid_get_selected_device_slot();
                } else if (s_menu_sel == SETTING_AIR_MOUSE) {
                    s_menu_page = MENU_PAGE_AIR_MOUSE_CONFIG;
                    s_menu_sel = 0;
                } else if (s_menu_sel == SETTING_AIR_WHEEL) {
                    s_menu_page = MENU_PAGE_AIR_WHEEL_CONFIG;
                    s_menu_sel = 0;
                } else if (s_menu_sel == SETTING_DATA_COLLECTION) {
                    s_menu_page = MENU_PAGE_DATA_COLLECTION;
                    s_menu_sel = 0;
                } else if (s_menu_sel == SETTING_GESTURE) {
                    s_menu_page = MENU_PAGE_GESTURE_INFERENCE;
                    s_menu_sel = 0;
                } else if (s_menu_sel == SETTING_NETWORK_UPDATE) {
                    s_menu_page = MENU_PAGE_NETWORK_UPDATE;
                    s_menu_sel = 0;
                    s_update_confirm = false;
                }
            } else if (s_menu_page == MENU_PAGE_STATUS) {
                s_menu_sel = 0;
            } else if (s_menu_page == MENU_PAGE_ABOUT) {
                s_menu_sel = 0;
            } else if (s_menu_page == MENU_PAGE_WEB_CONTROL) {
                s_menu_sel = 0;
            } else if (s_menu_page == MENU_PAGE_HID_CONFIRM) {
                if (action != NULL) {
                    action->type = MODE_ACTION_HID_MODE_TOGGLE;
                    action->value = s_menu_sel;
                }
                s_menu_page = MENU_PAGE_DEVICES;
            }
            changed = true;
        } else if (key == BUTTON_KEY_FUNC2 && key != s_last_key) {
            if (s_menu_page == MENU_PAGE_ROOT) {
                s_screen = APP_SCREEN_MODE;
            } else if (s_menu_page == MENU_PAGE_WEB_CONTROL) {
                if (action != NULL) {
                    action->type = MODE_ACTION_WEB_STOP;
                }
                s_web_head_testing = false;
                s_menu_page = MENU_PAGE_ROOT;
                s_menu_sel = 0;
            } else if (s_menu_page == MENU_PAGE_HID_CONFIRM) {
                s_menu_page = MENU_PAGE_DEVICES;
            } else if (s_menu_page == MENU_PAGE_AIR_MOUSE_CONFIG) {
                s_menu_page = MENU_PAGE_SETTINGS;
                s_menu_sel = SETTING_AIR_MOUSE;
            } else if (s_menu_page == MENU_PAGE_AIR_WHEEL_CONFIG) {
                s_menu_page = MENU_PAGE_SETTINGS;
                s_menu_sel = SETTING_AIR_WHEEL;
            } else if (s_menu_page == MENU_PAGE_DATA_COLLECTION) {
                s_menu_page = MENU_PAGE_SETTINGS;
                s_menu_sel = SETTING_DATA_COLLECTION;
            } else if (s_menu_page == MENU_PAGE_GESTURE_INFERENCE) {
                s_menu_page = MENU_PAGE_SETTINGS;
                s_menu_sel = SETTING_GESTURE;
            } else {
                s_menu_page = MENU_PAGE_ROOT;
                s_menu_sel = 0;
            }
            changed = true;
        } else if (key == BUTTON_KEY_FUNC3 && key != s_last_key && s_menu_page == MENU_PAGE_DEVICES) {
            s_menu_page = MENU_PAGE_HID_CONFIRM;
            changed = true;
        } else if (key == BUTTON_KEY_UP && key != s_last_key) {
            if (s_menu_page != MENU_PAGE_HID_CONFIRM && s_menu_sel > 0) s_menu_sel--;
            changed = true;
        } else if (key == BUTTON_KEY_DOWN && key != s_last_key) {
            uint8_t max_sel = 0;
            if (s_menu_page == MENU_PAGE_ROOT) {
                max_sel = (sizeof(ROOT_MENU_ITEMS) / sizeof(ROOT_MENU_ITEMS[0])) - 1;
            } else if (s_menu_page == MENU_PAGE_DEVICES) {
                max_sel = BLE_HID_DEVICE_SLOT_COUNT - 1;
            } else if (s_menu_page == MENU_PAGE_MODES) {
                max_sel = s_menu_mode_count - 1;
            } else if (s_menu_page == MENU_PAGE_GAMES) {
                max_sel = (sizeof(GAME_MENU_ITEMS) / sizeof(GAME_MENU_ITEMS[0])) - 1;
            } else if (s_menu_page == MENU_PAGE_SETTINGS) {
                max_sel = (sizeof(SETTINGS_MENU_ITEMS) / sizeof(SETTINGS_MENU_ITEMS[0])) - 1;
            } else if (s_menu_page == MENU_PAGE_STATUS) {
                max_sel = 0;
            } else if (s_menu_page == MENU_PAGE_ABOUT) {
                max_sel = 0;
            } else if (s_menu_page == MENU_PAGE_WEB_CONTROL) {
                max_sel = 0;
            } else if (s_menu_page == MENU_PAGE_TEMPERATURE_ALERT_CONFIG) {
                max_sel = 0;
            } else if (s_menu_page == MENU_PAGE_HID_CONFIRM) {
                max_sel = 0;
            } else if (s_menu_page == MENU_PAGE_AIR_MOUSE_CONFIG) {
                max_sel = 0;
            } else if (s_menu_page == MENU_PAGE_AIR_WHEEL_CONFIG) {
                max_sel = 0;
            } else if (s_menu_page == MENU_PAGE_DATA_COLLECTION) {
                max_sel = 0;
            } else if (s_menu_page == MENU_PAGE_GESTURE_INFERENCE) {
                max_sel = 0;
            }
            if (s_menu_sel < max_sel) s_menu_sel++;
            changed = true;
        }
        s_last_key = key;
        fill_view(view);
        return changed;
    }

    /* ── Mode screen ── */
    if (s_mode == APP_MODE_DOUYIN_PC && action != NULL &&
        handle_douyin_pc_right(key, now_ms, action)) {
        s_last_key = key;
        fill_view(view);
        return changed;
    }

    if (s_mode == APP_MODE_MOUSE && s_temporary_mouse &&
        key == BUTTON_KEY_FUNC2 && key != s_last_key) {
        s_mode = s_temporary_return_mode;
        s_temporary_mouse = false;
        s_last_action = "待机";
        changed = true;
        s_last_key = key;
        fill_view(view);
        return changed;
    }

    if (s_mode == APP_MODE_DOUYIN_PC && key == BUTTON_KEY_FUNC4 && key != s_last_key) {
        if (s_pc_right_held && action != NULL) {
            action->type = MODE_ACTION_KEYBOARD_RELEASE;
            action->value = 0x4F;
            s_pc_right_held = false;
        }
        s_temporary_return_mode = s_mode;
        s_temporary_mouse = true;
        s_mode = APP_MODE_MOUSE;
        s_last_action = "临时鼠标";
        changed = true;
        s_last_key = key;
        fill_view(view);
        return changed;
    }

    // FUNC1 enters menu in normal modes. Gamepad mode uses FUNC1+FUNC2 long press.
    if (s_mode != APP_MODE_GAMEPAD && !s_temporary_mouse &&
        key == BUTTON_KEY_FUNC1 && key != s_last_key) {
        if (s_pc_right_held && action != NULL) {
            action->type = MODE_ACTION_KEYBOARD_RELEASE;
            action->value = 0x4F;
            s_pc_right_held = false;
        }
        mode_manager_enter_menu(view);
        changed = true;
        s_last_key = key;
        return changed;
    }

    if (s_mode == APP_MODE_ETS2_HEAD) {
        if (changed && key == BUTTON_KEY_FUNC4) {
            s_screen = APP_SCREEN_MENU;
            s_menu_page = MENU_PAGE_HEAD_SETTINGS;
            s_menu_sel = 0;
        } else if (changed) {
            head_tracking_key(key);
        }
        s_last_key = key;
        fill_view(view);
        return changed;
    }

    // Direction keys → trigger action
    if (s_mode == APP_MODE_CUSTOM && key == BUTTON_KEY_NONE &&
        s_last_key != BUTTON_KEY_NONE && s_last_key != BUTTON_KEY_FUNC1) {
        if (action != NULL) {
            action->type = MODE_ACTION_CUSTOM_SHORTCUT_RELEASE;
            action->key = s_last_key;
        }
        changed = true;
    } else if (key != BUTTON_KEY_FUNC1 && key != s_last_key) {
        s_last_action = action_text(s_mode, key);
        if (action != NULL) {
            *action = make_action(s_mode, key);
        }
        if (uses_douyin_pc_controls(s_mode) && key == BUTTON_KEY_RIGHT) {
            s_last_action = s_pc_right_held ? "右键已锁定" : "右键已解除";
        } else if (uses_douyin_pc_controls(s_mode) && key == BUTTON_KEY_LEFT) {
            s_last_action = "X";
        } else if (uses_douyin_pc_controls(s_mode) && key == BUTTON_KEY_FUNC2) {
            s_last_action = "H";
        } else if (uses_douyin_pc_controls(s_mode) && key == BUTTON_KEY_FUNC3) {
            s_last_action = "空格";
        } else if (s_mode == APP_MODE_MOUSE && key == BUTTON_KEY_FUNC4) {
            s_last_action = "左键";
        } else if (s_mode == APP_MODE_MOUSE && key == BUTTON_KEY_FUNC3) {
            s_last_action = "右键";
        }
    }

    s_last_key = key;
    fill_view(view);
    return changed;
}
