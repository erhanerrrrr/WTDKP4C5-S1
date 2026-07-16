#include "observation_bus.h"

#include <stddef.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "runtime_metrics.h"

#define OBSERVATION_BUS_MAX_SUBSCRIBERS 4
#define OBSERVATION_BUS_TASK_STACK_SIZE 6144
#define OBSERVATION_BUS_TASK_PRIORITY 6
#define OBSERVATION_BUS_EXPIRY_POLL_MS 25

typedef struct {
    observation_bus_handler_t handler;
    void *user_ctx;
    uint32_t in_flight;
    bool active;
    bool retiring;
} observation_subscriber_t;

static const char *TAG = "observation_bus";
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t s_task;
static bool s_initialized;
static observation_t s_pending[OBSERVATION_SOURCE_COUNT];
static bool s_has_pending[OBSERVATION_SOURCE_COUNT];
static uint32_t s_next_sequence[OBSERVATION_SOURCE_COUNT];
static uint32_t s_overwritten[OBSERVATION_SOURCE_COUNT];
static observation_subscriber_t s_subscribers[OBSERVATION_BUS_MAX_SUBSCRIBERS];
static size_t s_subscriber_count;

uint32_t observation_bus_default_ttl_ms(observation_source_t source)
{
    switch (source) {
    case OBSERVATION_SOURCE_DISTANCE:
        return 300;
    case OBSERVATION_SOURCE_VISION:
        return 2000;
    case OBSERVATION_SOURCE_NAVIGATION:
        return 10000;
    default:
        return 0;
    }
}

bool observation_bus_is_fresh(const observation_t *observation, int64_t now_us)
{
    if (observation == NULL || observation->kind != OBSERVATION_KIND_UPDATE ||
        observation->timestamp_us <= 0 || observation->ttl_ms == 0) {
        return false;
    }
    if (now_us < observation->timestamp_us) {
        return true;
    }
    return now_us - observation->timestamp_us < (int64_t)observation->ttl_ms * 1000;
}

static uint32_t next_sequence_locked(observation_source_t source)
{
    uint32_t sequence = ++s_next_sequence[source];
    if (sequence == 0) {
        sequence = ++s_next_sequence[source];
    }
    return sequence;
}

static void deliver_observation(const observation_t *observation)
{
    typedef struct {
        size_t slot;
        observation_bus_handler_t handler;
        void *user_ctx;
    } delivery_target_t;

    delivery_target_t targets[OBSERVATION_BUS_MAX_SUBSCRIBERS];
    size_t count = 0;

    portENTER_CRITICAL(&s_lock);
    for (size_t i = 0; i < OBSERVATION_BUS_MAX_SUBSCRIBERS; i++) {
        observation_subscriber_t *subscriber = &s_subscribers[i];
        if (!subscriber->active) {
            continue;
        }
        subscriber->in_flight++;
        targets[count].slot = i;
        targets[count].handler = subscriber->handler;
        targets[count].user_ctx = subscriber->user_ctx;
        count++;
    }
    portEXIT_CRITICAL(&s_lock);

    for (size_t i = 0; i < count; i++) {
        targets[i].handler(observation, targets[i].user_ctx);
        portENTER_CRITICAL(&s_lock);
        s_subscribers[targets[i].slot].in_flight--;
        portEXIT_CRITICAL(&s_lock);
    }
}

static void expire_active_observations(observation_t *active, bool *has_active)
{
    const int64_t now_us = esp_timer_get_time();
    for (int source = 0; source < OBSERVATION_SOURCE_COUNT; source++) {
        if (!has_active[source] || observation_bus_is_fresh(&active[source], now_us)) {
            continue;
        }

        observation_t clear = active[source];
        clear.kind = OBSERVATION_KIND_CLEAR;
        clear.health = OBSERVATION_HEALTH_STALE;
        clear.timestamp_us = now_us;
        clear.ttl_ms = 0;
        portENTER_CRITICAL(&s_lock);
        clear.sequence = next_sequence_locked((observation_source_t)source);
        portEXIT_CRITICAL(&s_lock);
        has_active[source] = false;
        deliver_observation(&clear);
    }
}

