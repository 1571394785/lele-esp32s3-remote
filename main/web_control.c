#include "device_names.h"
#include "web_control.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "custom_mode.h"
#include "ble_hid.h"
#include "cJSON.h"
#include "head_tracking.h"
#include "mode_manager.h"
#include "firmware_update.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#define WEB_AP_SSID "自定义设置"
#define WEB_AP_PASSWORD ""
#define WEB_AP_CHANNEL 6
#define DNS_PORT 53
#define WEB_SAVE_BODY_MAX 24576
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_DISCONNECTED_BIT BIT1
#define CUSTOM_HTTP_CONNECT_TIMEOUT_MS 15000
#define CUSTOM_HTTP_REQUEST_TIMEOUT_MS 12000
#define CUSTOM_HTTP_RESULT_DISPLAY_MS 2500
#define CUSTOM_HTTP_TASK_STACK 8192
#define WEB_CONTROL_TASK_STACK 8192
#define WEB_WIFI_SCAN_MAX 32
#define OTA_URL_MAX 512
#define CUSTOM_HTTP_ENCODED_URL_MAX_LEN (CUSTOM_HTTP_URL_MAX_LEN * 3 + 1)

static const char *TAG = "web_control";

static bool s_netif_ready;
static bool s_wifi_started;
static bool s_dns_running;
static esp_netif_t *s_ap_netif;
static esp_netif_t *s_sta_netif;
static httpd_handle_t s_httpd;
static TaskHandle_t s_dns_task;
static TaskHandle_t s_custom_http_task;
static TaskHandle_t s_web_control_task;
static volatile bool s_web_control_requested;
static int s_dns_sock = -1;
static EventGroupHandle_t s_wifi_events;
static esp_event_handler_instance_t s_wifi_event_instance;
static esp_event_handler_instance_t s_ip_event_instance;
static portMUX_TYPE s_http_status_lock = portMUX_INITIALIZER_UNLOCKED;
static custom_http_status_t s_custom_http_status;
static char s_wifi_scan_ssids[WEB_WIFI_SCAN_MAX][CUSTOM_WIFI_SSID_MAX_LEN + 1];
static uint16_t s_wifi_scan_count;

typedef struct {
    char ssid[CUSTOM_WIFI_SSID_MAX_LEN + 1];
    char password[CUSTOM_WIFI_PASSWORD_MAX_LEN + 1];
    custom_http_method_t method;
    char url[CUSTOM_HTTP_URL_MAX_LEN + 1];
    char body[CUSTOM_HTTP_BODY_MAX_LEN + 1];
} custom_http_task_config_t;

static custom_http_task_config_t s_custom_http_config;

typedef enum { OTA_IDLE, OTA_BUSY, OTA_FAILED, OTA_READY } web_ota_state_t;
static atomic_int s_network_update_state;
static atomic_uchar s_network_update_progress;
static firmware_catalog_t s_update_catalog;

static atomic_int s_ota_state;
static atomic_uint s_ota_pin;
static TickType_t s_ota_retry_after;

unsigned web_control_ota_pin(void)
{
    unsigned pin = atomic_load(&s_ota_pin);
    if (pin == 0) {
        unsigned candidate = 100000 + esp_random() % 900000;
        if (atomic_compare_exchange_strong(&s_ota_pin, &pin, candidate)) pin = candidate;
    }
    return pin;
}
typedef struct {
    wifi_config_t wifi;
    char url[OTA_URL_MAX + 1];
} web_ota_request_t;

static const button_key_t WEB_KEYS[] = {
    BUTTON_KEY_UP, BUTTON_KEY_DOWN, BUTTON_KEY_LEFT, BUTTON_KEY_RIGHT,
    BUTTON_KEY_FUNC2, BUTTON_KEY_FUNC3, BUTTON_KEY_FUNC4,
};

static const char * const WEB_KEY_IDS[] = {
    "up", "down", "left", "right", "f2", "f3", "f4",
};

static const char * const WEB_KEY_LABELS[] = {
    "上", "下", "左", "右", "功能二", "功能三", "功能四",
};

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode_range(char *dst, size_t dst_len, const char *src, size_t src_len)
{
    size_t used = 0;
    size_t pos = 0;
    while (pos < src_len && used + 1 < dst_len) {
        if (src[pos] == '+') {
            dst[used++] = ' ';
            pos++;
        } else if (src[pos] == '%' && pos + 2 < src_len &&
                   isxdigit((unsigned char)src[pos + 1]) &&
                   isxdigit((unsigned char)src[pos + 2])) {
            dst[used++] = (char)((hex_value(src[pos + 1]) << 4) | hex_value(src[pos + 2]));
            pos += 3;
        } else {
            dst[used++] = src[pos++];
        }
    }
    dst[used] = '\0';
}

static bool find_param(const char *body, const char *name, char *value, size_t value_len)
{
    size_t name_len = strlen(name);
    const char *p = body;
    while (p != NULL && *p != '\0') {
        if (strncmp(p, name, name_len) == 0 && p[name_len] == '=') {
            const char *start = p + name_len + 1;
            const char *end = strchr(start, '&');
            size_t len = end != NULL ? (size_t)(end - start) : strlen(start);
            url_decode_range(value, value_len, start, len);
            return true;
        }
        p = strchr(p, '&');
        if (p != NULL) {
            p++;
        }
    }
    value[0] = '\0';
    return false;
}

static void html_attr_escape(char *dst, size_t dst_len, const char *src)
{
    size_t used = 0;
    while (*src != '\0' && used + 1 < dst_len) {
        const char *rep = NULL;
        if (*src == '&') rep = "&amp;";
        else if (*src == '"') rep = "&quot;";
        else if (*src == 39) rep = "&#39;";
        else if (*src == '<') rep = "&lt;";
        else if (*src == '>') rep = "&gt;";

        if (rep != NULL) {
            size_t rep_len = strlen(rep);
            if (used + rep_len >= dst_len) {
                break;
            }
            memcpy(dst + used, rep, rep_len);
            used += rep_len;
        } else {
            dst[used++] = *src;
        }
        src++;
    }
    dst[used] = '\0';
}

static void set_custom_http_status(custom_http_state_t state, int http_status, const char *detail)
{
    portENTER_CRITICAL(&s_http_status_lock);
    s_custom_http_status.state = state;
    s_custom_http_status.http_status = http_status;
    snprintf(s_custom_http_status.detail, sizeof(s_custom_http_status.detail), "%s",
             detail != NULL ? detail : "");
    portEXIT_CRITICAL(&s_http_status_lock);
}

