#include "runtime_gate.h"

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "runtime_gate";
static const EventBits_t CLOUD_ALLOWED_BIT = BIT0;
static const EventBits_t YOLO_WARMUP_DONE_BIT = BIT1;

#define RUNTIME_GATE_DEFAULT_HTTP_WAIT_MS 5000U
#define RUNTIME_GATE_CANCEL_POLL_MS 100U
#define RUNTIME_GATE_BACKGROUND_TASK_PRIORITY 1U
#define RUNTIME_GATE_NORMAL_TASK_PRIORITY 2U
#define RUNTIME_GATE_USER_TASK_PRIORITY 3U

static EventGroupHandle_t s_gate;
static SemaphoreHandle_t s_cloud_http_mutex;
static portMUX_TYPE s_gate_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_cloud_allowed = true;
static bool s_yolo_warmup_completed;
static TaskHandle_t s_cloud_http_owner;
static UBaseType_t s_cloud_http_owner_original_priority;

static EventGroupHandle_t ensure_gate(void)
{
    EventGroupHandle_t gate;
    portENTER_CRITICAL(&s_gate_lock);
    gate = s_gate;
    portEXIT_CRITICAL(&s_gate_lock);
    if (gate != NULL) {
        return gate;
    }

    EventGroupHandle_t created = xEventGroupCreate();
    if (created == NULL) {
        return NULL;
    }
    xEventGroupSetBits(created, CLOUD_ALLOWED_BIT | YOLO_WARMUP_DONE_BIT);

    portENTER_CRITICAL(&s_gate_lock);
    if (s_gate == NULL) {
        s_gate = created;
        created = NULL;
    }
    gate = s_gate;
    portEXIT_CRITICAL(&s_gate_lock);

    if (created != NULL) {
        vEventGroupDelete(created);
    }
    return gate;
}

static SemaphoreHandle_t ensure_cloud_http_mutex(void)
{
    SemaphoreHandle_t mutex;
    portENTER_CRITICAL(&s_gate_lock);
    mutex = s_cloud_http_mutex;
    portEXIT_CRITICAL(&s_gate_lock);
    if (mutex != NULL) {
        return mutex;
    }

    SemaphoreHandle_t created = xSemaphoreCreateMutex();
    if (created == NULL) {
        return NULL;
    }
    portENTER_CRITICAL(&s_gate_lock);
    if (s_cloud_http_mutex == NULL) {
        s_cloud_http_mutex = created;
        created = NULL;
    }
    mutex = s_cloud_http_mutex;
    portEXIT_CRITICAL(&s_gate_lock);
    if (created != NULL) {
        vSemaphoreDelete(created);
    }
    return mutex;
}

static UBaseType_t cloud_task_priority(runtime_gate_cloud_priority_t priority)
{
    switch (priority) {
    case RUNTIME_GATE_CLOUD_PRIORITY_BACKGROUND:
        return RUNTIME_GATE_BACKGROUND_TASK_PRIORITY;
    case RUNTIME_GATE_CLOUD_PRIORITY_USER:
        return RUNTIME_GATE_USER_TASK_PRIORITY;
    case RUNTIME_GATE_CLOUD_PRIORITY_NORMAL:
    default:
        return RUNTIME_GATE_NORMAL_TASK_PRIORITY;
    }
}

static bool cloud_memory_available(const char *owner,
                                   size_t psram_peak_bytes,
                                   size_t psram_largest_allocation_bytes)
{
    if (psram_peak_bytes > SIZE_MAX - CONFIG_RUNTIME_GATE_PSRAM_RESERVE_BYTES ||
        psram_largest_allocation_bytes >
            SIZE_MAX - CONFIG_RUNTIME_GATE_PSRAM_LARGEST_RESERVE_BYTES) {
        return false;
    }
    const size_t psram_free =
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const size_t psram_largest =
        heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const size_t internal_free =
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t required_free =
        psram_peak_bytes + CONFIG_RUNTIME_GATE_PSRAM_RESERVE_BYTES;
    const size_t required_largest =
        psram_largest_allocation_bytes +
        CONFIG_RUNTIME_GATE_PSRAM_LARGEST_RESERVE_BYTES;
    const size_t required_internal =
        CONFIG_RUNTIME_GATE_INTERNAL_RESERVE_BYTES +
        CONFIG_RUNTIME_GATE_INTERNAL_HTTP_HEADROOM_BYTES;

    const bool allowed = psram_free >= required_free &&
                         psram_largest >= required_largest &&
                         internal_free >= required_internal;
    if (!allowed) {
        ESP_LOGW(TAG,
                 "cloud memory admission rejected: %s peak=%u largest_alloc=%u "
                 "psram_free=%u psram_largest=%u internal_free=%u",
                 owner ? owner : "unknown",
                 (unsigned)psram_peak_bytes,
                 (unsigned)psram_largest_allocation_bytes,
                 (unsigned)psram_free,
                 (unsigned)psram_largest,
                 (unsigned)internal_free);
    }
    return allowed;
}