static void process_pending_observations(observation_t *active, bool *has_active)
{
    observation_t pending[OBSERVATION_SOURCE_COUNT];
    bool has_pending[OBSERVATION_SOURCE_COUNT] = {0};

    portENTER_CRITICAL(&s_lock);
    for (int source = 0; source < OBSERVATION_SOURCE_COUNT; source++) {
        if (s_has_pending[source]) {
            pending[source] = s_pending[source];
            has_pending[source] = true;
            s_has_pending[source] = false;
        }
    }
    portEXIT_CRITICAL(&s_lock);

    const int64_t now_us = esp_timer_get_time();
    for (int source = 0; source < OBSERVATION_SOURCE_COUNT; source++) {
        if (!has_pending[source]) {
            continue;
        }

        observation_t current = pending[source];
        if (current.kind == OBSERVATION_KIND_UPDATE &&
            !observation_bus_is_fresh(&current, now_us)) {
            current.kind = OBSERVATION_KIND_CLEAR;
            current.health = OBSERVATION_HEALTH_STALE;
            current.timestamp_us = now_us;
            current.ttl_ms = 0;
        }

        if (current.kind == OBSERVATION_KIND_UPDATE) {
            active[source] = current;
            has_active[source] = true;
        } else if (current.kind == OBSERVATION_KIND_CLEAR) {
            has_active[source] = false;
        }
        deliver_observation(&current);
    }
}

static void observation_bus_task(void *arg)
{
    (void)arg;
    runtime_metrics_register_task("observation_bus", xTaskGetCurrentTaskHandle());
    observation_t active[OBSERVATION_SOURCE_COUNT] = {0};
    bool has_active[OBSERVATION_SOURCE_COUNT] = {0};

    ESP_LOGI(TAG, "owner task started: sources=%d distance_ttl_ms=%u vision_ttl_ms=%u",
             OBSERVATION_SOURCE_COUNT,
             (unsigned)observation_bus_default_ttl_ms(OBSERVATION_SOURCE_DISTANCE),
             (unsigned)observation_bus_default_ttl_ms(OBSERVATION_SOURCE_VISION));
    while (true) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(OBSERVATION_BUS_EXPIRY_POLL_MS));
        process_pending_observations(active, has_active);
        expire_active_observations(active, has_active);
    }
}

esp_err_t observation_bus_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    memset(s_pending, 0, sizeof(s_pending));
    memset(s_has_pending, 0, sizeof(s_has_pending));
    memset(s_next_sequence, 0, sizeof(s_next_sequence));
    memset(s_overwritten, 0, sizeof(s_overwritten));
    memset(s_subscribers, 0, sizeof(s_subscribers));
    s_subscriber_count = 0;

    BaseType_t ret = xTaskCreate(observation_bus_task,
                                 "observation_bus",
                                 OBSERVATION_BUS_TASK_STACK_SIZE,
                                 NULL,
                                 OBSERVATION_BUS_TASK_PRIORITY,
                                 &s_task);
    ESP_RETURN_ON_FALSE(ret == pdPASS, ESP_ERR_NO_MEM, TAG, "create owner task failed");
    s_initialized = true;
    return ESP_OK;
}

esp_err_t observation_bus_subscribe(observation_bus_handler_t handler, void *user_ctx)
{
    ESP_RETURN_ON_FALSE(handler != NULL, ESP_ERR_INVALID_ARG, TAG, "missing subscriber");
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "bus is not initialized");

    esp_err_t result = ESP_OK;
    portENTER_CRITICAL(&s_lock);
    size_t free_slot = OBSERVATION_BUS_MAX_SUBSCRIBERS;
    for (size_t i = 0; i < OBSERVATION_BUS_MAX_SUBSCRIBERS; i++) {
        if (s_subscribers[i].active && s_subscribers[i].handler == handler &&
            s_subscribers[i].user_ctx == user_ctx) {
            portEXIT_CRITICAL(&s_lock);
            return ESP_OK;
        }
        if (!s_subscribers[i].active && !s_subscribers[i].retiring &&
            s_subscribers[i].in_flight == 0 &&
            free_slot == OBSERVATION_BUS_MAX_SUBSCRIBERS) {
            free_slot = i;
        }
    }
    if (free_slot == OBSERVATION_BUS_MAX_SUBSCRIBERS) {
        result = ESP_ERR_NO_MEM;
    } else {
        s_subscribers[free_slot].handler = handler;
        s_subscribers[free_slot].user_ctx = user_ctx;
        s_subscribers[free_slot].active = true;
        s_subscriber_count++;
    }
    portEXIT_CRITICAL(&s_lock);
    return result;
}

