#include "cloud_audio.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "cloud_llm.h"
#include "cloud_vision.h"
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
#include "sdkconfig.h"
#include "speech_player.h"
#include "speech_semantics.h"
#include "runtime_gate.h"
#include "runtime_metrics.h"
#include "voice_assistant.h"
#include "voice_input.h"

static const char *TAG = "cloud_audio";
static const EventBits_t CLOUD_AUDIO_GOT_IP_BIT = BIT0;
static bool s_initialized;
static bool s_ip_handler_registered;
static esp_event_handler_instance_t s_ip_handler_instance;
static EventGroupHandle_t s_event_group;
static QueueHandle_t s_tts_queue;
static TaskHandle_t s_tts_worker_task;
static QueueHandle_t s_record_queue;
static TaskHandle_t s_record_worker_task;
static TaskHandle_t s_cancel_worker_task;
static volatile bool s_voice_chain_active;
static volatile bool s_microphone_capture_active;
static volatile int s_tts_pending_count;
static volatile int s_voice_chain_tts_pending_count;
static bool s_auto_wake_listen_task_started;
static bool s_explicit_record_pending;
static portMUX_TYPE s_state_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_tts_cancel_generation;
static uint32_t s_tts_priority_cancel_generation[CLOUD_AUDIO_TTS_PRIORITY_USER + 1];
static uint32_t s_record_cancel_generation;
static uint32_t s_voice_chain_generation = 1;
static SemaphoreHandle_t s_http_client_mutex;
static SemaphoreHandle_t s_tts_queue_mutex;
static SemaphoreHandle_t s_network_dispatch_mutex;
static SemaphoreHandle_t s_record_callback_mutex;
static esp_http_client_handle_t s_active_tts_client;
static esp_http_client_handle_t s_active_record_client;
static uint32_t s_active_tts_cancel_generation;
static uint32_t s_active_tts_priority_cancel_generation;
static cloud_audio_tts_priority_t s_active_tts_priority;
static uint32_t s_active_record_cancel_generation;

#define CLOUD_AUDIO_TTS_QUEUE_DEPTH 4
#define CLOUD_AUDIO_TTS_TASK_STACK_SIZE 8192
#define CLOUD_AUDIO_TTS_TASK_PRIORITY 4
#define CLOUD_AUDIO_RECORD_QUEUE_DEPTH 1
#define CLOUD_AUDIO_RECORD_TASK_STACK_SIZE 8192
#define CLOUD_AUDIO_RECORD_TASK_PRIORITY 4
#define CLOUD_AUDIO_CANCEL_TASK_STACK_SIZE 4096
#define CLOUD_AUDIO_CANCEL_TASK_PRIORITY 5
#define CLOUD_AUDIO_CANCEL_RECORD_HTTP_BIT BIT0
#define CLOUD_AUDIO_CANCEL_TTS_HTTP_BIT BIT1
#define CLOUD_AUDIO_MAX_TRANSCRIPT_BYTES 4096
#define CLOUD_AUDIO_TTS_MAX_METADATA_BYTES 16384

#ifndef CONFIG_CLOUD_AUDIO_HTTP_TIMEOUT_MS
#define CONFIG_CLOUD_AUDIO_HTTP_TIMEOUT_MS 45000
#endif
#ifndef CONFIG_CLOUD_AUDIO_ASR_MAX_RESPONSE_BYTES
#define CONFIG_CLOUD_AUDIO_ASR_MAX_RESPONSE_BYTES 16384
#endif
#ifndef CONFIG_CLOUD_AUDIO_TTS_MAX_RESPONSE_BYTES
#define CONFIG_CLOUD_AUDIO_TTS_MAX_RESPONSE_BYTES 262144
#endif
#ifndef CONFIG_CLOUD_AUDIO_TTS_TTL_MS
#define CONFIG_CLOUD_AUDIO_TTS_TTL_MS 15000
#endif
#ifndef CONFIG_CLOUD_AUDIO_HTTP_LOCK_TIMEOUT_MS
#define CONFIG_CLOUD_AUDIO_HTTP_LOCK_TIMEOUT_MS 5000
#endif
#ifndef CONFIG_CLOUD_AUDIO_ASR_JOB_TTL_MS
#define CONFIG_CLOUD_AUDIO_ASR_JOB_TTL_MS 20000
#endif
#ifndef CONFIG_CLOUD_AUDIO_MAX_PCM_BYTES
#define CONFIG_CLOUD_AUDIO_MAX_PCM_BYTES 131072
#endif
#ifndef CONFIG_CLOUD_AUDIO_MIC_RECORD_MS
#define CONFIG_CLOUD_AUDIO_MIC_RECORD_MS 3000
#endif
#ifndef CONFIG_CLOUD_AUDIO_MIC_ASR_MODEL
#define CONFIG_CLOUD_AUDIO_MIC_ASR_MODEL "mimo-v2.5-asr"
#endif
#ifndef CONFIG_CLOUD_AUDIO_WAKE_PHRASE
#define CONFIG_CLOUD_AUDIO_WAKE_PHRASE "\u6211\u60f3\u95ee"
#endif
#ifndef CONFIG_CLOUD_AUDIO_ENABLE_AUTO_WAKE_LISTEN
#define CONFIG_CLOUD_AUDIO_ENABLE_AUTO_WAKE_LISTEN 0
#endif
#ifndef CONFIG_CLOUD_AUDIO_PROACTIVE_UPLOAD_CONSENT
#define CONFIG_CLOUD_AUDIO_PROACTIVE_UPLOAD_CONSENT 0
#endif
#ifndef CONFIG_CLOUD_AUDIO_WAKE_LISTEN_INTERVAL_MS
#define CONFIG_CLOUD_AUDIO_WAKE_LISTEN_INTERVAL_MS 1000
#endif
#ifndef CONFIG_CLOUD_AUDIO_WAKE_LISTEN_RECORD_MS
#define CONFIG_CLOUD_AUDIO_WAKE_LISTEN_RECORD_MS CONFIG_CLOUD_AUDIO_MIC_RECORD_MS
#endif
#ifndef CONFIG_CLOUD_AUDIO_WAKE_LISTEN_SILENCE_MS
#define CONFIG_CLOUD_AUDIO_WAKE_LISTEN_SILENCE_MS 1000
#endif
#ifndef CONFIG_CLOUD_AUDIO_WAKE_LISTEN_MAX_EXTRA_MS
#define CONFIG_CLOUD_AUDIO_WAKE_LISTEN_MAX_EXTRA_MS 10000
#endif
#ifndef CONFIG_CLOUD_AUDIO_WAKE_LISTEN_SILENCE_THRESHOLD
#define CONFIG_CLOUD_AUDIO_WAKE_LISTEN_SILENCE_THRESHOLD 700
#endif

#define CLOUD_AUDIO_AUTO_WAKE_ENABLED                                                   \
    (CONFIG_CLOUD_AUDIO_ENABLE_MIC_UPLOAD && CONFIG_CLOUD_AUDIO_ENABLE_AUTO_WAKE_LISTEN && \
     CONFIG_CLOUD_AUDIO_PROACTIVE_UPLOAD_CONSENT)

typedef enum {
    HTTP_CONTENT_TYPE_UNKNOWN = 0,
    HTTP_CONTENT_TYPE_JSON,
    HTTP_CONTENT_TYPE_EVENT_STREAM,
    HTTP_CONTENT_TYPE_AUDIO,
    HTTP_CONTENT_TYPE_BINARY,
    HTTP_CONTENT_TYPE_UNSUPPORTED,
} http_content_type_t;

typedef enum {
    TTS_SOURCE_GUARD_NONE = 0,
    TTS_SOURCE_GUARD_CLOUD_LLM,
    TTS_SOURCE_GUARD_CLOUD_VISION,
} tts_source_guard_t;

typedef struct {
    char *data;
    int len;
    int capacity;
    bool overflow;
    bool is_tts;
    uint32_t cancel_generation;
    http_content_type_t content_type;
    cloud_audio_tts_priority_t tts_priority;
    uint32_t priority_cancel_generation;
} http_buffer_t;

typedef struct {
    int16_t *data;
    size_t samples;
    size_t capacity;
} pcm_buffer_t;

typedef struct {
    char text[384];
    uint32_t cancel_generation;
    uint32_t priority_cancel_generation;
    TickType_t queued_at;
    int64_t deadline_us;
    cloud_audio_tts_priority_t priority;
    bool interrupt;
    bool voice_chain;
    uint32_t voice_chain_generation;
} tts_task_arg_t;

typedef struct {
    uint32_t duration_ms;
    cloud_audio_text_cb_t callback;
    void *user_ctx;
    bool prompt_on_missing_wake;
    uint32_t cancel_generation;
    uint32_t voice_chain_generation;
    int64_t deadline_us;
} record_task_arg_t;

typedef struct {
    uint32_t cancel_generation;
    uint32_t priority_cancel_generation;
    cloud_audio_tts_priority_t priority;
    int64_t deadline_us;
} tts_gate_cancel_ctx_t;

typedef struct {
    uint32_t cancel_generation;
    int64_t deadline_us;
} record_gate_cancel_ctx_t;

static esp_err_t enqueue_tts_request(const char *text, bool voice_chain,
                                     uint32_t voice_chain_generation,
                                     cloud_audio_tts_priority_t priority,
                                     bool interrupt, uint32_t ttl_ms,
                                     tts_source_guard_t source_guard);
static esp_err_t enqueue_tts_request_online(const char *text, bool voice_chain,
                                            uint32_t voice_chain_generation,
                                            cloud_audio_tts_priority_t priority,
                                            bool interrupt, uint32_t ttl_ms,
                                            tts_source_guard_t source_guard);

static bool tts_source_guard_is_current(tts_source_guard_t source_guard)
{
    if (source_guard == TTS_SOURCE_GUARD_CLOUD_LLM) {
        return cloud_llm_output_context_is_current();
    }
    if (source_guard == TTS_SOURCE_GUARD_CLOUD_VISION) {
        return cloud_vision_output_context_is_current();
    }
    return true;
}

static uint32_t next_nonzero_generation(uint32_t generation)
{
    generation++;
    return generation == 0 ? 1 : generation;
}

static bool voice_chain_is_current(uint32_t generation)
{
    bool current;
    portENTER_CRITICAL(&s_state_lock);
    current = s_voice_chain_active && generation != 0 &&
              generation == s_voice_chain_generation;
    portEXIT_CRITICAL(&s_state_lock);
    return current;
}

static bool voice_chain_active(void)
{
    bool active;
    portENTER_CRITICAL(&s_state_lock);
    active = s_voice_chain_active;
    portEXIT_CRITICAL(&s_state_lock);
    return active;
}

static void voice_chain_release(uint32_t generation)
{
    portENTER_CRITICAL(&s_state_lock);
    if (s_voice_chain_active && generation != 0 &&
        generation == s_voice_chain_generation) {
        s_voice_chain_tts_pending_count = 0;
        s_voice_chain_active = false;
    }
    portEXIT_CRITICAL(&s_state_lock);
}

static uint32_t begin_voice_chain_locked(void)
{
    s_voice_chain_generation = next_nonzero_generation(s_voice_chain_generation);
    s_voice_chain_tts_pending_count = 0;
    s_voice_chain_active = true;
    return s_voice_chain_generation;
}

static void cancel_voice_chain_locked(void)
{
    s_voice_chain_generation = next_nonzero_generation(s_voice_chain_generation);
    s_voice_chain_tts_pending_count = 0;
    s_voice_chain_active = false;
}

static uint32_t tts_cancel_generation(void)
{
    uint32_t generation;
    portENTER_CRITICAL(&s_state_lock);
    generation = s_tts_cancel_generation;
    portEXIT_CRITICAL(&s_state_lock);
    return generation;
}

static uint32_t record_cancel_generation(void)
{
    uint32_t generation;
    portENTER_CRITICAL(&s_state_lock);
    generation = s_record_cancel_generation;
    portEXIT_CRITICAL(&s_state_lock);
    return generation;
}

static uint32_t tts_priority_cancel_generation(cloud_audio_tts_priority_t priority)
{
    uint32_t generation = 0;
    portENTER_CRITICAL(&s_state_lock);
    if (priority >= CLOUD_AUDIO_TTS_PRIORITY_BACKGROUND &&
        priority <= CLOUD_AUDIO_TTS_PRIORITY_USER) {
        generation = s_tts_priority_cancel_generation[priority];
    }
    portEXIT_CRITICAL(&s_state_lock);
    return generation;
}

static bool is_tts_cancelled(uint32_t generation)
{
    return generation != tts_cancel_generation();
}

static bool is_tts_request_cancelled(uint32_t generation,
                                     cloud_audio_tts_priority_t priority,
                                     uint32_t priority_generation)
{
    return is_tts_cancelled(generation) ||
           priority_generation != tts_priority_cancel_generation(priority);
}

static bool is_record_cancelled(uint32_t generation)
{
    return generation != record_cancel_generation();
}

static bool tts_item_expired(const tts_task_arg_t *item)
{
    return item == NULL || item->deadline_us <= 0 || esp_timer_get_time() >= item->deadline_us;
}

static bool tts_item_cancelled(const tts_task_arg_t *item)
{
    return item == NULL ||
           is_tts_request_cancelled(item->cancel_generation, item->priority,
                                    item->priority_cancel_generation) ||
           (item->voice_chain && !voice_chain_is_current(item->voice_chain_generation));
}

static bool checked_size_add(size_t left, size_t right, size_t *out)
{
    if (out == NULL || left > SIZE_MAX - right) {
        return false;
    }
    *out = left + right;
    return true;
}

static bool checked_size_mul(size_t left, size_t right, size_t *out)
{
    if (out == NULL || (left != 0 && right > SIZE_MAX / left)) {
        return false;
    }
    *out = left * right;
    return true;
}

static bool tts_gate_cancelled(void *user_ctx)
{
    const tts_gate_cancel_ctx_t *ctx = (const tts_gate_cancel_ctx_t *)user_ctx;
    return ctx == NULL || ctx->deadline_us <= 0 ||
           esp_timer_get_time() >= ctx->deadline_us ||
           is_tts_request_cancelled(ctx->cancel_generation, ctx->priority,
                                    ctx->priority_cancel_generation);
}

static bool record_gate_cancelled(void *user_ctx)
{
    const record_gate_cancel_ctx_t *ctx = (const record_gate_cancel_ctx_t *)user_ctx;
    return ctx == NULL || ctx->deadline_us <= 0 ||
           esp_timer_get_time() >= ctx->deadline_us ||
           is_record_cancelled(ctx->cancel_generation);
}

static esp_err_t tts_memory_budget(size_t *peak_bytes,
                                   size_t *largest_allocation_bytes)
{
    ESP_RETURN_ON_FALSE(peak_bytes != NULL && largest_allocation_bytes != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "missing TTS memory budget output");
    const size_t response_bytes = (size_t)CONFIG_CLOUD_AUDIO_TTS_MAX_RESPONSE_BYTES + 1U;
    size_t peak = 0;
    if (!checked_size_mul(response_bytes, 4U, &peak) ||
        !checked_size_add(peak, 64U * 1024U, &peak)) {
        return ESP_ERR_INVALID_SIZE;
    }
    *peak_bytes = peak;
    *largest_allocation_bytes = response_bytes;
    return ESP_OK;
}

static esp_err_t asr_memory_budget(size_t samples,
                                   size_t *peak_bytes,
                                   size_t *largest_allocation_bytes)
{
    ESP_RETURN_ON_FALSE(peak_bytes != NULL && largest_allocation_bytes != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "missing ASR memory budget output");
    size_t pcm_bytes = 0;
    size_t wav_bytes = 0;
    size_t rounded_wav = 0;
    size_t encoded_bytes = 0;
    size_t body_bytes = 0;
    size_t response_bytes = (size_t)CONFIG_CLOUD_AUDIO_ASR_MAX_RESPONSE_BYTES + 1U;
    if (!checked_size_mul(samples, sizeof(int16_t), &pcm_bytes) ||
        !checked_size_add(pcm_bytes, 44U, &wav_bytes) ||
        !checked_size_add(wav_bytes, 2U, &rounded_wav) ||
        !checked_size_mul(rounded_wav / 3U, 4U, &encoded_bytes) ||
        !checked_size_add(encoded_bytes, 1024U, &body_bytes)) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t peak = 0;
    if (!checked_size_add(peak, wav_bytes, &peak) ||
        !checked_size_add(peak, encoded_bytes, &peak) ||
        !checked_size_add(peak, body_bytes, &peak) ||
        !checked_size_add(peak, response_bytes, &peak) ||
        !checked_size_add(peak, 64U * 1024U, &peak)) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t largest = body_bytes > response_bytes ? body_bytes : response_bytes;
    if (wav_bytes > largest) {
        largest = wav_bytes;
    }
    *peak_bytes = peak;
    *largest_allocation_bytes = largest;
    return ESP_OK;
}

static esp_err_t deadline_remaining_ms(int64_t deadline_us, uint32_t *remaining_ms)
{
    ESP_RETURN_ON_FALSE(remaining_ms != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "missing deadline output");
    const int64_t remaining_us = deadline_us - esp_timer_get_time();
    if (remaining_us <= 0) {
        *remaining_ms = 0;
        return ESP_ERR_TIMEOUT;
    }
    const uint64_t rounded_ms = ((uint64_t)remaining_us + 999U) / 1000U;
    *remaining_ms = rounded_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)rounded_ms;
    return ESP_OK;
}

static bool try_claim_microphone_capture(void)
{
    bool claimed = false;
    portENTER_CRITICAL(&s_state_lock);
    if (!s_microphone_capture_active) {
        s_microphone_capture_active = true;
        claimed = true;
    }
    portEXIT_CRITICAL(&s_state_lock);
    return claimed;
}

static void release_microphone_capture_claim(void)
{
    portENTER_CRITICAL(&s_state_lock);
    s_microphone_capture_active = false;
    portEXIT_CRITICAL(&s_state_lock);
}

