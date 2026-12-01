#pragma once

#include <stddef.h>
#include "esp_err.h"

typedef int (*firmware_update_reader_t)(void *context, void *buffer, size_t capacity);

size_t firmware_update_capacity(void);
esp_err_t firmware_update_upload(size_t size, firmware_update_reader_t read, void *context);
esp_err_t firmware_update_download(const char *https_url);
void firmware_update_confirm_boot(void);