void runtime_gate_prepare_yolo_warmup(void)
{
    EventGroupHandle_t gate = ensure_gate();
    if (gate == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_gate_lock);
    const bool prepare = !s_yolo_warmup_completed;
    if (prepare) {
        s_cloud_allowed = false;
    }
    portEXIT_CRITICAL(&s_gate_lock);
    if (!prepare) {
        return;
    }
    xEventGroupClearBits(gate, YOLO_WARMUP_DONE_BIT | CLOUD_ALLOWED_BIT);
    portENTER_CRITICAL(&s_gate_lock);
    const bool completed_during_clear = s_yolo_warmup_completed;
    if (completed_during_clear) {
        s_cloud_allowed = true;
    }
    portEXIT_CRITICAL(&s_gate_lock);
    if (completed_during_clear) {
        xEventGroupSetBits(gate, YOLO_WARMUP_DONE_BIT | CLOUD_ALLOWED_BIT);
        return;
    }
    ESP_LOGI(TAG, "YOLO warmup prepared; cloud requests and auto ASR will wait for first frame");
}

void runtime_gate_set_yolo_warmup_active(bool active)
{
    EventGroupHandle_t gate = ensure_gate();
    if (gate == NULL) {
        return;
    }
    if (active) {
        portENTER_CRITICAL(&s_gate_lock);
        const bool pause = !s_yolo_warmup_completed;
        if (pause) {
            s_cloud_allowed = false;
        }
        portEXIT_CRITICAL(&s_gate_lock);
        if (!pause) {
            return;
        }
        xEventGroupClearBits(gate, CLOUD_ALLOWED_BIT);
        portENTER_CRITICAL(&s_gate_lock);
        const bool completed_during_clear = s_yolo_warmup_completed;
        if (completed_during_clear) {
            s_cloud_allowed = true;
        }
        portEXIT_CRITICAL(&s_gate_lock);
        if (completed_during_clear) {
            xEventGroupSetBits(gate, YOLO_WARMUP_DONE_BIT | CLOUD_ALLOWED_BIT);
            return;
        }
        ESP_LOGI(TAG, "cloud requests paused for YOLO first-frame warmup");
    } else {
        portENTER_CRITICAL(&s_gate_lock);
        s_cloud_allowed = true;
        portEXIT_CRITICAL(&s_gate_lock);
        xEventGroupSetBits(gate, CLOUD_ALLOWED_BIT);
        ESP_LOGI(TAG, "cloud requests resumed after YOLO first-frame warmup");
    }
}

void runtime_gate_set_yolo_warmup_done(void)
{
    EventGroupHandle_t gate = ensure_gate();
    if (gate == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_gate_lock);
    s_yolo_warmup_completed = true;
    s_cloud_allowed = true;
    portEXIT_CRITICAL(&s_gate_lock);
    xEventGroupSetBits(gate, YOLO_WARMUP_DONE_BIT | CLOUD_ALLOWED_BIT);
    ESP_LOGI(TAG, "YOLO first-frame warmup done");
}

void runtime_gate_wait_cloud_allowed(void)
{
    if (runtime_gate_wait_cloud_allowed_timeout(RUNTIME_GATE_DEFAULT_HTTP_WAIT_MS) != ESP_OK) {
        ESP_LOGW(TAG, "cloud gate wait reached default timeout");
    }
}

