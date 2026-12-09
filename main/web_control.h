#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "buttons.h"
#include "firmware_update.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CUSTOM_HTTP_STATE_IDLE = 0,
    CUSTOM_HTTP_STATE_STARTING_WIFI,
    CUSTOM_HTTP_STATE_CONNECTING_WIFI,
    CUSTOM_HTTP_STATE_SENDING,
    CUSTOM_HTTP_STATE_DISCONNECTING,
    CUSTOM_HTTP_STATE_SUCCESS,
    CUSTOM_HTTP_STATE_FAILED,
} custom_http_state_t;

typedef struct {
    custom_http_state_t state;
    int http_status;
    char detail[64];
} custom_http_status_t;

typedef enum {
    NETWORK_UPDATE_IDLE = 0,
    NETWORK_UPDATE_FETCHING,
    NETWORK_UPDATE_LIST_READY,
    NETWORK_UPDATE_INSTALLING,
    NETWORK_UPDATE_RESTARTING,
    NETWORK_UPDATE_NO_WIFI,
    NETWORK_UPDATE_WIFI_FAILED,
    NETWORK_UPDATE_FAILED,
} network_update_state_t;

network_update_state_t web_control_update_state(void);
uint8_t web_control_update_progress(void);
const firmware_catalog_t *web_control_update_catalog(void);
void web_control_fetch_updates(void);
void web_control_install_update(uint8_t selection);

esp_err_t web_control_start(void);
esp_err_t web_control_stop(void);
bool web_control_is_running(void);
enum {
    WEB_HEAD_RECENTER = 1,
};
bool web_control_head_test_requested(void);
unsigned web_control_take_head_actions(void);
unsigned web_control_ota_pin(void);
esp_err_t web_control_start_custom_http(button_key_t key);
void web_control_get_custom_http_status(custom_http_status_t *status);

#ifdef __cplusplus
}
#endif
