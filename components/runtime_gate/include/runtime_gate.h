#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RUNTIME_GATE_CLOUD_PRIORITY_BACKGROUND = 0,
    RUNTIME_GATE_CLOUD_PRIORITY_NORMAL,
    RUNTIME_GATE_CLOUD_PRIORITY_USER,
    RUNTIME_GATE_CLOUD_PRIORITY_COUNT,
} runtime_gate_cloud_priority_t;

/* Return true to abort a pending cloud-slot admission. The callback runs in
 * the calling task and must not block or enter the cloud HTTP gate. */
typedef bool (*runtime_gate_cancel_check_t)(void *user_ctx);

void runtime_gate_prepare_yolo_warmup(void);
void runtime_gate_set_yolo_warmup_active(bool active);
void runtime_gate_set_yolo_warmup_done(void);
void runtime_gate_wait_cloud_allowed(void);
void runtime_gate_wait_yolo_warmup_done(void);
esp_err_t runtime_gate_wait_cloud_allowed_timeout(uint32_t timeout_ms);
esp_err_t runtime_gate_wait_yolo_warmup_done_timeout(uint32_t timeout_ms);
esp_err_t runtime_gate_enter_cloud_http(const char *owner);
esp_err_t runtime_gate_enter_cloud_http_timeout(const char *owner, uint32_t timeout_ms);
esp_err_t runtime_gate_enter_cloud_http_priority(const char *owner,
                                                 runtime_gate_cloud_priority_t priority,
                                                 uint32_t timeout_ms);
esp_err_t runtime_gate_enter_cloud_http_priority_memory(const char *owner,
                                                        runtime_gate_cloud_priority_t priority,
                                                        uint32_t timeout_ms,
                                                        size_t psram_peak_bytes,
                                                        size_t psram_largest_allocation_bytes);
esp_err_t runtime_gate_enter_cloud_http_priority_memory_cancellable(
    const char *owner,
    runtime_gate_cloud_priority_t priority,
    uint32_t timeout_ms,
    size_t psram_peak_bytes,
    size_t psram_largest_allocation_bytes,
    runtime_gate_cancel_check_t cancel_check,
    void *cancel_ctx);
void runtime_gate_leave_cloud_http(const char *owner);

#ifdef __cplusplus
}
#endif