void web_control_get_custom_http_status(custom_http_status_t *status)
{
    if (status == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_http_status_lock);
    *status = s_custom_http_status;
    portEXIT_CRITICAL(&s_http_status_lock);
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_data;
    if (s_wifi_events == NULL) {
        return;
    }
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupSetBits(s_wifi_events, WIFI_DISCONNECTED_BIT);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static esp_err_t ensure_wifi_ready(void)
{
    if (s_netif_ready) {
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif init failed");
    esp_err_t event_ret = esp_event_loop_create_default();
    if (event_ret != ESP_OK && event_ret != ESP_ERR_INVALID_STATE) {
        return event_ret;
    }

    s_ap_netif = esp_netif_create_default_wifi_ap();
    s_sta_netif = esp_netif_create_default_wifi_sta();
    if (s_ap_netif == NULL || s_sta_netif == NULL) {
        return ESP_ERR_NO_MEM;
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "wifi init failed");

    s_wifi_events = xEventGroupCreate();
    if (s_wifi_events == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ESP_RETURN_ON_ERROR(
        esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                            wifi_event_handler, NULL, &s_wifi_event_instance),
        TAG, "register wifi event failed");
    ESP_RETURN_ON_ERROR(
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                            wifi_event_handler, NULL, &s_ip_event_instance),
        TAG, "register ip event failed");

    s_netif_ready = true;
    return ESP_OK;
}

static esp_err_t refresh_wifi_scan_cache(void)
{
    s_wifi_scan_count = 0;
    memset(s_wifi_scan_ssids, 0, sizeof(s_wifi_scan_ssids));

    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "set scan storage failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set scan mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start scan wifi failed");

    wifi_scan_config_t scan_config = {
        .show_hidden = false,
    };
    esp_err_t ret = esp_wifi_scan_start(&scan_config, true);
    if (ret != ESP_OK) {
        esp_wifi_stop();
        return ret;
    }

    uint16_t count = 0;
    ret = esp_wifi_scan_get_ap_num(&count);
    if (ret != ESP_OK) {
        esp_wifi_stop();
        return ret;
    }
    if (count > WEB_WIFI_SCAN_MAX) {
        count = WEB_WIFI_SCAN_MAX;
    }

    wifi_ap_record_t *records = count > 0 ? calloc(count, sizeof(*records)) : NULL;
    if (count > 0 && records == NULL) {
        esp_wifi_stop();
        return ESP_ERR_NO_MEM;
    }
    if (count > 0) {
        ret = esp_wifi_scan_get_ap_records(&count, records);
    }
    if (ret == ESP_OK) {
        for (uint16_t i = 0; i < count && s_wifi_scan_count < WEB_WIFI_SCAN_MAX; i++) {
            const char *ssid = (const char *)records[i].ssid;
            if (ssid[0] == '\0') {
                continue;
            }
            bool duplicate = false;
            for (uint16_t j = 0; j < s_wifi_scan_count; j++) {
                if (strcmp(ssid, s_wifi_scan_ssids[j]) == 0) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                snprintf(s_wifi_scan_ssids[s_wifi_scan_count],
                         sizeof(s_wifi_scan_ssids[s_wifi_scan_count]), "%s", ssid);
                s_wifi_scan_count++;
            }
        }
    }

    free(records);
    esp_wifi_stop();
    ESP_LOGI(TAG, "Wi-Fi scan cached %u networks", s_wifi_scan_count);
    return ret;
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(req,
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1,maximum-scale=1,user-scalable=no,viewport-fit=cover'>"
        "<title>万能遥控器</title><link rel='stylesheet' href='/portal.css'><style>"
        ".row{display:flex;align-items:center;gap:10px;margin:9px 0}.row label{width:72px;flex:none}"
        "input,select,textarea{box-sizing:border-box;flex:1;min-width:0;padding:11px;border-radius:8px;border:1px solid #444;background:#242424;color:#fff;font-size:15px}"
        "textarea{min-height:72px;resize:vertical}.hidden{display:none}"
        ".mode-choice{display:flex;align-items:center;gap:10px;min-height:42px}"
        ".mode-choice input{flex:none;width:18px;height:18px;accent-color:#2e7dff}"
        ".tab-page{display:none}.tab-page.active{display:block}</style></head><body><main>"
        "<h1>自定义模式</h1><section id='tab_wifi' class='tab-page active'>"
        "<form method='post' action='/save_wifi'>"
        "<h2>联网设置</h2><div class='card'>");

    char wifi_values[1800];
    char escaped_ssid[(CUSTOM_WIFI_SSID_MAX_LEN + 1) * 5];
    char escaped_password[(CUSTOM_WIFI_PASSWORD_MAX_LEN + 1) * 5];
    html_attr_escape(escaped_ssid, sizeof(escaped_ssid), custom_mode_get_wifi_ssid());
    html_attr_escape(escaped_password, sizeof(escaped_password), custom_mode_get_wifi_password());
    snprintf(wifi_values, sizeof(wifi_values),
             "<div class='row'><label>Wi-Fi</label><select id='wifi_ssid' name='wifi_ssid'>"
             "<option value='%s'>%s</option></select>"
             "<button class='scan' type='button' onclick='scanWifi()'>扫描</button></div>"
             "<div class='row'><label>密码</label><input readonly data-editable type='text' name='wifi_pass' maxlength='%d' "
             "value='%s' placeholder='开放网络可留空'></div>"
             "<div class='row'><label>开放网络</label><input style='flex:none;width:22px;height:22px' "
             "type='checkbox' name='wifi_clear' value='1'><span class='hint'>清除已保存密码</span></div>"
             "<div id='scan_status' class='hint'>网络已在热点启动前扫描；重新进入网页控制可刷新列表。</div></div>"
             "<button class='primary' type='submit'>保存 Wi-Fi 设置</button></form>",
             escaped_ssid, escaped_ssid[0] != '\0' ? escaped_ssid : "请先扫描 Wi-Fi",
             CUSTOM_WIFI_PASSWORD_MAX_LEN, escaped_password);
    httpd_resp_sendstr_chunk(req, wifi_values);
    httpd_resp_sendstr_chunk(req,
        "<h2>设备名称</h2><form method='post' action='/save_devices'><div class='card'>"
        "<p class='hint'>名称显示在遥控器的当前设备和设备列表中。支持中文，最多16个字；留空恢复默认名称。保存后断电保留。</p>");
    for (uint8_t i = 0; i < DEVICE_NAME_COUNT; ++i) {
        char name[DEVICE_NAME_BYTES + 1], escaped[(DEVICE_NAME_BYTES + 1) * 6], field[600];
        device_names_get(i, name, sizeof(name));
        html_attr_escape(escaped, sizeof(escaped), name);
        snprintf(field, sizeof(field),
                 "<div class='row'><label>设备%u</label><input readonly data-editable name='device%u' maxlength='%u' value='%s' placeholder='设备%u'></div>",
                 i + 1, i + 1, DEVICE_NAME_CHARS, escaped, i + 1);
        httpd_resp_sendstr_chunk(req, field);
    }
    httpd_resp_sendstr_chunk(req,
        "</div><button class='primary' type='submit'>保存设备名称</button></form></section>"
        "<section id='tab_buttons' class='tab-page'><form method='post' action='/save_buttons'><h2>按键功能</h2>");

    char *row = calloc(7000, 1);
    char *escaped_values = calloc(5200, 1);
    if (row == NULL || escaped_values == NULL) {
        free(row);
        free(escaped_values);
        httpd_resp_sendstr_chunk(req, "<p>内存不足，无法生成配置页面。</p></main></body></html>");
        httpd_resp_sendstr_chunk(req, NULL);
        return ESP_ERR_NO_MEM;
    }
    char *shortcut = escaped_values;
    char *url = shortcut + (CUSTOM_SHORTCUT_MAX_LEN + 1) * 5;
    char *body = url + (CUSTOM_HTTP_URL_MAX_LEN + 1) * 5;
    for (size_t i = 0; i < sizeof(WEB_KEYS) / sizeof(WEB_KEYS[0]); i++) {
        custom_button_config_t config;
        custom_mode_get_button_config(WEB_KEYS[i], &config);
        html_attr_escape(shortcut, (CUSTOM_SHORTCUT_MAX_LEN + 1) * 5, config.shortcut);
        html_attr_escape(url, (CUSTOM_HTTP_URL_MAX_LEN + 1) * 5, config.url);
        html_attr_escape(body, (CUSTOM_HTTP_BODY_MAX_LEN + 1) * 5, config.body);
        snprintf(row, 7000,
                 "<div class='card key-card'><div class='row'><label>%s</label>"
                 "<select name='type_%s' onchange='toggleCard(this)'>"
                 "<option value='shortcut'%s>键盘快捷键</option><option value='http'%s>HTTP 请求</option></select></div>"
                 "<div class='shortcut-fields%s'><div class='row'><label>快捷键</label>"
                 "<input readonly data-editable name='%s' maxlength='%d' value='%s' placeholder='ctrl+c'></div></div>"
                 "<div class='http-fields%s'><div class='row'><label>方法</label><select name='method_%s'>"
                 "<option value='get'%s>GET</option><option value='post'%s>POST</option></select></div>"
                 "<div class='row'><label>URL</label><textarea readonly data-editable name='url_%s' maxlength='%d' rows='3' "
                 "placeholder='https://example.com/api'>%s</textarea></div>"
                 "<div class='row'><label>POST 数据</label><textarea readonly data-editable name='body_%s' maxlength='%d' "
                 "placeholder='{\"key\":\"value\"}'>%s</textarea></div></div></div>",
                 WEB_KEY_LABELS[i], WEB_KEY_IDS[i],
                 config.type == CUSTOM_ACTION_SHORTCUT ? " selected" : "",
                 config.type == CUSTOM_ACTION_HTTP ? " selected" : "",
                 config.type == CUSTOM_ACTION_SHORTCUT ? "" : " hidden",
                 WEB_KEY_IDS[i], CUSTOM_SHORTCUT_MAX_LEN, shortcut,
                 config.type == CUSTOM_ACTION_HTTP ? "" : " hidden",
                 WEB_KEY_IDS[i],
                 config.method == CUSTOM_HTTP_GET ? " selected" : "",
                 config.method == CUSTOM_HTTP_POST ? " selected" : "",
                 WEB_KEY_IDS[i], CUSTOM_HTTP_URL_MAX_LEN, url,
                 WEB_KEY_IDS[i], CUSTOM_HTTP_BODY_MAX_LEN, body);
        httpd_resp_sendstr_chunk(req, row);
    }
    free(row);
    free(escaped_values);

    httpd_resp_sendstr_chunk(req,
        "<button class='primary' type='submit'>保存按键设置</button></form>"
        "<p class='hint'>快捷键示例：ctrl+c、shift+a、enter、H e l l o。HTTP 按键会连接上方 Wi-Fi，"
        "发送一次 GET 或 POST 后自动断开；POST 数据按 application/json 发送。支持 http:// 和 https://。</p></section>"
        "<section id='tab_modes' class='tab-page'><h2>模式显示</h2>"
        "<form method='post' action='/save_modes'><div class='card'>");
    uint8_t mode_mask = mode_manager_get_visible_modes();
    for (uint8_t i = 0; i < MODE_COUNT; i++) {
        char item[160];
        snprintf(item, sizeof(item),
                 "<label class='mode-choice'><input type='checkbox' name='mode%u' value='1'%s>%s</label>",
                 i, (mode_mask & (1U << i)) ? " checked" : "", mode_manager_name(i));
        httpd_resp_sendstr_chunk(req, item);
    }
    httpd_resp_sendstr_chunk(req,
        "</div><p class='hint'>勾选要在遥控器模式切换菜单中显示的项目，至少保留一项。</p>"
        "<input type='hidden' name='submitted' value='1'>"
        "<button class='primary' type='submit'>保存模式显示</button></form></section>"
        "<section id='tab_update' class='tab-page'><h2>固件更新</h2>"
        "<div class='row'><label for='ota_pin'>更新码</label><input id='ota_pin' type='text' readonly data-editable "
        "inputmode='numeric' maxlength='6' autocomplete='off' placeholder='遥控器屏幕上的 6 位数字'></div>"
        "<div class='card'><label for='ota_file'>应用固件（caiji.bin）</label>"
        "<input id='ota_file' type='file' accept='.bin,application/octet-stream'>"
        "<button class='primary' type='button' onclick='uploadFirmware()'>上传并升级</button></div>"
        "<div class='card'><label for='ota_url'>服务器固件地址（HTTP / HTTPS）</label>"
        "<input id='ota_url' type='url' readonly data-editable maxlength='512'>"
        "<p class='hint'>使用已保存的 Wi-Fi，服务器需提供可直接下载的应用固件。</p>"
        "<button class='primary' type='button' onclick='serverFirmware()'>联网升级</button></div>"
        "<p id='ota_status' class='hint' role='status'></p></section>"
        "</main><nav class='tabbar' aria-label='网页控制'>"
        "<a id='nav_wifi' data-tab='wifi' href='/?tab=wifi'>Wi-Fi 设置</a>"
        "<a id='nav_buttons' data-tab='buttons' href='/?tab=buttons'>按键配置</a>"
        "<a id='nav_modes' data-tab='modes' href='/?tab=modes'>模式显示</a>"
        "<a id='nav_update' data-tab='update' href='/?tab=update'>更新</a>"
        "<a href='/head'>头瞄</a></nav>"
        "<script>function toggleCard(s){const c=s.closest('.key-card'),h=s.value==='http';"
        "c.querySelector('.shortcut-fields').classList.toggle('hidden',h);"
        "c.querySelector('.http-fields').classList.toggle('hidden',!h)}"
        "const tabLinks=[...document.querySelectorAll('.tabbar [data-tab]')];"
        "function showTab(n){let current=tabLinks.find(a=>a.dataset.tab===n)||tabLinks[0];"
        "for(const a of tabLinks){const selected=a===current;document.getElementById('tab_'+a.dataset.tab).classList.toggle('active',selected);"
        "if(selected)a.setAttribute('aria-current','page');else a.removeAttribute('aria-current');}"
        "current.scrollIntoView({block:'nearest',inline:'nearest'});history.replaceState(null,'',current.getAttribute('href'))}"
        "for(const a of tabLinks)a.addEventListener('click',e=>{if(e.button===0&&!e.ctrlKey&&!e.metaKey&&!e.shiftKey&&!e.altKey){"
        "e.preventDefault();showTab(a.dataset.tab);}});"
        "document.querySelectorAll('[data-editable]').forEach(e=>{"
        "const edit=()=>{e.readOnly=false;};"
        "e.addEventListener('pointerdown',edit);e.addEventListener('click',edit);"
        "e.addEventListener('keydown',event=>{if(e.readOnly&&event.key==='Enter'){event.preventDefault();edit();}});"
        "e.addEventListener('blur',()=>{e.readOnly=true;});});"
        "const otaStatus=document.getElementById('ota_status');let otaPending=false;"
        "function otaPin(){const pin=document.getElementById('ota_pin').value.trim();"
        "if(!/^\\d{6}$/.test(pin)){otaStatus.textContent='请输入遥控器屏幕上的 6 位更新码';return null}return pin;}"
        "function uploadFirmware(){const file=document.getElementById('ota_file').files[0];"
        "if(!file){otaStatus.textContent='请选择应用固件 .bin';return}if(otaPending)return;const pin=otaPin();if(!pin)return;"
        "const req=new XMLHttpRequest();req.open('POST','/ota/upload');req.setRequestHeader('X-OTA-PIN',pin);"
        "otaPending=true;otaStatus.textContent='正在上传…';"
        "req.upload.onprogress=e=>{if(e.lengthComputable)otaStatus.textContent='上传 '+Math.round(e.loaded*100/e.total)+'%';};"
        "req.onload=()=>{otaPending=false;otaStatus.textContent=req.responseText;};"
        "req.onerror=()=>{otaPending=false;otaStatus.textContent='连接中断，请重新连接热点查看设备状态。';};req.send(file);}"
        "async function serverFirmware(){const url=document.getElementById('ota_url').value.trim();"
        "if(!url.startsWith('https://')&&!url.startsWith('http://')){otaStatus.textContent='请输入 HTTP 或 HTTPS 固件地址';return}if(otaPending)return;const pin=otaPin();if(!pin)return;"
        "otaPending=true;otaStatus.textContent='正在连接 Wi-Fi…';try{"
        "const result=await fetch('/ota/server',{method:'POST',headers:{'X-OTA-PIN':pin},body:url});"
        "if(!result.ok){otaStatus.textContent=await result.text();return}"
        "for(let i=0;i<100;i++){await new Promise(r=>setTimeout(r,2000));"
        "try{const status=await fetch('/ota/status',{cache:'no-store'});if(!status.ok)continue;"
        "const state=await status.text();if(state==='ready'){otaStatus.textContent='升级完成，设备即将重启。';return}"
        "if(state==='failed'){otaStatus.textContent='联网升级失败，请检查 Wi-Fi 和固件地址。';return}"
        "otaStatus.textContent='正在连接 Wi-Fi 或下载固件…';}catch(e){}}"
        "otaStatus.textContent='状态连接已中断，请重新连接热点或查看设备。';"
        "}catch(e){otaStatus.textContent='连接中断，请重新连接热点查看设备状态。';}finally{otaPending=false;}}"
        "async function scanWifi(){const e=document.getElementById('scan_status'),s=document.getElementById('wifi_ssid');"
        "e.textContent='正在扫描，请稍候…';try{const r=await fetch('/scan');if(!r.ok)throw Error();"
        "const a=await r.json(),old=s.value;s.innerHTML='';"
        "if(old){s.add(new Option(old,old));}else{s.add(new Option('请选择 Wi-Fi',''));}"
        "a.forEach(x=>{if(x!==old)s.add(new Option(x,x))});"
        "e.textContent=a.length?'找到 '+a.length+' 个网络，请从下拉框选择':'没有发现网络，请重新扫描';}"
        "catch(x){e.textContent='扫描失败，请重试';}}"
        "showTab(new URLSearchParams(location.search).get('tab'));</script></body></html>");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static void json_escape(char *dst, size_t dst_len, const char *src)
{
    size_t used = 0;
    while (*src != '\0' && used + 1 < dst_len) {
        unsigned char c = (unsigned char)*src++;
        if (c == '"' || c == '\\') {
            if (used + 2 >= dst_len) break;
            dst[used++] = '\\';
            dst[used++] = (char)c;
        } else if (c >= 0x20) {
            dst[used++] = (char)c;
        }
    }
    dst[used] = '\0';
}

static esp_err_t scan_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr_chunk(req, "[");
    bool first = true;
    for (uint16_t i = 0; i < s_wifi_scan_count; i++) {
        char escaped[2 * (CUSTOM_WIFI_SSID_MAX_LEN + 1)];
        char item[2 * (CUSTOM_WIFI_SSID_MAX_LEN + 1) + 4];
        json_escape(escaped, sizeof(escaped), s_wifi_scan_ssids[i]);
        snprintf(item, sizeof(item), "%s\"%s\"", first ? "" : ",", escaped);
        httpd_resp_sendstr_chunk(req, item);
        first = false;
    }
    httpd_resp_sendstr_chunk(req, "]");
    httpd_resp_sendstr_chunk(req, NULL);
    return ESP_OK;
}