esp_err_t observation_bus_unsubscribe(observation_bus_handler_t handler, void *user_ctx)
{
    ESP_RETURN_ON_FALSE(handler != NULL, ESP_ERR_INVALID_ARG, TAG, "missing subscriber");
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "bus is not initialized");
    ESP_RETURN_ON_FALSE(xTaskGetCurrentTaskHandle() != s_task, ESP_ERR_INVALID_STATE, TAG,
                        "unsubscribe cannot run from an observation handler");

    size_t slot = OBSERVATION_BUS_MAX_SUBSCRIBERS;
    portENTER_CRITICAL(&s_lock);
    for (size_t i = 0; i < OBSERVATION_BUS_MAX_SUBSCRIBERS; i++) {
        if (s_subscribers[i].active && s_subscribers[i].handler == handler &&
            s_subscribers[i].user_ctx == user_ctx) {
            s_subscribers[i].active = false;
            s_subscribers[i].retiring = true;
            slot = i;
            s_subscriber_count--;
            break;
        }
    }
    portEXIT_CRITICAL(&s_lock);

    if (slot == OBSERVATION_BUS_MAX_SUBSCRIBERS) {
        return ESP_ERR_NOT_FOUND;
    }

    while (true) {
        uint32_t in_flight = 0;
        portENTER_CRITICAL(&s_lock);
        in_flight = s_subscribers[slot].in_flight;
        if (in_flight == 0) {
            s_subscribers[slot].handler = NULL;
            s_subscribers[slot].user_ctx = NULL;
            s_subscribers[slot].retiring = false;
        }
        portEXIT_CRITICAL(&s_lock);
        if (in_flight == 0) {
            return ESP_OK;
        }
        vTaskDelay(1);
    }
}

esp_err_t observation_bus_publish(const observation_t *observation)
{
    ESP_RETURN_ON_FALSE(observation != NULL, ESP_ERR_INVALID_ARG, TAG, "missing observation");
    ESP_RETURN_ON_FALSE(s_initialized && s_task != NULL, ESP_ERR_INVALID_STATE, TAG, "bus is not initialized");
    ESP_RETURN_ON_FALSE(observation->source >= 0 && observation->source < OBSERVATION_SOURCE_COUNT,
                        ESP_ERR_INVALID_ARG, TAG, "invalid source");
    ESP_RETURN_ON_FALSE(observation->kind >= OBSERVATION_KIND_UPDATE &&
                            observation->kind <= OBSERVATION_KIND_HEALTH,
                        ESP_ERR_INVALID_ARG, TAG, "invalid observation kind");
    ESP_RETURN_ON_FALSE(observation->health >= OBSERVATION_HEALTH_UNKNOWN &&
                            observation->health <= OBSERVATION_HEALTH_STALE,
                        ESP_ERR_INVALID_ARG, TAG, "invalid observation health");

    observation_t copy = *observation;
    const int64_t now_us = esp_timer_get_time();
    if (copy.timestamp_us <= 0 || copy.timestamp_us > now_us) {
        copy.timestamp_us = now_us;
    }
    if (copy.kind == OBSERVATION_KIND_UPDATE && copy.ttl_ms == 0) {
        copy.ttl_ms = observation_bus_default_ttl_ms(copy.source);
    }

    uint32_t overwritten = 0;
    portENTER_CRITICAL(&s_lock);
    copy.sequence = next_sequence_locked(copy.source);
    if (s_has_pending[copy.source]) {
        overwritten = ++s_overwritten[copy.source];
    }
    s_pending[copy.source] = copy;
    s_has_pending[copy.source] = true;
    portEXIT_CRITICAL(&s_lock);

    if (overwritten != 0 && (overwritten & (overwritten - 1U)) == 0) {
        ESP_LOGD(TAG, "coalesced source=%d observations=%u", copy.source, (unsigned)overwritten);
    }
    xTaskNotifyGive(s_task);
    return ESP_OK;
}