static bool microphone_capture_active(void)
{
    bool active;
    portENTER_CRITICAL(&s_state_lock);
    active = s_microphone_capture_active;
    portEXIT_CRITICAL(&s_state_lock);
    return active;
}

static bool cancel_active_http_request(bool tts)
{
    if (s_http_client_mutex == NULL) {
        return true;
    }
    if (xSemaphoreTake(s_http_client_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    esp_http_client_handle_t client = tts ? s_active_tts_client : s_active_record_client;
    const uint32_t active_generation = tts ? s_active_tts_cancel_generation
                                           : s_active_record_cancel_generation;
    const uint32_t current_generation = tts ? tts_cancel_generation()
                                            : record_cancel_generation();
    bool completed = true;
    const bool stale_priority = tts &&
        s_active_tts_priority_cancel_generation !=
            tts_priority_cancel_generation(s_active_tts_priority);
    if (client != NULL && (active_generation != current_generation || stale_priority)) {
        esp_err_t err = esp_http_client_cancel_request(client);
        if (err == ESP_ERR_INVALID_STATE) {
            // The client may have been registered just before perform() starts.
            // Retry while this exact stale generation remains active.
            completed = false;
        } else if (err != ESP_OK) {
            ESP_LOGW(TAG, "cancel active %s HTTP request failed: %s",
                     tts ? "TTS" : "ASR", esp_err_to_name(err));
        }
    }
    xSemaphoreGive(s_http_client_mutex);
    return completed;
}

static void cancel_worker_task(void *arg)
{
    (void)arg;
    runtime_metrics_register_task("cloud_cancel", xTaskGetCurrentTaskHandle());
    while (true) {
        uint32_t bits = 0;
        if (xTaskNotifyWait(0, UINT32_MAX, &bits, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if ((bits & CLOUD_AUDIO_CANCEL_RECORD_HTTP_BIT) != 0) {
            while (!cancel_active_http_request(false)) {
                vTaskDelay(pdMS_TO_TICKS(1));
            }
        }
        if ((bits & CLOUD_AUDIO_CANCEL_TTS_HTTP_BIT) != 0) {
            while (!cancel_active_http_request(true)) {
                vTaskDelay(pdMS_TO_TICKS(1));
            }
        }
    }
}

static void notify_cancel_worker(uint32_t bits)
{
    if (s_cancel_worker_task != NULL && bits != 0) {
        xTaskNotify(s_cancel_worker_task, bits, eSetBits);
    }
}

static void cloud_audio_cancel_pending_tts_nonblocking(bool cancel_voice_chain)
{
    portENTER_CRITICAL(&s_state_lock);
    s_tts_cancel_generation = next_nonzero_generation(s_tts_cancel_generation);
    s_tts_pending_count = 0;
    s_voice_chain_tts_pending_count = 0;
    if (cancel_voice_chain) {
        cancel_voice_chain_locked();
    }
    portEXIT_CRITICAL(&s_state_lock);
    if (s_tts_queue != NULL) {
        xQueueReset(s_tts_queue);
    }
    notify_cancel_worker(CLOUD_AUDIO_CANCEL_TTS_HTTP_BIT);
}

static uint32_t cloud_audio_cancel_all_nonblocking(void)
{
    /* Invalidate cloud producers before advancing the audio admission epoch. */
    cloud_llm_cancel_all_requests();
    cloud_vision_cancel_all_requests_async();
    uint32_t record_generation = 0;
    portENTER_CRITICAL(&s_state_lock);
    s_record_cancel_generation = next_nonzero_generation(s_record_cancel_generation);
    record_generation = s_record_cancel_generation;
    s_tts_cancel_generation = next_nonzero_generation(s_tts_cancel_generation);
    s_tts_pending_count = 0;
    s_voice_chain_tts_pending_count = 0;
    s_explicit_record_pending = false;
    cancel_voice_chain_locked();
    portEXIT_CRITICAL(&s_state_lock);
    if (s_record_queue != NULL) {
        xQueueReset(s_record_queue);
    }
    if (s_tts_queue != NULL) {
        xQueueReset(s_tts_queue);
    }
    voice_input_cancel_read();
    (void)speech_player_cancel_external_audio();
    notify_cancel_worker(CLOUD_AUDIO_CANCEL_RECORD_HTTP_BIT |
                         CLOUD_AUDIO_CANCEL_TTS_HTTP_BIT);
    return record_generation;
}

static esp_err_t wait_for_voice_path_idle(const tts_task_arg_t *item)
{
    if (item != NULL && !item->voice_chain && voice_chain_active()) {
        return ESP_ERR_INVALID_STATE;
    }
    while (microphone_capture_active()) {
        if (tts_item_cancelled(item)) {
            return ESP_ERR_INVALID_STATE;
        }
        if (tts_item_expired(item)) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (tts_item_cancelled(item)) {
        return ESP_ERR_INVALID_STATE;
    }
    return tts_item_expired(item) ? ESP_ERR_TIMEOUT : ESP_OK;
}

void cloud_audio_cancel_recording(void)
{
    portENTER_CRITICAL(&s_state_lock);
    s_record_cancel_generation = next_nonzero_generation(s_record_cancel_generation);
    s_explicit_record_pending = false;
    cancel_voice_chain_locked();
    portEXIT_CRITICAL(&s_state_lock);
    if (s_record_queue != NULL) {
        xQueueReset(s_record_queue);
    }
    voice_input_cancel_read();
    notify_cancel_worker(CLOUD_AUDIO_CANCEL_RECORD_HTTP_BIT);
}

esp_err_t cloud_audio_cancel_recording_sync(uint32_t timeout_ms)
{
#if CONFIG_CLOUD_AUDIO_ENABLE_MIC_UPLOAD
    cloud_audio_cancel_recording();
    if (xTaskGetCurrentTaskHandle() == s_record_worker_task) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_RETURN_ON_FALSE(s_record_callback_mutex != NULL,
                        ESP_ERR_INVALID_STATE, TAG,
                        "record callback barrier is not ready");
    TickType_t wait_ticks = pdMS_TO_TICKS(timeout_ms);
    if (timeout_ms > 0 && wait_ticks == 0) {
        wait_ticks = 1;
    }
    if (xSemaphoreTake(s_record_callback_mutex, wait_ticks) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    xSemaphoreGive(s_record_callback_mutex);
    return ESP_OK;
#else
    (void)timeout_ms;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

void cloud_audio_cancel_tts(void)
{
    cloud_audio_cancel_pending_tts_nonblocking(true);
    (void)speech_player_cancel_external_audio();
}

void cloud_audio_cancel_all(void)
{
    cloud_audio_cancel_all_nonblocking();
}

static void *cloud_audio_malloc(size_t size)
{
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void *cloud_audio_calloc(size_t count, size_t size)
{
    return heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void *cloud_audio_realloc(void *ptr, size_t size)
{
    return heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static bool mimo_voice_alias_to_json_escape(const char *configured_voice,
                                            char *output,
                                            size_t output_size)
{
    if (configured_voice == NULL || output == NULL || output_size == 0) {
        return false;
    }
    if (strcmp(configured_voice, "bingtang") == 0) {
        strlcpy(output, "\\u51b0\\u7cd6", output_size);
        return true;
    }
    if (strcmp(configured_voice, "moli") == 0 || strcmp(configured_voice, "jasmine") == 0) {
        strlcpy(output, "\\u8309\\u8389", output_size);
        return true;
    }
    return false;
}

static void ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_data;
    if (event_base == IP_EVENT && s_event_group != NULL &&
        s_network_dispatch_mutex != NULL &&
        xSemaphoreTake(s_network_dispatch_mutex, portMAX_DELAY) == pdTRUE) {
        if (event_id == IP_EVENT_STA_GOT_IP) {
            xEventGroupSetBits(s_event_group, CLOUD_AUDIO_GOT_IP_BIT);
            ESP_LOGI(TAG, "network is ready for cloud audio requests");
        } else if (event_id == IP_EVENT_STA_LOST_IP) {
            xEventGroupClearBits(s_event_group, CLOUD_AUDIO_GOT_IP_BIT);
            cloud_audio_cancel_all_nonblocking();
            ESP_LOGW(TAG, "network lost; cloud audio work cancelled");
        }
        xSemaphoreGive(s_network_dispatch_mutex);
    }
}

static esp_err_t cloud_audio_register_ip_handler(void)
{
    if (s_ip_handler_registered) {
        return ESP_OK;
    }
    if (s_event_group == NULL) {
        s_event_group = xEventGroupCreate();
        ESP_RETURN_ON_FALSE(s_event_group != NULL, ESP_ERR_NO_MEM, TAG, "event group allocation failed");
    }

    esp_event_handler_instance_t instance = NULL;
    esp_err_t ret = esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID,
                                                        ip_event_handler, NULL, &instance);
    if (ret == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "default event loop is not ready; IP handler registration deferred");
        return ret;
    }
    ESP_RETURN_ON_ERROR(ret, TAG, "register IP event handler failed");
    s_ip_handler_instance = instance;
    s_ip_handler_registered = true;
    ESP_LOGI(TAG, "cloud audio IP event handler registered");
    return ESP_OK;
}

static void json_escape(const char *input, char *output, size_t output_size)
{
    if (output == NULL || output_size == 0) {
        return;
    }
    if (input == NULL) {
        output[0] = '\0';
        return;
    }

    size_t out = 0;
    for (size_t i = 0; input[i] != '\0' && out + 1 < output_size; i++) {
        const unsigned char c = (unsigned char)input[i];
        if ((c == '"' || c == '\\') && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = (char)c;
        } else if (c == '\n' && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = 'n';
        } else if (c == '\r' && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = 'r';
        } else if (c == '\t' && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = 't';
        } else if (c >= 0x20) {
            output[out++] = (char)c;
        }
    }
    output[out] = '\0';
}

static bool http_request_cancelled(const http_buffer_t *buffer)
{
    if (buffer == NULL) {
        return false;
    }
    return buffer->is_tts
               ? is_tts_request_cancelled(buffer->cancel_generation,
                                          buffer->tts_priority,
                                          buffer->priority_cancel_generation)
                           : is_record_cancelled(buffer->cancel_generation);
}

static bool content_type_is(const char *value, const char *expected)
{
    if (value == NULL || expected == NULL) {
        return false;
    }
    while (*value == ' ' || *value == '\t') {
        value++;
    }
    const char *end = value;
    while (*end != '\0' && *end != ';' && *end != ' ' && *end != '\t') {
        end++;
    }
    const size_t actual_len = (size_t)(end - value);
    const size_t expected_len = strlen(expected);
    return actual_len == expected_len && strncasecmp(value, expected, expected_len) == 0;
}

static http_content_type_t classify_content_type(const char *value)
{
    if (content_type_is(value, "application/json") ||
        content_type_is(value, "text/json")) {
        return HTTP_CONTENT_TYPE_JSON;
    }
    if (content_type_is(value, "text/event-stream")) {
        return HTTP_CONTENT_TYPE_EVENT_STREAM;
    }
    if (content_type_is(value, "application/octet-stream")) {
        return HTTP_CONTENT_TYPE_BINARY;
    }
    if (value != NULL) {
        while (*value == ' ' || *value == '\t') {
            value++;
        }
        if (strncasecmp(value, "audio/", 6) == 0) {
            return HTTP_CONTENT_TYPE_AUDIO;
        }
    }
    return HTTP_CONTENT_TYPE_UNSUPPORTED;
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    http_buffer_t *buffer = (http_buffer_t *)evt->user_data;
    if (http_request_cancelled(buffer)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (evt->event_id == HTTP_EVENT_ON_HEADER && buffer != NULL &&
        evt->header_key != NULL && evt->header_value != NULL &&
        strcasecmp(evt->header_key, "Content-Type") == 0) {
        buffer->content_type = classify_content_type(evt->header_value);
    } else if (evt->event_id == HTTP_EVENT_ON_DATA && buffer != NULL &&
               evt->data != NULL && evt->data_len > 0) {
        if (evt->data_len >= buffer->capacity - buffer->len) {
            buffer->overflow = true;
            return ESP_ERR_INVALID_SIZE;
        }
        memcpy(buffer->data + buffer->len, evt->data, evt->data_len);
        buffer->len += evt->data_len;
        buffer->data[buffer->len] = '\0';
    }
    return ESP_OK;
}

static esp_err_t register_active_http_client(const http_buffer_t *response,
                                             esp_http_client_handle_t client)
{
    ESP_RETURN_ON_FALSE(response != NULL && client != NULL && s_http_client_mutex != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "HTTP cancellation state is not ready");
    ESP_RETURN_ON_FALSE(xSemaphoreTake(s_http_client_mutex, portMAX_DELAY) == pdTRUE,
                        ESP_FAIL, TAG, "take HTTP cancellation mutex failed");
    esp_http_client_handle_t *slot = response->is_tts ? &s_active_tts_client : &s_active_record_client;
    uint32_t *generation_slot = response->is_tts ? &s_active_tts_cancel_generation
                                                  : &s_active_record_cancel_generation;
    const uint32_t current_generation = response->is_tts ? tts_cancel_generation()
                                                          : record_cancel_generation();
    if (response->cancel_generation != current_generation ||
        (response->is_tts && response->priority_cancel_generation !=
                                 tts_priority_cancel_generation(response->tts_priority))) {
        xSemaphoreGive(s_http_client_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    if (*slot != NULL) {
        xSemaphoreGive(s_http_client_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    *slot = client;
    *generation_slot = response->cancel_generation;
    if (response->is_tts) {
        s_active_tts_priority = response->tts_priority;
        s_active_tts_priority_cancel_generation = response->priority_cancel_generation;
    }
    xSemaphoreGive(s_http_client_mutex);
    return ESP_OK;
}

static void unregister_active_http_client(const http_buffer_t *response,
                                          esp_http_client_handle_t client)
{
    if (response == NULL || client == NULL || s_http_client_mutex == NULL ||
        xSemaphoreTake(s_http_client_mutex, portMAX_DELAY) != pdTRUE) {
        return;
    }
    esp_http_client_handle_t *slot = response->is_tts ? &s_active_tts_client : &s_active_record_client;
    uint32_t *generation_slot = response->is_tts ? &s_active_tts_cancel_generation
                                                  : &s_active_record_cancel_generation;
    if (*slot == client) {
        *slot = NULL;
        *generation_slot = 0;
        if (response->is_tts) {
            s_active_tts_priority = CLOUD_AUDIO_TTS_PRIORITY_UNSPECIFIED;
            s_active_tts_priority_cancel_generation = 0;
        }
    }
    xSemaphoreGive(s_http_client_mutex);
}

static esp_err_t post_json_locked(const char *url, const char *api_key, const char *api_key_header,
                                  const char *body, uint32_t timeout_ms,
                                  http_buffer_t *response)
{
    ESP_RETURN_ON_FALSE(url && url[0] != '\0', ESP_ERR_INVALID_STATE, TAG, "missing URL");
    ESP_RETURN_ON_FALSE(body && response, ESP_ERR_INVALID_ARG, TAG, "invalid post args");
    ESP_RETURN_ON_FALSE(timeout_ms > 0 && timeout_ms <= INT32_MAX,
                        ESP_ERR_INVALID_ARG, TAG, "invalid HTTP timeout");
    ESP_RETURN_ON_FALSE(!http_request_cancelled(response), ESP_ERR_INVALID_STATE, TAG,
                        "cloud audio request cancelled");

    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = (int)timeout_ms,
        .event_handler = http_event_handler,
        .user_data = response,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    ESP_RETURN_ON_FALSE(client != NULL, ESP_FAIL, TAG, "http client init failed");

    esp_err_t err = esp_http_client_set_header(client, "Content-Type", "application/json");
    if (err == ESP_OK) {
        err = esp_http_client_set_header(client, "Accept", "application/json");
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_header(client, "Accept-Encoding", "identity");
    }
    if (api_key && api_key[0] != '\0') {
        if (err == ESP_OK && api_key_header && strcmp(api_key_header, "api-key") == 0) {
            err = esp_http_client_set_header(client, "api-key", api_key);
        } else {
            char auth[256];
            const int auth_len = snprintf(auth, sizeof(auth), "Bearer %s", api_key);
            if (err == ESP_OK && auth_len > 0 && auth_len < (int)sizeof(auth)) {
                err = esp_http_client_set_header(client, "Authorization", auth);
            } else if (err == ESP_OK) {
                err = ESP_ERR_INVALID_SIZE;
            }
            memset(auth, 0, sizeof(auth));
        }
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_post_field(client, body, strlen(body));
    }
    if (err == ESP_OK) {
        err = register_active_http_client(response, client);
    }
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        return err;
    }
    err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    unregister_active_http_client(response, client);
    esp_http_client_cleanup(client);

    if (response->overflow) {
        ESP_LOGW(TAG, "cloud audio response exceeded its %d-byte limit", response->capacity - 1);
        return ESP_ERR_INVALID_SIZE;
    }
    if (http_request_cancelled(response)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP request failed: %s", esp_err_to_name(err));
        return err;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGE(TAG, "HTTP status=%d response_bytes=%d", status, response->len);
        return ESP_FAIL;
    }
    if ((!response->is_tts && response->content_type != HTTP_CONTENT_TYPE_JSON) ||
        (response->is_tts && response->content_type != HTTP_CONTENT_TYPE_JSON &&
         response->content_type != HTTP_CONTENT_TYPE_EVENT_STREAM &&
#if CONFIG_CLOUD_AUDIO_TTS_PROVIDER_RAW_WAV
         response->content_type != HTTP_CONTENT_TYPE_AUDIO &&
         response->content_type != HTTP_CONTENT_TYPE_BINARY &&
#endif
         true)) {
        ESP_LOGW(TAG, "cloud audio response has unsupported Content-Type");
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

static esp_err_t base64_decode_alloc(const char *input, size_t input_len,
                                     uint8_t **out, size_t *out_len)
{
    ESP_RETURN_ON_FALSE(input && input_len > 0 && out && out_len,
                        ESP_ERR_INVALID_ARG, TAG, "invalid base64 args");
    *out = NULL;
    *out_len = 0;

    size_t needed = 0;
    int ret = mbedtls_base64_decode(NULL, 0, &needed,
                                    (const unsigned char *)input, input_len);
    if (ret != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL || needed == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t *buffer = (uint8_t *)cloud_audio_malloc(needed);
    ESP_RETURN_ON_FALSE(buffer != NULL, ESP_ERR_NO_MEM, TAG, "base64 decode allocation failed");
    ret = mbedtls_base64_decode(buffer, needed, out_len,
                                (const unsigned char *)input, input_len);
    if (ret != 0) {
        free(buffer);
        return ESP_ERR_INVALID_ARG;
    }
    *out = buffer;
    return ESP_OK;
}

static esp_err_t append_string(char **out, size_t *len, size_t *capacity, const char *value)
{
    ESP_RETURN_ON_FALSE(out && len && capacity && value, ESP_ERR_INVALID_ARG, TAG, "invalid append args");
    const size_t add_len = strlen(value);
    if (add_len == 0) {
        return ESP_OK;
    }
    const size_t needed = *len + add_len + 1;
    ESP_RETURN_ON_FALSE(needed <= (size_t)CONFIG_CLOUD_AUDIO_TTS_MAX_RESPONSE_BYTES + 1,
                        ESP_ERR_INVALID_SIZE, TAG, "TTS audio data exceeds configured limit");
    if (needed > *capacity) {
        size_t new_capacity = *capacity > 0 ? *capacity : 4096;
        while (new_capacity < needed) {
            new_capacity *= 2;
        }
        if (new_capacity > (size_t)CONFIG_CLOUD_AUDIO_TTS_MAX_RESPONSE_BYTES + 1) {
            new_capacity = (size_t)CONFIG_CLOUD_AUDIO_TTS_MAX_RESPONSE_BYTES + 1;
        }
        char *new_buffer = (char *)cloud_audio_realloc(*out, new_capacity);
        ESP_RETURN_ON_FALSE(new_buffer != NULL, ESP_ERR_NO_MEM, TAG, "audio base64 allocation failed");
        *out = new_buffer;
        *capacity = new_capacity;
    }
    memcpy(*out + *len, value, add_len);
    *len += add_len;
    (*out)[*len] = '\0';
    return ESP_OK;
}

static void speech_event_handler(const char *event, const char *detail_json, void *user_ctx)
{
    (void)user_ctx;
    if (!event || strcmp(event, "tts_request") != 0 || !detail_json) {
        return;
    }
    cJSON *root = cJSON_Parse(detail_json);
    if (!root) {
        return;
    }
    const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
    const cJSON *priority_json = cJSON_GetObjectItemCaseSensitive(root, "priority");
    const cJSON *interrupt_json = cJSON_GetObjectItemCaseSensitive(root, "interrupt");
    const cJSON *source_json = cJSON_GetObjectItemCaseSensitive(root, "source");
    tts_source_guard_t source_guard = TTS_SOURCE_GUARD_NONE;
    if (cJSON_IsString(source_json) && source_json->valuestring != NULL) {
        if (strcmp(source_json->valuestring, "cloud_llm") == 0) {
            source_guard = TTS_SOURCE_GUARD_CLOUD_LLM;
        } else if (strcmp(source_json->valuestring, "cloud_vision") == 0) {
            source_guard = TTS_SOURCE_GUARD_CLOUD_VISION;
        }
    }
    cloud_audio_tts_priority_t priority = CLOUD_AUDIO_TTS_PRIORITY_NORMAL;
    if (priority_json != NULL) {
        if (!cJSON_IsString(priority_json) || priority_json->valuestring == NULL) {
            cJSON_Delete(root);
            return;
        }
        if (strcmp(priority_json->valuestring, "low") == 0 ||
            strcmp(priority_json->valuestring, "background") == 0) {
            priority = CLOUD_AUDIO_TTS_PRIORITY_BACKGROUND;
        } else if (strcmp(priority_json->valuestring, "normal") == 0) {
            priority = CLOUD_AUDIO_TTS_PRIORITY_NORMAL;
        } else if (strcmp(priority_json->valuestring, "high") == 0 ||
                   strcmp(priority_json->valuestring, "critical") == 0 ||
                   strcmp(priority_json->valuestring, "user") == 0) {
            priority = CLOUD_AUDIO_TTS_PRIORITY_USER;
        } else {
            cJSON_Delete(root);
            return;
        }
    }
    if (interrupt_json != NULL && !cJSON_IsBool(interrupt_json)) {
        cJSON_Delete(root);
        return;
    }
    if (cJSON_IsString(text) && text->valuestring && text->valuestring[0] != '\0') {
        if (source_guard != TTS_SOURCE_GUARD_CLOUD_VISION) {
            cloud_vision_cancel_proactive_requests();
        }
        esp_err_t ret = enqueue_tts_request_online(
            text->valuestring, false, 0, priority,
            cJSON_IsTrue(interrupt_json), 0, source_guard);
        if (ret != ESP_OK && ret != ESP_ERR_NOT_SUPPORTED && ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "queue board TTS playback failed: %s", esp_err_to_name(ret));
        }
    }
    cJSON_Delete(root);
}

static const cJSON *get_unique_object_item(const cJSON *object, const char *name,
                                           bool *schema_valid)
{
    if (!cJSON_IsObject(object) || name == NULL || schema_valid == NULL || !*schema_valid) {
        if (schema_valid != NULL) {
            *schema_valid = false;
        }
        return NULL;
    }
    const cJSON *match = NULL;
    for (const cJSON *item = object->child; item != NULL; item = item->next) {
        if (item->string != NULL && strcmp(item->string, name) == 0) {
            if (match != NULL) {
                *schema_valid = false;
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
        if (strncmp(cursor, "u0000", 5) == 0) {
            return true;
        }
    }
    return false;
}

static bool valid_utf8_text(const char *value, size_t len)
{
    if (value == NULL) {
        return false;
    }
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

static void speech_preempt_handler(speech_player_priority_t incoming_priority,
                                   speech_player_request_id_t request_id,
                                   void *user_ctx)
{
    (void)request_id;
    (void)user_ctx;
    if (incoming_priority == SPEECH_PLAYER_PRIORITY_CRITICAL) {
        cloud_audio_cancel_all_nonblocking();
    } else if (incoming_priority == SPEECH_PLAYER_PRIORITY_HIGH) {
        /* A local high-risk distance alert outranks even user cloud speech. */
        cloud_audio_cancel_recording();
        cloud_audio_cancel_pending_tts_nonblocking(true);
    }
}

static esp_err_t wrap_pcm16_as_wav(uint8_t *pcm, size_t pcm_len, uint32_t sample_rate,
                                   uint8_t **wav_out, size_t *wav_len_out);

static esp_err_t decode_tts_audio_base64(const char *audio_b64, size_t audio_b64_len,
                                         const char *audio_format,
                                         uint8_t **wav_out, size_t *wav_len_out)
{
    uint8_t *decoded = NULL;
    size_t decoded_len = 0;
    esp_err_t err = audio_b64
                        ? base64_decode_alloc(audio_b64, audio_b64_len, &decoded, &decoded_len)
                        : ESP_ERR_NOT_FOUND;
    ESP_RETURN_ON_ERROR(err, TAG, "decode TTS audio failed");
    if (decoded_len >= 44 && memcmp(decoded, "RIFF", 4) == 0) {
        *wav_out = decoded;
        *wav_len_out = decoded_len;
        return ESP_OK;
    }
    if (audio_format && strcmp(audio_format, "pcm16") == 0) {
        err = wrap_pcm16_as_wav(decoded, decoded_len, 24000, wav_out, wav_len_out);
        free(decoded);
        return err;
    }
    free(decoded);
    *wav_out = NULL;
    *wav_len_out = 0;
    return ESP_ERR_INVALID_ARG;
}

static void log_response_preview(const http_buffer_t *response)
{
    if (!response) {
        return;
    }
    ESP_LOGW(TAG, "unsupported TTS response: bytes=%d", response->len);
}

static const char *trim_leading_spaces(const char *line)
{
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    return line;
}

static const char *skip_json_whitespace(const char *cursor)
{
    while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' || *cursor == '\n') {
        cursor++;
    }
    return cursor;
}

static const char *scan_json_string_end(const char *start, bool *had_escape)
{
    if (start == NULL || *start != '"') {
        return NULL;
    }
    bool escaped = false;
    bool saw_escape = false;
    for (const char *cursor = start + 1; *cursor != '\0'; cursor++) {
        const unsigned char c = (unsigned char)*cursor;
        if (escaped) {
            escaped = false;
            continue;
        }
        if (c < 0x20) {
            return NULL;
        }
        if (*cursor == '\\') {
            escaped = true;
            saw_escape = true;
        } else if (*cursor == '"') {
            if (had_escape != NULL) {
                *had_escape = saw_escape;
            }
            return cursor;
        }
    }
    return NULL;
}

static esp_err_t find_unique_json_string_value_span(const char *json, const char *key,
                                                     const char **value_start,
                                                     const char **value_end)
{
    ESP_RETURN_ON_FALSE(json && key && value_start && value_end,
                        ESP_ERR_INVALID_ARG, TAG, "invalid JSON span args");
    *value_start = NULL;
    *value_end = NULL;
    unsigned int matches = 0;
    const size_t key_len = strlen(key);

    for (const char *cursor = json; *cursor != '\0'; cursor++) {
        if (*cursor != '"') {
            continue;
        }
        bool key_had_escape = false;
        const char *token_end = scan_json_string_end(cursor, &key_had_escape);
        if (token_end == NULL) {
            return ESP_ERR_INVALID_RESPONSE;
        }
        const char *after_key = skip_json_whitespace(token_end + 1);
        const size_t token_len = (size_t)(token_end - cursor - 1);
        if (!key_had_escape && token_len == key_len &&
            memcmp(cursor + 1, key, key_len) == 0 && *after_key == ':') {
            const char *value = skip_json_whitespace(after_key + 1);
            bool value_had_escape = false;
            const char *end = scan_json_string_end(value, &value_had_escape);
            if (end == NULL || value_had_escape) {
                return ESP_ERR_INVALID_RESPONSE;
            }
            matches++;
            if (matches != 1) {
                return ESP_ERR_INVALID_RESPONSE;
            }
            *value_start = value + 1;
            *value_end = end;
        }
        cursor = token_end;
    }
    return matches == 1 ? ESP_OK : ESP_ERR_NOT_FOUND;
}

static esp_err_t extract_wav_from_json_response(http_buffer_t *response,
                                                uint8_t **wav_out, size_t *wav_len_out)
{
    if (response->len <= 0 || strlen(response->data) != (size_t)response->len ||
        json_contains_nul_escape(response->data)) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    const char *audio_start = NULL;
    const char *audio_end = NULL;
    esp_err_t err = find_unique_json_string_value_span(response->data, "data",
                                                        &audio_start, &audio_end);
    if (err != ESP_OK || audio_start == NULL || audio_end <= audio_start) {
        return err == ESP_OK ? ESP_ERR_INVALID_RESPONSE : err;
    }

    const size_t prefix_len = (size_t)(audio_start - response->data);
    const size_t suffix_len = strlen(audio_end);
    if (prefix_len > SIZE_MAX - suffix_len - 1 ||
        prefix_len + suffix_len + 1 > CLOUD_AUDIO_TTS_MAX_METADATA_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }
    const size_t skeleton_len = prefix_len + suffix_len;
    char *skeleton = (char *)cloud_audio_malloc(skeleton_len + 1);
    ESP_RETURN_ON_FALSE(skeleton != NULL, ESP_ERR_NO_MEM, TAG,
                        "TTS JSON metadata allocation failed");
    memcpy(skeleton, response->data, prefix_len);
    memcpy(skeleton + prefix_len, audio_end, suffix_len + 1);

    cJSON *root = cJSON_ParseWithOpts(skeleton, NULL, true);
    free(skeleton);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    bool schema_valid = true;
    const cJSON *choices = get_unique_object_item(root, "choices", &schema_valid);
    const cJSON *first = cJSON_IsArray(choices) && cJSON_GetArraySize(choices) > 0
                             ? cJSON_GetArrayItem(choices, 0) : NULL;
    const cJSON *message = first != NULL
                               ? get_unique_object_item(first, "message", &schema_valid) : NULL;
    const cJSON *audio = message != NULL
                             ? get_unique_object_item(message, "audio", &schema_valid) : NULL;
    const cJSON *data = audio != NULL
                            ? get_unique_object_item(audio, "data", &schema_valid) : NULL;
    const cJSON *format_json = audio != NULL
                                   ? get_unique_object_item(audio, "format", &schema_valid) : NULL;
    if (!schema_valid || !cJSON_IsObject(first) || !cJSON_IsObject(message) ||
        !cJSON_IsObject(audio) || !cJSON_IsString(data) || data->valuestring == NULL ||
        data->valuestring[0] != '\0' ||
        (format_json != NULL && (!cJSON_IsString(format_json) ||
                                 format_json->valuestring == NULL))) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    const char *format = format_json != NULL ? format_json->valuestring : "wav";
    err = decode_tts_audio_base64(audio_start, (size_t)(audio_end - audio_start),
                                  format, wav_out, wav_len_out);
    cJSON_Delete(root);
    return err;
}

static esp_err_t extract_wav_from_sse_response(http_buffer_t *response,
                                               uint8_t **wav_out, size_t *wav_len_out)
{
    char *audio_b64 = NULL;
    size_t audio_b64_len = 0;
    size_t audio_b64_capacity = 0;
    char *cursor = response->data;
    bool saw_sse_line = false;
    bool saw_pcm16_format = false;
    bool saw_wav_format = false;

    while (cursor != NULL && *cursor != '\0') {
        char *line_end = strchr(cursor, '\n');
        char *content_end = line_end != NULL ? line_end : cursor + strlen(cursor);
        char saved_newline = '\0';
        char saved_carriage_return = '\0';
        char *carriage_return = NULL;
        if (line_end != NULL) {
            saved_newline = *line_end;
            *line_end = '\0';
        }
        if (content_end > cursor && content_end[-1] == '\r') {
            carriage_return = content_end - 1;
            saved_carriage_return = *carriage_return;
            *carriage_return = '\0';
        }

        esp_err_t line_err = ESP_OK;
        const char *payload = trim_leading_spaces(cursor);
        if (strncmp(payload, "data:", 5) == 0) {
            saw_sse_line = true;
            payload = trim_leading_spaces(payload + 5);
        } else if (payload[0] != '\0' && payload[0] != ':' &&
                   strncmp(payload, "event:", 6) != 0 &&
                   strncmp(payload, "id:", 3) != 0 &&
                   strncmp(payload, "retry:", 6) != 0) {
            line_err = ESP_ERR_INVALID_RESPONSE;
        }
        if (line_err == ESP_OK && strncmp(trim_leading_spaces(cursor), "data:", 5) == 0 &&
            payload[0] != '\0' && strcmp(payload, "[DONE]") != 0) {
            if (json_contains_nul_escape(payload)) {
                line_err = ESP_ERR_INVALID_RESPONSE;
            } else {
                cJSON *root = cJSON_ParseWithOpts(payload, NULL, true);
                bool schema_valid = cJSON_IsObject(root);
                const cJSON *direct_data = get_unique_object_item(root, "data", &schema_valid);
                const cJSON *direct_format = get_unique_object_item(root, "format", &schema_valid);
                const cJSON *audio = get_unique_object_item(root, "audio", &schema_valid);
                const cJSON *nested_data = audio != NULL
                                               ? get_unique_object_item(audio, "data", &schema_valid) : NULL;
                const cJSON *nested_format = audio != NULL
                                                 ? get_unique_object_item(audio, "format", &schema_valid) : NULL;
                const unsigned int data_candidates = (direct_data != NULL ? 1U : 0U) +
                                                     (nested_data != NULL ? 1U : 0U);
                const cJSON *data = direct_data != NULL ? direct_data : nested_data;
                const cJSON *format = direct_format != NULL ? direct_format : nested_format;
                if (!schema_valid || (audio != NULL && !cJSON_IsObject(audio)) ||
                    data_candidates != 1 || !cJSON_IsString(data) || data->valuestring == NULL ||
                    (direct_format != NULL && nested_format != NULL) ||
                    (format != NULL && (!cJSON_IsString(format) || format->valuestring == NULL))) {
                    line_err = ESP_ERR_INVALID_RESPONSE;
                } else if (format != NULL && strcmp(format->valuestring, "pcm16") == 0) {
                    saw_pcm16_format = true;
                } else if (format != NULL && strcmp(format->valuestring, "wav") == 0) {
                    saw_wav_format = true;
                } else if (format != NULL) {
                    line_err = ESP_ERR_INVALID_RESPONSE;
                }
                if (line_err == ESP_OK && saw_pcm16_format && saw_wav_format) {
                    line_err = ESP_ERR_INVALID_RESPONSE;
                }
                if (line_err == ESP_OK) {
                    line_err = append_string(&audio_b64, &audio_b64_len,
                                             &audio_b64_capacity, data->valuestring);
                }
                cJSON_Delete(root);
            }
        }

        if (carriage_return != NULL) {
            *carriage_return = saved_carriage_return;
        }
        if (line_end != NULL) {
            *line_end = saved_newline;
        }
        if (line_err != ESP_OK) {
            free(audio_b64);
            return line_err;
        }
        if (line_end == NULL) {
            break;
        }
        cursor = line_end + 1;
    }

    if (audio_b64_len == 0) {
        free(audio_b64);
        return saw_sse_line ? ESP_ERR_NOT_FOUND : ESP_ERR_INVALID_RESPONSE;
    }

    esp_err_t err = decode_tts_audio_base64(audio_b64, audio_b64_len,
                                            saw_pcm16_format ? "pcm16" : "wav",
                                            wav_out, wav_len_out);
    free(audio_b64);
    return err;
}

static esp_err_t extract_wav_from_response(http_buffer_t *response, uint8_t **wav_out, size_t *wav_len_out)
{
    ESP_RETURN_ON_FALSE(response && response->data && wav_out && wav_len_out, ESP_ERR_INVALID_ARG, TAG, "invalid response");
    *wav_out = NULL;
    *wav_len_out = 0;

    if ((response->content_type == HTTP_CONTENT_TYPE_AUDIO ||
         response->content_type == HTTP_CONTENT_TYPE_BINARY) &&
        response->len >= 44 && memcmp(response->data, "RIFF", 4) == 0) {
        *wav_out = (uint8_t *)response->data;
        *wav_len_out = response->len;
        response->data = NULL;
        response->len = 0;
        response->capacity = 0;
        return ESP_OK;
    }

    if (response->content_type == HTTP_CONTENT_TYPE_JSON) {
        return extract_wav_from_json_response(response, wav_out, wav_len_out);
    }
    if (response->content_type == HTTP_CONTENT_TYPE_EVENT_STREAM) {
        return extract_wav_from_sse_response(response, wav_out, wav_len_out);
    }
    log_response_preview(response);
    return ESP_ERR_INVALID_RESPONSE;
}

static runtime_gate_cloud_priority_t runtime_gate_priority_for_tts(cloud_audio_tts_priority_t priority)
{
    if (priority == CLOUD_AUDIO_TTS_PRIORITY_USER) {
        return RUNTIME_GATE_CLOUD_PRIORITY_USER;
    }
    if (priority == CLOUD_AUDIO_TTS_PRIORITY_BACKGROUND) {
        return RUNTIME_GATE_CLOUD_PRIORITY_BACKGROUND;
    }
    return RUNTIME_GATE_CLOUD_PRIORITY_NORMAL;
}

static speech_player_priority_t speech_priority_for_tts(cloud_audio_tts_priority_t priority)
{
    if (priority == CLOUD_AUDIO_TTS_PRIORITY_USER) {
        return SPEECH_PLAYER_PRIORITY_HIGH;
    }
    if (priority == CLOUD_AUDIO_TTS_PRIORITY_BACKGROUND) {
        return SPEECH_PLAYER_PRIORITY_BACKGROUND;
    }
    return SPEECH_PLAYER_PRIORITY_NORMAL;
}

static esp_err_t perform_tts_request(const char *text, uint32_t cancel_generation,
                                     cloud_audio_tts_priority_t priority,
                                     uint32_t priority_cancel_generation,
                                     int64_t deadline_us,
                                     uint8_t **wav_out, size_t *wav_len_out)
{
    ESP_RETURN_ON_FALSE(text && text[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty TTS text");
    ESP_RETURN_ON_FALSE(wav_out && wav_len_out, ESP_ERR_INVALID_ARG, TAG, "missing WAV output");
    *wav_out = NULL;
    *wav_len_out = 0;

    if (CONFIG_CLOUD_AUDIO_TTS_API_KEY[0] == '\0') {
        ESP_LOGW(TAG, "CLOUD_AUDIO_TTS_API_KEY status=EMPTY; configure it locally with idf.py menuconfig");
        return ESP_ERR_INVALID_STATE;
    }
    if (is_tts_request_cancelled(cancel_generation, priority,
                                 priority_cancel_generation)) {
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t remaining_ms = 0;
    esp_err_t err = deadline_remaining_ms(deadline_us, &remaining_ms);
    if (err != ESP_OK) {
        return err;
    }
    const uint32_t gate_wait_ms = remaining_ms < CONFIG_CLOUD_AUDIO_HTTP_LOCK_TIMEOUT_MS
                                      ? remaining_ms : CONFIG_CLOUD_AUDIO_HTTP_LOCK_TIMEOUT_MS;
    size_t peak_bytes = 0;
    size_t largest_allocation_bytes = 0;
    ESP_RETURN_ON_ERROR(tts_memory_budget(&peak_bytes, &largest_allocation_bytes),
                        TAG, "calculate TTS memory budget failed");
    tts_gate_cancel_ctx_t cancel_ctx = {
        .cancel_generation = cancel_generation,
        .priority_cancel_generation = priority_cancel_generation,
        .priority = priority,
        .deadline_us = deadline_us,
    };
    err = runtime_gate_enter_cloud_http_priority_memory_cancellable(
        "cloud_tts", runtime_gate_priority_for_tts(priority),
        gate_wait_ms, peak_bytes, largest_allocation_bytes,
        tts_gate_cancelled, &cancel_ctx);
    if (err != ESP_OK) {
        return err;
    }

    char *body = NULL;
    http_buffer_t response = {
        .is_tts = true,
        .cancel_generation = cancel_generation,
        .tts_priority = priority,
        .priority_cancel_generation = priority_cancel_generation,
    };

    char escaped_text[768];
    char escaped_style[256];
    char escaped_voice[128];
    json_escape(text, escaped_text, sizeof(escaped_text));
    json_escape(CONFIG_CLOUD_AUDIO_TTS_STYLE, escaped_style, sizeof(escaped_style));
    if (!mimo_voice_alias_to_json_escape(CONFIG_CLOUD_AUDIO_TTS_VOICE,
                                         escaped_voice,
                                         sizeof(escaped_voice))) {
        json_escape(CONFIG_CLOUD_AUDIO_TTS_VOICE, escaped_voice, sizeof(escaped_voice));
    }

#if CONFIG_CLOUD_AUDIO_TTS_PROVIDER_RAW_WAV
    int body_len = snprintf(NULL, 0,
                            "{\"text\":\"%s\",\"voice\":\"%s\",\"format\":\"wav\",\"sample_rate\":16000}",
                            escaped_text, escaped_voice);
#else
    int body_len = snprintf(NULL, 0,
                            "{\"model\":\"%s\",\"messages\":[{\"role\":\"user\",\"content\":\"%s\"},"
                            "{\"role\":\"assistant\",\"content\":\"%s\"}],"
                            "\"audio\":{\"format\":\"wav\",\"voice\":\"%s\"},\"stream\":false}",
                            CONFIG_CLOUD_AUDIO_TTS_MODEL, escaped_style, escaped_text, escaped_voice);
#endif
    if (body_len < 0) {
        err = ESP_FAIL;
        goto cleanup;
    }
    body = (char *)cloud_audio_malloc((size_t)body_len + 1);
    if (body == NULL) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }
#if CONFIG_CLOUD_AUDIO_TTS_PROVIDER_RAW_WAV
    snprintf(body, body_len + 1,
             "{\"text\":\"%s\",\"voice\":\"%s\",\"format\":\"wav\",\"sample_rate\":16000}",
             escaped_text, escaped_voice);
#else
    snprintf(body, body_len + 1,
             "{\"model\":\"%s\",\"messages\":[{\"role\":\"user\",\"content\":\"%s\"},"
             "{\"role\":\"assistant\",\"content\":\"%s\"}],"
             "\"audio\":{\"format\":\"wav\",\"voice\":\"%s\"},\"stream\":false}",
             CONFIG_CLOUD_AUDIO_TTS_MODEL, escaped_style, escaped_text, escaped_voice);
#endif

    response.data = (char *)cloud_audio_calloc(1, (size_t)CONFIG_CLOUD_AUDIO_TTS_MAX_RESPONSE_BYTES + 1);
    response.capacity = CONFIG_CLOUD_AUDIO_TTS_MAX_RESPONSE_BYTES + 1;
    if (response.data == NULL) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    ESP_LOGI(TAG, "calling cloud TTS with response_limit=%d", CONFIG_CLOUD_AUDIO_TTS_MAX_RESPONSE_BYTES);
    err = deadline_remaining_ms(deadline_us, &remaining_ms);
    if (err != ESP_OK) {
        goto cleanup;
    }
    const uint32_t http_timeout_ms = remaining_ms < CONFIG_CLOUD_AUDIO_HTTP_TIMEOUT_MS
                                         ? remaining_ms : CONFIG_CLOUD_AUDIO_HTTP_TIMEOUT_MS;
#if CONFIG_CLOUD_AUDIO_TTS_PROVIDER_MIMO
    err = post_json_locked(CONFIG_CLOUD_AUDIO_TTS_URL, CONFIG_CLOUD_AUDIO_TTS_API_KEY,
                           "api-key", body, http_timeout_ms, &response);
#else
    err = post_json_locked(CONFIG_CLOUD_AUDIO_TTS_URL, CONFIG_CLOUD_AUDIO_TTS_API_KEY,
                           "Authorization", body, http_timeout_ms, &response);
#endif
    if (err == ESP_OK &&
        !is_tts_request_cancelled(cancel_generation, priority,
                                  priority_cancel_generation) &&
        esp_timer_get_time() < deadline_us) {
        err = extract_wav_from_response(&response, wav_out, wav_len_out);
    } else if (err == ESP_OK) {
        err = is_tts_request_cancelled(cancel_generation, priority,
                                       priority_cancel_generation)
                  ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT;
    }

cleanup:
    free(body);
    free(response.data);
    runtime_gate_leave_cloud_http("cloud_tts");
    return err;
}

static void finish_tts_queue_item(const tts_task_arg_t *item)
{
    if (item == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_state_lock);
    if (item->cancel_generation == s_tts_cancel_generation) {
        if (item->voice_chain &&
            item->voice_chain_generation == s_voice_chain_generation &&
            s_voice_chain_tts_pending_count > 0) {
            s_voice_chain_tts_pending_count--;
        }
        if (item->voice_chain &&
            item->voice_chain_generation == s_voice_chain_generation &&
            s_voice_chain_tts_pending_count == 0 && s_voice_chain_active) {
            s_voice_chain_active = false;
        }
        if (s_tts_pending_count > 0) {
            s_tts_pending_count--;
        }
    }
    portEXIT_CRITICAL(&s_state_lock);
}

static esp_err_t wait_for_tts_network(const tts_task_arg_t *item)
{
    if (s_event_group == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    while (!tts_item_cancelled(item)) {
        if (tts_item_expired(item)) {
            return ESP_ERR_TIMEOUT;
        }
        if ((xEventGroupGetBits(s_event_group) & CLOUD_AUDIO_GOT_IP_BIT) != 0) {
            return ESP_OK;
        }
        const int64_t remaining_us = item->deadline_us - esp_timer_get_time();
        TickType_t wait_ticks = pdMS_TO_TICKS(100);
        const TickType_t remaining_ticks = pdMS_TO_TICKS((remaining_us + 999) / 1000);
        if (remaining_ticks < wait_ticks) {
            wait_ticks = remaining_ticks;
        }
        if (wait_ticks == 0) {
            wait_ticks = 1;
        }
        xEventGroupWaitBits(s_event_group, CLOUD_AUDIO_GOT_IP_BIT,
                            pdFALSE, pdTRUE, wait_ticks);
    }
    return ESP_ERR_INVALID_STATE;
}

static void tts_worker_task(void *arg)
{
    (void)arg;
    runtime_metrics_register_task("cloud_tts", xTaskGetCurrentTaskHandle());
    ESP_LOGI(TAG, "TTS queue worker started");
    tts_task_arg_t item;
    while (true) {
        if (xQueueReceive(s_tts_queue, &item, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (tts_item_cancelled(&item)) {
            finish_tts_queue_item(&item);
            continue;
        }
        if (tts_item_expired(&item)) {
            ESP_LOGI(TAG, "discarded expired cloud TTS item");
            finish_tts_queue_item(&item);
            continue;
        }
        esp_err_t err = wait_for_tts_network(&item);
        if (err != ESP_OK) {
            ESP_LOGI(TAG, "discarded cloud TTS item while network was unavailable");
            finish_tts_queue_item(&item);
            continue;
        }
        err = wait_for_voice_path_idle(&item);
        if (err != ESP_OK) {
            finish_tts_queue_item(&item);
            continue;
        }

        uint8_t *wav = NULL;
        size_t wav_len = 0;
        ESP_LOGI(TAG, "TTS queue item started: pending=%d", s_tts_pending_count);
        err = perform_tts_request(item.text, item.cancel_generation, item.priority,
                                  item.priority_cancel_generation,
                                  item.deadline_us,
                                  &wav, &wav_len);
        if (err == ESP_OK && tts_item_cancelled(&item)) {
            err = ESP_ERR_INVALID_STATE;
        }
        if (err == ESP_OK && tts_item_expired(&item)) {
            ESP_LOGI(TAG, "discarded cloud TTS response after its deadline");
            err = ESP_ERR_TIMEOUT;
        }
        if (err == ESP_OK) {
            err = wait_for_voice_path_idle(&item);
        }
        if (err == ESP_OK && !tts_item_cancelled(&item) && !tts_item_expired(&item)) {
            err = speech_player_play_external_wav_data_priority_until(
                wav, wav_len, speech_priority_for_tts(item.priority),
                item.interrupt, item.deadline_us);
        }
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT && !tts_item_cancelled(&item)) {
            ESP_LOGW(TAG, "cloud TTS playback failed: %s", esp_err_to_name(err));
        }
        free(wav);
        finish_tts_queue_item(&item);
    }
}

static void write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)(v >> 8);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static esp_err_t wrap_pcm16_as_wav(uint8_t *pcm, size_t pcm_len, uint32_t sample_rate,
                                   uint8_t **wav_out, size_t *wav_len_out)
{
    ESP_RETURN_ON_FALSE(pcm && pcm_len > 0 && wav_out && wav_len_out, ESP_ERR_INVALID_ARG,
                        TAG, "invalid PCM WAV wrap args");
    const size_t wav_len = 44 + pcm_len;
    uint8_t *wav = (uint8_t *)cloud_audio_malloc(wav_len);
    ESP_RETURN_ON_FALSE(wav != NULL, ESP_ERR_NO_MEM, TAG, "PCM WAV allocation failed");

    memcpy(wav, "RIFF", 4);
    write_le32(wav + 4, (uint32_t)(36 + pcm_len));
    memcpy(wav + 8, "WAVEfmt ", 8);
    write_le32(wav + 16, 16);
    write_le16(wav + 20, 1);
    write_le16(wav + 22, 1);
    write_le32(wav + 24, sample_rate);
    write_le32(wav + 28, sample_rate * 2);
    write_le16(wav + 32, 2);
    write_le16(wav + 34, 16);
    memcpy(wav + 36, "data", 4);
    write_le32(wav + 40, (uint32_t)pcm_len);
    memcpy(wav + 44, pcm, pcm_len);

    *wav_out = wav;
    *wav_len_out = wav_len;
    return ESP_OK;
}

static esp_err_t build_wav_from_pcm(const int16_t *pcm, size_t samples, uint8_t **wav_out, size_t *wav_len_out)
{
    ESP_RETURN_ON_FALSE(pcm && samples > 0 && wav_out && wav_len_out, ESP_ERR_INVALID_ARG, TAG, "invalid PCM");
    const uint32_t data_bytes = samples * sizeof(int16_t);
    const size_t wav_len = 44 + data_bytes;
    uint8_t *wav = (uint8_t *)cloud_audio_malloc(wav_len);
    ESP_RETURN_ON_FALSE(wav != NULL, ESP_ERR_NO_MEM, TAG, "WAV allocation failed");
    memcpy(wav, "RIFF", 4);
    write_le32(wav + 4, 36 + data_bytes);
    memcpy(wav + 8, "WAVEfmt ", 8);
    write_le32(wav + 16, 16);
    write_le16(wav + 20, 1);
    write_le16(wav + 22, 1);
    write_le32(wav + 24, CONFIG_VOICE_INPUT_SAMPLE_RATE);
    write_le32(wav + 28, CONFIG_VOICE_INPUT_SAMPLE_RATE * 2);
    write_le16(wav + 32, 2);
    write_le16(wav + 34, 16);
    memcpy(wav + 36, "data", 4);
    write_le32(wav + 40, data_bytes);
    memcpy(wav + 44, pcm, data_bytes);
    *wav_out = wav;
    *wav_len_out = wav_len;
    return ESP_OK;
}

static esp_err_t base64_encode_alloc(const uint8_t *input, size_t input_len, char **out)
{
    ESP_RETURN_ON_FALSE(input && input_len > 0 && out, ESP_ERR_INVALID_ARG, TAG, "invalid base64 encode args");
    *out = NULL;
    size_t needed = 0;
    int ret = mbedtls_base64_encode(NULL, 0, &needed, input, input_len);
    if (ret != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL || needed == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    char *buffer = (char *)cloud_audio_malloc(needed + 1);
    ESP_RETURN_ON_FALSE(buffer != NULL, ESP_ERR_NO_MEM, TAG, "base64 allocation failed");
    ret = mbedtls_base64_encode((unsigned char *)buffer, needed, &needed, input, input_len);
    if (ret != 0) {
        free(buffer);
        return ESP_ERR_INVALID_ARG;
    }
    buffer[needed] = '\0';
    *out = buffer;
    return ESP_OK;
}

static esp_err_t extract_mimo_asr_text(const http_buffer_t *response, char **text_out)
{
    ESP_RETURN_ON_FALSE(response && response->data && text_out, ESP_ERR_INVALID_ARG, TAG, "invalid ASR response args");
    *text_out = NULL;

    if (response->len <= 0 || strlen(response->data) != (size_t)response->len ||
        json_contains_nul_escape(response->data)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    cJSON *root = cJSON_ParseWithOpts(response->data, NULL, true);
    if (!cJSON_IsObject(root)) {
        ESP_LOGW(TAG, "ASR response is not JSON");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    bool schema_valid = true;
    const char *text = NULL;
    unsigned int text_candidates = 0;
    const cJSON *choices = get_unique_object_item(root, "choices", &schema_valid);
    if (choices != NULL) {
        if (!cJSON_IsArray(choices) || cJSON_GetArraySize(choices) < 1) {
            schema_valid = false;
        } else {
            const cJSON *first = cJSON_GetArrayItem(choices, 0);
            const cJSON *message = get_unique_object_item(first, "message", &schema_valid);
            const cJSON *content = message != NULL
                                       ? get_unique_object_item(message, "content", &schema_valid)
                                       : NULL;
            if (!cJSON_IsObject(first) || !cJSON_IsObject(message) ||
                !cJSON_IsString(content) || content->valuestring == NULL) {
                schema_valid = false;
            } else {
                text = content->valuestring;
                text_candidates++;
            }
        }
    }

    const cJSON *direct_text = get_unique_object_item(root, "text", &schema_valid);
    if (direct_text != NULL) {
        if (!cJSON_IsString(direct_text) || direct_text->valuestring == NULL) {
            schema_valid = false;
        } else {
            text = direct_text->valuestring;
            text_candidates++;
        }
    }
    const cJSON *transcript = get_unique_object_item(root, "transcript", &schema_valid);
    if (transcript != NULL) {
        if (!cJSON_IsString(transcript) || transcript->valuestring == NULL) {
            schema_valid = false;
        } else {
            text = transcript->valuestring;
            text_candidates++;
        }
    }

    if (!schema_valid || text_candidates != 1 || text == NULL) {
        ESP_LOGW(TAG, "ASR response JSON has an invalid or ambiguous text field");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    const size_t text_len = strnlen(text, CLOUD_AUDIO_MAX_TRANSCRIPT_BYTES);
    if (text_len == 0 || text_len >= CLOUD_AUDIO_MAX_TRANSCRIPT_BYTES ||
        !valid_utf8_text(text, text_len)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_SIZE;
    }
    *text_out = (char *)cloud_audio_malloc(text_len + 1);
    if (*text_out != NULL) {
        memcpy(*text_out, text, text_len + 1);
    }
    cJSON_Delete(root);
    return *text_out ? ESP_OK : ESP_ERR_NO_MEM;
}

static const char *find_wake_phrase(const char *text)
{
    if (text == NULL || text[0] == '\0' || CONFIG_CLOUD_AUDIO_WAKE_PHRASE[0] == '\0') {
        return NULL;
    }
    return strstr(text, CONFIG_CLOUD_AUDIO_WAKE_PHRASE);
}

typedef enum {
    MIC_TRANSCRIPT_IGNORE = 0,
    MIC_TRANSCRIPT_STRONG_WAKE,
    MIC_TRANSCRIPT_QUESTION,
} mic_transcript_intent_t;

static bool contains_token(const char *text, const char *token)
{
    return text && token && token[0] != '\0' && strstr(text, token) != NULL;
}

static const char *find_strong_question_phrase(const char *text, size_t *phrase_len)
{
    if (phrase_len) {
        *phrase_len = 0;
    }
    if (text == NULL || text[0] == '\0') {
        return NULL;
    }

    const char *configured = find_wake_phrase(text);
    if (configured) {
        if (phrase_len) {
            *phrase_len = strlen(CONFIG_CLOUD_AUDIO_WAKE_PHRASE);
        }
        return configured;
    }

    static const char *const phrases[] = {
        "\u6211\u60f3\u95ee",
        "\u8bf7\u95ee",
        "\u95ee\u4e00\u4e0b",
        "\u5e2e\u6211\u770b\u770b",
        "\u5e2e\u6211\u770b\u4e00\u4e0b",
    };
    for (size_t i = 0; i < sizeof(phrases) / sizeof(phrases[0]); i++) {
        const char *pos = strstr(text, phrases[i]);
        if (pos) {
            if (phrase_len) {
                *phrase_len = strlen(phrases[i]);
            }
            return pos;
        }
    }
    return NULL;
}

static bool transcript_is_short_casual_noise(const char *text)
{
    if (text == NULL) {
        return true;
    }
    const size_t len = strlen(text);
    if (len == 0) {
        return true;
    }
    if (len > 18) {
        return false;
    }

    static const char *const noises[] = {
        "\u55ef",
        "\u554a",
        "\u54e6",
        "\u597d\u5427",
        "\u7b97\u4e86",
        "\u6ca1\u4e8b",
        "yeah",
        "ok",
        "okay",
    };
    for (size_t i = 0; i < sizeof(noises) / sizeof(noises[0]); i++) {
        if (contains_token(text, noises[i])) {
            return true;
        }
    }
    return false;
}

static mic_transcript_intent_t classify_mic_transcript(const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return MIC_TRANSCRIPT_IGNORE;
    }
    if (find_strong_question_phrase(text, NULL) != NULL) {
        return MIC_TRANSCRIPT_STRONG_WAKE;
    }
    if (transcript_is_short_casual_noise(text)) {
        return MIC_TRANSCRIPT_IGNORE;
    }

    static const char *const question_tokens[] = {
        "\u4ec0\u4e48",
        "\u4e3a\u4ec0\u4e48",
        "\u600e\u4e48",
        "\u54ea\u91cc",
        "\u54ea\u4e2a",
        "\u80fd\u4e0d\u80fd",
        "\u53ef\u4ee5\u5417",
        "\u662f\u4e0d\u662f",
        "\u600e\u4e48\u529e",
        "\u591a\u5c11",
        "\u51e0",
        "\u5417",
        "\u5462",
        "?",
        "\uff1f",
        "\u4e3a\u6211\u4ecb\u7ecd",
        "\u7ed9\u6211\u4ecb\u7ecd",
        "\u5e2e\u6211\u4ecb\u7ecd",
        "\u8bf7\u4ecb\u7ecd",
        "\u4ecb\u7ecd\u4e0b",
        "\u4ecb\u7ecd\u4e00\u4e0b",
        "\u4ecb\u7ecd\u4ecb\u7ecd",
        "\u8bf4\u660e\u4e00\u4e0b",
        "\u8bf4\u660e\u4e0b",
        "\u8bf7\u8bf4\u660e",
        "\u8bb2\u89e3\u4e00\u4e0b",
        "\u8bb2\u89e3\u4e0b",
        "\u89e3\u91ca\u4e00\u4e0b",
        "\u89e3\u91ca\u4e0b",
        "\u8bb2\u8bb2",
        "\u8bf4\u8bf4",
        "\u770b\u770b",
        "\u5e2e\u6211\u770b",
        "\u5e2e\u6211\u770b\u770b",
        "\u5e2e\u6211\u770b\u4e00\u4e0b",
        "\u770b\u4e00\u4e0b",
        "\u5e2e\u6211\u5224\u65ad",
    };
    for (size_t i = 0; i < sizeof(question_tokens) / sizeof(question_tokens[0]); i++) {
        if (contains_token(text, question_tokens[i])) {
            return MIC_TRANSCRIPT_QUESTION;
        }
    }
    return MIC_TRANSCRIPT_IGNORE;
}

static char *copy_question_from_transcript(const char *text, mic_transcript_intent_t *intent_out)
{
    mic_transcript_intent_t intent = classify_mic_transcript(text);
    if (intent_out) {
        *intent_out = intent;
    }
    if (intent == MIC_TRANSCRIPT_IGNORE) {
        return NULL;
    }

    size_t phrase_len = 0;
    const char *wake = find_strong_question_phrase(text, &phrase_len);
    const char *question = (wake != NULL) ? wake + phrase_len : text;
    while (*question == ' ' || *question == '\t' || *question == ':' || *question == ',' ||
           *question == '?' || *question == '!') {
        question++;
    }
    if (question[0] == '\0') {
        question = text;
    }
    return strdup(question);
}

static bool mic_question_needs_vision(const char *question)
{
    if (question == NULL || question[0] == '\0') {
        return false;
    }

    static const char *const vision_tokens[] = {
        "\u524d\u9762",
        "\u524d\u65b9",
        "\u5468\u56f4",
        "\u56db\u5468",
        "\u753b\u9762",
        "\u73af\u5883",
        "\u8fd9\u662f\u4ec0\u4e48",
        "\u90a3\u662f\u4ec0\u4e48",
        "\u6709\u6ca1\u6709",
        "\u6709\u4ec0\u4e48",
        "\u770b\u5230",
        "\u770b\u89c1",
        "\u770b\u770b",
        "\u770b\u4e00\u4e0b",
        "\u5e2e\u6211\u770b",
        "\u5e2e\u6211\u770b\u770b",
        "\u5e2e\u6211\u770b\u4e00\u4e0b",
        "\u4ecb\u7ecd",
        "\u4ecb\u7ecd\u4e00\u4e0b",
        "\u8bf4\u660e",
        "\u8bb2\u89e3",
        "\u969c\u788d",
        "\u884c\u4eba",
        "\u8f66\u8f86",
        "\u7ea2\u7eff\u706f",
        "\u8def\u51b5",
    };
    for (size_t i = 0; i < sizeof(vision_tokens) / sizeof(vision_tokens[0]); i++) {
        if (contains_token(question, vision_tokens[i])) {
            return true;
        }
    }
    return false;
}

static uint32_t voice_chain_generation_from_ctx(void *user_ctx)
{
    return (uint32_t)(uintptr_t)user_ctx;
}

static void queue_voice_chain_tts_guarded(const char *text,
                                          uint32_t voice_chain_generation,
                                          tts_source_guard_t source_guard)
{
    if (!voice_chain_is_current(voice_chain_generation)) {
        ESP_LOGI(TAG, "discarded stale voice-chain TTS callback");
        return;
    }
    const char *reply = text && text[0] ? text :
                        "\u6211\u6ca1\u6709\u7406\u89e3\u60a8\u7684\u610f\u601d\uff0c\u80fd\u518d\u8bf4\u4e00\u904d\u5417";
    esp_err_t speak_ret = enqueue_tts_request_online(reply, true, voice_chain_generation,
                                                      CLOUD_AUDIO_TTS_PRIORITY_USER, true, 0,
                                                      source_guard);
    if (speak_ret != ESP_OK) {
        ESP_LOGW(TAG, "queue voice chain TTS failed: %s", esp_err_to_name(speak_ret));
        voice_chain_release(voice_chain_generation);
    }
}

static void queue_voice_chain_tts_and_finish(const char *text,
                                             uint32_t voice_chain_generation)
{
    queue_voice_chain_tts_guarded(text, voice_chain_generation,
                                  TTS_SOURCE_GUARD_NONE);
}

static void mic_llm_response_cb(esp_err_t err, const char *answer, void *user_ctx)
{
    const uint32_t voice_chain_generation = voice_chain_generation_from_ctx(user_ctx);
    if (!voice_chain_is_current(voice_chain_generation)) {
        ESP_LOGI(TAG, "discarded stale microphone LLM callback");
        return;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "microphone LLM answer failed: %s", esp_err_to_name(err));
        queue_voice_chain_tts_guarded("\u62b1\u6b49\uff0c\u6211\u73b0\u5728\u6ca1\u80fd\u751f\u6210\u56de\u7b54\uff0c\u8bf7\u518d\u95ee\u4e00\u6b21\u3002",
                                      voice_chain_generation,
                                      TTS_SOURCE_GUARD_CLOUD_LLM);
        return;
    }

    ESP_LOGI(TAG, "microphone LLM answer ready: text_bytes=%u",
             (unsigned)(answer ? strlen(answer) : 0));
    queue_voice_chain_tts_guarded(answer && answer[0] ? answer : "\u6211\u8fd8\u6ca1\u6709\u60f3\u597d\u600e\u4e48\u56de\u7b54\uff0c\u8bf7\u518d\u95ee\u4e00\u6b21\u3002",
                                  voice_chain_generation,
                                  TTS_SOURCE_GUARD_CLOUD_LLM);
}

static void mic_vision_response_cb(esp_err_t err, const char *answer, void *user_ctx)
{
    const uint32_t voice_chain_generation = voice_chain_generation_from_ctx(user_ctx);
    if (!voice_chain_is_current(voice_chain_generation)) {
        ESP_LOGI(TAG, "discarded stale microphone vision callback");
        return;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "microphone vision answer failed: %s", esp_err_to_name(err));
        queue_voice_chain_tts_guarded("\u6211\u73b0\u5728\u8fd8\u770b\u4e0d\u5230\u6e05\u6670\u753b\u9762\uff0c\u8bf7\u7a0d\u540e\u518d\u8bd5\u3002",
                                      voice_chain_generation,
                                      TTS_SOURCE_GUARD_CLOUD_VISION);
        return;
    }

    ESP_LOGI(TAG, "microphone vision answer ready: text_bytes=%u",
             (unsigned)(answer ? strlen(answer) : 0));
    queue_voice_chain_tts_guarded(answer && answer[0] ? answer : "\u6211\u770b\u5230\u4e86\u753b\u9762\uff0c\u4f46\u6ca1\u6709\u5f97\u5230\u6709\u6548\u56de\u7b54\u3002",
                                  voice_chain_generation,
                                  TTS_SOURCE_GUARD_CLOUD_VISION);
}

static void submit_mic_transcript_to_llm(const char *text, bool prompt_on_missing_wake,
                                         uint32_t voice_chain_generation)
{
    if (text == NULL || text[0] == '\0' || !voice_chain_is_current(voice_chain_generation)) {
        return;
    }

    /* Jobs admitted during ASR must not get ahead of its user-visible answer. */
    cloud_vision_cancel_all_requests_async();
    cloud_llm_cancel_all_requests();

    mic_transcript_intent_t intent = MIC_TRANSCRIPT_IGNORE;
    char *question = copy_question_from_transcript(text, &intent);
    if (question == NULL) {
        ESP_LOGI(TAG, "microphone transcript ignored because it is not a question");
        if (prompt_on_missing_wake) {
            queue_voice_chain_tts_and_finish("\u6211\u542c\u5230\u4e86\uff0c\u4f46\u4e0d\u786e\u5b9a\u4f60\u60f3\u95ee\u4ec0\u4e48\u3002\u8bf7\u8bf4\u6211\u60f3\u95ee\uff0c\u7136\u540e\u8bf4\u95ee\u9898\u3002",
                                             voice_chain_generation);
        } else {
            voice_chain_release(voice_chain_generation);
        }
        return;
    }
    ESP_LOGI(TAG, "microphone transcript accepted: intent=%s",
             intent == MIC_TRANSCRIPT_STRONG_WAKE ? "strong_wake" : "question");

    if (mic_question_needs_vision(question)) {
        char vision_question[512];
        snprintf(vision_question, sizeof(vision_question),
                 "%s\n\n"
                 "Please answer based on the current camera image. If safety is involved, "
                 "give a clear action first, then briefly describe key objects or obstacles.",
                 question);
        esp_err_t vision_ret =
            cloud_vision_ask_current_frame_callback_async(vision_question, mic_vision_response_cb,
                                                          (void *)(uintptr_t)voice_chain_generation);
        free(question);
        if (vision_ret != ESP_OK) {
            ESP_LOGW(TAG, "queue microphone vision question failed: %s", esp_err_to_name(vision_ret));
            queue_voice_chain_tts_and_finish("\u73b0\u5728\u8fd8\u6ca1\u6709\u53ef\u7528\u7684\u76f8\u673a\u753b\u9762\uff0c\u8bf7\u7a0d\u540e\u518d\u8bd5\u3002",
                                             voice_chain_generation);
        }
        return;
    }

    char context[640];
    speech_semantics_get_recent_context(context, sizeof(context));
    char prompt[1280];
    snprintf(prompt, sizeof(prompt),
             "User voice question: %s\n\n"
             "Recent device observation log: %s\n\n"
             "Please infer the user environment from the observation log. If the log is unrelated, answer the user question first. "
             "If travel safety is involved, give a clear action first, then briefly explain. "
             "If you do not understand, ask the user in Chinese to repeat the question. "
             "Never mention model failures, empty model output, JSON, HTTP, or internal errors.",
             question,
             context);

    const cloud_llm_request_t request = {
        .prompt = prompt,
        .callback = mic_llm_response_cb,
        .user_ctx = (void *)(uintptr_t)voice_chain_generation,
        .priority = CLOUD_LLM_PRIORITY_USER,
    };
    esp_err_t ret = cloud_llm_submit_text_async(&request);
    free(question);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "queue microphone transcript to LLM failed: %s", esp_err_to_name(ret));
        queue_voice_chain_tts_and_finish("\u95ee\u9898\u5df2\u6536\u5230\uff0c\u4f46\u6682\u65f6\u65e0\u6cd5\u63d0\u4ea4\u7ed9\u5927\u6a21\u578b\uff0c\u8bf7\u518d\u8bd5\u4e00\u6b21\u3002",
                                         voice_chain_generation);
    }
}


static esp_err_t pcm_buffer_init(pcm_buffer_t *buffer, size_t requested_samples)
{
    ESP_RETURN_ON_FALSE(buffer, ESP_ERR_INVALID_ARG, TAG, "missing PCM buffer");
    const size_t max_samples = CONFIG_CLOUD_AUDIO_MAX_PCM_BYTES / sizeof(int16_t);
    ESP_RETURN_ON_FALSE(max_samples > 0, ESP_ERR_INVALID_SIZE, TAG, "PCM limit is too small");
    if (requested_samples == 0 || requested_samples > max_samples) {
        requested_samples = max_samples;
    }
    buffer->data = (int16_t *)cloud_audio_malloc(requested_samples * sizeof(int16_t));
    ESP_RETURN_ON_FALSE(buffer->data != NULL, ESP_ERR_NO_MEM, TAG, "PCM buffer allocation failed");
    buffer->samples = 0;
    buffer->capacity = requested_samples;
    return ESP_OK;
}

#if CLOUD_AUDIO_AUTO_WAKE_ENABLED
static uint32_t pcm_mean_abs(const int16_t *samples, size_t sample_count)
{
    if (samples == NULL || sample_count == 0) {
        return 0;
    }
    uint64_t sum = 0;
    for (size_t i = 0; i < sample_count; i++) {
        int32_t v = samples[i];
        sum += (uint32_t)(v < 0 ? -v : v);
    }
    return (uint32_t)(sum / sample_count);
}
#endif

static esp_err_t record_pcm_fixed(uint32_t duration_ms, pcm_buffer_t *buffer,
                                  uint32_t cancel_generation,
                                  int64_t deadline_us)
{
    ESP_RETURN_ON_FALSE(buffer, ESP_ERR_INVALID_ARG, TAG, "missing PCM output");
    size_t sample_count = ((size_t)CONFIG_VOICE_INPUT_SAMPLE_RATE * duration_ms) / 1000;
    const size_t available = buffer->capacity - buffer->samples;
    if (sample_count > available) {
        ESP_LOGW(TAG, "microphone capture clipped to bounded PCM buffer");
        sample_count = available;
    }
    ESP_RETURN_ON_FALSE(sample_count > 0, ESP_ERR_INVALID_SIZE, TAG, "PCM buffer is full");

    size_t total_read = 0;
    while (total_read < sample_count) {
        if (is_record_cancelled(cancel_generation)) {
            return ESP_ERR_INVALID_STATE;
        }
        if (deadline_us > 0 && esp_timer_get_time() >= deadline_us) {
            return ESP_ERR_TIMEOUT;
        }
        size_t samples_read = 0;
        size_t remaining = sample_count - total_read;
        size_t chunk = remaining > 512 ? 512 : remaining;
        esp_err_t err = voice_input_read(buffer->data + buffer->samples + total_read,
                                         chunk,
                                         &samples_read,
                                         100);
        if (err != ESP_OK) {
            return err;
        }
        if (samples_read == 0) {
            return ESP_ERR_TIMEOUT;
        }
        total_read += samples_read;
    }
    buffer->samples += total_read;
    return ESP_OK;
}

#if CLOUD_AUDIO_AUTO_WAKE_ENABLED
static esp_err_t record_pcm_until_silence(pcm_buffer_t *buffer,
                                          uint32_t cancel_generation,
                                          int64_t deadline_us)
{
    ESP_RETURN_ON_FALSE(buffer, ESP_ERR_INVALID_ARG, TAG, "missing PCM output");
    const size_t chunk_samples = 512;
    const uint32_t chunk_ms = (uint32_t)((chunk_samples * 1000U) / CONFIG_VOICE_INPUT_SAMPLE_RATE);
    uint32_t silence_ms = 0;
    uint32_t recorded_ms = 0;

    while (recorded_ms < CONFIG_CLOUD_AUDIO_WAKE_LISTEN_MAX_EXTRA_MS) {
        if (is_record_cancelled(cancel_generation)) {
            return ESP_ERR_INVALID_STATE;
        }
        if (deadline_us > 0 && esp_timer_get_time() >= deadline_us) {
            return ESP_ERR_TIMEOUT;
        }
        const size_t available = buffer->capacity - buffer->samples;
        if (available == 0) {
            ESP_LOGI(TAG, "auto wake continuation reached bounded PCM limit");
            return ESP_OK;
        }
        const size_t read_samples = available < chunk_samples ? available : chunk_samples;
        size_t samples_read = 0;
        esp_err_t err = voice_input_read(buffer->data + buffer->samples,
                                         read_samples,
                                         &samples_read,
                                         100);
        if (err != ESP_OK) {
            return err;
        }
        if (samples_read == 0) {
            return ESP_ERR_TIMEOUT;
        }
        uint32_t mean_abs = pcm_mean_abs(buffer->data + buffer->samples, samples_read);
        buffer->samples += samples_read;
        uint32_t elapsed_ms = samples_read > 0
                                  ? (uint32_t)((samples_read * 1000U) / CONFIG_VOICE_INPUT_SAMPLE_RATE)
                                  : chunk_ms;
        recorded_ms += elapsed_ms;
        if (mean_abs < CONFIG_CLOUD_AUDIO_WAKE_LISTEN_SILENCE_THRESHOLD) {
            silence_ms += elapsed_ms;
            if (silence_ms >= CONFIG_CLOUD_AUDIO_WAKE_LISTEN_SILENCE_MS) {
                ESP_LOGI(TAG, "auto wake continuation stopped after silence: extra_ms=%u", (unsigned)recorded_ms);
                return ESP_OK;
            }
        } else {
            silence_ms = 0;
        }
    }
    ESP_LOGI(TAG, "auto wake continuation reached max extra duration: extra_ms=%u", (unsigned)recorded_ms);
    return ESP_OK;
}
#endif

static esp_err_t cancel_competing_cloud_for_asr(uint32_t cancel_generation,
                                                int64_t deadline_us)
{
    cloud_audio_cancel_pending_tts_nonblocking(false);
    (void)speech_player_cancel_external_audio();

    uint32_t remaining_ms = 0;
    ESP_RETURN_ON_ERROR(deadline_remaining_ms(deadline_us, &remaining_ms), TAG,
                        "ASR deadline expired before vision cancellation");
    uint32_t wait_ms = remaining_ms < CONFIG_CLOUD_AUDIO_HTTP_LOCK_TIMEOUT_MS
                           ? remaining_ms : CONFIG_CLOUD_AUDIO_HTTP_LOCK_TIMEOUT_MS;
    esp_err_t err = cloud_vision_cancel_all_requests_sync(wait_ms);
    if (err != ESP_OK && err != ESP_ERR_NOT_SUPPORTED) {
        return err;
    }
    if (is_record_cancelled(cancel_generation)) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_RETURN_ON_ERROR(deadline_remaining_ms(deadline_us, &remaining_ms), TAG,
                        "ASR deadline expired before LLM cancellation");
    wait_ms = remaining_ms < CONFIG_CLOUD_AUDIO_HTTP_LOCK_TIMEOUT_MS
                  ? remaining_ms : CONFIG_CLOUD_AUDIO_HTTP_LOCK_TIMEOUT_MS;
    err = cloud_llm_cancel_all_requests_sync(wait_ms);
    if (err != ESP_OK && err != ESP_ERR_NOT_SUPPORTED) {
        return err;
    }
    if (is_record_cancelled(cancel_generation)) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_RETURN_ON_ERROR(deadline_remaining_ms(deadline_us, &remaining_ms), TAG,
                        "ASR deadline expired after cloud cancellation");

    /* A callback already inside its dispatch barrier may have queued TTS. */
    cloud_audio_cancel_pending_tts_nonblocking(false);
    (void)speech_player_cancel_external_audio();
    return is_record_cancelled(cancel_generation) ? ESP_ERR_INVALID_STATE : ESP_OK;
}

static esp_err_t perform_asr_from_pcm(const int16_t *pcm, size_t samples,
                                      uint32_t cancel_generation,
                                      int64_t deadline_us,
                                      char **text_out)
{
    ESP_RETURN_ON_FALSE(text_out, ESP_ERR_INVALID_ARG, TAG, "missing text_out");
    *text_out = NULL;
    if (CONFIG_CLOUD_AUDIO_MIC_UPLOAD_URL[0] == '\0') {
        ESP_LOGW(TAG, "CLOUD_AUDIO_MIC_UPLOAD_URL is empty; configure it locally with idf.py menuconfig");
        return ESP_ERR_INVALID_STATE;
    }
    if (CONFIG_CLOUD_AUDIO_MIC_UPLOAD_API_KEY[0] == '\0') {
        ESP_LOGW(TAG, "CLOUD_AUDIO_MIC_UPLOAD_API_KEY status=EMPTY; configure it locally with idf.py menuconfig");
        return ESP_ERR_INVALID_STATE;
    }

    if (is_record_cancelled(cancel_generation)) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_RETURN_ON_ERROR(cancel_competing_cloud_for_asr(cancel_generation, deadline_us),
                        TAG, "cancel competing cloud work before ASR failed");

    uint32_t remaining_ms = 0;
    ESP_RETURN_ON_ERROR(deadline_remaining_ms(deadline_us, &remaining_ms), TAG,
                        "ASR deadline expired before cloud gate");
    const uint32_t gate_wait_ms = remaining_ms < CONFIG_CLOUD_AUDIO_HTTP_LOCK_TIMEOUT_MS
                                      ? remaining_ms : CONFIG_CLOUD_AUDIO_HTTP_LOCK_TIMEOUT_MS;
    size_t peak_bytes = 0;
    size_t largest_allocation_bytes = 0;
    ESP_RETURN_ON_ERROR(asr_memory_budget(samples, &peak_bytes,
                                          &largest_allocation_bytes),
                        TAG, "calculate ASR memory budget failed");
    record_gate_cancel_ctx_t cancel_ctx = {
        .cancel_generation = cancel_generation,
        .deadline_us = deadline_us,
    };
    esp_err_t err = runtime_gate_enter_cloud_http_priority_memory_cancellable(
        "cloud_asr", RUNTIME_GATE_CLOUD_PRIORITY_USER,
        gate_wait_ms, peak_bytes, largest_allocation_bytes,
        record_gate_cancelled, &cancel_ctx);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t *wav = NULL;
    size_t wav_len = 0;
    char *audio_b64 = NULL;
    char *body = NULL;
    http_buffer_t response = {
        .is_tts = false,
        .cancel_generation = cancel_generation,
    };

    err = build_wav_from_pcm(pcm, samples, &wav, &wav_len);
    if (err != ESP_OK) {
        goto cleanup;
    }
    if (is_record_cancelled(cancel_generation) ||
        esp_timer_get_time() >= deadline_us) {
        err = is_record_cancelled(cancel_generation)
                  ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT;
        goto cleanup;
    }

    err = base64_encode_alloc(wav, wav_len, &audio_b64);
    free(wav);
    wav = NULL;
    if (err != ESP_OK) {
        goto cleanup;
    }

    int body_len = snprintf(NULL, 0,
                            "{\"model\":\"%s\",\"messages\":[{\"role\":\"user\",\"content\":["
                            "{\"type\":\"input_audio\",\"input_audio\":{\"data\":\"%s\",\"format\":\"wav\"}}]}],"
                            "\"stream\":false}",
                            CONFIG_CLOUD_AUDIO_MIC_ASR_MODEL, audio_b64);
    if (body_len < 0) {
        err = ESP_FAIL;
        goto cleanup;
    }
    body = (char *)cloud_audio_malloc((size_t)body_len + 1);
    if (body == NULL) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    snprintf(body, body_len + 1,
             "{\"model\":\"%s\",\"messages\":[{\"role\":\"user\",\"content\":["
             "{\"type\":\"input_audio\",\"input_audio\":{\"data\":\"%s\",\"format\":\"wav\"}}]}],"
             "\"stream\":false}",
             CONFIG_CLOUD_AUDIO_MIC_ASR_MODEL, audio_b64);
    free(audio_b64);
    audio_b64 = NULL;

    if (is_record_cancelled(cancel_generation) ||
        esp_timer_get_time() >= deadline_us) {
        err = is_record_cancelled(cancel_generation)
                  ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT;
        goto cleanup;
    }

    response.data = (char *)cloud_audio_calloc(1, (size_t)CONFIG_CLOUD_AUDIO_ASR_MAX_RESPONSE_BYTES + 1);
    response.capacity = CONFIG_CLOUD_AUDIO_ASR_MAX_RESPONSE_BYTES + 1;
    if (!response.data) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    ESP_LOGI(TAG, "calling cloud ASR: samples=%u response_limit=%d",
             (unsigned)samples, CONFIG_CLOUD_AUDIO_ASR_MAX_RESPONSE_BYTES);
    err = deadline_remaining_ms(deadline_us, &remaining_ms);
    if (err != ESP_OK) {
        goto cleanup;
    }
    const uint32_t http_timeout_ms = remaining_ms < CONFIG_CLOUD_AUDIO_HTTP_TIMEOUT_MS
                                         ? remaining_ms : CONFIG_CLOUD_AUDIO_HTTP_TIMEOUT_MS;
    err = post_json_locked(CONFIG_CLOUD_AUDIO_MIC_UPLOAD_URL, CONFIG_CLOUD_AUDIO_MIC_UPLOAD_API_KEY,
                           "api-key", body, http_timeout_ms, &response);
    if (err == ESP_OK && !is_record_cancelled(cancel_generation) &&
        esp_timer_get_time() < deadline_us) {
        err = extract_mimo_asr_text(&response, text_out);
    } else if (err == ESP_OK) {
        err = is_record_cancelled(cancel_generation)
                  ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT;
    }
    if (err == ESP_OK && (is_record_cancelled(cancel_generation) ||
                          esp_timer_get_time() >= deadline_us)) {
        free(*text_out);
        *text_out = NULL;
        err = is_record_cancelled(cancel_generation)
                  ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT;
    }

cleanup:
    free(wav);
    free(audio_b64);
    free(body);
    free(response.data);
    runtime_gate_leave_cloud_http("cloud_asr");
    return err;
}

static esp_err_t wait_for_yolo_warmup_or_cancel(uint32_t cancel_generation,
                                                int64_t deadline_us)
{
    while (!is_record_cancelled(cancel_generation)) {
        uint32_t remaining_ms = 0;
        esp_err_t err = deadline_remaining_ms(deadline_us, &remaining_ms);
        if (err != ESP_OK) {
            return err;
        }
        const uint32_t wait_ms = remaining_ms < 100U ? remaining_ms : 100U;
        err = runtime_gate_wait_yolo_warmup_done_timeout(wait_ms);
        if (err == ESP_OK) {
            return ESP_OK;
        }
        if (err != ESP_ERR_TIMEOUT) {
            return err;
        }
    }
    return ESP_ERR_INVALID_STATE;
}

static esp_err_t reserve_and_start_microphone_capture(uint32_t cancel_generation,
                                                      int64_t deadline_us)
{
    while (!try_claim_microphone_capture()) {
        if (is_record_cancelled(cancel_generation)) {
            return ESP_ERR_INVALID_STATE;
        }
        if (deadline_us > 0 && esp_timer_get_time() >= deadline_us) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    /* Reserve output first. The reservation blocks new playback while the
     * existing TX owner drains, and is owned by this recording task. */
    esp_err_t err = speech_player_reserve_input_capture();
    const bool speech_path_reserved = err == ESP_OK;
    while (err == ESP_OK) {
        if (is_record_cancelled(cancel_generation)) {
            err = ESP_ERR_INVALID_STATE;
            break;
        }
        uint32_t remaining_ms = 0;
        err = deadline_remaining_ms(deadline_us, &remaining_ms);
        if (err != ESP_OK) {
            break;
        }
        const uint32_t wait_ms = remaining_ms < 20U ? remaining_ms : 20U;
        err = speech_player_wait_output_idle(wait_ms);
        if (err == ESP_ERR_TIMEOUT) {
            err = ESP_OK;
            continue;
        }
        break;
    }
    if (err == ESP_OK && is_record_cancelled(cancel_generation)) {
        err = ESP_ERR_INVALID_STATE;
    }
    if (err == ESP_OK && deadline_us > 0 && esp_timer_get_time() >= deadline_us) {
        err = ESP_ERR_TIMEOUT;
    }
    if (err == ESP_OK) {
        err = voice_input_start();
    }
    if (err != ESP_OK) {
        if (speech_path_reserved) {
            (void)speech_player_release_input_capture();
        }
        release_microphone_capture_claim();
    }
    return err;
}

static esp_err_t stop_and_release_microphone_capture(void)
{
    esp_err_t err = voice_input_stop();
    esp_err_t speech_err = speech_player_release_input_capture();
    release_microphone_capture_claim();
    if (err == ESP_OK) {
        err = speech_err;
    }
    return err;
}

static esp_err_t perform_record_upload(uint32_t duration_ms, uint32_t cancel_generation,
                                       int64_t deadline_us,
                                       char **text_out)
{
    ESP_RETURN_ON_FALSE(text_out, ESP_ERR_INVALID_ARG, TAG, "missing text_out");
    *text_out = NULL;

    pcm_buffer_t pcm = {0};
    size_t requested_samples = ((size_t)CONFIG_VOICE_INPUT_SAMPLE_RATE * duration_ms) / 1000;
    esp_err_t err = pcm_buffer_init(&pcm, requested_samples);
    if (err != ESP_OK) {
        return err;
    }
    err = wait_for_yolo_warmup_or_cancel(cancel_generation, deadline_us);
    if (err == ESP_OK) {
        err = reserve_and_start_microphone_capture(cancel_generation, deadline_us);
    }
    if (err == ESP_OK) {
        err = record_pcm_fixed(duration_ms, &pcm, cancel_generation, deadline_us);
        esp_err_t stop_err = stop_and_release_microphone_capture();
        if (err == ESP_OK) {
            err = stop_err;
        }
    }
    if (is_record_cancelled(cancel_generation)) {
        err = ESP_ERR_INVALID_STATE;
    }
    if (err != ESP_OK) {
        free(pcm.data);
        return err;
    }

    err = perform_asr_from_pcm(pcm.data, pcm.samples, cancel_generation,
                               deadline_us, text_out);
    free(pcm.data);
    return err;
}

#if CLOUD_AUDIO_AUTO_WAKE_ENABLED
static esp_err_t perform_auto_wake_record_upload(uint32_t cancel_generation,
                                                 int64_t deadline_us,
                                                 char **text_out)
{
    ESP_RETURN_ON_FALSE(text_out, ESP_ERR_INVALID_ARG, TAG, "missing text_out");
    *text_out = NULL;

    pcm_buffer_t pcm = {0};
    char *probe_text = NULL;
    esp_err_t err = pcm_buffer_init(&pcm, CONFIG_CLOUD_AUDIO_MAX_PCM_BYTES / sizeof(int16_t));
    if (err != ESP_OK) {
        return err;
    }
    err = wait_for_yolo_warmup_or_cancel(cancel_generation, deadline_us);
    if (err == ESP_OK) {
        err = reserve_and_start_microphone_capture(cancel_generation, deadline_us);
    }
    if (err == ESP_OK) {
        err = record_pcm_fixed(CONFIG_CLOUD_AUDIO_WAKE_LISTEN_RECORD_MS, &pcm,
                               cancel_generation, deadline_us);
        esp_err_t stop_err = stop_and_release_microphone_capture();
        if (err == ESP_OK) {
            err = stop_err;
        }
    }
    if (is_record_cancelled(cancel_generation)) {
        err = ESP_ERR_INVALID_STATE;
    }
    if (err != ESP_OK) {
        free(pcm.data);
        return err;
    }

    err = perform_asr_from_pcm(pcm.data, pcm.samples, cancel_generation,
                               deadline_us, &probe_text);
    if (err != ESP_OK) {
        free(pcm.data);
        return err;
    }
    ESP_LOGI(TAG, "auto wake probe completed: text_bytes=%u",
             (unsigned)(probe_text ? strlen(probe_text) : 0));
    const mic_transcript_intent_t probe_intent = classify_mic_transcript(probe_text);
    if (probe_intent == MIC_TRANSCRIPT_QUESTION) {
        ESP_LOGI(TAG, "question detected without wake phrase; submitting directly");
        *text_out = probe_text;
        free(pcm.data);
        return ESP_OK;
    }
    if (probe_intent != MIC_TRANSCRIPT_STRONG_WAKE) {
        free(probe_text);
        *text_out = NULL;
        free(pcm.data);
        return ESP_OK;
    }
    free(probe_text);

    ESP_LOGI(TAG, "wake phrase detected; continuing recording until %d ms silence",
             CONFIG_CLOUD_AUDIO_WAKE_LISTEN_SILENCE_MS);
    err = reserve_and_start_microphone_capture(cancel_generation, deadline_us);
    if (err == ESP_OK) {
        err = record_pcm_until_silence(&pcm, cancel_generation, deadline_us);
        esp_err_t stop_err = stop_and_release_microphone_capture();
        if (err == ESP_OK) {
            err = stop_err;
        }
    }
    if (is_record_cancelled(cancel_generation)) {
        err = ESP_ERR_INVALID_STATE;
    }
    if (err != ESP_OK) {
        free(pcm.data);
        return err;
    }

    err = perform_asr_from_pcm(pcm.data, pcm.samples, cancel_generation,
                               deadline_us, text_out);
    free(pcm.data);
    return err;
}
#endif

static esp_err_t take_network_dispatch_for_record(const record_task_arg_t *task_arg)
{
    ESP_RETURN_ON_FALSE(task_arg != NULL && s_network_dispatch_mutex != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "network dispatch state is not ready");
    while (!is_record_cancelled(task_arg->cancel_generation)) {
        uint32_t remaining_ms = 0;
        esp_err_t err = deadline_remaining_ms(task_arg->deadline_us, &remaining_ms);
        if (err != ESP_OK) {
            return err;
        }
        uint32_t wait_ms = remaining_ms < 20U ? remaining_ms : 20U;
        TickType_t wait_ticks = pdMS_TO_TICKS(wait_ms);
        if (wait_ticks == 0) {
            wait_ticks = 1;
        }
        if (xSemaphoreTake(s_network_dispatch_mutex, wait_ticks) == pdTRUE) {
            return ESP_OK;
        }
    }
    return ESP_ERR_INVALID_STATE;
}

static esp_err_t prepare_record_voice_chain(record_task_arg_t *task_arg)
{
    ESP_RETURN_ON_FALSE(task_arg != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "missing record task");
    if (is_record_cancelled(task_arg->cancel_generation)) {
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t remaining_ms = 0;
    ESP_RETURN_ON_ERROR(deadline_remaining_ms(task_arg->deadline_us, &remaining_ms),
                        TAG, "microphone request expired before vision barrier");
    uint32_t wait_ms = remaining_ms < CONFIG_CLOUD_AUDIO_HTTP_LOCK_TIMEOUT_MS
                           ? remaining_ms : CONFIG_CLOUD_AUDIO_HTTP_LOCK_TIMEOUT_MS;
    esp_err_t err = cloud_vision_cancel_all_requests_sync(wait_ms);
    if (err != ESP_OK && err != ESP_ERR_NOT_SUPPORTED) {
        return err;
    }
    if (is_record_cancelled(task_arg->cancel_generation)) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_RETURN_ON_ERROR(deadline_remaining_ms(task_arg->deadline_us, &remaining_ms),
                        TAG, "microphone request expired before LLM barrier");
    wait_ms = remaining_ms < CONFIG_CLOUD_AUDIO_HTTP_LOCK_TIMEOUT_MS
                  ? remaining_ms : CONFIG_CLOUD_AUDIO_HTTP_LOCK_TIMEOUT_MS;
    err = cloud_llm_cancel_all_requests_sync(wait_ms);
    if (err != ESP_OK && err != ESP_ERR_NOT_SUPPORTED) {
        return err;
    }
    if (is_record_cancelled(task_arg->cancel_generation)) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_RETURN_ON_ERROR(take_network_dispatch_for_record(task_arg), TAG,
                        "microphone network admission failed");
    if (s_event_group == NULL ||
        (xEventGroupGetBits(s_event_group) & CLOUD_AUDIO_GOT_IP_BIT) == 0 ||
        is_record_cancelled(task_arg->cancel_generation) ||
        esp_timer_get_time() >= task_arg->deadline_us) {
        xSemaphoreGive(s_network_dispatch_mutex);
        return is_record_cancelled(task_arg->cancel_generation)
                   ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT;
    }

    /* Close the gap between the synchronous barriers and final admission. */
    cloud_vision_cancel_all_requests_async();
    cloud_llm_cancel_all_requests();
    cloud_audio_cancel_pending_tts_nonblocking(false);
    (void)speech_player_cancel_external_audio();
    (void)speech_player_preempt_below(SPEECH_PLAYER_PRIORITY_HIGH);

    portENTER_CRITICAL(&s_state_lock);
    if (task_arg->cancel_generation == s_record_cancel_generation &&
        esp_timer_get_time() < task_arg->deadline_us) {
        task_arg->voice_chain_generation = begin_voice_chain_locked();
        s_explicit_record_pending = false;
    }
    portEXIT_CRITICAL(&s_state_lock);
    xSemaphoreGive(s_network_dispatch_mutex);
    return task_arg->voice_chain_generation != 0
               ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static void process_record_request(record_task_arg_t *task_arg)
{
    char *text = NULL;
    esp_err_t err = prepare_record_voice_chain(task_arg);
    if (err == ESP_OK) {
        err = perform_record_upload(task_arg->duration_ms,
                                    task_arg->cancel_generation,
                                    task_arg->deadline_us,
                                    &text);
    }
    if (task_arg->voice_chain_generation == 0) {
        portENTER_CRITICAL(&s_state_lock);
        if (task_arg->cancel_generation == s_record_cancel_generation) {
            s_explicit_record_pending = false;
        }
        portEXIT_CRITICAL(&s_state_lock);
    }
    bool cancelled = is_record_cancelled(task_arg->cancel_generation);
    bool expired = esp_timer_get_time() >= task_arg->deadline_us;
    if (err == ESP_OK && (cancelled || expired)) {
        free(text);
        text = NULL;
        err = cancelled ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT;
    }
    if (task_arg->callback && s_record_callback_mutex != NULL &&
        xSemaphoreTake(s_record_callback_mutex, portMAX_DELAY) == pdTRUE) {
        cancelled = is_record_cancelled(task_arg->cancel_generation);
        expired = esp_timer_get_time() >= task_arg->deadline_us;
        if (!cancelled && !expired) {
            task_arg->callback(err, text, task_arg->user_ctx);
        }
        xSemaphoreGive(s_record_callback_mutex);
    }
    cancelled = is_record_cancelled(task_arg->cancel_generation);
    const bool current_chain = voice_chain_is_current(task_arg->voice_chain_generation);
    expired = esp_timer_get_time() >= task_arg->deadline_us;
#if CONFIG_CLOUD_AUDIO_FORWARD_TRANSCRIPT_TO_LLM
    if (cancelled || !current_chain || expired) {
        voice_chain_release(task_arg->voice_chain_generation);
    } else if (err == ESP_OK && text != NULL && text[0] != '\0') {
        submit_mic_transcript_to_llm(text, task_arg->prompt_on_missing_wake,
                                     task_arg->voice_chain_generation);
    } else if (err == ESP_OK) {
        queue_voice_chain_tts_and_finish("\u6211\u6ca1\u6709\u542c\u6e05\uff0c\u8bf7\u518d\u8bf4\u4e00\u904d\u3002",
                                         task_arg->voice_chain_generation);
    } else {
        queue_voice_chain_tts_and_finish("\u5f55\u97f3\u8bc6\u522b\u5931\u8d25\uff0c\u8bf7\u518d\u8bd5\u4e00\u6b21\u3002",
                                         task_arg->voice_chain_generation);
    }
#elif CONFIG_CLOUD_AUDIO_FORWARD_TRANSCRIPT_TO_ASSISTANT
    if (!cancelled && current_chain && err == ESP_OK && text != NULL && text[0] != '\0') {
        voice_assistant_submit_text_question(text);
    }
    voice_chain_release(task_arg->voice_chain_generation);
#else
    voice_chain_release(task_arg->voice_chain_generation);
#endif
    free(text);
}

static void record_worker_task(void *arg)
{
    (void)arg;
    runtime_metrics_register_task("cloud_mic", xTaskGetCurrentTaskHandle());
    record_task_arg_t item;
    while (true) {
        if (xQueueReceive(s_record_queue, &item, portMAX_DELAY) == pdTRUE) {
            process_record_request(&item);
        }
    }
}


#if CLOUD_AUDIO_AUTO_WAKE_ENABLED
static bool try_begin_voice_chain(uint32_t *generation_out)
{
    bool started = false;
    portENTER_CRITICAL(&s_state_lock);
    if (s_voice_chain_active || s_explicit_record_pending) {
        started = false;
    } else {
        uint32_t generation = begin_voice_chain_locked();
        if (generation_out != NULL) {
            *generation_out = generation;
        }
        started = true;
    }
    portEXIT_CRITICAL(&s_state_lock);
    return started;
}

static void auto_wake_listen_task(void *arg)
{
    (void)arg;
    runtime_metrics_register_task("auto_wake_asr", xTaskGetCurrentTaskHandle());
    if (s_event_group != NULL) {
        xEventGroupWaitBits(s_event_group, CLOUD_AUDIO_GOT_IP_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    }
    runtime_gate_wait_yolo_warmup_done();
    ESP_LOGI(TAG, "auto wake listening started: record_ms=%d interval_ms=%d",
             CONFIG_CLOUD_AUDIO_WAKE_LISTEN_RECORD_MS,
             CONFIG_CLOUD_AUDIO_WAKE_LISTEN_INTERVAL_MS);

    while (true) {
        if (CONFIG_CLOUD_AUDIO_MIC_UPLOAD_API_KEY[0] == '\0' || CONFIG_CLOUD_AUDIO_MIC_UPLOAD_URL[0] == '\0') {
            ESP_LOGW(TAG, "auto wake listening disabled until ASR URL/API key is configured");
            vTaskDelay(pdMS_TO_TICKS(10000));
            continue;
        }
        if (s_event_group == NULL || s_network_dispatch_mutex == NULL) {
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }
        xEventGroupWaitBits(s_event_group, CLOUD_AUDIO_GOT_IP_BIT,
                            pdFALSE, pdTRUE, portMAX_DELAY);
        if (xSemaphoreTake(s_network_dispatch_mutex, portMAX_DELAY) != pdTRUE) {
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }
        if ((xEventGroupGetBits(s_event_group) & CLOUD_AUDIO_GOT_IP_BIT) == 0) {
            xSemaphoreGive(s_network_dispatch_mutex);
            continue;
        }

        uint32_t voice_chain_generation = 0;
        if (!try_begin_voice_chain(&voice_chain_generation)) {
            xSemaphoreGive(s_network_dispatch_mutex);
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }
        const uint32_t cancel_generation = record_cancel_generation();
        xSemaphoreGive(s_network_dispatch_mutex);
        const int64_t deadline_us = esp_timer_get_time() +
                                    (int64_t)CONFIG_CLOUD_AUDIO_ASR_JOB_TTL_MS * 1000;
        char *text = NULL;
        esp_err_t err = perform_auto_wake_record_upload(cancel_generation,
                                                        deadline_us,
                                                        &text);
        if (err == ESP_OK && text != NULL && text[0] != '\0') {
            ESP_LOGI(TAG, "auto wake ASR completed: text_bytes=%u", (unsigned)strlen(text));
            if (classify_mic_transcript(text) != MIC_TRANSCRIPT_IGNORE) {
                submit_mic_transcript_to_llm(text, false, voice_chain_generation);
            } else {
                ESP_LOGI(TAG, "auto wake transcript ignored because it is not a question");
                voice_chain_release(voice_chain_generation);
            }
        } else {
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "auto wake ASR failed: %s", esp_err_to_name(err));
            }
            voice_chain_release(voice_chain_generation);
        }
        free(text);
        vTaskDelay(pdMS_TO_TICKS(CONFIG_CLOUD_AUDIO_WAKE_LISTEN_INTERVAL_MS));
    }
}

static void start_auto_wake_listen_task(void)
{
    if (s_auto_wake_listen_task_started) {
        return;
    }
    BaseType_t ret = xTaskCreate(auto_wake_listen_task, "auto_wake_asr", 8192, NULL, 3, NULL);
    if (ret == pdPASS) {
        s_auto_wake_listen_task_started = true;
    } else {
        ESP_LOGW(TAG, "failed to create auto wake listening task");
    }
}
#endif

#if CONFIG_CLOUD_AUDIO_ENABLE_MIC_BOOT_TEST
static void boot_record_cb(esp_err_t err, const char *text, void *user_ctx)
{
    (void)user_ctx;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "microphone boot upload failed: %s", esp_err_to_name(err));
        return;
    }
    char escaped[384];
    char detail[448];
    json_escape(text ? text : "", escaped, sizeof(escaped));
    snprintf(detail, sizeof(detail), "{\"text\":\"%s\",\"source\":\"mic_upload_boot_test\"}", escaped);
    ESP_LOGI(TAG, "microphone boot upload completed: text_bytes=%u",
             (unsigned)(text ? strlen(text) : 0));
    speech_player_emit_event("voice_upload_result", detail);
}
#endif

static void delete_cloud_audio_task(TaskHandle_t *task_slot)
{
    TaskHandle_t task = task_slot != NULL ? *task_slot : NULL;
    if (task_slot != NULL) {
        *task_slot = NULL;
    }
    if (task != NULL) {
        vTaskSuspend(task);
        (void)runtime_metrics_unregister_task(task);
        vTaskDelete(task);
    }
}

static void cloud_audio_cleanup_failed_init(void)
{
    if (s_ip_handler_registered && s_ip_handler_instance != NULL) {
        esp_err_t unregister_err = esp_event_handler_instance_unregister(
            IP_EVENT, ESP_EVENT_ANY_ID, s_ip_handler_instance);
        if (unregister_err != ESP_OK) {
            ESP_LOGW(TAG, "unregister IP event handler after init failure failed: %s",
                     esp_err_to_name(unregister_err));
        }
    }
    s_ip_handler_registered = false;
    s_ip_handler_instance = NULL;

    delete_cloud_audio_task(&s_record_worker_task);
    delete_cloud_audio_task(&s_tts_worker_task);
    delete_cloud_audio_task(&s_cancel_worker_task);

    if (s_record_queue != NULL) {
        vQueueDelete(s_record_queue);
        s_record_queue = NULL;
    }
    if (s_tts_queue != NULL) {
        vQueueDelete(s_tts_queue);
        s_tts_queue = NULL;
    }
    if (s_event_group != NULL) {
        vEventGroupDelete(s_event_group);
        s_event_group = NULL;
    }
    if (s_tts_queue_mutex != NULL) {
        vSemaphoreDelete(s_tts_queue_mutex);
        s_tts_queue_mutex = NULL;
    }
    if (s_network_dispatch_mutex != NULL) {
        vSemaphoreDelete(s_network_dispatch_mutex);
        s_network_dispatch_mutex = NULL;
    }
    if (s_record_callback_mutex != NULL) {
        vSemaphoreDelete(s_record_callback_mutex);
        s_record_callback_mutex = NULL;
    }
    if (s_http_client_mutex != NULL) {
        vSemaphoreDelete(s_http_client_mutex);
        s_http_client_mutex = NULL;
    }

    portENTER_CRITICAL(&s_state_lock);
    s_voice_chain_active = false;
    s_microphone_capture_active = false;
    s_tts_pending_count = 0;
    s_voice_chain_tts_pending_count = 0;
    s_explicit_record_pending = false;
    s_tts_cancel_generation = 0;
    s_record_cancel_generation = 0;
    s_voice_chain_generation = 1;
    s_active_tts_client = NULL;
    s_active_record_client = NULL;
    s_active_tts_cancel_generation = 0;
    s_active_record_cancel_generation = 0;
    portEXIT_CRITICAL(&s_state_lock);
    s_auto_wake_listen_task_started = false;
    s_initialized = false;
}

esp_err_t cloud_audio_init(void)
{
#if CONFIG_CLOUD_AUDIO_ENABLE
    if (s_initialized) {
        return ESP_OK;
    }
    esp_err_t init_err = ESP_OK;
    if (s_http_client_mutex == NULL) {
        s_http_client_mutex = xSemaphoreCreateMutex();
        if (s_http_client_mutex == NULL) {
            ESP_LOGE(TAG, "HTTP cancellation mutex allocation failed");
            init_err = ESP_ERR_NO_MEM;
            goto init_failed;
        }
    }
    if (s_tts_queue_mutex == NULL) {
        s_tts_queue_mutex = xSemaphoreCreateMutex();
        if (s_tts_queue_mutex == NULL) {
            ESP_LOGE(TAG, "TTS queue mutex allocation failed");
            init_err = ESP_ERR_NO_MEM;
            goto init_failed;
        }
    }
    if (s_network_dispatch_mutex == NULL) {
        s_network_dispatch_mutex = xSemaphoreCreateMutex();
        if (s_network_dispatch_mutex == NULL) {
            ESP_LOGE(TAG, "network dispatch mutex allocation failed");
            init_err = ESP_ERR_NO_MEM;
            goto init_failed;
        }
    }
    if (s_record_callback_mutex == NULL) {
        s_record_callback_mutex = xSemaphoreCreateMutex();
        if (s_record_callback_mutex == NULL) {
            ESP_LOGE(TAG, "record callback mutex allocation failed");
            init_err = ESP_ERR_NO_MEM;
            goto init_failed;
        }
    }
    if (s_cancel_worker_task == NULL) {
        BaseType_t cancel_task_ret = xTaskCreate(cancel_worker_task,
                                                 "cloud_cancel",
                                                 CLOUD_AUDIO_CANCEL_TASK_STACK_SIZE,
                                                 NULL,
                                                 CLOUD_AUDIO_CANCEL_TASK_PRIORITY,
                                                 &s_cancel_worker_task);
        if (cancel_task_ret != pdPASS) {
            ESP_LOGE(TAG, "create cloud cancel worker failed");
            init_err = ESP_ERR_NO_MEM;
            goto init_failed;
        }
    }
    if (s_event_group == NULL) {
        s_event_group = xEventGroupCreate();
        if (s_event_group == NULL) {
            ESP_LOGE(TAG, "event group allocation failed");
            init_err = ESP_ERR_NO_MEM;
            goto init_failed;
        }
    }
    if (s_tts_queue == NULL) {
        s_tts_queue = xQueueCreate(CLOUD_AUDIO_TTS_QUEUE_DEPTH, sizeof(tts_task_arg_t));
        if (s_tts_queue == NULL) {
            ESP_LOGE(TAG, "TTS queue allocation failed");
            init_err = ESP_ERR_NO_MEM;
            goto init_failed;
        }
    }
    if (s_tts_worker_task == NULL) {
        BaseType_t task_ret = xTaskCreate(tts_worker_task,
                                          "cloud_tts_q",
                                          CLOUD_AUDIO_TTS_TASK_STACK_SIZE,
                                          NULL,
                                          CLOUD_AUDIO_TTS_TASK_PRIORITY,
                                          &s_tts_worker_task);
        if (task_ret != pdPASS) {
            ESP_LOGE(TAG, "create TTS queue worker failed");
            init_err = ESP_ERR_NO_MEM;
            goto init_failed;
        }
    }
#if CONFIG_CLOUD_AUDIO_ENABLE_MIC_UPLOAD
    if (s_record_queue == NULL) {
        s_record_queue = xQueueCreate(CLOUD_AUDIO_RECORD_QUEUE_DEPTH, sizeof(record_task_arg_t));
        if (s_record_queue == NULL) {
            ESP_LOGE(TAG, "record queue allocation failed");
            init_err = ESP_ERR_NO_MEM;
            goto init_failed;
        }
    }
    if (s_record_worker_task == NULL) {
        BaseType_t task_ret = xTaskCreate(record_worker_task,
                                          "cloud_mic_q",
                                          CLOUD_AUDIO_RECORD_TASK_STACK_SIZE,
                                          NULL,
                                          CLOUD_AUDIO_RECORD_TASK_PRIORITY,
                                          &s_record_worker_task);
        if (task_ret != pdPASS) {
            ESP_LOGE(TAG, "create record worker failed");
            init_err = ESP_ERR_NO_MEM;
            goto init_failed;
        }
    }
#endif
    esp_err_t register_ret = cloud_audio_register_ip_handler();
    if (register_ret != ESP_OK) {
        init_err = register_ret;
        goto init_failed;
    }
    speech_player_register_event_handler(speech_event_handler, NULL);
    speech_player_register_preempt_handler(speech_preempt_handler, NULL);
    s_initialized = true;
    ESP_LOGI(TAG, "cloud audio client ready");
#if CONFIG_CLOUD_AUDIO_ENABLE_TTS_BOOT_TEST
    const cloud_audio_tts_request_t tts_request = {
        .text = CONFIG_CLOUD_AUDIO_TTS_BOOT_TEST_TEXT,
    };
    esp_err_t tts_ret = cloud_audio_speak_text_async(&tts_request);
    if (tts_ret != ESP_OK) {
        ESP_LOGW(TAG, "failed to queue boot TTS test: %s", esp_err_to_name(tts_ret));
    }
#endif

#if CONFIG_CLOUD_AUDIO_ENABLE_MIC_BOOT_TEST
    const cloud_audio_record_request_t request = {
        .duration_ms = CONFIG_CLOUD_AUDIO_MIC_RECORD_MS,
        .callback = boot_record_cb,
        .user_ctx = NULL,
    };
    esp_err_t ret = cloud_audio_record_and_upload_async(&request);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "failed to queue microphone boot upload: %s", esp_err_to_name(ret));
    }
#endif

#if CLOUD_AUDIO_AUTO_WAKE_ENABLED
    start_auto_wake_listen_task();
#endif
    return ESP_OK;

init_failed:
    cloud_audio_cleanup_failed_init();
    return init_err;
#endif
    return ESP_OK;
}

static esp_err_t enqueue_tts_request(const char *text, bool voice_chain,
                                     uint32_t voice_chain_generation,
                                     cloud_audio_tts_priority_t priority,
                                     bool interrupt,
                                     uint32_t ttl_ms,
                                     tts_source_guard_t source_guard)
{
#if CONFIG_CLOUD_AUDIO_ENABLE_TTS_PLAYBACK
    uint32_t admission_generation = tts_cancel_generation();
    ESP_RETURN_ON_FALSE(text && text[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty TTS request");
    const size_t text_len = strnlen(text, sizeof(((tts_task_arg_t *)0)->text));
    ESP_RETURN_ON_FALSE(text_len > 0 && text_len < sizeof(((tts_task_arg_t *)0)->text),
                        ESP_ERR_INVALID_SIZE, TAG, "TTS text exceeds queue limit");
    ESP_RETURN_ON_FALSE(s_tts_queue_mutex != NULL, ESP_ERR_INVALID_STATE, TAG,
                        "TTS queue mutex is not ready");
    ESP_RETURN_ON_FALSE(xSemaphoreTake(s_tts_queue_mutex, pdMS_TO_TICKS(20)) == pdTRUE,
                        ESP_ERR_TIMEOUT, TAG, "take TTS queue mutex timed out");
    if (priority == CLOUD_AUDIO_TTS_PRIORITY_UNSPECIFIED) {
        priority = CLOUD_AUDIO_TTS_PRIORITY_NORMAL;
    }
    if (priority < CLOUD_AUDIO_TTS_PRIORITY_BACKGROUND ||
        priority > CLOUD_AUDIO_TTS_PRIORITY_USER) {
        xSemaphoreGive(s_tts_queue_mutex);
        return ESP_ERR_INVALID_ARG;
    }
    if (!tts_source_guard_is_current(source_guard)) {
        xSemaphoreGive(s_tts_queue_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    bool cancel_record = false;
    bool cancel_background = priority >= CLOUD_AUDIO_TTS_PRIORITY_NORMAL;
    if (interrupt || cancel_background) {
        portENTER_CRITICAL(&s_state_lock);
        if (s_tts_cancel_generation != admission_generation) {
            portEXIT_CRITICAL(&s_state_lock);
            xSemaphoreGive(s_tts_queue_mutex);
            return ESP_ERR_INVALID_STATE;
        }
        if (cancel_background) {
            s_tts_priority_cancel_generation[CLOUD_AUDIO_TTS_PRIORITY_BACKGROUND] =
                next_nonzero_generation(
                    s_tts_priority_cancel_generation[CLOUD_AUDIO_TTS_PRIORITY_BACKGROUND]);
        }
        if (interrupt) {
            s_tts_cancel_generation = next_nonzero_generation(s_tts_cancel_generation);
            admission_generation = s_tts_cancel_generation;
            s_tts_pending_count = 0;
            s_voice_chain_tts_pending_count = 0;
            if (!voice_chain) {
                s_record_cancel_generation =
                    next_nonzero_generation(s_record_cancel_generation);
                s_explicit_record_pending = false;
                cancel_voice_chain_locked();
                cancel_record = true;
            }
        }
        portEXIT_CRITICAL(&s_state_lock);
    }

    if (interrupt) {
        tts_task_arg_t stale;
        while (xQueueReceive(s_tts_queue, &stale, 0) == pdTRUE) {
        }
        (void)speech_player_cancel_external_audio();
    } else if (cancel_background) {
        UBaseType_t queued_count = uxQueueMessagesWaiting(s_tts_queue);
        for (UBaseType_t i = 0; i < queued_count; i++) {
            tts_task_arg_t queued_item;
            if (xQueueReceive(s_tts_queue, &queued_item, 0) != pdTRUE) {
                break;
            }
            if (queued_item.priority == CLOUD_AUDIO_TTS_PRIORITY_BACKGROUND) {
                finish_tts_queue_item(&queued_item);
            } else if (xQueueSend(s_tts_queue, &queued_item, 0) != pdTRUE) {
                finish_tts_queue_item(&queued_item);
                ESP_LOGW(TAG, "failed to retain queued non-background TTS item");
            }
        }
    }
    if (cancel_record) {
        if (s_record_queue != NULL) {
            xQueueReset(s_record_queue);
        }
        voice_input_cancel_read();
    }
    const bool cancel_cloud_after_admission =
        cancel_record && source_guard != TTS_SOURCE_GUARD_NONE;
    if (cancel_record && !cancel_cloud_after_admission) {
        cloud_llm_cancel_all_requests();
        cloud_vision_cancel_all_requests_async();
    }
    uint32_t cancel_bits = 0;
    if (interrupt || cancel_background) {
        cancel_bits |= CLOUD_AUDIO_CANCEL_TTS_HTTP_BIT;
    }
    if (cancel_record) {
        cancel_bits |= CLOUD_AUDIO_CANCEL_RECORD_HTTP_BIT;
    }
    notify_cancel_worker(cancel_bits);

    tts_task_arg_t item = {0};
    memcpy(item.text, text, text_len + 1);
    item.queued_at = xTaskGetTickCount();
    item.deadline_us = esp_timer_get_time() +
                       (int64_t)(ttl_ms > 0 ? ttl_ms : CONFIG_CLOUD_AUDIO_TTS_TTL_MS) * 1000;
    item.priority = priority;
    item.interrupt = interrupt;
    item.voice_chain = voice_chain;

    portENTER_CRITICAL(&s_state_lock);
    if (s_tts_cancel_generation != admission_generation ||
        !tts_source_guard_is_current(source_guard)) {
        portEXIT_CRITICAL(&s_state_lock);
        xSemaphoreGive(s_tts_queue_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    if (item.voice_chain) {
        if (voice_chain_generation == 0) {
            voice_chain_generation = s_voice_chain_generation;
        }
        if (!s_voice_chain_active || voice_chain_generation != s_voice_chain_generation) {
            portEXIT_CRITICAL(&s_state_lock);
            xSemaphoreGive(s_tts_queue_mutex);
            return ESP_ERR_INVALID_STATE;
        }
        item.voice_chain_generation = voice_chain_generation;
    }
    item.cancel_generation = s_tts_cancel_generation;
    item.priority_cancel_generation = s_tts_priority_cancel_generation[priority];
    s_tts_pending_count++;
    if (item.voice_chain) {
        s_voice_chain_tts_pending_count++;
    }
    portEXIT_CRITICAL(&s_state_lock);

    const BaseType_t queued = (interrupt || priority == CLOUD_AUDIO_TTS_PRIORITY_USER)
                                  ? xQueueSendToFront(s_tts_queue, &item, 0)
                                  : xQueueSend(s_tts_queue, &item, 0);
    if (queued != pdTRUE) {
        portENTER_CRITICAL(&s_state_lock);
        if (item.cancel_generation == s_tts_cancel_generation && s_tts_pending_count > 0) {
            s_tts_pending_count--;
        }
        if (item.voice_chain && item.voice_chain_generation == s_voice_chain_generation &&
            s_voice_chain_tts_pending_count > 0) {
            s_voice_chain_tts_pending_count--;
            if (s_voice_chain_tts_pending_count == 0 && s_voice_chain_active) {
                s_voice_chain_active = false;
            }
        }
        portEXIT_CRITICAL(&s_state_lock);
        if (cancel_cloud_after_admission) {
            cloud_llm_cancel_all_requests();
            cloud_vision_cancel_all_requests_async();
        }
        xSemaphoreGive(s_tts_queue_mutex);
        ESP_LOGW(TAG, "TTS queue full, dropping newest request");
        return ESP_ERR_NO_MEM;
    }
    if (cancel_cloud_after_admission) {
        cloud_llm_cancel_all_requests();
        cloud_vision_cancel_all_requests_async();
    }
    xSemaphoreGive(s_tts_queue_mutex);
    ESP_LOGI(TAG, "queued cloud TTS");
    return ESP_OK;
#else
    (void)text;
    (void)voice_chain;
    (void)voice_chain_generation;
    (void)priority;
    (void)interrupt;
    (void)ttl_ms;
    (void)source_guard;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

static esp_err_t enqueue_tts_request_online(const char *text, bool voice_chain,
                                            uint32_t voice_chain_generation,
                                            cloud_audio_tts_priority_t priority,
                                            bool interrupt,
                                            uint32_t ttl_ms,
                                            tts_source_guard_t source_guard)
{
#if CONFIG_CLOUD_AUDIO_ENABLE_TTS_PLAYBACK
    ESP_RETURN_ON_FALSE(s_network_dispatch_mutex != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "network dispatch state is not ready");
    ESP_RETURN_ON_FALSE(xSemaphoreTake(s_network_dispatch_mutex, portMAX_DELAY) == pdTRUE,
                        ESP_FAIL, TAG, "take network dispatch mutex failed");
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (s_event_group != NULL &&
        (xEventGroupGetBits(s_event_group) & CLOUD_AUDIO_GOT_IP_BIT) != 0) {
        err = enqueue_tts_request(text, voice_chain, voice_chain_generation,
                                  priority, interrupt, ttl_ms, source_guard);
    }
    xSemaphoreGive(s_network_dispatch_mutex);
    return err;
#else
    (void)text;
    (void)voice_chain;
    (void)voice_chain_generation;
    (void)priority;
    (void)interrupt;
    (void)ttl_ms;
    (void)source_guard;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t cloud_audio_speak_text_async(const cloud_audio_tts_request_t *request)
{
#if CONFIG_CLOUD_AUDIO_ENABLE_TTS_PLAYBACK
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "cloud audio is not initialized");
    ESP_RETURN_ON_FALSE(request && request->text && request->text[0] != '\0', ESP_ERR_INVALID_ARG,
                        TAG, "empty TTS request");
    ESP_RETURN_ON_FALSE(s_tts_queue != NULL, ESP_ERR_INVALID_STATE, TAG, "TTS queue is not ready");
    cloud_vision_cancel_proactive_requests();
    return enqueue_tts_request_online(request->text, request->voice_chain, 0,
                                      request->priority, request->interrupt, request->ttl_ms,
                                      TTS_SOURCE_GUARD_NONE);
#else
    (void)request;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t cloud_audio_record_and_upload_async(const cloud_audio_record_request_t *request)
{
#if CONFIG_CLOUD_AUDIO_ENABLE_MIC_UPLOAD
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "cloud audio is not initialized");
    ESP_RETURN_ON_FALSE(s_event_group != NULL &&
                            (xEventGroupGetBits(s_event_group) & CLOUD_AUDIO_GOT_IP_BIT),
                        ESP_ERR_INVALID_STATE, TAG, "cloud audio network is not ready");
    if (s_record_queue == NULL) {
        ESP_LOGE(TAG, "record queue is not ready");
        return ESP_ERR_INVALID_STATE;
    }
    ESP_RETURN_ON_FALSE(s_network_dispatch_mutex != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "network dispatch state is not ready");

    record_task_arg_t task_arg = {0};
    uint32_t duration_ms = request && request->duration_ms > 0 ? request->duration_ms : CONFIG_CLOUD_AUDIO_MIC_RECORD_MS;
    const uint32_t max_duration_ms = (uint32_t)(((size_t)CONFIG_CLOUD_AUDIO_MAX_PCM_BYTES * 1000U) /
                                                (sizeof(int16_t) * CONFIG_VOICE_INPUT_SAMPLE_RATE));
    if (duration_ms > max_duration_ms) {
        duration_ms = max_duration_ms;
        ESP_LOGW(TAG, "microphone request clipped to bounded PCM duration: %u ms", (unsigned)duration_ms);
    }
    task_arg.duration_ms = duration_ms;
    task_arg.callback = request ? request->callback : NULL;
    task_arg.user_ctx = request ? request->user_ctx : NULL;
    task_arg.prompt_on_missing_wake = true;
    task_arg.deadline_us = esp_timer_get_time() +
                           (int64_t)CONFIG_CLOUD_AUDIO_ASR_JOB_TTL_MS * 1000;

    ESP_RETURN_ON_FALSE(xSemaphoreTake(s_network_dispatch_mutex,
                                       pdMS_TO_TICKS(100)) == pdTRUE,
                        ESP_FAIL, TAG, "take network dispatch mutex failed");
    if (s_event_group == NULL ||
        (xEventGroupGetBits(s_event_group) & CLOUD_AUDIO_GOT_IP_BIT) == 0) {
        xSemaphoreGive(s_network_dispatch_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    task_arg.cancel_generation = cloud_audio_cancel_all_nonblocking();
    cloud_vision_cancel_all_requests_async();
    bool admitted = false;
    portENTER_CRITICAL(&s_state_lock);
    if (task_arg.cancel_generation == s_record_cancel_generation) {
        s_explicit_record_pending = true;
        admitted = true;
    }
    portEXIT_CRITICAL(&s_state_lock);
    if (!admitted) {
        xSemaphoreGive(s_network_dispatch_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    const BaseType_t queued = xQueueOverwrite(s_record_queue, &task_arg);
    xSemaphoreGive(s_network_dispatch_mutex);
    if (queued != pdTRUE) {
        portENTER_CRITICAL(&s_state_lock);
        if (task_arg.cancel_generation == s_record_cancel_generation) {
            s_explicit_record_pending = false;
        }
        portEXIT_CRITICAL(&s_state_lock);
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "queued newest microphone request: ttl_ms=%d",
             CONFIG_CLOUD_AUDIO_ASR_JOB_TTL_MS);
    return ESP_OK;
#else
    (void)request;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}