static esp_err_t receive_post_body(httpd_req_t *req, char **body_out)
{
    if (body_out == NULL || req->content_len <= 0 || req->content_len >= WEB_SAVE_BODY_MAX) {
        httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "Save data is too large");
        return ESP_ERR_INVALID_SIZE;
    }

    char *body = calloc((size_t)req->content_len + 1, 1);
    if (body == NULL) {
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }

    int remaining = req->content_len;
    int offset = 0;
    while (remaining > 0) {
        int ret = httpd_req_recv(req, body + offset, remaining);
        if (ret <= 0) {
            free(body);
            return ESP_FAIL;
        }
        offset += ret;
        remaining -= ret;
    }
    body[offset] = '\0';
    *body_out = body;
    return ESP_OK;
}

static esp_err_t send_save_redirect(httpd_req_t *req, const char *tab)
{
    char location[32];
    snprintf(location, sizeof(location), "/?tab=%s", tab);
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", location);
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t ota_reply(httpd_req_t *req, const char *status, const char *message)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, message);
}

static bool ota_claim(httpd_req_t *req)
{
    TickType_t now = xTaskGetTickCount();
    if (s_ota_retry_after != 0 && (int32_t)(now - s_ota_retry_after) < 0) {
        ota_reply(req, "429 Too Many Requests", "请稍候再试。");
        return false;
    }
    char header[7], expected[7];
    snprintf(expected, sizeof(expected), "%06u", web_control_ota_pin());
    if (httpd_req_get_hdr_value_str(req, "X-OTA-PIN", header, sizeof(header)) != ESP_OK ||
        strcmp(header, expected) != 0) {
        s_ota_retry_after = now + pdMS_TO_TICKS(1000);
        ota_reply(req, "403 Forbidden", "请输入遥控器屏幕上的更新码。");
        return false;
    }
    s_ota_retry_after = 0;
    int state = atomic_load(&s_ota_state);
    if (state == OTA_BUSY || state == OTA_READY ||
        !atomic_compare_exchange_strong(&s_ota_state, &state, OTA_BUSY)) {
        ota_reply(req, "409 Conflict", "已有更新任务正在运行。");
        return false;
    }
    return true;
}

