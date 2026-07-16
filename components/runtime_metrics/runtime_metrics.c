/*
 * SPDX-FileCopyrightText: 2026
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "runtime_metrics.h"

#include <stdbool.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

#define TASK_NAME_BYTES 20
#define METRIC_HISTOGRAM_BINS 33

typedef struct {
    char name[TASK_NAME_BYTES];
    TaskHandle_t handle;
} registered_task_t;

static const char *TAG = "runtime_metrics";
static const char *const s_metric_names[RUNTIME_METRIC_COUNT] = {
    [RUNTIME_METRIC_CAMERA_DQBUF_WAIT_US] = "camera_dqbuf_wait_us",
    [RUNTIME_METRIC_CAMERA_COPY_US] = "camera_copy_us",
    [RUNTIME_METRIC_CAMERA_FRAME_AGE_US] = "camera_frame_age_us",
    [RUNTIME_METRIC_CAMERA_FRAME_COUNT] = "camera_frame_count",
    [RUNTIME_METRIC_INFERENCE_US] = "inference_us",
    [RUNTIME_METRIC_FRAME_OVERWRITTEN_COUNT] = "frame_overwritten_count",
    [RUNTIME_METRIC_TINYF_FRAME_TO_SEMANTIC_US] = "tinyf_to_semantic_us",
    [RUNTIME_METRIC_SEMANTIC_TO_AUDIO_US] = "semantic_to_audio_us",
    [RUNTIME_METRIC_DISTANCE_TO_AUDIO_US] = "distance_to_audio_us",
    [RUNTIME_METRIC_MIC_READ_US] = "mic_read_us",
    [RUNTIME_METRIC_MIC_LEFT_PEAK] = "mic_left_peak",
    [RUNTIME_METRIC_MIC_RIGHT_PEAK] = "mic_right_peak",
};

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static runtime_metric_snapshot_t s_metrics[RUNTIME_METRIC_COUNT];
static uint32_t s_metric_histograms[RUNTIME_METRIC_COUNT][METRIC_HISTOGRAM_BINS];
static registered_task_t s_tasks[CONFIG_RUNTIME_METRICS_MAX_REGISTERED_TASKS];
static size_t s_task_count;
static SemaphoreHandle_t s_task_mutex;
static TaskHandle_t s_reporter_task;

/* Bin 0 is zero; bins 1..32 are logarithmic upper bounds 1, 3, 7, ... UINT32_MAX. */
static unsigned metric_histogram_bin(uint32_t value)
{
    if (value == 0) {
        return 0;
    }
    return 32U - (unsigned)__builtin_clz(value);
}

static uint32_t metric_histogram_upper_bound(unsigned bin)
{
    if (bin == 0) {
        return 0;
    }
    if (bin >= 32) {
        return UINT32_MAX;
    }
    return (1U << bin) - 1U;
}

static uint32_t metric_percentile_95_locked(runtime_metric_id_t id)
{
    uint64_t histogram_samples = 0;
    for (unsigned bin = 0; bin < METRIC_HISTOGRAM_BINS; ++bin) {
        histogram_samples += s_metric_histograms[id][bin];
    }
    if (histogram_samples == 0) {
        return 0;
    }

    const uint64_t target = histogram_samples - histogram_samples / 20U;
    uint64_t cumulative = 0;
    for (unsigned bin = 0; bin < METRIC_HISTOGRAM_BINS; ++bin) {
        cumulative += s_metric_histograms[id][bin];
        if (cumulative >= target) {
            return metric_histogram_upper_bound(bin);
        }
    }
    return UINT32_MAX;
}

static SemaphoreHandle_t ensure_task_mutex(void)
{
    portENTER_CRITICAL(&s_lock);
    SemaphoreHandle_t existing = s_task_mutex;
    portEXIT_CRITICAL(&s_lock);
    if (existing != NULL) {
        return existing;
    }

    SemaphoreHandle_t created = xSemaphoreCreateMutex();
    if (created == NULL) {
        return NULL;
    }

    portENTER_CRITICAL(&s_lock);
    if (s_task_mutex == NULL) {
        s_task_mutex = created;
        created = NULL;
    }
    SemaphoreHandle_t result = s_task_mutex;
    portEXIT_CRITICAL(&s_lock);

    if (created != NULL) {
        vSemaphoreDelete(created);
    }
    return result;
}

