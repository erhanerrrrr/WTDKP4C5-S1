#include "cloud_vision.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "driver/jpeg_encode.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "navigation_bridge.h"
#include "runtime_gate.h"
#include "runtime_metrics.h"
#include "sdkconfig.h"
#include "speech_player.h"
#include "voice_assistant.h"

static const char *TAG = "cloud_vision";
static const EventBits_t CLOUD_VISION_GOT_IP_BIT = BIT0;
static const EventBits_t CLOUD_VISION_NETWORK_CANCEL_BIT = BIT1;
static const EventBits_t CLOUD_VISION_WORKERS_START_BIT = BIT2;
#define CLOUD_VISION_CANCEL_NETWORK_NOTIFICATION BIT0
#define CLOUD_VISION_CANCEL_REQUESTS_NOTIFICATION BIT1
#define CLOUD_VISION_CANCEL_PROACTIVE_NOTIFICATION BIT2
#define CLOUD_VISION_SNAPSHOT_WAIT_MS 3000
#define CLOUD_VISION_SNAPSHOT_WAIT_STEP_MS 100
#define CLOUD_VISION_QUEUE_LENGTH 2
#define CLOUD_VISION_PROACTIVE_QUEUE_LENGTH 1
#define CLOUD_VISION_EXPLICIT_POLL_MS 20
#define CLOUD_VISION_JOB_GRACE_MS 5000
#define CLOUD_VISION_CANCEL_SYNC_DEFAULT_MS 5000
#define CLOUD_VISION_SNAPSHOT_MAX_AGE_MS 3000
#define CLOUD_VISION_MAX_REQUEST_BYTES (512 * 1024)
#define CLOUD_VISION_MAX_SNAPSHOT_PIXELS ((512 * 1024) / sizeof(uint16_t))
#define CLOUD_VISION_MAX_MODEL_BYTES 128
#define CLOUD_VISION_MAX_SYSTEM_PROMPT_BYTES 2048

typedef struct {
    char *data;
    int len;
    int capacity;
    bool overflowed;
} http_buffer_t;

typedef struct {
    char question[384];
    cloud_vision_answer_cb_t callback;
    void *user_ctx;
    bool emit_tts;
    bool proactive;
    int64_t deadline_us;
    uint32_t network_generation;
    uint32_t request_generation;
    uint32_t proactive_generation;
} vision_task_arg_t;

typedef struct {
    int64_t deadline_us;
    uint32_t network_generation;
    uint32_t request_generation;
    bool proactive;
    uint32_t proactive_generation;
} vision_gate_cancel_ctx_t;

static bool s_initialized;
static bool s_ip_handler_registered;
static EventGroupHandle_t s_event_group;
static SemaphoreHandle_t s_frame_mutex;
static SemaphoreHandle_t s_client_mutex;
static SemaphoreHandle_t s_explicit_dispatch_mutex;
static QueueHandle_t s_explicit_request_queue;
static QueueHandle_t s_proactive_request_queue;
static esp_http_client_handle_t s_active_client;
static uint32_t s_active_client_network_generation;
static uint32_t s_active_client_request_generation;
static bool s_active_client_proactive;
static uint32_t s_active_client_proactive_generation;
static TaskHandle_t s_cancel_worker_task;
static TaskHandle_t s_vision_worker_task;
static SemaphoreHandle_t s_frame_router_mutex;
static TaskHandle_t s_frame_router_task;
static uint8_t *s_frame_router_buffer;
static size_t s_frame_router_bytes;
static uint32_t s_frame_router_width;
static uint32_t s_frame_router_height;
static bool s_frame_router_pending;
static int64_t s_frame_router_next_submit_us;
static uint16_t *s_snapshot;
static uint32_t s_snapshot_width;
static uint32_t s_snapshot_height;
static bool s_have_snapshot;
static int64_t s_last_snapshot_us;
static int64_t s_last_snapshot_error_log_us;
static bool s_worker_busy;

static SemaphoreHandle_t frame_mutex_load(void)
{
    return __atomic_load_n(&s_frame_mutex, __ATOMIC_ACQUIRE);
}
static bool s_worker_output_active;
static int64_t s_worker_deadline_us;
static uint32_t s_worker_network_generation;
static uint32_t s_worker_request_generation;
static bool s_worker_proactive;
static uint32_t s_worker_proactive_generation;
static bool s_proactive_scan_started;
static uint32_t s_network_generation;
static uint32_t s_request_generation;
static uint32_t s_proactive_generation;

static bool network_is_available(void);

static uint32_t network_generation_get(void)
{
    return __atomic_load_n(&s_network_generation, __ATOMIC_RELAXED);
}

static uint32_t proactive_generation_get(void)
{
    return __atomic_load_n(&s_proactive_generation, __ATOMIC_RELAXED);
}

static uint32_t request_generation_get(void)
{
    return __atomic_load_n(&s_request_generation, __ATOMIC_RELAXED);
}

static bool proactive_request_is_current(bool proactive, uint32_t generation)
{
    return !proactive || generation == proactive_generation_get();
}

static bool vision_request_is_current(const vision_gate_cancel_ctx_t *ctx)
{
    return ctx != NULL && ctx->deadline_us > 0 &&
           esp_timer_get_time() < ctx->deadline_us &&
           network_is_available() &&
           ctx->network_generation == network_generation_get() &&
           ctx->request_generation == request_generation_get() &&
           proactive_request_is_current(ctx->proactive,
                                        ctx->proactive_generation);
}

static bool vision_gate_cancelled(void *user_ctx)
{
    return !vision_request_is_current(
        (const vision_gate_cancel_ctx_t *)user_ctx);
}

static void active_client_set(esp_http_client_handle_t client,
                              uint32_t network_generation,
                              uint32_t request_generation,
                              bool proactive,
                              uint32_t proactive_generation)
{
    if (s_client_mutex != NULL && xSemaphoreTake(s_client_mutex, portMAX_DELAY) == pdTRUE) {
        s_active_client = client;
        s_active_client_network_generation = network_generation;
        s_active_client_request_generation = request_generation;
        s_active_client_proactive = proactive;
        s_active_client_proactive_generation = proactive_generation;
        xSemaphoreGive(s_client_mutex);
    }
}

static void active_client_clear(esp_http_client_handle_t client)
{
    if (s_client_mutex != NULL && xSemaphoreTake(s_client_mutex, portMAX_DELAY) == pdTRUE) {
        if (s_active_client == client) {
            s_active_client = NULL;
            s_active_client_network_generation = 0;
            s_active_client_request_generation = 0;
            s_active_client_proactive = false;
            s_active_client_proactive_generation = 0;
        }
        xSemaphoreGive(s_client_mutex);
    }
}