static int ota_read_request(void *context, void *buffer, size_t capacity)
{
    return httpd_req_recv(context, buffer, capacity);
}

static esp_err_t ota_upload_handler(httpd_req_t *req)
{
    if (req->content_len == 0 || req->content_len > firmware_update_capacity()) {
        httpd_resp_set_hdr(req, "Connection", "close");
        ota_reply(req, "413 Content Too Large", "固件为空、超过分区大小，或设备尚未启用 OTA。");
        return ESP_FAIL;
    }
    if (!ota_claim(req)) return ESP_FAIL;

    esp_err_t ret = firmware_update_upload(req->content_len, ota_read_request, req);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "OTA upload failed: %s", esp_err_to_name(ret));
        atomic_store(&s_ota_state, OTA_FAILED);
        httpd_resp_set_hdr(req, "Connection", "close");
        ota_reply(req, "400 Bad Request", "升级失败，请检查是否为完整的遥控器应用固件 caiji.bin。");
        return ESP_FAIL;
    }
    atomic_store(&s_ota_state, OTA_READY);
    ota_reply(req, "200 OK", "升级完成，设备即将重启。");
    vTaskDelay(pdMS_TO_TICKS(750));
    esp_restart();
    return ESP_OK;
}

static void ota_download_task(void *arg)
{
    web_ota_request_t *update = arg;
    esp_err_t ret = esp_wifi_set_config(WIFI_IF_STA, &update->wifi);
    if (ret == ESP_OK) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_DISCONNECTED_BIT);
        ret = esp_wifi_connect();
    }
    if (ret == ESP_OK) {
        EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_DISCONNECTED_BIT,
                                              pdTRUE, pdFALSE, pdMS_TO_TICKS(CUSTOM_HTTP_CONNECT_TIMEOUT_MS));
        ret = (bits & WIFI_CONNECTED_BIT) ? firmware_update_download(update->url, NULL) : ESP_ERR_TIMEOUT;
    }
    free(update);
    if (ret == ESP_OK) {
        atomic_store(&s_ota_state, OTA_READY);
        vTaskDelay(pdMS_TO_TICKS(2500));
        esp_restart();
    }
    ESP_LOGW(TAG, "OTA download failed: %s", esp_err_to_name(ret));
    esp_wifi_disconnect();
    atomic_store(&s_ota_state, OTA_FAILED);
    vTaskDelete(NULL);
}

static esp_err_t ota_server_handler(httpd_req_t *req)
{
    if (req->content_len <= 7 || req->content_len > OTA_URL_MAX) {
        ota_reply(req, "400 Bad Request", "固件地址长度无效。");
        return ESP_FAIL;
    }
    if (!ota_claim(req)) return ESP_FAIL;

    char *url = NULL;
    esp_err_t ret = receive_post_body(req, &url);
    if (ret != ESP_OK) {
        atomic_store(&s_ota_state, OTA_FAILED);
        return ret;
    }
    size_t scheme_length = 0;
    if (strncmp(url, "https://", 8) == 0) scheme_length = 8;
    if (strncmp(url, "http://", 7) == 0) scheme_length = 7;
    const char *host = url + scheme_length;
    size_t authority = strcspn(host, "/?#");
    if (strlen(url) != req->content_len || scheme_length == 0 ||
        authority == 0 || memchr(host, '@', authority) != NULL ||
        strpbrk(url, " \r\n\t") != NULL ||
        custom_mode_get_wifi_ssid()[0] == '\0' || firmware_update_capacity() == 0) {
        free(url);
        atomic_store(&s_ota_state, OTA_FAILED);
        return ota_reply(req, "400 Bad Request", "请先保存 Wi-Fi 设置并填写有效的 HTTP 或 HTTPS 固件地址。");
    }
    web_ota_request_t *update = calloc(1, sizeof(*update));
    if (update != NULL) {
        memcpy(update->url, url, req->content_len + 1);
        const char *ssid = custom_mode_get_wifi_ssid();
        memcpy(update->wifi.sta.ssid, ssid, strlen(ssid));
        const char *password = custom_mode_get_wifi_password();
        memcpy(update->wifi.sta.password, password, strlen(password));
    }
    free(url);
    if (update == NULL || xTaskCreate(ota_download_task, "ota_download", 8192, update, 5, NULL) != pdPASS) {
        free(update);
        atomic_store(&s_ota_state, OTA_FAILED);
        return httpd_resp_send_500(req);
    }
    return ota_reply(req, "202 Accepted", "已开始联网更新。");
}

