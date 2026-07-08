#include "runtime_gate.h"

#include "esp_log.h"
#include "freertos/event_groups.h"

static const char *TAG = "runtime_gate";
static const EventBits_t CLOUD_ALLOWED_BIT = BIT0;
static const EventBits_t YOLO_WARMUP_DONE_BIT = BIT1;

static EventGroupHandle_t s_gate;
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
