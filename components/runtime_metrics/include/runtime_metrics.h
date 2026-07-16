/*
 * SPDX-FileCopyrightText: 2026
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RUNTIME_METRIC_CAMERA_DQBUF_WAIT_US,
    RUNTIME_METRIC_CAMERA_COPY_US,
    RUNTIME_METRIC_CAMERA_FRAME_AGE_US,
    RUNTIME_METRIC_CAMERA_FRAME_COUNT,
    RUNTIME_METRIC_INFERENCE_US,
    RUNTIME_METRIC_FRAME_OVERWRITTEN_COUNT,
    RUNTIME_METRIC_TINYF_FRAME_TO_SEMANTIC_US,
    RUNTIME_METRIC_SEMANTIC_TO_AUDIO_US,
    RUNTIME_METRIC_DISTANCE_TO_AUDIO_US,
    RUNTIME_METRIC_MIC_READ_US,
    RUNTIME_METRIC_MIC_LEFT_PEAK,
    RUNTIME_METRIC_MIC_RIGHT_PEAK,
    RUNTIME_METRIC_COUNT,
} runtime_metric_id_t;

typedef struct {
    size_t internal_free;
    size_t internal_minimum_free;
    size_t internal_largest_block;
    size_t psram_free;
    size_t psram_minimum_free;
    size_t psram_largest_block;
    int64_t timestamp_us;
} runtime_memory_snapshot_t;

typedef struct {
    uint64_t samples;
    uint64_t total;
    uint32_t minimum;
    uint32_t percentile_95;
    uint32_t maximum;
    uint32_t last;
    uint64_t at_or_below_100000;
    uint64_t at_or_below_200000;
    uint64_t at_or_below_250000;
} runtime_metric_snapshot_t;

esp_err_t runtime_metrics_start(void);
void runtime_metrics_stop(void);
void runtime_metrics_get_memory(runtime_memory_snapshot_t *snapshot);
void runtime_metrics_log_memory(const char *reason);
void runtime_metrics_record(runtime_metric_id_t id, uint32_t value);
esp_err_t runtime_metrics_get(runtime_metric_id_t id, runtime_metric_snapshot_t *snapshot);
esp_err_t runtime_metrics_register_task(const char *name, TaskHandle_t task);
esp_err_t runtime_metrics_unregister_task(TaskHandle_t task);
int64_t runtime_metrics_now_us(void);

#ifdef __cplusplus
}
#endif