network_update_state_t web_control_update_state(void)
{
    return atomic_load(&s_network_update_state);
}

uint8_t web_control_update_progress(void)
{
    return atomic_load(&s_network_update_progress);
}

static void set_network_update_progress(uint8_t percent)
{
    atomic_store(&s_network_update_progress, percent);
}

const firmware_catalog_t *web_control_update_catalog(void)
{
    return &s_update_catalog;
}

static bool network_update_busy(void)
{
    network_update_state_t state = web_control_update_state();
    return state == NETWORK_UPDATE_FETCHING || state == NETWORK_UPDATE_INSTALLING ||
           state == NETWORK_UPDATE_RESTARTING;
}

typedef struct {
    wifi_config_t wifi;
    bool install;
    char version[FIRMWARE_VERSION_LENGTH + 1];
} network_update_request_t;

static void network_update_task(void *arg)
{
    network_update_request_t *request = arg;
    bool wifi_running = false;
    esp_err_t ret = ensure_wifi_ready();
    if (ret == ESP_OK) ret = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (ret == ESP_OK) ret = esp_wifi_set_mode(WIFI_MODE_STA);
    if (ret == ESP_OK) ret = esp_wifi_set_config(WIFI_IF_STA, &request->wifi);
    if (ret == ESP_OK) {
        ret = esp_wifi_start();
        wifi_running = ret == ESP_OK;
    }
    if (ret == ESP_OK) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_DISCONNECTED_BIT);
        ret = esp_wifi_connect();
    }
    if (ret == ESP_OK) {
        EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_DISCONNECTED_BIT,
                                              pdTRUE, pdFALSE, pdMS_TO_TICKS(CUSTOM_HTTP_CONNECT_TIMEOUT_MS));
        if (!(bits & WIFI_CONNECTED_BIT)) ret = ESP_ERR_TIMEOUT;
    }

    network_update_state_t result = NETWORK_UPDATE_WIFI_FAILED;
    if (ret == ESP_OK) {
        ret = request->install ? firmware_update_install_version(request->version, set_network_update_progress) :
                                firmware_update_fetch_catalog(&s_update_catalog);
        if (ret != ESP_OK) {
            result = NETWORK_UPDATE_FAILED;
        } else {
            result = request->install ? NETWORK_UPDATE_RESTARTING : NETWORK_UPDATE_LIST_READY;
        }
    }
    if (wifi_running) {
        esp_wifi_disconnect();
        esp_wifi_stop();
    }
    free(request);
    if (ret != ESP_OK) ESP_LOGW(TAG, "network OTA failed: %s", esp_err_to_name(ret));
    atomic_store(&s_network_update_state, result);
    if (result == NETWORK_UPDATE_RESTARTING) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    vTaskDelete(NULL);
}

static void start_network_update(const char *version)
{
    if (network_update_busy()) return;
    const char *ssid = custom_mode_get_wifi_ssid();
    if (ssid[0] == '\0') {
        atomic_store(&s_network_update_state, NETWORK_UPDATE_NO_WIFI);
        return;
    }
    if (s_wifi_started || s_web_control_task != NULL || s_custom_http_task != NULL) {
        atomic_store(&s_network_update_state, NETWORK_UPDATE_WIFI_FAILED);
        return;
    }

    network_update_request_t *request = calloc(1, sizeof(*request));
    if (request == NULL) {
        atomic_store(&s_network_update_state, NETWORK_UPDATE_FAILED);
        return;
    }
    memcpy(request->wifi.sta.ssid, ssid, strlen(ssid));
    const char *password = custom_mode_get_wifi_password();
    memcpy(request->wifi.sta.password, password, strlen(password));
    request->install = version != NULL;
    if (version != NULL) snprintf(request->version, sizeof(request->version), "%s", version);
    set_network_update_progress(0);
    atomic_store(&s_network_update_state, request->install ? NETWORK_UPDATE_INSTALLING : NETWORK_UPDATE_FETCHING);
    if (xTaskCreate(network_update_task, "network_update", 8192, request, 5, NULL) != pdPASS) {
        free(request);
        atomic_store(&s_network_update_state, NETWORK_UPDATE_FAILED);
    }
}

void web_control_fetch_updates(void)
{
    start_network_update(NULL);
}

void web_control_install_update(uint8_t selection)
{
    if (web_control_update_state() == NETWORK_UPDATE_LIST_READY && selection < s_update_catalog.count &&
        (selection != 0 || s_update_catalog.current_downloadable)) {
        start_network_update(s_update_catalog.versions[selection]);
    }
}

static esp_err_t ota_status_handler(httpd_req_t *req)
{
    int state = atomic_load(&s_ota_state);
    return ota_reply(req, "200 OK", state == OTA_READY ? "ready" :
                     state == OTA_FAILED ? "failed" : state == OTA_BUSY ? "busy" : "idle");
}

// AP+STA OTA must not expose the portal or its saved Wi-Fi settings on the LAN.
static esp_err_t portal_accept_ap_only(httpd_handle_t hd, int sockfd)
{
    (void)hd;
    struct sockaddr_storage local = {0};
    socklen_t length = sizeof(local);
    esp_netif_ip_info_t ap_ip;
    if (getsockname(sockfd, (struct sockaddr *)&local, &length) != 0 ||
        esp_netif_get_ip_info(s_ap_netif, &ap_ip) != ESP_OK) return ESP_FAIL;
    if (local.ss_family == AF_INET) {
        const struct sockaddr_in *address = (const struct sockaddr_in *)&local;
        return address->sin_addr.s_addr == ap_ip.ip.addr ? ESP_OK : ESP_FAIL;
    }
#if CONFIG_LWIP_IPV6
    if (local.ss_family == AF_INET6) {
        const struct sockaddr_in6 *address = (const struct sockaddr_in6 *)&local;
        if (IN6_IS_ADDR_V4MAPPED(&address->sin6_addr) &&
            memcmp(&address->sin6_addr.s6_addr[12], &ap_ip.ip.addr, 4) == 0) return ESP_OK;
    }
#endif
    return ESP_FAIL;
}

static esp_err_t save_modes_post_handler(httpd_req_t *req)
{
    char *body = NULL;
    esp_err_t ret = receive_post_body(req, &body);
    if (ret != ESP_OK) return ret;

    uint8_t mask = 0;
    for (uint8_t i = 0; i < MODE_COUNT; i++) {
        char key[12];
        char value[8];
        snprintf(key, sizeof(key), "mode%u", i);
        if (find_param(body, key, value, sizeof(value)) && strcmp(value, "1") == 0) {
            mask |= 1U << i;
        }
    }
    free(body);

    if (mask == 0) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        return httpd_resp_sendstr(req, "请返回并至少勾选一个模式。");
    }
    ret = mode_manager_set_visible_modes(mask);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "save visible modes failed: %s", esp_err_to_name(ret));
        return httpd_resp_send_500(req);
    }
    return send_save_redirect(req, "modes");
}

static esp_err_t save_devices_post_handler(httpd_req_t *req)
{
    char *body = NULL;
    esp_err_t ret = receive_post_body(req, &body);
    if (ret != ESP_OK) return ret;
    char names[DEVICE_NAME_COUNT][DEVICE_NAME_BYTES + 1] = {{0}};
    for (uint8_t i = 0; i < DEVICE_NAME_COUNT; ++i) {
        char key[12], value[DEVICE_NAME_BYTES + 2];
        snprintf(key, sizeof(key), "device%u", i + 1);
        if (!find_param(body, key, value, sizeof(value)) || strlen(value) > DEVICE_NAME_BYTES) {
            free(body);
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Device names are missing or too long");
        }
        memcpy(names[i], value, strlen(value) + 1);
    }
    free(body);
    ret = device_names_save(names);
    if (ret == ESP_ERR_INVALID_ARG)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Use up to 16 characters per name without control characters");
    if (ret != ESP_OK) return httpd_resp_send_500(req);
    ESP_LOGI(TAG, "device names saved");
    return send_save_redirect(req, "wifi");
}

