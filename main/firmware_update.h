#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define FIRMWARE_VERSION_LIMIT 32
#define FIRMWARE_VERSION_LENGTH 100
#define FIRMWARE_LABEL_LENGTH 160

typedef struct {
    uint8_t count;
    bool current_downloadable;
    char versions[FIRMWARE_VERSION_LIMIT][FIRMWARE_VERSION_LENGTH + 1];
    char labels[FIRMWARE_VERSION_LIMIT][FIRMWARE_LABEL_LENGTH + 1];
} firmware_catalog_t;

typedef int (*firmware_update_reader_t)(void *context, void *buffer, size_t capacity);

typedef void (*firmware_update_progress_t)(uint8_t percent);

const char *firmware_update_current_version(void);
size_t firmware_update_capacity(void);
esp_err_t firmware_update_upload(size_t size, firmware_update_reader_t read, void *context);
esp_err_t firmware_update_download(const char *url, firmware_update_progress_t progress);
esp_err_t firmware_update_fetch_catalog(firmware_catalog_t *catalog);
esp_err_t firmware_update_install_version(const char *version, firmware_update_progress_t progress);
void firmware_update_confirm_boot(void);
