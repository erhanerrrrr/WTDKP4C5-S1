#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t yolo_vehicle_debug_init(void);
esp_err_t yolo_vehicle_debug_start_rgb565(uint16_t width, uint16_t height);
bool yolo_vehicle_debug_submit_rgb565_frame(const void *frame,
                                            size_t bytesused,
                                            uint16_t width,
                                            uint16_t height,
                                            uint32_t frame_id,
                                            int64_t frame_timestamp_us);

#ifdef __cplusplus
}
#endif