static esp_err_t save_wifi_post_handler(httpd_req_t *req)
{
    char *body = NULL;
    esp_err_t ret = receive_post_body(req, &body);
    if (ret != ESP_OK) {
        return ret;
    }

    char wifi_ssid[CUSTOM_WIFI_SSID_MAX_LEN + 1];
    char wifi_password[CUSTOM_WIFI_PASSWORD_MAX_LEN + 1];
    char wifi_clear[4];
    find_param(body, "wifi_ssid", wifi_ssid, sizeof(wifi_ssid));
    find_param(body, "wifi_pass", wifi_password, sizeof(wifi_password));
    bool clear_password = find_param(body, "wifi_clear", wifi_clear, sizeof(wifi_clear));
    if (wifi_password[0] == '\0' && !clear_password) {
        snprintf(wifi_password, sizeof(wifi_password), "%s", custom_mode_get_wifi_password());
    }
    ret = custom_mode_set_wifi(wifi_ssid, wifi_password);
    free(body);

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "save Wi-Fi configuration failed: %s", esp_err_to_name(ret));
        httpd_resp_send_500(req);
        return ret;
    }
    ESP_LOGI(TAG, "Wi-Fi configuration saved: ssid=%s", wifi_ssid);
    return send_save_redirect(req, "wifi");
}

static esp_err_t save_buttons_post_handler(httpd_req_t *req)
{
    char *body = NULL;
    esp_err_t ret = receive_post_body(req, &body);
    if (ret != ESP_OK) {
        return ret;
    }

    esp_err_t save_ret = ESP_OK;
    for (size_t i = 0; i < sizeof(WEB_KEYS) / sizeof(WEB_KEYS[0]); i++) {
        custom_button_config_t config = {0};
        char param_name[24];
        char value[16];

        snprintf(param_name, sizeof(param_name), "type_%s", WEB_KEY_IDS[i]);
        find_param(body, param_name, value, sizeof(value));
        config.type = strcmp(value, "http") == 0 ? CUSTOM_ACTION_HTTP : CUSTOM_ACTION_SHORTCUT;

        snprintf(param_name, sizeof(param_name), "method_%s", WEB_KEY_IDS[i]);
        find_param(body, param_name, value, sizeof(value));
        config.method = strcmp(value, "post") == 0 ? CUSTOM_HTTP_POST : CUSTOM_HTTP_GET;

        find_param(body, WEB_KEY_IDS[i], config.shortcut, sizeof(config.shortcut));
        snprintf(param_name, sizeof(param_name), "url_%s", WEB_KEY_IDS[i]);
        find_param(body, param_name, config.url, sizeof(config.url));
        snprintf(param_name, sizeof(param_name), "body_%s", WEB_KEY_IDS[i]);
        find_param(body, param_name, config.body, sizeof(config.body));

        if (save_ret == ESP_OK) {
            save_ret = custom_mode_set_button_config(WEB_KEYS[i], &config);
        }
    }
    free(body);

    if (save_ret != ESP_OK) {
        ESP_LOGE(TAG, "save custom configuration failed: %s", esp_err_to_name(save_ret));
        httpd_resp_send_500(req);
        return save_ret;
    }

    ESP_LOGI(TAG, "button configuration saved");
    return send_save_redirect(req, "buttons");
}

static esp_err_t redirect_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static void dns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    s_dns_sock = sock;

    struct timeval timeout = {
        .tv_sec = 0,
        .tv_usec = 100000,
    };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    esp_netif_ip_info_t ap_ip;
    if (esp_netif_get_ip_info(s_ap_netif, &ap_ip) != ESP_OK) goto finish;
    struct sockaddr_in server = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = ap_ip.ip.addr,
    };
    if (bind(sock, (struct sockaddr *)&server, sizeof(server)) != 0) goto finish;

    uint8_t packet[512];
    while (s_dns_running) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int len = recvfrom(sock, packet, sizeof(packet), 0, (struct sockaddr *)&from, &from_len);
        if (!s_dns_running) {
            break;
        }
        if (len < 12) {
            continue;
        }

        uint8_t response[512];
        memcpy(response, packet, len);
        response[2] = 0x81;
        response[3] = 0x80;
        response[7] = 0x01;
        int pos = len;
        if (pos + 16 <= (int)sizeof(response)) {
            response[pos++] = 0xC0; response[pos++] = 0x0C;
            response[pos++] = 0x00; response[pos++] = 0x01;
            response[pos++] = 0x00; response[pos++] = 0x01;
            response[pos++] = 0x00; response[pos++] = 0x00; response[pos++] = 0x00; response[pos++] = 0x3C;
            response[pos++] = 0x00; response[pos++] = 0x04;
            memcpy(&response[pos], &ap_ip.ip.addr, 4);
            pos += 4;
            sendto(sock, response, pos, 0, (struct sockaddr *)&from, from_len);
        }
    }

finish:
    closesocket(sock);
    s_dns_sock = -1;
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

static bool encode_http_url(char *dst, size_t dst_len, const char *src)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t used = 0;
    while (*src != '\0') {
        unsigned char c = (unsigned char)*src++;
        bool keep = isalnum(c) || strchr("-._~:/?#[]@!$&'()*+,;=%", c) != NULL;
        if (keep) {
            if (used + 1 >= dst_len) {
                return false;
            }
            dst[used++] = (char)c;
        } else {
            if (used + 3 >= dst_len) {
                return false;
            }
            dst[used++] = '%';
            dst[used++] = hex[c >> 4];
            dst[used++] = hex[c & 0x0F];
        }
    }
    dst[used] = '\0';
    return true;
}

static void custom_http_task(void *arg)
{
    (void)arg;
    custom_http_task_config_t config = s_custom_http_config;
    bool wifi_running = false;
    bool request_ok = false;
    int http_status = 0;
    char result_detail[64] = "";

    if (config.ssid[0] == '\0') {
        snprintf(result_detail, sizeof(result_detail), "未配置 WiFi");
        goto finish;
    }
    if (config.url[0] == '\0') {
        snprintf(result_detail, sizeof(result_detail), "未配置 URL");
        goto finish;
    }
    if (strncmp(config.url, "http://", 7) != 0 &&
        strncmp(config.url, "https://", 8) != 0) {
        snprintf(result_detail, sizeof(result_detail), "URL 格式错误");
        goto finish;
    }

    set_custom_http_status(CUSTOM_HTTP_STATE_STARTING_WIFI, 0, "初始化网络");
    vTaskDelay(pdMS_TO_TICKS(120));
    esp_err_t ret = ensure_wifi_ready();
    if (ret != ESP_OK) {
        snprintf(result_detail, sizeof(result_detail), "WiFi初始化失败");
        goto finish;
    }

    wifi_config_t wifi_config = {0};
    size_t ssid_len = strnlen(config.ssid, CUSTOM_WIFI_SSID_MAX_LEN);
    size_t password_len = strnlen(config.password, CUSTOM_WIFI_PASSWORD_MAX_LEN);
    memcpy(wifi_config.sta.ssid, config.ssid,
           ssid_len < sizeof(wifi_config.sta.ssid) ? ssid_len : sizeof(wifi_config.sta.ssid));
    memcpy(wifi_config.sta.password, config.password,
           password_len < sizeof(wifi_config.sta.password) ? password_len : sizeof(wifi_config.sta.password));
    wifi_config.sta.threshold.authmode = WIFI_AUTH_OPEN;
    wifi_config.sta.pmf_cfg.capable = true;
    wifi_config.sta.pmf_cfg.required = false;

    ret = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (ret == ESP_OK) ret = esp_wifi_set_mode(WIFI_MODE_STA);
    if (ret == ESP_OK) ret = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (ret == ESP_OK) ret = esp_wifi_start();
    if (ret != ESP_OK) {
        snprintf(result_detail, sizeof(result_detail), "WiFi启动失败");
        goto finish;
    }
    s_wifi_started = true;
    wifi_running = true;

    set_custom_http_status(CUSTOM_HTTP_STATE_CONNECTING_WIFI, 0, config.ssid);
    vTaskDelay(pdMS_TO_TICKS(120));
    bool connected = false;
    for (int attempt = 0; attempt < 3 && !connected; attempt++) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT | WIFI_DISCONNECTED_BIT);
        ret = esp_wifi_connect();
        if (ret != ESP_OK) {
            continue;
        }
        EventBits_t bits = xEventGroupWaitBits(
            s_wifi_events, WIFI_CONNECTED_BIT | WIFI_DISCONNECTED_BIT,
            pdTRUE, pdFALSE, pdMS_TO_TICKS(CUSTOM_HTTP_CONNECT_TIMEOUT_MS / 3));
        connected = (bits & WIFI_CONNECTED_BIT) != 0;
    }
    if (!connected) {
        snprintf(result_detail, sizeof(result_detail), "连接失败/超时");
        goto disconnect;
    }

    set_custom_http_status(CUSTOM_HTTP_STATE_SENDING, 0,
                           config.method == CUSTOM_HTTP_POST ? "正在发送 POST" : "正在发送 GET");
    vTaskDelay(pdMS_TO_TICKS(120));
    char encoded_url[CUSTOM_HTTP_ENCODED_URL_MAX_LEN];
    if (!encode_http_url(encoded_url, sizeof(encoded_url), config.url)) {
        snprintf(result_detail, sizeof(result_detail), "URL 太长");
        goto disconnect;
    }
    esp_http_client_config_t http_config = {
        .url = encoded_url,
        .timeout_ms = CUSTOM_HTTP_REQUEST_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&http_config);
    if (client == NULL) {
        snprintf(result_detail, sizeof(result_detail), "请求初始化失败");
        goto disconnect;
    }

    if (config.method == CUSTOM_HTTP_POST) {
        esp_http_client_set_method(client, HTTP_METHOD_POST);
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, config.body, (int)strlen(config.body));
    } else {
        esp_http_client_set_method(client, HTTP_METHOD_GET);
    }

    ret = esp_http_client_perform(client);
    if (ret == ESP_OK) {
        http_status = esp_http_client_get_status_code(client);
        request_ok = http_status >= 200 && http_status < 400;
        snprintf(result_detail, sizeof(result_detail), "HTTP %d", http_status);
    } else {
        snprintf(result_detail, sizeof(result_detail), "%s", esp_err_to_name(ret));
    }
    esp_http_client_cleanup(client);

