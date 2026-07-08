#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t cloud_vision_init(void);
esp_err_t cloud_vision_notify_network_stack_ready(void);
esp_err_t cloud_vision_update_frame_rgb565(const uint16_t *pixels, uint32_t width, uint32_t height, size_t len);
esp_err_t cloud_vision_ask_current_frame_async(const char *question);

#ifdef __cplusplus
}
#endif
