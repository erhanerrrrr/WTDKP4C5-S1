#include "runtime_gate.h"

#include "esp_err.h"
#include "esp_log.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

static const char *TAG = "runtime_gate";
static const EventBits_t CLOUD_ALLOWED_BIT = BIT0;
static const EventBits_t YOLO_WARMUP_DONE_BIT = BIT1;

static EventGroupHandle_t s_gate;
static SemaphoreHandle_t s_cloud_http_mutex;
static portMUX_TYPE s_gate_lock = portMUX_INITIALIZER_UNLOCKED;

static EventGroupHandle_t ensure_gate(void)
{
    if (s_gate != NULL) {
        return s_gate;
    }

    EventGroupHandle_t created = xEventGroupCreate();
    if (created == NULL) {
        return NULL;
    }

    portENTER_CRITICAL(&s_gate_lock);
    if (s_gate == NULL) {
        s_gate = created;
        created = NULL;
    }
    portEXIT_CRITICAL(&s_gate_lock);

    if (created != NULL) {
        vEventGroupDelete(created);
    }
    xEventGroupSetBits(s_gate, CLOUD_ALLOWED_BIT | YOLO_WARMUP_DONE_BIT);
    return s_gate;
}

static SemaphoreHandle_t ensure_cloud_http_mutex(void)
{
    if (s_cloud_http_mutex != NULL) {
        return s_cloud_http_mutex;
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
    portEXIT_CRITICAL(&s_gate_lock);

    if (created != NULL) {
        vSemaphoreDelete(created);
    }
    return s_cloud_http_mutex;
}

void runtime_gate_prepare_yolo_warmup(void)
{
    EventGroupHandle_t gate = ensure_gate();
    if (gate == NULL) {
        return;
    }
    xEventGroupClearBits(gate, YOLO_WARMUP_DONE_BIT);
    xEventGroupClearBits(gate, CLOUD_ALLOWED_BIT);
    ESP_LOGI(TAG, "YOLO warmup prepared; cloud requests and auto ASR will wait for first frame");
}

void runtime_gate_set_yolo_warmup_active(bool active)
{
    EventGroupHandle_t gate = ensure_gate();
    if (gate == NULL) {
        return;
    }
    if (active) {
        xEventGroupClearBits(gate, CLOUD_ALLOWED_BIT);
        ESP_LOGI(TAG, "cloud requests paused for YOLO first-frame warmup");
    } else {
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
    xEventGroupSetBits(gate, YOLO_WARMUP_DONE_BIT | CLOUD_ALLOWED_BIT);
    ESP_LOGI(TAG, "YOLO first-frame warmup done");
}

void runtime_gate_wait_cloud_allowed(void)
{
    EventGroupHandle_t gate = ensure_gate();
    if (gate == NULL) {
        return;
    }
    xEventGroupWaitBits(gate, CLOUD_ALLOWED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
}

void runtime_gate_wait_yolo_warmup_done(void)
{
    EventGroupHandle_t gate = ensure_gate();
    if (gate == NULL) {
        return;
    }
    xEventGroupWaitBits(gate, YOLO_WARMUP_DONE_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
}

esp_err_t runtime_gate_enter_cloud_http(const char *owner)
{
    runtime_gate_wait_cloud_allowed();

    SemaphoreHandle_t mutex = ensure_cloud_http_mutex();
    if (mutex == NULL) {
        ESP_LOGE(TAG, "cloud HTTP mutex allocation failed");
        return ESP_ERR_NO_MEM;
    }

    if (xSemaphoreTake(mutex, portMAX_DELAY) != pdTRUE) {
        ESP_LOGE(TAG, "take cloud HTTP mutex failed: %s", owner ? owner : "unknown");
        return ESP_ERR_TIMEOUT;
    }
    ESP_LOGD(TAG, "cloud HTTP entered: %s", owner ? owner : "unknown");
    return ESP_OK;
}

void runtime_gate_leave_cloud_http(const char *owner)
{
    SemaphoreHandle_t mutex = ensure_cloud_http_mutex();
    if (mutex == NULL) {
        return;
    }
    ESP_LOGD(TAG, "cloud HTTP left: %s", owner ? owner : "unknown");
    xSemaphoreGive(mutex);
}