disconnect:
    set_custom_http_status(CUSTOM_HTTP_STATE_DISCONNECTING, http_status, "关闭 WiFi");
    vTaskDelay(pdMS_TO_TICKS(120));
    if (wifi_running) {
        esp_wifi_disconnect();
        esp_wifi_stop();
        s_wifi_started = false;
        wifi_running = false;
    }

finish:
    if (wifi_running) {
        esp_wifi_disconnect();
        esp_wifi_stop();
        s_wifi_started = false;
    }
    set_custom_http_status(request_ok ? CUSTOM_HTTP_STATE_SUCCESS : CUSTOM_HTTP_STATE_FAILED,
                           http_status, result_detail[0] != '\0' ? result_detail : "请求失败");
    vTaskDelay(pdMS_TO_TICKS(CUSTOM_HTTP_RESULT_DISPLAY_MS));
    set_custom_http_status(CUSTOM_HTTP_STATE_IDLE, http_status, "");
    s_custom_http_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t web_control_start_custom_http(button_key_t key)
{
    if (s_custom_http_task != NULL || s_wifi_started || network_update_busy()) {
        return ESP_ERR_INVALID_STATE;
    }

    custom_button_config_t button_config;
    if (!custom_mode_get_button_config(key, &button_config) ||
        button_config.type != CUSTOM_ACTION_HTTP) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(&s_custom_http_config, 0, sizeof(s_custom_http_config));
    snprintf(s_custom_http_config.ssid, sizeof(s_custom_http_config.ssid), "%s",
             custom_mode_get_wifi_ssid());
    snprintf(s_custom_http_config.password, sizeof(s_custom_http_config.password), "%s",
             custom_mode_get_wifi_password());
    s_custom_http_config.method = button_config.method;
    snprintf(s_custom_http_config.url, sizeof(s_custom_http_config.url), "%s", button_config.url);
    snprintf(s_custom_http_config.body, sizeof(s_custom_http_config.body), "%s", button_config.body);

    set_custom_http_status(CUSTOM_HTTP_STATE_STARTING_WIFI, 0, "准备执行");
    BaseType_t task_ret = xTaskCreate(custom_http_task, "custom_http", CUSTOM_HTTP_TASK_STACK,
                                      NULL, 5, &s_custom_http_task);
    if (task_ret != pdPASS) {
        s_custom_http_task = NULL;
        set_custom_http_status(CUSTOM_HTTP_STATE_IDLE, 0, "");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}


extern const char portal_css_start[] asm("_binary_portal_css_start");
extern const char portal_css_end[] asm("_binary_portal_css_end");

static esp_err_t portal_css_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/css; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, portal_css_start, portal_css_end - portal_css_start - 1);
}

extern const char head_tracking_html_start[] asm("_binary_head_tracking_html_start");
extern const char head_tracking_html_end[] asm("_binary_head_tracking_html_end");

static atomic_uint s_head_web_actions;
static atomic_uint s_head_web_last_tick;

static unsigned head_web_tick(void)
{
    // Zero marks a stopped session.
    return (unsigned)xTaskGetTickCount() | 1u;
}

static bool head_web_test_recent(unsigned last_tick, unsigned now)
{
    return last_tick != 0 && now - last_tick < pdMS_TO_TICKS(3000);
}

bool web_control_head_test_requested(void)
{
    unsigned last_tick = atomic_load(&s_head_web_last_tick);
    if (head_web_test_recent(last_tick, head_web_tick())) return true;
    if (last_tick != 0) {
        atomic_compare_exchange_strong(&s_head_web_last_tick, &last_tick, 0);
    }
    return false;
}

unsigned web_control_take_head_actions(void)
{
    return atomic_exchange(&s_head_web_actions, 0);
}

static esp_err_t head_page_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, head_tracking_html_start,
                           head_tracking_html_end - head_tracking_html_start - 1);
}

static esp_err_t head_state_handler(httpd_req_t *req)
{
    unsigned last_tick = atomic_load(&s_head_web_last_tick);
    unsigned now = head_web_tick();
    if (head_web_test_recent(last_tick, now)) {
        // A poll in flight must not revive a stopped test.
        atomic_compare_exchange_strong(&s_head_web_last_tick, &last_tick, now);
    }

    head_tracking_config_t config = head_tracking_get_config();
    head_tracking_view_t view = head_tracking_view();
    const uint8_t *v = config.values;
    const uint8_t *yaw = config.yaw_curve;
    const uint8_t *pitch = config.pitch_curve;
    char body[384];
    snprintf(body, sizeof(body),
             "{\"values\":[%u,%u,%u,%u,%u,%u],\"yawCurve\":[%u,%u,%u],\"pitchCurve\":[%u,%u,%u],"
             "\"yaw\":%.2f,\"pitch\":%.2f,\"rx\":%u,\"ry\":%u,\"full\":%u,\"connected\":%u,"
             "\"active\":%u,\"ready\":%u,\"paused\":%u}",
             v[0], v[1], v[2], v[3], v[4], v[5], yaw[0], yaw[1], yaw[2], pitch[0], pitch[1], pitch[2],
             view.yaw, view.pitch, view.rx, view.ry, ble_hid_is_full_mode(), ble_hid_is_connected(),
             view.active, view.ready, view.paused);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

static bool read_head_values(const cJSON *array, uint8_t *out, size_t count)
{
    if (!cJSON_IsArray(array) || cJSON_GetArraySize(array) != (int)count) return false;
    for (size_t i = 0; i < count; ++i) {
        const cJSON *item = cJSON_GetArrayItem(array, (int)i);
        if (!cJSON_IsNumber(item) || item->valueint < 0 || item->valueint > UINT8_MAX ||
            item->valuedouble != item->valueint) return false;
        out[i] = (uint8_t)item->valueint;
    }
    return true;
}

static esp_err_t head_control_handler(httpd_req_t *req)
{
    char content_type[32];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", content_type, sizeof(content_type)) != ESP_OK ||
        strcmp(content_type, "application/json") != 0 || req->content_len == 0 || req->content_len > 512) {
        return ota_reply(req, "400 Bad Request", "请求格式错误");
    }

    char *body;
    esp_err_t ret = receive_post_body(req, &body);
    if (ret != ESP_OK) return ret;
    cJSON *root = cJSON_ParseWithLengthOpts(body, req->content_len + 1, NULL, true);
    free(body);

    const char *op = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "op"));
    ret = ESP_ERR_INVALID_ARG;
    if (op != NULL && strcmp(op, "enter") == 0) {
        atomic_store(&s_head_web_last_tick, head_web_tick());
        ret = ESP_OK;
    } else if (op != NULL && strcmp(op, "leave") == 0) {
        atomic_store(&s_head_web_last_tick, 0);
        atomic_store(&s_head_web_actions, 0);
        ret = ESP_OK;
    } else if (op != NULL && strcmp(op, "recenter") == 0) {
        atomic_fetch_or(&s_head_web_actions, WEB_HEAD_RECENTER);
        ret = ESP_OK;
    } else if (op != NULL && (strcmp(op, "preview") == 0 || strcmp(op, "save") == 0)) {
        head_tracking_config_t config;
        if (read_head_values(cJSON_GetObjectItemCaseSensitive(root, "values"), config.values, HEAD_SETTING_COUNT) &&
            read_head_values(cJSON_GetObjectItemCaseSensitive(root, "yawCurve"), config.yaw_curve, HEAD_CURVE_POINTS) &&
            read_head_values(cJSON_GetObjectItemCaseSensitive(root, "pitchCurve"), config.pitch_curve, HEAD_CURVE_POINTS)) {
            ret = head_tracking_set_config(&config, strcmp(op, "save") == 0);
        }
    }
    cJSON_Delete(root);

    if (ret == ESP_ERR_INVALID_ARG) return ota_reply(req, "400 Bad Request", "参数超出范围或曲线不单调");
    if (ret != ESP_OK) return ota_reply(req, "500 Internal Server Error", "无法保存到设备");
    return httpd_resp_send(req, NULL, 0);
}