static esp_err_t wait_for_gate_bit(EventBits_t bit, uint32_t timeout_ms)
{
    EventGroupHandle_t gate = ensure_gate();
    if (gate == NULL) {
        return ESP_ERR_NO_MEM;
    }
    const EventBits_t bits = xEventGroupWaitBits(gate,
                                                  bit,
                                                  pdFALSE,
                                                  pdTRUE,
                                                  pdMS_TO_TICKS(timeout_ms));
    return (bits & bit) != 0 ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t runtime_gate_wait_cloud_allowed_timeout(uint32_t timeout_ms)
{
    return wait_for_gate_bit(CLOUD_ALLOWED_BIT, timeout_ms);
}

esp_err_t runtime_gate_wait_yolo_warmup_done_timeout(uint32_t timeout_ms)
{
    return wait_for_gate_bit(YOLO_WARMUP_DONE_BIT, timeout_ms);
}

void runtime_gate_wait_yolo_warmup_done(void)
{
    if (runtime_gate_wait_yolo_warmup_done_timeout(RUNTIME_GATE_DEFAULT_HTTP_WAIT_MS) != ESP_OK) {
        ESP_LOGW(TAG, "YOLO warmup wait reached default timeout");
    }
}

esp_err_t runtime_gate_enter_cloud_http(const char *owner)
{
    return runtime_gate_enter_cloud_http_timeout(owner, RUNTIME_GATE_DEFAULT_HTTP_WAIT_MS);
}

esp_err_t runtime_gate_enter_cloud_http_timeout(const char *owner, uint32_t timeout_ms)
{
    return runtime_gate_enter_cloud_http_priority(owner,
                                                  RUNTIME_GATE_CLOUD_PRIORITY_NORMAL,
                                                  timeout_ms);
}

esp_err_t runtime_gate_enter_cloud_http_priority(const char *owner,
                                                 runtime_gate_cloud_priority_t priority,
                                                 uint32_t timeout_ms)
{
    return runtime_gate_enter_cloud_http_priority_memory(owner, priority, timeout_ms, 0, 0);
}

esp_err_t runtime_gate_enter_cloud_http_priority_memory(const char *owner,
                                                        runtime_gate_cloud_priority_t priority,
                                                        uint32_t timeout_ms,
                                                        size_t psram_peak_bytes,
                                                        size_t psram_largest_allocation_bytes)
{
    return runtime_gate_enter_cloud_http_priority_memory_cancellable(
        owner, priority, timeout_ms, psram_peak_bytes,
        psram_largest_allocation_bytes, NULL, NULL);
}

esp_err_t runtime_gate_enter_cloud_http_priority_memory_cancellable(
    const char *owner,
    runtime_gate_cloud_priority_t priority,
    uint32_t timeout_ms,
    size_t psram_peak_bytes,
    size_t psram_largest_allocation_bytes,
    runtime_gate_cancel_check_t cancel_check,
    void *cancel_ctx)
{
    if (priority < RUNTIME_GATE_CLOUD_PRIORITY_BACKGROUND ||
        priority >= RUNTIME_GATE_CLOUD_PRIORITY_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    SemaphoreHandle_t http_mutex = ensure_cloud_http_mutex();
    if (http_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    EventGroupHandle_t gate = ensure_gate();
    if (gate == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const TickType_t started = xTaskGetTickCount();
    TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);
    if (timeout_ms > 0 && timeout_ticks == 0) {
        timeout_ticks = 1;
    }
    const TaskHandle_t current = xTaskGetCurrentTaskHandle();
    const UBaseType_t original_priority = uxTaskPriorityGet(current);
    const UBaseType_t scheduled_priority = cloud_task_priority(priority);
    TickType_t poll_ticks = pdMS_TO_TICKS(RUNTIME_GATE_CANCEL_POLL_MS);
    if (poll_ticks == 0) {
        poll_ticks = 1;
    }

    while (true) {
        if (cancel_check != NULL && cancel_check(cancel_ctx)) {
            return ESP_ERR_INVALID_STATE;
        }
        const TickType_t elapsed_before_gate = xTaskGetTickCount() - started;
        if (timeout_ticks > 0 && elapsed_before_gate >= timeout_ticks) {
            ESP_LOGW(TAG, "cloud HTTP gate wait timed out: %s priority=%d",
                     owner ? owner : "unknown", (int)priority);
            return ESP_ERR_TIMEOUT;
        }
        const TickType_t gate_remaining_ticks = timeout_ticks > elapsed_before_gate
                                                    ? timeout_ticks - elapsed_before_gate : 0;
        const TickType_t gate_wait_ticks = gate_remaining_ticks > poll_ticks
                                               ? poll_ticks : gate_remaining_ticks;
        const EventBits_t bits = xEventGroupWaitBits(gate,
                                                     CLOUD_ALLOWED_BIT,
                                                     pdFALSE,
                                                     pdTRUE,
                                                     gate_wait_ticks);
        if ((bits & CLOUD_ALLOWED_BIT) == 0) {
            if (timeout_ticks == 0 ||
                xTaskGetTickCount() - started >= timeout_ticks) {
                ESP_LOGW(TAG, "cloud HTTP gate wait timed out: %s priority=%d",
                         owner ? owner : "unknown", (int)priority);
                return ESP_ERR_TIMEOUT;
            }
            continue;
        }

        if (cancel_check != NULL && cancel_check(cancel_ctx)) {
            return ESP_ERR_INVALID_STATE;
        }

        const TickType_t elapsed_before_mutex = xTaskGetTickCount() - started;
        if (timeout_ticks > 0 && elapsed_before_mutex >= timeout_ticks) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskPrioritySet(current, scheduled_priority);
        const TickType_t mutex_remaining_ticks = timeout_ticks > elapsed_before_mutex
                                                    ? timeout_ticks - elapsed_before_mutex : 0;
        const TickType_t mutex_wait_ticks = mutex_remaining_ticks > poll_ticks
                                                ? poll_ticks : mutex_remaining_ticks;
        if (xSemaphoreTake(http_mutex, mutex_wait_ticks) != pdTRUE) {
            vTaskPrioritySet(current, original_priority);
            if (timeout_ticks == 0 ||
                xTaskGetTickCount() - started >= timeout_ticks) {
                ESP_LOGW(TAG, "cloud HTTP scheduler wait timed out: %s priority=%d",
                         owner ? owner : "unknown", (int)priority);
                return ESP_ERR_TIMEOUT;
            }
            continue;
        }

        if (cancel_check != NULL && cancel_check(cancel_ctx)) {
            xSemaphoreGive(http_mutex);
            vTaskPrioritySet(current, original_priority);
            return ESP_ERR_INVALID_STATE;
        }

        bool gate_allowed;
        portENTER_CRITICAL(&s_gate_lock);
        gate_allowed = s_cloud_allowed;
        portEXIT_CRITICAL(&s_gate_lock);

        if (!gate_allowed) {
            xSemaphoreGive(http_mutex);
            vTaskPrioritySet(current, original_priority);
            if (timeout_ticks == 0 ||
                xTaskGetTickCount() - started >= timeout_ticks) {
                return ESP_ERR_TIMEOUT;
            }
            vTaskDelay(1);
            continue;
        }

        if (!cloud_memory_available(owner, psram_peak_bytes,
                                    psram_largest_allocation_bytes)) {
            xSemaphoreGive(http_mutex);
            vTaskPrioritySet(current, original_priority);
            return ESP_ERR_NO_MEM;
        }

        bool admitted = false;
        portENTER_CRITICAL(&s_gate_lock);
        if (s_cloud_allowed) {
            s_cloud_http_owner = current;
            s_cloud_http_owner_original_priority = original_priority;
            admitted = true;
        }
        portEXIT_CRITICAL(&s_gate_lock);
        if (admitted) {
            ESP_LOGD(TAG, "cloud HTTP entered: %s priority=%d",
                     owner ? owner : "unknown", (int)priority);
            return ESP_OK;
        }
        xSemaphoreGive(http_mutex);
        vTaskPrioritySet(current, original_priority);
        if (timeout_ticks == 0) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
}

void runtime_gate_leave_cloud_http(const char *owner)
{
    const TaskHandle_t current = xTaskGetCurrentTaskHandle();
    bool released = false;
    UBaseType_t original_priority = uxTaskPriorityGet(current);
    portENTER_CRITICAL(&s_gate_lock);
    if (s_cloud_http_owner == current) {
        s_cloud_http_owner = NULL;
        original_priority = s_cloud_http_owner_original_priority;
        s_cloud_http_owner_original_priority = 0;
        released = true;
    }
    portEXIT_CRITICAL(&s_gate_lock);
    if (released) {
        xSemaphoreGive(s_cloud_http_mutex);
        vTaskPrioritySet(current, original_priority);
        ESP_LOGD(TAG, "cloud HTTP left: %s", owner ? owner : "unknown");
    } else {
        ESP_LOGE(TAG, "cloud HTTP leave rejected for non-owner: %s", owner ? owner : "unknown");
    }
}
