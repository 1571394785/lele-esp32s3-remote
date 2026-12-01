#include "firmware_update.h"

#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"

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

esp_err_t firmware_update_upload(size_t size, firmware_update_reader_t read, void *context)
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

static int read_download(void *context, void *buffer, size_t capacity)
{
    return esp_http_client_read(context, buffer, (int)capacity);
}

esp_err_t firmware_update_download(const char *https_url)
{
    size_t capacity = firmware_update_capacity();
    if (capacity == 0) return ESP_ERR_NOT_SUPPORTED;
    if (strncmp(https_url, "https://", 8) != 0) return ESP_ERR_INVALID_ARG;
    const esp_http_client_config_t config = {
        .url = https_url,
        .crt_bundle_attach = esp_crt_bundle_attach,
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
            ret = firmware_update_upload((size_t)length, read_download, client);
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    return ret;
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