static bool cancel_active_client(uint32_t notifications)
{
    if (s_client_mutex == NULL || xSemaphoreTake(s_client_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    bool completed = true;
    const bool stale_network_client = s_active_client_network_generation != network_generation_get();
    const bool stale_request_client = s_active_client_request_generation != request_generation_get();
    const bool stale_proactive_client = s_active_client_proactive &&
                                         s_active_client_proactive_generation != proactive_generation_get();
    const bool cancel_stale_network =
        (notifications & CLOUD_VISION_CANCEL_NETWORK_NOTIFICATION) != 0 && stale_network_client;
    const bool cancel_stale_request =
        (notifications & CLOUD_VISION_CANCEL_REQUESTS_NOTIFICATION) != 0 && stale_request_client;
    const bool cancel_stale_proactive =
        (notifications & CLOUD_VISION_CANCEL_PROACTIVE_NOTIFICATION) != 0 && stale_proactive_client;
    if (s_active_client != NULL &&
        (cancel_stale_network || cancel_stale_request || cancel_stale_proactive)) {
        const esp_err_t err = esp_http_client_cancel_request(s_active_client);
        if (err == ESP_ERR_INVALID_STATE) {
            completed = false;
        } else if (err != ESP_OK) {
            ESP_LOGW(TAG, "failed to cancel stale vision request: %s", esp_err_to_name(err));
        }
    }
    xSemaphoreGive(s_client_mutex);
    return completed;
}

static void cancel_worker_task(void *arg)
{
    (void)arg;
    xEventGroupWaitBits(s_event_group,
                        CLOUD_VISION_WORKERS_START_BIT,
                        pdFALSE,
                        pdTRUE,
                        portMAX_DELAY);
    while (true) {
        uint32_t notifications = 0;
        if (xTaskNotifyWait(0, UINT32_MAX, &notifications, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        while (!cancel_active_client(notifications)) {
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
}

static void notify_cancel_worker(uint32_t notification)
{
    TaskHandle_t task = __atomic_load_n(&s_cancel_worker_task, __ATOMIC_ACQUIRE);
    if (task != NULL) {
        xTaskNotify(task, notification, eSetBits);
    }
}

static esp_err_t deadline_remaining_ms(int64_t deadline_us, uint32_t *remaining_ms)
{
    if (remaining_ms == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const int64_t remaining_us = deadline_us - esp_timer_get_time();
    if (remaining_us <= 0) {
        *remaining_ms = 0;
        return ESP_ERR_TIMEOUT;
    }
    const uint64_t rounded_ms = ((uint64_t)remaining_us + 999U) / 1000U;
    *remaining_ms = rounded_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)rounded_ms;
    return ESP_OK;
}

static bool network_is_available(void)
{
    const EventBits_t bits = s_event_group != NULL ? xEventGroupGetBits(s_event_group) : 0;
    return (bits & CLOUD_VISION_GOT_IP_BIT) != 0 &&
           (bits & CLOUD_VISION_NETWORK_CANCEL_BIT) == 0;
}

static bool begin_request_dispatch(const vision_task_arg_t *request, bool *lock_held)
{
    if (lock_held != NULL) {
        *lock_held = false;
    }
    if (request == NULL || lock_held == NULL) {
        return false;
    }
    uint32_t remaining_ms = 0;
    if (s_explicit_dispatch_mutex == NULL ||
        deadline_remaining_ms(request->deadline_us, &remaining_ms) != ESP_OK) {
        return false;
    }
    TickType_t wait_ticks = pdMS_TO_TICKS(remaining_ms);
    if (wait_ticks == 0) {
        wait_ticks = 1;
    }
    if (xSemaphoreTake(s_explicit_dispatch_mutex, wait_ticks) != pdTRUE) {
        return false;
    }
    const bool current = esp_timer_get_time() < request->deadline_us &&
                         request->network_generation == network_generation_get() &&
                         request->request_generation == request_generation_get() &&
                         proactive_request_is_current(request->proactive,
                                                      request->proactive_generation) &&
                         network_is_available();
    if (!current) {
        xSemaphoreGive(s_explicit_dispatch_mutex);
    } else {
        *lock_held = true;
    }
    return current;
}

static const cJSON *get_unique_object_item(const cJSON *object, const char *name)
{
    if (!cJSON_IsObject(object) || name == NULL) {
        return NULL;
    }
    const cJSON *match = NULL;
    for (const cJSON *item = object->child; item != NULL; item = item->next) {
        if (item->string != NULL && strcmp(item->string, name) == 0) {
            if (match != NULL) {
                return NULL;
            }
            match = item;
        }
    }
    return match;
}

static bool json_contains_nul_escape(const char *json)
{
    if (json == NULL) {
        return false;
    }
    for (const char *cursor = json; *cursor != '\0'; cursor++) {
        if (*cursor != '\\') {
            continue;
        }
        cursor++;
        if (*cursor == '\0') {
            break;
        }
        if (*cursor == 'u' && cursor[1] == '0' && cursor[2] == '0' &&
            cursor[3] == '0' && cursor[4] == '0') {
            return true;
        }
    }
    return false;
}

static bool valid_utf8_text(const char *value, size_t len)
{
    for (size_t i = 0; i < len;) {
        const unsigned char c = (unsigned char)value[i];
        if ((c < 0x20 && c != '\n' && c != '\r' && c != '\t') || c == 0x7f) {
            return false;
        }
        if (c < 0x80) {
            i++;
            continue;
        }
        if (c < 0xc2 || c > 0xf4) {
            return false;
        }
        const size_t sequence_len = c <= 0xdf ? 2 : (c <= 0xef ? 3 : 4);
        if (sequence_len > len - i) {
            return false;
        }
        for (size_t j = 1; j < sequence_len; j++) {
            if (((unsigned char)value[i + j] & 0xc0) != 0x80) {
                return false;
            }
        }
        if ((c == 0xe0 && (unsigned char)value[i + 1] < 0xa0) ||
            (c == 0xed && (unsigned char)value[i + 1] >= 0xa0) ||
            (c == 0xf0 && (unsigned char)value[i + 1] < 0x90) ||
            (c == 0xf4 && (unsigned char)value[i + 1] > 0x8f)) {
            return false;
        }
        i += sequence_len;
    }
    return true;
}

static bool json_escape(const char *input, char *output, size_t output_size)
{
    if (output == NULL || output_size == 0) {
        return false;
    }
    if (input == NULL) {
        output[0] = '\0';
        return true;
    }

    size_t out = 0;
    for (size_t i = 0; input[i] != '\0';) {
        const unsigned char c = (unsigned char)input[i];
        if (c == '"' || c == '\\') {
            if (out + 2 >= output_size) {
                output[out] = '\0';
                return false;
            }
            output[out++] = '\\';
            output[out++] = (char)c;
            i++;
        } else if (c == '\b' || c == '\f' || c == '\n' || c == '\r' || c == '\t') {
            if (out + 2 >= output_size) {
                output[out] = '\0';
                return false;
            }
            output[out++] = '\\';
            output[out++] = c == '\b' ? 'b' : c == '\f' ? 'f' : c == '\n' ? 'n' : c == '\r' ? 'r' : 't';
            i++;
        } else if (c < 0x20) {
            if (out + 6 >= output_size) {
                output[out] = '\0';
                return false;
            }
            static const char hex[] = "0123456789abcdef";
            output[out++] = '\\';
            output[out++] = 'u';
            output[out++] = '0';
            output[out++] = '0';
            output[out++] = hex[c >> 4];
            output[out++] = hex[c & 0x0f];
            i++;
        } else if (c < 0x80) {
            if (out + 1 >= output_size) {
                output[out] = '\0';
                return false;
            }
            output[out++] = (char)c;
            i++;
        } else if (c >= 0xc2 && c <= 0xf4) {
            const size_t len = c <= 0xdf ? 2 : (c <= 0xef ? 3 : 4);
            bool valid = true;
            for (size_t j = 1; j < len; j++) {
                const unsigned char next = (unsigned char)input[i + j];
                if (next == '\0' || (next & 0xc0) != 0x80) {
                    valid = false;
                    break;
                }
            }
            if (valid && ((c == 0xe0 && (unsigned char)input[i + 1] < 0xa0) ||
                          (c == 0xed && (unsigned char)input[i + 1] >= 0xa0) ||
                          (c == 0xf0 && (unsigned char)input[i + 1] < 0x90) ||
                          (c == 0xf4 && (unsigned char)input[i + 1] > 0x8f))) {
                valid = false;
            }
            if (!valid || out + len >= output_size) {
                output[out] = '\0';
                return false;
            }
            memcpy(output + out, input + i, len);
            out += len;
            i += len;
        } else {
            output[out] = '\0';
            return false;
        }
    }
    output[out] = '\0';
    return true;
}

static esp_err_t json_escape_to_spiram(const char *input,
                                       size_t max_input_bytes,
                                       char **escaped_out)
{
    ESP_RETURN_ON_FALSE(input != NULL && escaped_out != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "invalid JSON string input");
    *escaped_out = NULL;
    const size_t input_len = strnlen(input, max_input_bytes + 1);
    ESP_RETURN_ON_FALSE(input_len <= max_input_bytes,
                        ESP_ERR_INVALID_SIZE, TAG, "JSON string exceeds configured limit");
    ESP_RETURN_ON_FALSE(input_len <= (SIZE_MAX - 1) / 6,
                        ESP_ERR_INVALID_SIZE, TAG, "JSON string size overflow");

    const size_t capacity = input_len * 6 + 1;
    char *escaped = (char *)heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(escaped != NULL, ESP_ERR_NO_MEM, TAG, "JSON escape allocation failed");
    if (!json_escape(input, escaped, capacity)) {
        free(escaped);
        return ESP_ERR_INVALID_ARG;
    }
    *escaped_out = escaped;
    return ESP_OK;
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    http_buffer_t *buffer = (http_buffer_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && buffer != NULL && evt->data != NULL && evt->data_len > 0) {
        const int available = buffer->capacity > buffer->len
                                  ? buffer->capacity - buffer->len - 1
                                  : 0;
        int copy_len = evt->data_len < available ? evt->data_len : available;
        if (copy_len < evt->data_len) {
            buffer->overflowed = true;
        }
        if (copy_len > 0) {
            memcpy(buffer->data + buffer->len, evt->data, copy_len);
            buffer->len += copy_len;
            buffer->data[buffer->len] = '\0';
        }
    }
    return ESP_OK;
}

static const char *extract_chat_completion_text(const cJSON *root)
{
    const cJSON *choices = get_unique_object_item(root, "choices");
    if (!cJSON_IsArray(choices) || cJSON_GetArraySize(choices) < 1) {
        return NULL;
    }
    const cJSON *choice = cJSON_GetArrayItem(choices, 0);
    const cJSON *message = get_unique_object_item(choice, "message");
    const cJSON *content = get_unique_object_item(message, "content");
    return cJSON_IsString(content) ? content->valuestring : NULL;
}

static esp_err_t extract_answer_text(const char *raw_response, char **answer_out)
{
    if (raw_response == NULL || answer_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *answer_out = NULL;
    if (json_contains_nul_escape(raw_response)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    cJSON *root = cJSON_ParseWithOpts(raw_response, NULL, true);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    const char *answer = extract_chat_completion_text(root);

    if (answer == NULL || answer[0] == '\0') {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }
    const size_t answer_len = strnlen(answer, CONFIG_CLOUD_VISION_MAX_RESPONSE_BYTES);
    if (answer_len == 0 || answer_len >= CONFIG_CLOUD_VISION_MAX_RESPONSE_BYTES ||
        !valid_utf8_text(answer, answer_len)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_SIZE;
    }
    char *copy = (char *)heap_caps_malloc(answer_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy != NULL) {
        memcpy(copy, answer, answer_len);
        copy[answer_len] = '\0';
    }
    cJSON_Delete(root);
    if (copy == NULL) {
        return ESP_ERR_NO_MEM;
    }
    *answer_out = copy;
    return ESP_OK;
}

static void emit_tts_answer(const char *answer, bool proactive)
{
    if (answer == NULL || answer[0] == '\0') {
        return;
    }

    char escaped[768];
    if (!json_escape(answer, escaped, sizeof(escaped))) {
        ESP_LOGW(TAG, "vision answer is too long or invalid for the speech event");
        return;
    }
    char detail[896];
    snprintf(detail, sizeof(detail),
             "{\"text\":\"%s\",\"source\":\"cloud_vision\",\"route\":\"cloud_tts\","
             "\"priority\":\"%s\",\"interrupt\":%s}",
             escaped,
             proactive ? "background" : "user",
             proactive ? "false" : "true");
    speech_player_emit_event("tts_request", detail);
}

static esp_err_t encode_rgb565_to_jpeg(const uint16_t *pixels,
                                       uint32_t width,
                                       uint32_t height,
                                       int64_t deadline_us,
                                       uint8_t **jpeg_out,
                                       size_t *jpeg_len_out);

static esp_err_t snapshot_dimensions_wait(uint32_t *width_out,
                                          uint32_t *height_out,
                                          const vision_gate_cancel_ctx_t *cancel_ctx)
{
    ESP_RETURN_ON_FALSE(width_out != NULL && height_out != NULL,
                        ESP_ERR_INVALID_ARG, TAG,
                        "invalid snapshot dimensions output");
    *width_out = 0;
    *height_out = 0;
    SemaphoreHandle_t frame_mutex = frame_mutex_load();
    ESP_RETURN_ON_FALSE(frame_mutex != NULL, ESP_ERR_INVALID_STATE, TAG,
                        "frame mutex is not ready");

    const int64_t snapshot_deadline_us =
        esp_timer_get_time() + (int64_t)CLOUD_VISION_SNAPSHOT_WAIT_MS * 1000;
    const int64_t deadline_us = snapshot_deadline_us < cancel_ctx->deadline_us
                                    ? snapshot_deadline_us
                                    : cancel_ctx->deadline_us;
    while (esp_timer_get_time() < deadline_us) {
        if (vision_gate_cancelled((void *)cancel_ctx)) {
            return esp_timer_get_time() >= cancel_ctx->deadline_us
                       ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;
        }
        uint32_t remaining_ms = 0;
        ESP_RETURN_ON_ERROR(deadline_remaining_ms(deadline_us, &remaining_ms),
                            TAG, "snapshot dimensions wait expired");
        const uint32_t wait_ms = remaining_ms < CLOUD_VISION_SNAPSHOT_WAIT_STEP_MS
                                     ? remaining_ms
                                     : CLOUD_VISION_SNAPSHOT_WAIT_STEP_MS;
        TickType_t wait_ticks = pdMS_TO_TICKS(wait_ms);
        if (wait_ticks == 0) {
            wait_ticks = 1;
        }
        if (xSemaphoreTake(frame_mutex, wait_ticks) == pdTRUE) {
            const int64_t now_us = esp_timer_get_time();
            const bool current = s_have_snapshot && s_snapshot != NULL &&
                s_snapshot_width > 0 && s_snapshot_height > 0 &&
                now_us - s_last_snapshot_us <=
                    (int64_t)CLOUD_VISION_SNAPSHOT_MAX_AGE_MS * 1000;
            if (current) {
                *width_out = s_snapshot_width;
                *height_out = s_snapshot_height;
            }
            xSemaphoreGive(frame_mutex);
            if (current) {
                return ESP_OK;
            }
            vTaskDelay(pdMS_TO_TICKS(CLOUD_VISION_SNAPSHOT_WAIT_STEP_MS));
        }
    }
    return ESP_ERR_TIMEOUT;
}

static esp_err_t vision_memory_budget(uint32_t actual_width,
                                      uint32_t actual_height,
                                      size_t *peak_bytes,
                                      size_t *largest_allocation_bytes)
{
    ESP_RETURN_ON_FALSE(actual_width > 0 && actual_height > 0 &&
                            peak_bytes != NULL && largest_allocation_bytes != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "invalid vision memory budget args");
    if (actual_width > SIZE_MAX / actual_height ||
        CONFIG_CLOUD_VISION_MAX_WIDTH > SIZE_MAX / CONFIG_CLOUD_VISION_MAX_HEIGHT) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t actual_pixels = (size_t)actual_width * actual_height;
    size_t configured_pixels =
        (size_t)CONFIG_CLOUD_VISION_MAX_WIDTH * CONFIG_CLOUD_VISION_MAX_HEIGHT;
    if (configured_pixels > CLOUD_VISION_MAX_SNAPSHOT_PIXELS) {
        configured_pixels = CLOUD_VISION_MAX_SNAPSHOT_PIXELS;
    }
    size_t budget_pixels = actual_pixels > configured_pixels
                               ? actual_pixels : configured_pixels;
    if (budget_pixels > SIZE_MAX / sizeof(uint16_t)) {
        return ESP_ERR_INVALID_SIZE;
    }
    const size_t snapshot_bytes = budget_pixels * sizeof(uint16_t);
    const size_t response_bytes = (size_t)CONFIG_CLOUD_VISION_MAX_RESPONSE_BYTES;
    if (snapshot_bytes > (SIZE_MAX - 64U * 1024U) / 2U ||
        CLOUD_VISION_MAX_REQUEST_BYTES > SIZE_MAX - response_bytes - 64U * 1024U) {
        return ESP_ERR_INVALID_SIZE;
    }
    const size_t encode_peak = snapshot_bytes * 2U + 64U * 1024U;
    const size_t request_peak = CLOUD_VISION_MAX_REQUEST_BYTES +
                                response_bytes + 64U * 1024U;
    *peak_bytes = encode_peak > request_peak ? encode_peak : request_peak;
    size_t largest = snapshot_bytes > CLOUD_VISION_MAX_REQUEST_BYTES
                         ? snapshot_bytes : CLOUD_VISION_MAX_REQUEST_BYTES;
    if (response_bytes > largest) {
        largest = response_bytes;
    }
    *largest_allocation_bytes = largest;
    return ESP_OK;
}

static esp_err_t copy_snapshot_wait(uint16_t **pixels_out,
                                    uint32_t *width_out,
                                    uint32_t *height_out,
                                    int64_t job_deadline_us,
                                    const vision_gate_cancel_ctx_t *cancel_ctx)
{
    ESP_RETURN_ON_FALSE(pixels_out && width_out && height_out,
                        ESP_ERR_INVALID_ARG, TAG, "invalid snapshot output");
    *pixels_out = NULL;
    *width_out = 0;
    *height_out = 0;

    SemaphoreHandle_t frame_mutex = frame_mutex_load();
    ESP_RETURN_ON_FALSE(frame_mutex != NULL, ESP_ERR_INVALID_STATE, TAG, "frame mutex is not ready");
    const int64_t snapshot_deadline_us =
        esp_timer_get_time() + (int64_t)CLOUD_VISION_SNAPSHOT_WAIT_MS * 1000;
    const int64_t deadline_us = snapshot_deadline_us < job_deadline_us
                                    ? snapshot_deadline_us
                                    : job_deadline_us;
    esp_err_t last_err = ESP_ERR_TIMEOUT;
    do {
        if (vision_gate_cancelled((void *)cancel_ctx)) {
            return esp_timer_get_time() >= job_deadline_us
                       ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;
        }
        uint32_t remaining_ms = 0;
        if (deadline_remaining_ms(deadline_us, &remaining_ms) != ESP_OK) {
            break;
        }
        const uint32_t mutex_wait_ms =
            remaining_ms < CLOUD_VISION_SNAPSHOT_WAIT_STEP_MS
                ? remaining_ms : CLOUD_VISION_SNAPSHOT_WAIT_STEP_MS;
        const bool frame_lock_held =
            xSemaphoreTake(frame_mutex, pdMS_TO_TICKS(mutex_wait_ms)) == pdTRUE;
        if (frame_lock_held) {
            const int64_t now_us = esp_timer_get_time();
            if (s_have_snapshot && s_snapshot != NULL &&
                s_snapshot_width > 0 && s_snapshot_height > 0 &&
                now_us - s_last_snapshot_us <= (int64_t)CLOUD_VISION_SNAPSHOT_MAX_AGE_MS * 1000) {
                const size_t pixel_count = (size_t)s_snapshot_width * s_snapshot_height;
                const size_t snapshot_bytes = pixel_count * sizeof(uint16_t);
                uint16_t *copy = (uint16_t *)heap_caps_malloc(
                    snapshot_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (copy == NULL) {
                    xSemaphoreGive(frame_mutex);
                    return ESP_ERR_NO_MEM;
                }
                memcpy(copy, s_snapshot, snapshot_bytes);
                *width_out = s_snapshot_width;
                *height_out = s_snapshot_height;
                *pixels_out = copy;
                xSemaphoreGive(frame_mutex);
                return ESP_OK;
            }
            xSemaphoreGive(frame_mutex);
        } else {
            last_err = ESP_ERR_TIMEOUT;
        }
        if (frame_lock_held && esp_timer_get_time() < deadline_us) {
            vTaskDelay(pdMS_TO_TICKS(CLOUD_VISION_SNAPSHOT_WAIT_STEP_MS));
        }
    } while (esp_timer_get_time() < deadline_us);
    return last_err;
}

static esp_err_t encode_rgb565_to_jpeg(const uint16_t *pixels, uint32_t width, uint32_t height,
                                       int64_t deadline_us, uint8_t **jpeg_out, size_t *jpeg_len_out)
{
    ESP_RETURN_ON_FALSE(pixels && width > 0 && height > 0 && jpeg_out && jpeg_len_out,
                        ESP_ERR_INVALID_ARG, TAG, "invalid jpeg args");
    *jpeg_out = NULL;
    *jpeg_len_out = 0;

    uint32_t remaining_ms = 0;
    ESP_RETURN_ON_ERROR(deadline_remaining_ms(deadline_us, &remaining_ms), TAG, "jpeg deadline expired");
    if (remaining_ms > 2000U) {
        remaining_ms = 2000U;
    }

    jpeg_encoder_handle_t jpeg = NULL;
    jpeg_encode_engine_cfg_t engine_cfg = {
        .intr_priority = 0,
        .timeout_ms = (int)remaining_ms,
    };
    ESP_RETURN_ON_ERROR(jpeg_new_encoder_engine(&engine_cfg, &jpeg), TAG, "new jpeg encoder failed");

    const size_t input_size = (size_t)width * height * sizeof(uint16_t);
    jpeg_encode_memory_alloc_cfg_t out_cfg = {
        .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER,
    };
    size_t output_capacity = 0;
    uint8_t *output = (uint8_t *)jpeg_alloc_encoder_mem(input_size, &out_cfg, &output_capacity);
    if (output == NULL) {
        jpeg_del_encoder_engine(jpeg);
        return ESP_ERR_NO_MEM;
    }

    jpeg_encode_cfg_t cfg = {
        .height = height,
        .width = width,
        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
        .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
        .image_quality = CONFIG_CLOUD_VISION_JPEG_QUALITY,
    };

    uint32_t out_size = 0;
    esp_err_t err = jpeg_encoder_process(jpeg, &cfg, (const uint8_t *)pixels, input_size,
                                         output, output_capacity, &out_size);
    jpeg_del_encoder_engine(jpeg);
    if (err != ESP_OK) {
        free(output);
        return err;
    }

    *jpeg_out = output;
    *jpeg_len_out = out_size;
    return ESP_OK;
}

static esp_err_t perform_vision_request(const char *question,
                                        bool include_navigation_context,
                                        int64_t deadline_us,
                                        uint32_t network_generation,
                                        uint32_t request_generation,
                                        bool proactive,
                                        uint32_t proactive_generation,
                                        char **answer_out)
{
    ESP_RETURN_ON_FALSE(question && question[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty question");
    ESP_RETURN_ON_FALSE(answer_out, ESP_ERR_INVALID_ARG, TAG, "missing answer output");
    *answer_out = NULL;

    if (CONFIG_CLOUD_VISION_API_KEY[0] == '\0') {
        ESP_LOGW(TAG, "CLOUD_VISION_API_KEY status=EMPTY; configure it locally with idf.py menuconfig");
        return ESP_ERR_INVALID_STATE;
    }

    char nav_context[512];
    char combined_question[1152];
    nav_context[0] = '\0';
    if (include_navigation_context) {
        navigation_bridge_build_prompt_context(nav_context, sizeof(nav_context));
    }
    const int combined_len = snprintf(combined_question, sizeof(combined_question),
                                      "%s User question: %s", nav_context, question);
    if (combined_len <= 0 || combined_len >= (int)sizeof(combined_question)) {
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t *jpeg = NULL;
    uint16_t *snapshot_pixels = NULL;
    size_t jpeg_len = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    char *escaped_model = NULL;
    char *escaped_question = NULL;
    char *escaped_prompt = NULL;
    char *body = NULL;
    http_buffer_t response = {0};
    esp_http_client_handle_t client = NULL;
    bool gate_acquired = false;
    bool client_registered = false;
    int status = 0;
    uint32_t remaining_ms = 0;
    vision_gate_cancel_ctx_t cancel_ctx = {
        .deadline_us = deadline_us,
        .network_generation = network_generation,
        .request_generation = request_generation,
        .proactive = proactive,
        .proactive_generation = proactive_generation,
    };

    /* Wait for a usable frame without owning a copy. The latest frame is copied
     * only after the shared HTTP slot is admitted. */
    esp_err_t err = snapshot_dimensions_wait(&width, &height, &cancel_ctx);
    if (err != ESP_OK) {
        goto cleanup;
    }
    if (!vision_request_is_current(&cancel_ctx)) {
        err = ESP_ERR_INVALID_STATE;
        goto cleanup;
    }

    err = deadline_remaining_ms(deadline_us, &remaining_ms);
    if (err != ESP_OK) {
        goto cleanup;
    }
    size_t peak_bytes = 0;
    size_t largest_allocation_bytes = 0;
    err = vision_memory_budget(width, height, &peak_bytes,
                               &largest_allocation_bytes);
    if (err != ESP_OK) {
        goto cleanup;
    }
    err = runtime_gate_enter_cloud_http_priority_memory_cancellable(
        "cloud_vision",
        proactive ? RUNTIME_GATE_CLOUD_PRIORITY_BACKGROUND : RUNTIME_GATE_CLOUD_PRIORITY_USER,
        remaining_ms, peak_bytes, largest_allocation_bytes,
        vision_gate_cancelled, &cancel_ctx);
    if (err != ESP_OK) {
        goto cleanup;
    }
    gate_acquired = true;

#define VISION_REQUEST_CURRENT() vision_request_is_current(&cancel_ctx)

    if (!VISION_REQUEST_CURRENT()) {
        err = ESP_ERR_INVALID_STATE;
        goto cleanup;
    }
    err = copy_snapshot_wait(&snapshot_pixels, &width, &height,
                             deadline_us, &cancel_ctx);
    if (err != ESP_OK) {
        goto cleanup;
    }
    if (!VISION_REQUEST_CURRENT()) {
        err = ESP_ERR_INVALID_STATE;
        goto cleanup;
    }
    err = encode_rgb565_to_jpeg(snapshot_pixels, width, height,
                                deadline_us, &jpeg, &jpeg_len);
    free(snapshot_pixels);
    snapshot_pixels = NULL;
    if (err != ESP_OK) {
        goto cleanup;
    }
    if (!VISION_REQUEST_CURRENT()) {
        err = ESP_ERR_INVALID_STATE;
        goto cleanup;
    }

    err = json_escape_to_spiram(CONFIG_CLOUD_VISION_MODEL,
                                CLOUD_VISION_MAX_MODEL_BYTES,
                                &escaped_model);
    if (err == ESP_OK) {
        err = json_escape_to_spiram(combined_question,
                                    sizeof(combined_question) - 1,
                                    &escaped_question);
    }
    if (err == ESP_OK) {
        err = json_escape_to_spiram(CONFIG_CLOUD_VISION_SYSTEM_PROMPT,
                                    CLOUD_VISION_MAX_SYSTEM_PROMPT_BYTES,
                                    &escaped_prompt);
    }
    if (err != ESP_OK) {
        goto cleanup;
    }

    const int prefix_len = snprintf(NULL, 0,
                                    "{\"model\":\"%s\",\"messages\":["
                                    "{\"role\":\"system\",\"content\":\"%s\"},"
                                    "{\"role\":\"user\",\"content\":["
                                    "{\"type\":\"text\",\"text\":\"%s\"},"
                                    "{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:image/jpeg;base64,",
                                    escaped_model,
                                    escaped_prompt,
                                    escaped_question);
    static const char suffix[] = "\"}}]}],\"stream\":false,\"max_completion_tokens\":512}";
    if (prefix_len <= 0 || jpeg_len == 0 || jpeg_len > SIZE_MAX - 2) {
        err = ESP_ERR_INVALID_SIZE;
        goto cleanup;
    }
    const size_t b64_encoded_size = 4 * ((jpeg_len + 2) / 3);
    if ((size_t)prefix_len > SIZE_MAX - b64_encoded_size ||
        (size_t)prefix_len + b64_encoded_size > SIZE_MAX - sizeof(suffix)) {
        err = ESP_ERR_INVALID_SIZE;
        goto cleanup;
    }
    const size_t body_capacity = (size_t)prefix_len + b64_encoded_size + sizeof(suffix);
    if (body_capacity > CLOUD_VISION_MAX_REQUEST_BYTES || body_capacity > INT32_MAX) {
        err = ESP_ERR_INVALID_SIZE;
        goto cleanup;
    }
    body = (char *)heap_caps_malloc(body_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (body == NULL) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    const int prefix_written = snprintf(body,
                                        body_capacity,
                                        "{\"model\":\"%s\",\"messages\":["
                                        "{\"role\":\"system\",\"content\":\"%s\"},"
                                        "{\"role\":\"user\",\"content\":["
                                        "{\"type\":\"text\",\"text\":\"%s\"},"
                                        "{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:image/jpeg;base64,",
                                        escaped_model,
                                        escaped_prompt,
                                        escaped_question);
    free(escaped_model);
    free(escaped_question);
    free(escaped_prompt);
    escaped_model = NULL;
    escaped_question = NULL;
    escaped_prompt = NULL;
    if (prefix_written != prefix_len) {
        err = ESP_ERR_INVALID_SIZE;
        goto cleanup;
    }
    size_t b64_written = 0;
    const int b64_ret = mbedtls_base64_encode((unsigned char *)body + prefix_written,
                                              b64_encoded_size + 1,
                                              &b64_written,
                                              jpeg,
                                              jpeg_len);
    free(jpeg);
    jpeg = NULL;
    if (b64_ret != 0 || b64_written != b64_encoded_size) {
        err = ESP_ERR_INVALID_SIZE;
        goto cleanup;
    }
    memcpy(body + prefix_written + b64_written, suffix, sizeof(suffix));
    const int body_len = (int)((size_t)prefix_written + b64_written + sizeof(suffix) - 1);
    if (!VISION_REQUEST_CURRENT() || esp_timer_get_time() >= deadline_us) {
        err = VISION_REQUEST_CURRENT() ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;
        goto cleanup;
    }

    response.data = (char *)heap_caps_calloc(1,
                                             CONFIG_CLOUD_VISION_MAX_RESPONSE_BYTES,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    response.capacity = CONFIG_CLOUD_VISION_MAX_RESPONSE_BYTES;
    if (response.data == NULL) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    err = deadline_remaining_ms(deadline_us, &remaining_ms);
    if (err != ESP_OK) {
        goto cleanup;
    }

    esp_http_client_config_t config = {
        .url = CONFIG_CLOUD_VISION_API_BASE_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = (int)remaining_ms,
        .event_handler = http_event_handler,
        .user_data = &response,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    client = esp_http_client_init(&config);
    if (client == NULL) {
        err = ESP_FAIL;
        goto cleanup;
    }

    err = esp_http_client_set_header(client, "Content-Type", "application/json");
    if (err == ESP_OK) {
        err = esp_http_client_set_header(client, "Accept", "application/json");
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_header(client, "Accept-Encoding", "identity");
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_header(client, "api-key", CONFIG_CLOUD_VISION_API_KEY);
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_post_field(client, body, body_len);
    }
    if (err != ESP_OK) {
        goto cleanup;
    }

    ESP_LOGI(TAG, "calling configured vision endpoint: snapshot=%" PRIu32 "x%" PRIu32
                  " jpeg=%u bytes",
             width, height, (unsigned)jpeg_len);
    active_client_set(client,
                      network_generation,
                      request_generation,
                      proactive,
                      proactive_generation);
    client_registered = true;
    if (!VISION_REQUEST_CURRENT()) {
        err = ESP_ERR_INVALID_STATE;
    } else {
        err = esp_http_client_perform(client);
    }
    active_client_clear(client);
    client_registered = false;
    status = esp_http_client_get_status_code(client);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "vision HTTP request failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    if (network_generation_get() != network_generation ||
        request_generation_get() != request_generation ||
        !proactive_request_is_current(proactive, proactive_generation)) {
        err = ESP_ERR_INVALID_STATE;
        goto cleanup;
    }
    if (esp_timer_get_time() >= deadline_us) {
        err = ESP_ERR_TIMEOUT;
        goto cleanup;
    }
    if (response.overflowed) {
        ESP_LOGE(TAG, "vision response exceeded configured limit=%d", CONFIG_CLOUD_VISION_MAX_RESPONSE_BYTES);
        err = ESP_ERR_INVALID_SIZE;
        goto cleanup;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGE(TAG, "vision HTTP status=%d", status);
        err = ESP_FAIL;
        goto cleanup;
    }

    err = extract_answer_text(response.data, answer_out);
    if (err == ESP_OK &&
        (esp_timer_get_time() >= deadline_us ||
         network_generation_get() != network_generation ||
         request_generation_get() != request_generation ||
         !proactive_request_is_current(proactive,
                                       proactive_generation))) {
        free(*answer_out);
        *answer_out = NULL;
        err = esp_timer_get_time() >= deadline_us
                  ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;
    }

cleanup:
    if (client_registered && client != NULL) {
        active_client_clear(client);
    }
    if (client != NULL) {
        esp_http_client_cleanup(client);
    }
    free(escaped_model);
    free(escaped_question);
    free(escaped_prompt);
    free(snapshot_pixels);
    free(jpeg);
    free(body);
    free(response.data);
    if (gate_acquired) {
        runtime_gate_leave_cloud_http("cloud_vision");
    }
#undef VISION_REQUEST_CURRENT
    return err;
}

static void vision_worker_task(void *arg)
{
    (void)arg;
    xEventGroupWaitBits(s_event_group,
                        CLOUD_VISION_WORKERS_START_BIT,
                        pdFALSE,
                        pdTRUE,
                        portMAX_DELAY);
    vision_task_arg_t request;
    while (true) {
        bool received = xQueueReceive(s_explicit_request_queue, &request, 0) == pdTRUE;
#if CONFIG_CLOUD_VISION_ENABLE_PROACTIVE_SCAN && CONFIG_CLOUD_VISION_PROACTIVE_UPLOAD_CONSENT
        if (!received) {
            received = xQueueReceive(s_proactive_request_queue, &request, 0) == pdTRUE;
        }
#endif
        if (!received) {
            received = xQueueReceive(s_explicit_request_queue,
                                     &request,
                                     pdMS_TO_TICKS(CLOUD_VISION_EXPLICIT_POLL_MS)) == pdTRUE;
#if CONFIG_CLOUD_VISION_ENABLE_PROACTIVE_SCAN && CONFIG_CLOUD_VISION_PROACTIVE_UPLOAD_CONSENT
            if (!received) {
                received = xQueueReceive(s_proactive_request_queue, &request, 0) == pdTRUE;
            }
#endif
        }
        if (!received) {
            continue;
        }

        s_worker_deadline_us = request.deadline_us;
        s_worker_network_generation = request.network_generation;
        s_worker_proactive = request.proactive;
        s_worker_proactive_generation = request.proactive_generation;
        __atomic_store_n(&s_worker_request_generation,
                         request.request_generation,
                         __ATOMIC_RELAXED);
        __atomic_store_n(&s_worker_busy, true, __ATOMIC_RELEASE);
        char *answer = NULL;
        esp_err_t err = ESP_OK;
        const int64_t remaining_us = request.deadline_us - esp_timer_get_time();
        if (remaining_us <= 0) {
            err = ESP_ERR_TIMEOUT;
        } else {
            const TickType_t wait_ticks = pdMS_TO_TICKS((remaining_us + 999) / 1000);
            const EventBits_t bits = xEventGroupWaitBits(s_event_group,
                                                         CLOUD_VISION_GOT_IP_BIT |
                                                             CLOUD_VISION_NETWORK_CANCEL_BIT,
                                                         pdFALSE,
                                                         pdFALSE,
                                                         wait_ticks);
            if ((bits & CLOUD_VISION_NETWORK_CANCEL_BIT) != 0 ||
                request.network_generation != network_generation_get() ||
                request.request_generation != request_generation_get() ||
                !proactive_request_is_current(request.proactive,
                                               request.proactive_generation)) {
                err = ESP_ERR_INVALID_STATE;
            } else if ((bits & CLOUD_VISION_GOT_IP_BIT) == 0 ||
                esp_timer_get_time() >= request.deadline_us) {
                err = ESP_ERR_TIMEOUT;
            } else {
                err = perform_vision_request(request.question,
                                             !request.proactive,
                                             request.deadline_us,
                                             request.network_generation,
                                             request.request_generation,
                                             request.proactive,
                                             request.proactive_generation,
                                             &answer);
            }
        }

        bool dispatch_lock_held = false;
        /* Success and failure delivery share the cancellation barrier. */
        const bool deliver_callback = begin_request_dispatch(&request,
                                                              &dispatch_lock_held);
        if (!deliver_callback && err == ESP_OK) {
            free(answer);
            answer = NULL;
            err = ESP_ERR_INVALID_STATE;
        }
        if (dispatch_lock_held) {
            xSemaphoreGive(s_explicit_dispatch_mutex);
        }
        __atomic_store_n(&s_worker_output_active, deliver_callback,
                         __ATOMIC_RELEASE);
        if (deliver_callback && err == ESP_OK &&
            cloud_vision_output_context_is_current()) {
            ESP_LOGI(TAG, "vision answer received: yes");
            voice_assistant_emit_answer(answer ? answer : "");
            if (request.callback && cloud_vision_output_context_is_current()) {
                request.callback(ESP_OK, answer ? answer : "", request.user_ctx);
            }
            if (request.emit_tts && cloud_vision_output_context_is_current()) {
                emit_tts_answer(answer, request.proactive);
            }
        } else if (deliver_callback &&
                   cloud_vision_output_context_is_current()) {
            ESP_LOGW(TAG, "vision request failed: %s", esp_err_to_name(err));
            if (request.callback) {
                request.callback(err, NULL, request.user_ctx);
            }
        }
        __atomic_store_n(&s_worker_output_active, false, __ATOMIC_RELEASE);

        free(answer);
        __atomic_store_n(&s_worker_busy, false, __ATOMIC_RELEASE);
        memset(&request, 0, sizeof(request));
    }
}

#if CONFIG_CLOUD_VISION_ENABLE_PROACTIVE_SCAN && CONFIG_CLOUD_VISION_PROACTIVE_UPLOAD_CONSENT
static bool cloud_vision_has_snapshot(void)
{
    SemaphoreHandle_t frame_mutex = frame_mutex_load();
    if (frame_mutex == NULL) {
        return false;
    }
    if (xSemaphoreTake(frame_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return false;
    }
    bool ready = s_have_snapshot && s_snapshot != NULL && s_snapshot_width > 0 && s_snapshot_height > 0;
    xSemaphoreGive(frame_mutex);
    return ready;
}

static void proactive_scan_task(void *arg)
{
    (void)arg;
    esp_err_t metrics_ret = runtime_metrics_register_task("vision_scan", xTaskGetCurrentTaskHandle());
    if (metrics_ret != ESP_OK) {
        ESP_LOGW(TAG, "failed to register proactive metrics: %s", esp_err_to_name(metrics_ret));
    }
    bool warned_missing_key = false;

    xEventGroupWaitBits(s_event_group, CLOUD_VISION_GOT_IP_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    runtime_gate_wait_yolo_warmup_done();
    ESP_LOGI(TAG, "proactive street scan started: interval_ms=%d",
             CONFIG_CLOUD_VISION_PROACTIVE_SCAN_INTERVAL_MS);

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(CONFIG_CLOUD_VISION_PROACTIVE_SCAN_INTERVAL_MS));

        if (CONFIG_CLOUD_VISION_API_KEY[0] == '\0') {
            if (!warned_missing_key) {
                ESP_LOGW(TAG, "proactive street scan disabled: CLOUD_VISION_API_KEY status=EMPTY");
                warned_missing_key = true;
            }
            continue;
        }
        if ((xEventGroupGetBits(s_event_group) & CLOUD_VISION_GOT_IP_BIT) == 0) {
            continue;
        }
        if (__atomic_load_n(&s_worker_busy, __ATOMIC_ACQUIRE) ||
            uxQueueMessagesWaiting(s_explicit_request_queue) > 0 ||
            uxQueueMessagesWaiting(s_proactive_request_queue) > 0 || speech_player_is_busy()) {
            ESP_LOGI(TAG, "proactive street scan skipped because audio or vision is busy");
            continue;
        }
        if (!cloud_vision_has_snapshot()) {
            ESP_LOGI(TAG, "proactive street scan skipped because no camera snapshot is ready");
            continue;
        }

        vision_task_arg_t request = {
            .callback = NULL,
            .user_ctx = NULL,
            .emit_tts = true,
            .proactive = true,
            .deadline_us = esp_timer_get_time() +
                           (int64_t)(CONFIG_CLOUD_VISION_HTTP_TIMEOUT_MS + CLOUD_VISION_JOB_GRACE_MS) * 1000,
        };
        strlcpy(request.question,
            "Proactive street scan: describe the most important environment information in the current camera image. "
            "If there is travel risk, clearly say what to do, such as slow down, keep left, or stop and confirm. "
            "If there is no obvious risk, still give the user a sense of the scene. "
            "Keep the answer short, in Chinese, and do not use a bullet list.",
            sizeof(request.question));
        esp_err_t ret = ESP_ERR_INVALID_STATE;
        request.network_generation = network_generation_get();
        request.request_generation = request_generation_get();
        request.proactive_generation = proactive_generation_get();
        ret = xQueueSend(s_proactive_request_queue, &request, 0) == pdTRUE
                  ? ESP_OK : ESP_ERR_NO_MEM;
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "queue proactive street scan failed: %s", esp_err_to_name(ret));
        }
    }
}

static void start_proactive_scan_task(void)
{
    if (s_proactive_scan_started) {
        return;
    }
    if (xTaskCreate(proactive_scan_task, "vision_scan", 4096, NULL, 2, NULL) == pdPASS) {
        s_proactive_scan_started = true;
    } else {
        ESP_LOGW(TAG, "failed to create proactive street scan task");
    }
}
#endif

static char *extract_question_from_detail(const char *detail_json)
{
    if (detail_json == NULL) {
        return NULL;
    }
    cJSON *root = cJSON_ParseWithOpts(detail_json, NULL, true);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return NULL;
    }
    const cJSON *question = get_unique_object_item(root, "question");
    if (!cJSON_IsString(question) || question->valuestring == NULL || question->valuestring[0] == '\0') {
        question = get_unique_object_item(root, "text");
    }
    char *copy = NULL;
    if (cJSON_IsString(question) && question->valuestring) {
        const size_t question_len = strnlen(question->valuestring,
                                            sizeof(((vision_task_arg_t *)0)->question));
        if (question_len > 0 && question_len < sizeof(((vision_task_arg_t *)0)->question)) {
            copy = (char *)heap_caps_malloc(question_len + 1,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (copy != NULL) {
                memcpy(copy, question->valuestring, question_len + 1);
            }
        }
    }
    cJSON_Delete(root);
    return copy;
}

static void voice_event_handler(const char *event, const char *detail_json, void *user_ctx)
{
    (void)user_ctx;
    if (event == NULL || strcmp(event, "capture_photo_request") != 0) {
        return;
    }
    char *question = extract_question_from_detail(detail_json);
    esp_err_t ret = cloud_vision_ask_current_frame_async(question ? question : "Please briefly describe the current camera image in Chinese, focusing on obstacles, people, vehicles, signs, and safe walking direction.");
    if (ret != ESP_OK && ret != ESP_ERR_NOT_SUPPORTED && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "queue vision question failed: %s", esp_err_to_name(ret));
    }
    free(question);
}

static void ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_data;
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        xEventGroupClearBits(s_event_group, CLOUD_VISION_NETWORK_CANCEL_BIT);
        xEventGroupSetBits(s_event_group, CLOUD_VISION_GOT_IP_BIT);
        ESP_LOGI(TAG, "network is ready for cloud vision requests");
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_LOST_IP) {
        xEventGroupClearBits(s_event_group, CLOUD_VISION_GOT_IP_BIT);
        if (s_explicit_request_queue != NULL) {
            xQueueReset(s_explicit_request_queue);
        }
#if CONFIG_CLOUD_VISION_ENABLE_PROACTIVE_SCAN && CONFIG_CLOUD_VISION_PROACTIVE_UPLOAD_CONSENT
        if (s_proactive_request_queue != NULL) {
            xQueueReset(s_proactive_request_queue);
        }
#endif
        __atomic_add_fetch(&s_network_generation, 1, __ATOMIC_RELEASE);
        xEventGroupSetBits(s_event_group, CLOUD_VISION_NETWORK_CANCEL_BIT);
        notify_cancel_worker(CLOUD_VISION_CANCEL_NETWORK_NOTIFICATION);
        ESP_LOGW(TAG, "network lost; active and queued vision jobs cancelled");
    }
}

esp_err_t cloud_vision_notify_network_stack_ready(void)
{
#if CONFIG_CLOUD_VISION_ENABLE
    if (s_ip_handler_registered) {
        return ESP_OK;
    }
    if (s_event_group == NULL) {
        s_event_group = xEventGroupCreate();
        ESP_RETURN_ON_FALSE(s_event_group != NULL, ESP_ERR_NO_MEM, TAG, "event group allocation failed");
    }
    esp_err_t ret = esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID,
                                                        ip_event_handler, NULL, NULL);
    if (ret == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "default event loop is not ready; IP handler registration deferred");
        return ret;
    }
    ESP_RETURN_ON_ERROR(ret, TAG, "register IP event handler failed");
    s_ip_handler_registered = true;
    ESP_LOGI(TAG, "cloud vision IP event handler registered");
#endif
    return ESP_OK;
}

esp_err_t cloud_vision_update_frame_rgb565(const uint16_t *pixels, uint32_t width, uint32_t height, size_t len)
{
#if CONFIG_CLOUD_VISION_ENABLE
    ESP_RETURN_ON_FALSE(pixels && width > 0 && height > 0, ESP_ERR_INVALID_ARG, TAG, "invalid frame");
    ESP_RETURN_ON_FALSE(width <= SIZE_MAX / height &&
                            (size_t)width * height <= SIZE_MAX / sizeof(uint16_t),
                        ESP_ERR_INVALID_SIZE, TAG, "frame dimensions overflow");
    const size_t input_bytes = (size_t)width * height * sizeof(uint16_t);
    ESP_RETURN_ON_FALSE(len >= input_bytes, ESP_ERR_INVALID_SIZE, TAG, "frame too small");

    SemaphoreHandle_t frame_mutex = frame_mutex_load();
    if (frame_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t scale = 1;
    uint32_t out_w = width;
    uint32_t out_h = height;
    if (out_w > CONFIG_CLOUD_VISION_MAX_WIDTH || out_h > CONFIG_CLOUD_VISION_MAX_HEIGHT) {
        const uint32_t scale_w = (width + CONFIG_CLOUD_VISION_MAX_WIDTH - 1) / CONFIG_CLOUD_VISION_MAX_WIDTH;
        const uint32_t scale_h = (height + CONFIG_CLOUD_VISION_MAX_HEIGHT - 1) / CONFIG_CLOUD_VISION_MAX_HEIGHT;
        scale = scale_w > scale_h ? scale_w : scale_h;
        out_w = width / scale;
        out_h = height / scale;
    }
    while ((uint64_t)out_w * out_h > CLOUD_VISION_MAX_SNAPSHOT_PIXELS) {
        scale++;
        out_w = width / scale;
        out_h = height / scale;
    }
    out_w &= ~1U;
    out_h &= ~1U;
    ESP_RETURN_ON_FALSE(out_w > 0 && out_h > 0, ESP_ERR_INVALID_SIZE, TAG, "snapshot dimensions are invalid");

    const size_t out_bytes = (size_t)out_w * out_h * sizeof(uint16_t);
    if (xSemaphoreTake(frame_mutex, 0) != pdTRUE) {
        return ESP_OK;
    }
    const int64_t now = esp_timer_get_time();
    if (s_last_snapshot_us != 0 &&
        now - s_last_snapshot_us < (int64_t)CONFIG_CLOUD_VISION_SNAPSHOT_MIN_INTERVAL_MS * 1000) {
        xSemaphoreGive(frame_mutex);
        return ESP_OK;
    }
    if (s_snapshot == NULL || s_snapshot_width != out_w || s_snapshot_height != out_h) {
        uint16_t *new_snapshot = (uint16_t *)heap_caps_malloc(out_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (new_snapshot == NULL) {
            xSemaphoreGive(frame_mutex);
            const int64_t log_now = esp_timer_get_time();
            if (log_now - s_last_snapshot_error_log_us > 5000000) {
                ESP_LOGW(TAG, "camera snapshot allocation failed: %" PRIu32 "x%" PRIu32
                              " bytes=%u free_internal=%u free_spiram=%u",
                         out_w,
                         out_h,
                         (unsigned)out_bytes,
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                s_last_snapshot_error_log_us = log_now;
            }
            return ESP_ERR_NO_MEM;
        }
        free(s_snapshot);
        s_snapshot = new_snapshot;
        s_snapshot_width = out_w;
        s_snapshot_height = out_h;
    }

    for (uint32_t y = 0; y < out_h; y++) {
        const uint32_t src_y = y * scale;
        for (uint32_t x = 0; x < out_w; x++) {
            const uint32_t src_x = x * scale;
            s_snapshot[(size_t)y * out_w + x] = pixels[(size_t)src_y * width + src_x];
        }
    }
    s_have_snapshot = true;
    s_last_snapshot_us = now;
    xSemaphoreGive(frame_mutex);
    return ESP_OK;
#else
    (void)pixels;
    (void)width;
    (void)height;
    (void)len;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t cloud_vision_ask_current_frame_async(const char *question)
{
#if CONFIG_CLOUD_VISION_ENABLE
    return cloud_vision_ask_current_frame_callback_async(question, NULL, NULL);
#else
    (void)question;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t cloud_vision_ask_current_frame_callback_async(const char *question,
                                                        cloud_vision_answer_cb_t callback,
                                                        void *user_ctx)
{
#if CONFIG_CLOUD_VISION_ENABLE
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "cloud vision is not initialized");
    ESP_RETURN_ON_FALSE(question && question[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty question");
    ESP_RETURN_ON_FALSE(s_explicit_request_queue != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "vision queue is not ready");

    const size_t question_len = strnlen(question, sizeof(((vision_task_arg_t *)0)->question));
    ESP_RETURN_ON_FALSE(question_len > 0 && question_len < sizeof(((vision_task_arg_t *)0)->question),
                        ESP_ERR_INVALID_SIZE, TAG, "vision question exceeds queue limit");

    cloud_vision_cancel_proactive_requests();

    vision_task_arg_t request = {
        .callback = callback,
        .user_ctx = user_ctx,
        .emit_tts = callback == NULL,
        .proactive = false,
        .deadline_us = esp_timer_get_time() +
                       (int64_t)(CONFIG_CLOUD_VISION_HTTP_TIMEOUT_MS + CLOUD_VISION_JOB_GRACE_MS) * 1000,
    };
    memcpy(request.question, question, question_len + 1);
    request.network_generation = network_generation_get();
    request.request_generation = request_generation_get();
    request.proactive_generation = proactive_generation_get();
    const BaseType_t queued = xQueueSend(s_explicit_request_queue, &request, 0);
    if (queued != pdTRUE) {
        ESP_LOGW(TAG, "cloud vision queue is full; dropping request");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
#else
    (void)question;
    (void)callback;
    (void)user_ctx;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

void cloud_vision_cancel_proactive_requests(void)
{
#if CONFIG_CLOUD_VISION_ENABLE && CONFIG_CLOUD_VISION_ENABLE_PROACTIVE_SCAN && \
    CONFIG_CLOUD_VISION_PROACTIVE_UPLOAD_CONSENT
    if (s_proactive_request_queue != NULL) {
        xQueueReset(s_proactive_request_queue);
    }
    __atomic_add_fetch(&s_proactive_generation, 1, __ATOMIC_RELEASE);
    notify_cancel_worker(CLOUD_VISION_CANCEL_PROACTIVE_NOTIFICATION);
#endif
}

static uint32_t cancel_all_requests_begin(void)
{
#if CONFIG_CLOUD_VISION_ENABLE
    if (s_explicit_request_queue != NULL) {
        xQueueReset(s_explicit_request_queue);
    }
#if CONFIG_CLOUD_VISION_ENABLE_PROACTIVE_SCAN && CONFIG_CLOUD_VISION_PROACTIVE_UPLOAD_CONSENT
    if (s_proactive_request_queue != NULL) {
        xQueueReset(s_proactive_request_queue);
    }
    __atomic_add_fetch(&s_proactive_generation, 1, __ATOMIC_RELEASE);
#endif
    const uint32_t generation =
        __atomic_add_fetch(&s_request_generation, 1, __ATOMIC_RELEASE);
    notify_cancel_worker(CLOUD_VISION_CANCEL_REQUESTS_NOTIFICATION |
                         CLOUD_VISION_CANCEL_PROACTIVE_NOTIFICATION);
    return generation;
#else
    return 0;
#endif
}

void cloud_vision_cancel_all_requests_async(void)
{
    (void)cancel_all_requests_begin();
}

bool cloud_vision_output_context_is_current(void)
{
#if CONFIG_CLOUD_VISION_ENABLE
    TaskHandle_t worker =
        __atomic_load_n(&s_vision_worker_task, __ATOMIC_ACQUIRE);
    if (worker == NULL || xTaskGetCurrentTaskHandle() != worker ||
        !__atomic_load_n(&s_worker_busy, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&s_worker_output_active, __ATOMIC_ACQUIRE)) {
        return false;
    }
    return esp_timer_get_time() < s_worker_deadline_us &&
           s_worker_network_generation == network_generation_get() &&
           __atomic_load_n(&s_worker_request_generation,
                           __ATOMIC_ACQUIRE) == request_generation_get() &&
           proactive_request_is_current(s_worker_proactive,
                                        s_worker_proactive_generation);
#else
    return false;
#endif
}

esp_err_t cloud_vision_cancel_all_requests_sync(uint32_t timeout_ms)
{
#if CONFIG_CLOUD_VISION_ENABLE
    if (__atomic_load_n(&s_vision_worker_task, __ATOMIC_ACQUIRE) ==
            xTaskGetCurrentTaskHandle() &&
        __atomic_load_n(&s_worker_busy, __ATOMIC_ACQUIRE)) {
        cloud_vision_cancel_all_requests_async();
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t generation = cancel_all_requests_begin();
    const int64_t deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (__atomic_load_n(&s_worker_busy, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&s_worker_request_generation, __ATOMIC_ACQUIRE) != generation) {
        if (timeout_ms == 0 || esp_timer_get_time() >= deadline_us) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }

    if (s_explicit_dispatch_mutex != NULL) {
        const int64_t remaining_us = deadline_us - esp_timer_get_time();
        if (remaining_us <= 0) {
            return ESP_ERR_TIMEOUT;
        }
        TickType_t wait_ticks = pdMS_TO_TICKS((remaining_us + 999) / 1000);
        if (wait_ticks == 0) {
            wait_ticks = 1;
        }
        if (xSemaphoreTake(s_explicit_dispatch_mutex, wait_ticks) != pdTRUE) {
            return ESP_ERR_TIMEOUT;
        }
        xSemaphoreGive(s_explicit_dispatch_mutex);
    }
    return ESP_OK;
#else
    (void)timeout_ms;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

void cloud_vision_cancel_all_requests(void)
{
    const esp_err_t err =
        cloud_vision_cancel_all_requests_sync(CLOUD_VISION_CANCEL_SYNC_DEFAULT_MS);
    if (err != ESP_OK && err != ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGW(TAG, "vision cancel barrier timed out: %s", esp_err_to_name(err));
    }
}

bool cloud_vision_is_configured(void)
{
#if CONFIG_CLOUD_VISION_ENABLE
    return CONFIG_CLOUD_VISION_API_BASE_URL[0] != '\0' &&
           CONFIG_CLOUD_VISION_MODEL[0] != '\0' &&
           CONFIG_CLOUD_VISION_API_KEY[0] != '\0';
#else
    return false;
#endif
}

esp_err_t cloud_vision_prepare_frame_store(void)
{
#if CONFIG_CLOUD_VISION_ENABLE
    if (frame_mutex_load() != NULL) {
        return ESP_OK;
    }
    SemaphoreHandle_t created = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(created != NULL, ESP_ERR_NO_MEM, TAG,
                        "frame mutex allocation failed");
    SemaphoreHandle_t expected = NULL;
    if (!__atomic_compare_exchange_n(&s_frame_mutex, &expected, created, false,
                                     __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        vSemaphoreDelete(created);
    }
    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

static void frame_router_task(void *arg)
{
    (void)arg;
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (s_frame_router_mutex == NULL ||
            xSemaphoreTake(s_frame_router_mutex, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (s_frame_router_pending) {
            s_frame_router_pending = false;
            (void)cloud_vision_update_frame_rgb565(
                (const uint16_t *)s_frame_router_buffer,
                s_frame_router_width,
                s_frame_router_height,
                s_frame_router_bytes);
        }
        xSemaphoreGive(s_frame_router_mutex);
    }
}

esp_err_t cloud_vision_prepare_frame_router_rgb565(uint32_t width, uint32_t height)
{
#if CONFIG_CLOUD_VISION_ENABLE
    ESP_RETURN_ON_FALSE(width > 0 && height > 0 && width <= SIZE_MAX / height &&
                            (size_t)width * height <= SIZE_MAX / sizeof(uint16_t),
                        ESP_ERR_INVALID_SIZE, TAG, "frame router dimensions overflow");
    ESP_RETURN_ON_ERROR(cloud_vision_prepare_frame_store(), TAG,
                        "prepare frame store failed");
    const size_t bytes = (size_t)width * height * sizeof(uint16_t);
    if (s_frame_router_buffer != NULL) {
        return s_frame_router_width == width && s_frame_router_height == height
                   ? ESP_OK : ESP_ERR_INVALID_STATE;
    }

    SemaphoreHandle_t router_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(router_mutex != NULL, ESP_ERR_NO_MEM, TAG,
                        "frame router mutex allocation failed");
    uint8_t *router_buffer = (uint8_t *)heap_caps_aligned_alloc(
        16, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (router_buffer == NULL) {
        vSemaphoreDelete(router_mutex);
        return ESP_ERR_NO_MEM;
    }

    s_frame_router_mutex = router_mutex;
    s_frame_router_buffer = router_buffer;
    s_frame_router_bytes = bytes;
    s_frame_router_width = width;
    s_frame_router_height = height;
    if (xTaskCreate(frame_router_task, "vision_router", 4096, NULL, 2,
                    &s_frame_router_task) != pdPASS) {
        s_frame_router_task = NULL;
        s_frame_router_mutex = NULL;
        s_frame_router_buffer = NULL;
        s_frame_router_bytes = 0;
        s_frame_router_width = 0;
        s_frame_router_height = 0;
        free(router_buffer);
        vSemaphoreDelete(router_mutex);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
#else
    (void)width;
    (void)height;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t cloud_vision_submit_frame_rgb565(const uint16_t *pixels, uint32_t width,
                                           uint32_t height, size_t len)
{
#if CONFIG_CLOUD_VISION_ENABLE
    if (pixels == NULL || s_frame_router_mutex == NULL ||
        s_frame_router_task == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_RETURN_ON_FALSE(width == s_frame_router_width &&
                            height == s_frame_router_height &&
                            len >= s_frame_router_bytes,
                        ESP_ERR_INVALID_SIZE, TAG, "frame router input mismatch");
    const int64_t now_us = esp_timer_get_time();
    if (now_us < s_frame_router_next_submit_us ||
        xSemaphoreTake(s_frame_router_mutex, 0) != pdTRUE) {
        return ESP_OK;
    }
    memcpy(s_frame_router_buffer, pixels, s_frame_router_bytes);
    s_frame_router_pending = true;
    s_frame_router_next_submit_us =
        now_us + (int64_t)CONFIG_CLOUD_VISION_SNAPSHOT_MIN_INTERVAL_MS * 1000;
    xSemaphoreGive(s_frame_router_mutex);
    xTaskNotifyGive(s_frame_router_task);
    return ESP_OK;
#else
    (void)pixels;
    (void)width;
    (void)height;
    (void)len;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t cloud_vision_init(void)
{
#if CONFIG_CLOUD_VISION_ENABLE
    if (s_initialized) {
        return ESP_OK;
    }

    bool created_event_group = false;
    bool created_client_mutex = false;
    bool created_explicit_dispatch_mutex = false;
    bool created_explicit_queue = false;
    bool created_proactive_queue = false;
    TaskHandle_t cancel_worker = NULL;
    TaskHandle_t vision_worker = NULL;
    esp_err_t err = ESP_OK;

    if (s_event_group == NULL) {
        s_event_group = xEventGroupCreate();
        if (s_event_group == NULL) {
            return ESP_ERR_NO_MEM;
        }
        created_event_group = true;
    }
    if (frame_mutex_load() == NULL) {
        err = cloud_vision_prepare_frame_store();
        if (err != ESP_OK) {
            goto cleanup;
        }
    }
    if (s_client_mutex == NULL) {
        s_client_mutex = xSemaphoreCreateMutex();
        if (s_client_mutex == NULL) {
            err = ESP_ERR_NO_MEM;
            goto cleanup;
        }
        created_client_mutex = true;
    }
    if (s_explicit_dispatch_mutex == NULL) {
        s_explicit_dispatch_mutex = xSemaphoreCreateMutex();
        if (s_explicit_dispatch_mutex == NULL) {
            err = ESP_ERR_NO_MEM;
            goto cleanup;
        }
        created_explicit_dispatch_mutex = true;
    }
    if (s_explicit_request_queue == NULL) {
        s_explicit_request_queue = xQueueCreate(CLOUD_VISION_QUEUE_LENGTH, sizeof(vision_task_arg_t));
        if (s_explicit_request_queue == NULL) {
            err = ESP_ERR_NO_MEM;
            goto cleanup;
        }
        created_explicit_queue = true;
    }
#if CONFIG_CLOUD_VISION_ENABLE_PROACTIVE_SCAN && CONFIG_CLOUD_VISION_PROACTIVE_UPLOAD_CONSENT
    if (s_proactive_request_queue == NULL) {
        s_proactive_request_queue = xQueueCreate(CLOUD_VISION_PROACTIVE_QUEUE_LENGTH,
                                                 sizeof(vision_task_arg_t));
        if (s_proactive_request_queue == NULL) {
            err = ESP_ERR_NO_MEM;
            goto cleanup;
        }
        created_proactive_queue = true;
    }
#endif

    xEventGroupClearBits(s_event_group, CLOUD_VISION_WORKERS_START_BIT);
    __atomic_store_n(&s_worker_busy, false, __ATOMIC_RELEASE);
    __atomic_store_n(&s_worker_output_active, false, __ATOMIC_RELEASE);
    __atomic_store_n(&s_worker_request_generation, 0, __ATOMIC_RELEASE);
    if (xTaskCreate(cancel_worker_task,
                    "vision_cancel",
                    4096,
                    NULL,
                    4,
                    &cancel_worker) != pdPASS) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    if (xTaskCreate(vision_worker_task,
                    "cloud_vision_worker",
                    12288,
                    NULL,
                    3,
                    &vision_worker) != pdPASS) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    __atomic_store_n(&s_vision_worker_task, vision_worker, __ATOMIC_RELEASE);

    esp_err_t register_ret = cloud_vision_notify_network_stack_ready();
    if (register_ret != ESP_OK && register_ret != ESP_ERR_INVALID_STATE) {
        err = register_ret;
        goto cleanup;
    }

    esp_err_t metrics_ret = runtime_metrics_register_task("vision_cancel", cancel_worker);
    if (metrics_ret != ESP_OK) {
        ESP_LOGW(TAG, "failed to register cancel worker metrics: %s", esp_err_to_name(metrics_ret));
    }
    metrics_ret = runtime_metrics_register_task("cloud_vision", vision_worker);
    if (metrics_ret != ESP_OK) {
        ESP_LOGW(TAG, "failed to register request worker metrics: %s", esp_err_to_name(metrics_ret));
    }

    __atomic_store_n(&s_cancel_worker_task, cancel_worker, __ATOMIC_RELEASE);
    voice_assistant_register_event_handler(voice_event_handler, NULL);
    s_initialized = true;
    xEventGroupSetBits(s_event_group, CLOUD_VISION_WORKERS_START_BIT);
#if CONFIG_CLOUD_VISION_ENABLE_PROACTIVE_SCAN && CONFIG_CLOUD_VISION_PROACTIVE_UPLOAD_CONSENT
    start_proactive_scan_task();
#elif CONFIG_CLOUD_VISION_ENABLE_PROACTIVE_SCAN
    ESP_LOGW(TAG, "proactive vision disabled: user consent status=EMPTY");
#endif
    ESP_LOGI(TAG, "cloud vision client ready: workers=1 explicit_queue=%d proactive_queue=%d response_limit=%d",
             CLOUD_VISION_QUEUE_LENGTH,
#if CONFIG_CLOUD_VISION_ENABLE_PROACTIVE_SCAN && CONFIG_CLOUD_VISION_PROACTIVE_UPLOAD_CONSENT
             CLOUD_VISION_PROACTIVE_QUEUE_LENGTH,
#else
             0,
#endif
             CONFIG_CLOUD_VISION_MAX_RESPONSE_BYTES);

    return ESP_OK;

cleanup:
    __atomic_store_n(&s_cancel_worker_task, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_vision_worker_task, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_worker_busy, false, __ATOMIC_RELEASE);
    __atomic_store_n(&s_worker_output_active, false, __ATOMIC_RELEASE);
    __atomic_store_n(&s_worker_request_generation, 0, __ATOMIC_RELEASE);
    if (vision_worker != NULL) {
        vTaskDelete(vision_worker);
    }
    if (cancel_worker != NULL) {
        vTaskDelete(cancel_worker);
    }
#if CONFIG_CLOUD_VISION_ENABLE_PROACTIVE_SCAN && CONFIG_CLOUD_VISION_PROACTIVE_UPLOAD_CONSENT
    if (created_proactive_queue) {
        vQueueDelete(s_proactive_request_queue);
        s_proactive_request_queue = NULL;
    }
#else
    (void)created_proactive_queue;
#endif
    if (created_explicit_queue) {
        vQueueDelete(s_explicit_request_queue);
        s_explicit_request_queue = NULL;
    }
    if (created_explicit_dispatch_mutex) {
        vSemaphoreDelete(s_explicit_dispatch_mutex);
        s_explicit_dispatch_mutex = NULL;
    }
    if (created_client_mutex) {
        vSemaphoreDelete(s_client_mutex);
        s_client_mutex = NULL;
    }
    if (created_event_group) {
        vEventGroupDelete(s_event_group);
        s_event_group = NULL;
    }
    ESP_LOGE(TAG, "cloud vision initialization failed: %s", esp_err_to_name(err));
    return err;
#endif
    return ESP_OK;
}