static esp_err_t web_control_start_sync(void)
{
    if (s_wifi_started) {
        return ESP_OK;
    }
    if (s_custom_http_task != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_RETURN_ON_ERROR(ensure_wifi_ready(), TAG, "prepare wifi failed");
    esp_err_t scan_ret = refresh_wifi_scan_cache();
    if (scan_ret != ESP_OK) {
        ESP_LOGW(TAG, "pre-AP Wi-Fi scan failed: %s", esp_err_to_name(scan_ret));
    }

    wifi_config_t wifi_config = {0};
    snprintf((char *)wifi_config.ap.ssid, sizeof(wifi_config.ap.ssid), "%s", WEB_AP_SSID);
    wifi_config.ap.ssid_len = strlen(WEB_AP_SSID);
    wifi_config.ap.channel = WEB_AP_CHANNEL;
    wifi_config.ap.max_connection = 2;
    wifi_config.ap.authmode = WIFI_AUTH_OPEN;

    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "set wifi storage failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "set apsta mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &wifi_config), TAG, "ap config failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "wifi start failed");
    s_wifi_started = true;

    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    http_cfg.uri_match_fn = httpd_uri_match_wildcard;
    http_cfg.stack_size = 8192;
    http_cfg.max_uri_handlers = 16;
    http_cfg.open_fn = portal_accept_ap_only;
    ESP_RETURN_ON_ERROR(httpd_start(&s_httpd, &http_cfg), TAG, "http start failed");

    httpd_uri_t root = {.uri = "/", .method = HTTP_GET, .handler = root_get_handler};
    httpd_uri_t scan = {.uri = "/scan", .method = HTTP_GET, .handler = scan_get_handler};
    httpd_uri_t save_wifi = {
        .uri = "/save_wifi", .method = HTTP_POST, .handler = save_wifi_post_handler
    };
    httpd_uri_t save_buttons = {
        .uri = "/save_buttons", .method = HTTP_POST, .handler = save_buttons_post_handler
    };
    httpd_uri_t all = {.uri = "/*", .method = HTTP_GET, .handler = redirect_handler};
    httpd_uri_t save_devices = {.uri = "/save_devices", .method = HTTP_POST, .handler = save_devices_post_handler};
    httpd_register_uri_handler(s_httpd, &save_devices);
    httpd_register_uri_handler(s_httpd, &root);
    httpd_register_uri_handler(s_httpd, &scan);
    httpd_register_uri_handler(s_httpd, &save_wifi);
    httpd_register_uri_handler(s_httpd, &save_buttons);
    httpd_uri_t save_modes = {.uri = "/save_modes", .method = HTTP_POST, .handler = save_modes_post_handler};
    httpd_register_uri_handler(s_httpd, &save_modes);
    const httpd_uri_t ota_handlers[] = {
        {.uri = "/ota/upload", .method = HTTP_POST, .handler = ota_upload_handler},
        {.uri = "/ota/server", .method = HTTP_POST, .handler = ota_server_handler},
        {.uri = "/ota/status", .method = HTTP_GET, .handler = ota_status_handler},
    };
    for (size_t i = 0; i < sizeof(ota_handlers) / sizeof(ota_handlers[0]); i++) {
        httpd_register_uri_handler(s_httpd, &ota_handlers[i]);
    }
    const httpd_uri_t head_handlers[] = {
        {.uri = "/portal.css", .method = HTTP_GET, .handler = portal_css_handler},
        {.uri = "/head", .method = HTTP_GET, .handler = head_page_handler},
        {.uri = "/head/state", .method = HTTP_GET, .handler = head_state_handler},
        {.uri = "/head/control", .method = HTTP_POST, .handler = head_control_handler},
    };
    for (size_t i = 0; i < sizeof(head_handlers) / sizeof(head_handlers[0]); ++i) {
        httpd_register_uri_handler(s_httpd, &head_handlers[i]);
    }
    httpd_register_uri_handler(s_httpd, &all);

    s_dns_running = true;
    xTaskCreate(dns_task, "dns_captive", 4096, NULL, 5, &s_dns_task);

    ESP_LOGI(TAG, "web control started: ssid=%s url=http://192.168.4.1", WEB_AP_SSID);
    return ESP_OK;
}

static esp_err_t web_control_stop_sync(void)
{
    if (s_httpd != NULL) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    atomic_store(&s_head_web_last_tick, 0);
    atomic_store(&s_head_web_actions, 0);

    // Stop servicing new requests, then allow an accepted download to finish.
    while (atomic_load(&s_ota_state) == OTA_BUSY || atomic_load(&s_ota_state) == OTA_READY) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    s_dns_running = false;
    if (s_dns_sock >= 0) {
        shutdown(s_dns_sock, 0);
    }
    vTaskDelay(pdMS_TO_TICKS(100));

    if (s_wifi_started) {
        esp_wifi_stop();
        s_wifi_started = false;
    }

    ESP_LOGI(TAG, "web control stopped");
    return ESP_OK;
}

static void web_control_task(void *arg)
{
    (void)arg;
    if (s_web_control_requested) {
        esp_err_t ret = web_control_start_sync();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "web control start failed: %s", esp_err_to_name(ret));
            s_web_control_requested = false;
        }
        if (!s_web_control_requested && s_wifi_started) {
            web_control_stop_sync();
        }
    } else if (s_wifi_started) {
        web_control_stop_sync();
    }
    s_web_control_task = NULL;
    vTaskDelete(NULL);
}

static esp_err_t schedule_web_control_task(void)
{
    if (s_web_control_task != NULL) {
        return ESP_OK;
    }
    BaseType_t task_ret = xTaskCreate(web_control_task, "web_control",
                                      WEB_CONTROL_TASK_STACK, NULL, 5,
                                      &s_web_control_task);
    if (task_ret != pdPASS) {
        s_web_control_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t web_control_start(void)
{
    if (network_update_busy()) return ESP_OK;
    if (s_custom_http_task != NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    s_web_control_requested = true;
    return schedule_web_control_task();
}

esp_err_t web_control_stop(void)
{
    s_web_control_requested = false;
    return schedule_web_control_task();
}

bool web_control_is_running(void)
{
    return s_wifi_started;
}
