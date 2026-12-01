#include "firmware_update.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"

#define UPDATE_ENDPOINT "http://39.104.86.15/remote-ota/index.py"
#define CATALOG_MAX_BYTES (32 * 1024)

#define OTA_BUFFER_SIZE 4096
#define OTA_TRANSFER_TIMEOUT_US (180LL * 1000000)

static const char *TAG = "firmware_update";

static bool matches_project(const esp_app_desc_t *image)
{
    return strncmp(image->project_name, esp_app_get_description()->project_name,
                   sizeof(image->project_name)) == 0;
}

size_t firmware_update_capacity(void)
{
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    return slot == NULL ? 0 : slot->size;
}

static esp_err_t write_update(size_t size, firmware_update_reader_t read, void *context,
                              firmware_update_progress_t progress)
{
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    if (slot == NULL) return ESP_ERR_NOT_SUPPORTED;
    if (size == 0 || size > slot->size) return ESP_ERR_INVALID_SIZE;

    void *buffer = malloc(OTA_BUFFER_SIZE);
    if (buffer == NULL) return ESP_ERR_NO_MEM;

    esp_ota_handle_t handle;
    esp_err_t ret = esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (ret != ESP_OK) {
        free(buffer);
        return ret;
    }

    size_t total = size;
    int64_t deadline = esp_timer_get_time() + OTA_TRANSFER_TIMEOUT_US;
    while (size != 0) {
        size_t capacity = size < OTA_BUFFER_SIZE ? size : OTA_BUFFER_SIZE;
        int length = read(context, buffer, capacity);
        if (length <= 0 || (size_t)length > capacity || esp_timer_get_time() > deadline) {
            ret = ESP_ERR_TIMEOUT;
            break;
        }
        ret = esp_ota_write(handle, buffer, length);
        if (ret != ESP_OK) break;
        size -= length;
        if (progress != NULL) progress((uint8_t)((total - size) * 100 / total));
    }
    free(buffer);

    if (ret != ESP_OK) {
        esp_ota_abort(handle);
        return ret;
    }
    ret = esp_ota_end(handle);
    if (ret != ESP_OK) return ret;

    esp_app_desc_t image;
    ret = esp_ota_get_partition_description(slot, &image);
    if (ret != ESP_OK) return ret;
    if (!matches_project(&image)) return ESP_ERR_OTA_VALIDATE_FAILED;
    return esp_ota_set_boot_partition(slot);
}

esp_err_t firmware_update_upload(size_t size, firmware_update_reader_t read, void *context)
{
    return write_update(size, read, context, NULL);
}

static int read_download(void *context, void *buffer, size_t capacity)
{
    return esp_http_client_read(context, buffer, (int)capacity);
}

esp_err_t firmware_update_download(const char *url, firmware_update_progress_t progress)
{
    size_t capacity = firmware_update_capacity();
    if (capacity == 0) return ESP_ERR_NOT_SUPPORTED;
    bool tls = strncmp(url, "https://", 8) == 0;
    if (!tls && strncmp(url, "http://", 7) != 0) return ESP_ERR_INVALID_ARG;
    const esp_http_client_config_t config = {
        .url = url,
        .crt_bundle_attach = tls ? esp_crt_bundle_attach : NULL,
        .disable_auto_redirect = true,
        .timeout_ms = 10000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) return ESP_ERR_NO_MEM;
    esp_err_t ret = esp_http_client_open(client, 0);
    if (ret == ESP_OK) {
        int64_t length = esp_http_client_fetch_headers(client);
        if (esp_http_client_get_status_code(client) != 200 ||
            esp_http_client_is_chunked_response(client) || length <= 0 || (uint64_t)length > capacity) {
            ret = ESP_ERR_INVALID_RESPONSE;
        } else {
            ret = write_update((size_t)length, read_download, client, progress);
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    return ret;
}

static bool valid_version(const char *version)
{
    if (version == NULL) return false;
    const char *alnum = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    size_t length = strlen(version);
    return length > 0 && length <= FIRMWARE_VERSION_LENGTH &&
           strchr(alnum, version[0]) != NULL &&
           strspn(version, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == length;
}

static esp_err_t parse_catalog(firmware_catalog_t *catalog, const char *data, size_t size)
{
    cJSON *root = cJSON_ParseWithLength(data, size);
    cJSON *versions = cJSON_GetObjectItemCaseSensitive(root, "versions");
    if (!cJSON_IsArray(versions)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    catalog->count = 0;
    const char *running_version = esp_app_get_description()->version;
    cJSON *entry;
    cJSON_ArrayForEach(entry, versions) {
        const char *version = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(entry, "version"));
        if (!valid_version(version) || strcmp(version, running_version) == 0 ||
            cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(entry, "prerelease"))) continue;
        snprintf(catalog->versions[catalog->count], sizeof(catalog->versions[0]), "%s", version);
        if (++catalog->count == FIRMWARE_VERSION_LIMIT) break;
    }
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t firmware_update_fetch_catalog(firmware_catalog_t *catalog)
{
    const esp_http_client_config_t config = {
        .url = UPDATE_ENDPOINT "?action=list",
        .disable_auto_redirect = true,
        .timeout_ms = 10000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) return ESP_ERR_NO_MEM;
    esp_err_t ret = esp_http_client_open(client, 0);
    if (ret == ESP_OK) {
        int64_t size = esp_http_client_fetch_headers(client);
        if (esp_http_client_get_status_code(client) != 200 || size <= 0 || size > CATALOG_MAX_BYTES) {
            ret = ESP_ERR_INVALID_RESPONSE;
        } else {
            char *body = malloc((size_t)size + 1);
            if (body == NULL) {
                ret = ESP_ERR_NO_MEM;
            } else {
                int received = esp_http_client_read_response(client, body, (int)size);
                if (received == size) {
                    body[received] = '\0';
                    ret = parse_catalog(catalog, body, received + 1);
                } else {
                    ret = ESP_ERR_INVALID_RESPONSE;
                }
                free(body);
            }
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    return ret;
}

esp_err_t firmware_update_install_version(const char *version, firmware_update_progress_t progress)
{
    if (!valid_version(version)) return ESP_ERR_INVALID_ARG;
    char url[sizeof(UPDATE_ENDPOINT "?action=download&version=") + FIRMWARE_VERSION_LENGTH];
    snprintf(url, sizeof(url), UPDATE_ENDPOINT "?action=download&version=%s", version);
    return firmware_update_download(url, progress);
}

void firmware_update_confirm_boot(void)
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_err_t ret = esp_ota_mark_app_valid_cancel_rollback();
        if (ret != ESP_OK) ESP_LOGE(TAG, "could not confirm OTA boot: %s", esp_err_to_name(ret));
    }
}