int64_t runtime_metrics_now_us(void)
{
    return esp_timer_get_time();
}

void runtime_metrics_get_memory(runtime_memory_snapshot_t *snapshot)
{
    if (snapshot == NULL) {
        return;
    }
    snapshot->timestamp_us = runtime_metrics_now_us();
    snapshot->internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    snapshot->internal_minimum_free = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    snapshot->internal_largest_block = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    snapshot->psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    snapshot->psram_minimum_free = heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    snapshot->psram_largest_block = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void runtime_metrics_log_memory(const char *reason)
{
    runtime_memory_snapshot_t snapshot;
    runtime_metrics_get_memory(&snapshot);
    ESP_LOGI(TAG,
             "METRIC memory reason=%s ts_us=%lld internal_free=%u internal_min=%u internal_largest=%u "
             "psram_free=%u psram_min=%u psram_largest=%u",
             reason != NULL ? reason : "snapshot", (long long)snapshot.timestamp_us, (unsigned)snapshot.internal_free,
             (unsigned)snapshot.internal_minimum_free, (unsigned)snapshot.internal_largest_block,
             (unsigned)snapshot.psram_free, (unsigned)snapshot.psram_minimum_free,
             (unsigned)snapshot.psram_largest_block);
}

void runtime_metrics_record(runtime_metric_id_t id, uint32_t value)
{
    if ((unsigned)id >= RUNTIME_METRIC_COUNT) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    runtime_metric_snapshot_t *metric = &s_metrics[id];
    if (metric->samples == 0 || value < metric->minimum) {
        metric->minimum = value;
    }
    if (value > metric->maximum) {
        metric->maximum = value;
    }
    metric->last = value;
    metric->total += value;
    ++metric->samples;
    if (value <= 100000U) {
        ++metric->at_or_below_100000;
    }
    if (value <= 200000U) {
        ++metric->at_or_below_200000;
    }
    if (value <= 250000U) {
        ++metric->at_or_below_250000;
    }
    uint32_t *bin_count = &s_metric_histograms[id][metric_histogram_bin(value)];
    if (*bin_count != UINT32_MAX) {
        ++(*bin_count);
    }
    portEXIT_CRITICAL(&s_lock);
}

esp_err_t runtime_metrics_get(runtime_metric_id_t id, runtime_metric_snapshot_t *snapshot)
{
    if ((unsigned)id >= RUNTIME_METRIC_COUNT || snapshot == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_lock);
    *snapshot = s_metrics[id];
    snapshot->percentile_95 = metric_percentile_95_locked(id);
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

esp_err_t runtime_metrics_register_task(const char *name, TaskHandle_t task)
{
    if (name == NULL || name[0] == '\0' || task == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    SemaphoreHandle_t mutex = ensure_task_mutex();
    if (mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(mutex, portMAX_DELAY) != pdTRUE) {
        return ESP_FAIL;
    }
    for (size_t i = 0; i < s_task_count; ++i) {
        if (s_tasks[i].handle == task) {
            xSemaphoreGive(mutex);
            return ESP_OK;
        }
    }
    if (s_task_count >= CONFIG_RUNTIME_METRICS_MAX_REGISTERED_TASKS) {
        xSemaphoreGive(mutex);
        return ESP_ERR_NO_MEM;
    }
    registered_task_t *entry = &s_tasks[s_task_count++];
    strlcpy(entry->name, name, sizeof(entry->name));
    entry->handle = task;
    xSemaphoreGive(mutex);
    return ESP_OK;
}

esp_err_t runtime_metrics_unregister_task(TaskHandle_t task)
{
    if (task == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    SemaphoreHandle_t mutex = ensure_task_mutex();
    if (mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(mutex, portMAX_DELAY) != pdTRUE) {
        return ESP_FAIL;
    }

    for (size_t i = 0; i < s_task_count; ++i) {
        if (s_tasks[i].handle != task) {
            continue;
        }
        if (i + 1 < s_task_count) {
            memmove(&s_tasks[i], &s_tasks[i + 1], (s_task_count - i - 1) * sizeof(s_tasks[0]));
        }
        --s_task_count;
        memset(&s_tasks[s_task_count], 0, sizeof(s_tasks[0]));
        xSemaphoreGive(mutex);
        return ESP_OK;
    }

    xSemaphoreGive(mutex);
    return ESP_ERR_NOT_FOUND;
}

static void log_accumulators(void)
{
    for (size_t i = 0; i < RUNTIME_METRIC_COUNT; ++i) {
        runtime_metric_snapshot_t metric;
        if (runtime_metrics_get((runtime_metric_id_t)i, &metric) != ESP_OK || metric.samples == 0) {
            continue;
        }
        const uint64_t average = metric.total / metric.samples;
        const uint64_t le_100k_pct_x100 = metric.at_or_below_100000 * 10000ULL / metric.samples;
        const uint64_t le_200k_pct_x100 = metric.at_or_below_200000 * 10000ULL / metric.samples;
        const uint64_t le_250k_pct_x100 = metric.at_or_below_250000 * 10000ULL / metric.samples;
        ESP_LOGI(TAG,
                 "METRIC sample name=%s count=%llu min=%u avg=%llu p95=%u max=%u last=%u "
                 "le100k_pct_x100=%llu le200k_pct_x100=%llu le250k_pct_x100=%llu",
                 s_metric_names[i], (unsigned long long)metric.samples, (unsigned)metric.minimum,
                 (unsigned long long)average, (unsigned)metric.percentile_95, (unsigned)metric.maximum,
                 (unsigned)metric.last, (unsigned long long)le_100k_pct_x100,
                 (unsigned long long)le_200k_pct_x100, (unsigned long long)le_250k_pct_x100);
    }
}

static void log_registered_tasks(void)
{
    SemaphoreHandle_t mutex = ensure_task_mutex();
    if (mutex == NULL || xSemaphoreTake(mutex, portMAX_DELAY) != pdTRUE) {
        return;
    }

    for (size_t i = 0; i < s_task_count; ++i) {
        UBaseType_t high_water_bytes = uxTaskGetStackHighWaterMark(s_tasks[i].handle);
        BaseType_t core = xTaskGetCoreID(s_tasks[i].handle);
        ESP_LOGI(TAG, "METRIC task name=%s core=%d stack_high_water_bytes=%u", s_tasks[i].name, (int)core,
                 (unsigned)high_water_bytes);
    }
    xSemaphoreGive(mutex);
}

static void reporter_task(void *arg)
{
    (void)arg;
    runtime_metrics_log_memory("start");
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(CONFIG_RUNTIME_METRICS_PERIOD_MS));
        runtime_metrics_log_memory("periodic");
        log_accumulators();
        log_registered_tasks();
    }
}

esp_err_t runtime_metrics_start(void)
{
    portENTER_CRITICAL(&s_lock);
    const bool already_started = s_reporter_task != NULL;
    portEXIT_CRITICAL(&s_lock);
    if (already_started) {
        return ESP_OK;
    }

    TaskHandle_t task = NULL;
    if (xTaskCreate(reporter_task, "runtime_metrics", CONFIG_RUNTIME_METRICS_TASK_STACK_SIZE, NULL,
                    CONFIG_RUNTIME_METRICS_TASK_PRIORITY, &task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    portENTER_CRITICAL(&s_lock);
    s_reporter_task = task;
    portEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

void runtime_metrics_stop(void)
{
    portENTER_CRITICAL(&s_lock);
    TaskHandle_t task = s_reporter_task;
    s_reporter_task = NULL;
    portEXIT_CRITICAL(&s_lock);
    if (task != NULL && task != xTaskGetCurrentTaskHandle()) {
        vTaskDelete(task);
    }
}
