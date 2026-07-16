#include "speech_player.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "runtime_metrics.h"

static const char *TAG = "speech_player";

#define SPEECH_PLAYER_QUEUE_DEPTH 4
#define SPEECH_PLAYER_TASK_STACK_SIZE 6144
#define SPEECH_PLAYER_TASK_PRIORITY 5
#define SPEECH_PLAYER_DEFAULT_TTL_MS 5000
#define SPEECH_PLAYER_CRITICAL_TTL_MS 2000
#define SPEECH_PLAYER_WRITE_TIMEOUT_MS 10
#define SPEECH_PLAYER_MAX_UNBOUNDED_PLAY_MS 30000

extern const uint8_t hello_world_wav_start[] asm("_binary_hello_world_wav_start");
extern const uint8_t hello_world_wav_end[] asm("_binary_hello_world_wav_end");
extern const uint8_t obstacle_alert_wav_start[] asm("_binary_obstacle_alert_wav_start");
extern const uint8_t obstacle_alert_wav_end[] asm("_binary_obstacle_alert_wav_end");

typedef struct {
    const uint8_t *pcm;
    size_t pcm_size;
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits_per_sample;
} wav_view_t;

typedef struct {
    speech_player_sample_request_t request;
    speech_player_request_id_t request_id;
    int64_t enqueued_us;
    uint32_t preempt_generation;
} speech_queue_item_t;

typedef struct {
    uint32_t key;
    speech_player_request_id_t request_id;
    speech_player_priority_t priority;
} pending_key_t;

static i2s_chan_handle_t s_i2s_tx;
static bool s_initialized;
static speech_player_event_handler_t s_event_handler;
static void *s_event_handler_ctx;
static speech_player_preempt_handler_t s_preempt_handler;
static void *s_preempt_handler_ctx;
static QueueHandle_t s_sample_queue;
static SemaphoreHandle_t s_play_mutex;
static TaskHandle_t s_player_task;
static portMUX_TYPE s_state_lock = portMUX_INITIALIZER_UNLOCKED;
static speech_player_request_id_t s_next_request_id;
static speech_player_request_id_t s_active_request_id;
static speech_player_priority_t s_active_priority;
static uint32_t s_active_dedup_key;
static bool s_cancel_active;
static pending_key_t s_pending_keys[SPEECH_PLAYER_QUEUE_DEPTH];
static speech_player_request_id_t s_cancelled_ids[SPEECH_PLAYER_QUEUE_DEPTH];
static size_t s_cancelled_next;
static uint32_t s_preempt_generation[SPEECH_PLAYER_PRIORITY_CRITICAL + 1];
static uint32_t s_external_cancel_generation;
static bool s_input_capture_active;
static TaskHandle_t s_input_capture_owner;

static speech_player_request_id_t next_request_id(void)
{
    portENTER_CRITICAL(&s_state_lock);
    speech_player_request_id_t request_id = ++s_next_request_id;
    if (request_id == 0) {
        request_id = ++s_next_request_id;
    }
    portEXIT_CRITICAL(&s_state_lock);
    return request_id;
}

static uint32_t request_dedup_key(const speech_player_sample_request_t *request)
{
    return request->dedup_key != 0 ? request->dedup_key : (uint32_t)request->sample + 1U;
}

static bool find_duplicate_locked(uint32_t key, speech_player_priority_t priority,
                                  speech_player_request_id_t *request_id)
{
    if (key == 0) {
        return false;
    }
    if (s_active_request_id != 0 && s_active_dedup_key == key &&
        s_active_priority >= priority) {
        if (request_id != NULL) {
            *request_id = s_active_request_id;
        }
        return true;
    }
    for (size_t i = 0; i < SPEECH_PLAYER_QUEUE_DEPTH; i++) {
        if (s_pending_keys[i].key == key && s_pending_keys[i].priority >= priority) {
            if (request_id != NULL) {
                *request_id = s_pending_keys[i].request_id;
            }
            return true;
        }
    }
    return false;
}

static bool add_pending_key_locked(uint32_t key, speech_player_request_id_t request_id,
                                   speech_player_priority_t priority)
{
    for (size_t i = 0; i < SPEECH_PLAYER_QUEUE_DEPTH; i++) {
        if (s_pending_keys[i].key == 0) {
            s_pending_keys[i].key = key;
            s_pending_keys[i].request_id = request_id;
            s_pending_keys[i].priority = priority;
            return true;
        }
    }
    return false;
}

static void remove_pending_key_locked(speech_player_request_id_t request_id)
{
    for (size_t i = 0; i < SPEECH_PLAYER_QUEUE_DEPTH; i++) {
        if (s_pending_keys[i].request_id == request_id) {
            s_pending_keys[i].key = 0;
            s_pending_keys[i].request_id = 0;
            s_pending_keys[i].priority = SPEECH_PLAYER_PRIORITY_BACKGROUND;
            return;
        }
    }
}

static bool take_cancelled_id(speech_player_request_id_t request_id)
{
    bool cancelled = false;
    portENTER_CRITICAL(&s_state_lock);
    for (size_t i = 0; i < SPEECH_PLAYER_QUEUE_DEPTH; i++) {
        if (s_cancelled_ids[i] == request_id) {
            s_cancelled_ids[i] = 0;
            cancelled = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_state_lock);
    return cancelled;
}

static bool is_cancelled_id(speech_player_request_id_t request_id)
{
    bool cancelled = false;
    portENTER_CRITICAL(&s_state_lock);
    for (size_t i = 0; i < SPEECH_PLAYER_QUEUE_DEPTH; i++) {
        if (s_cancelled_ids[i] == request_id) {
            cancelled = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_state_lock);
    return cancelled;
}

static uint32_t current_preempt_generation(speech_player_priority_t priority)
{
    uint32_t generation;
    portENTER_CRITICAL(&s_state_lock);
    generation = s_preempt_generation[priority];
    portEXIT_CRITICAL(&s_state_lock);
    return generation;
}

static bool generation_was_preempted(speech_player_priority_t priority, uint32_t generation)
{
    return current_preempt_generation(priority) != generation;
}

static uint32_t current_external_cancel_generation(void)
{
    uint32_t generation;
    portENTER_CRITICAL(&s_state_lock);
    generation = s_external_cancel_generation;
    portEXIT_CRITICAL(&s_state_lock);
    return generation;
}

static bool external_generation_was_cancelled(uint32_t dedup_key,
                                              uint32_t generation)
{
    return dedup_key == 0 &&
           current_external_cancel_generation() != generation;
}

static bool local_request_blocks_external(speech_player_priority_t priority)
{
    bool blocked = false;
    portENTER_CRITICAL(&s_state_lock);
    if (s_active_request_id != 0 && s_active_dedup_key != 0 &&
        s_active_priority >= priority) {
        blocked = true;
    }
    for (size_t i = 0; !blocked && i < SPEECH_PLAYER_QUEUE_DEPTH; i++) {
        if (s_pending_keys[i].key != 0 &&
            s_pending_keys[i].priority >= priority) {
            blocked = true;
        }
    }
    portEXIT_CRITICAL(&s_state_lock);
    return blocked;
}

static bool safety_output_pending_locked(void)
{
    if (s_active_request_id != 0 &&
        s_active_priority >= SPEECH_PLAYER_PRIORITY_HIGH) {
        return true;
    }
    for (size_t i = 0; i < SPEECH_PLAYER_QUEUE_DEPTH; i++) {
        if (s_pending_keys[i].key != 0 &&
            s_pending_keys[i].priority >= SPEECH_PLAYER_PRIORITY_HIGH) {
            return true;
        }
    }
    return false;
}

static void complete_request(const speech_queue_item_t *item,
                             speech_player_completion_status_t status)
{
    if (item->request.completion != NULL) {
        item->request.completion(item->request_id, status, item->request.user_ctx);
    }
}

static bool request_expired(const speech_queue_item_t *item)
{
    return item->request.ttl_ms > 0 &&
           esp_timer_get_time() - item->enqueued_us >= (int64_t)item->request.ttl_ms * 1000;
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static esp_err_t wav_parse(const uint8_t *data, size_t size, wav_view_t *out)
{
    ESP_RETURN_ON_FALSE(data && out, ESP_ERR_INVALID_ARG, TAG, "invalid WAV arguments");
    ESP_RETURN_ON_FALSE(size >= 44, ESP_ERR_INVALID_SIZE, TAG, "WAV is too small");
    ESP_RETURN_ON_FALSE(memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WAVE", 4) == 0,
                        ESP_ERR_INVALID_ARG, TAG, "not a RIFF/WAVE file");

    bool have_fmt = false;
    bool have_data = false;
    uint16_t audio_format = 0;
    memset(out, 0, sizeof(*out));

    size_t pos = 12;
    while (pos + 8 <= size) {
        const uint8_t *chunk = data + pos;
        uint32_t chunk_size = read_le32(chunk + 4);
        size_t payload = pos + 8;
        ESP_RETURN_ON_FALSE(payload <= size, ESP_ERR_INVALID_SIZE, TAG, "invalid WAV chunk");
        ESP_RETURN_ON_FALSE(chunk_size <= size - payload, ESP_ERR_INVALID_SIZE, TAG, "truncated WAV chunk");

        if (memcmp(chunk, "fmt ", 4) == 0) {
            ESP_RETURN_ON_FALSE(chunk_size >= 16, ESP_ERR_INVALID_SIZE, TAG, "invalid fmt chunk");
            audio_format = read_le16(data + payload);
            out->channels = read_le16(data + payload + 2);
            out->sample_rate = read_le32(data + payload + 4);
            out->bits_per_sample = read_le16(data + payload + 14);
            have_fmt = true;
        } else if (memcmp(chunk, "data", 4) == 0) {
            out->pcm = data + payload;
            out->pcm_size = chunk_size;
            have_data = true;
        }

        pos = payload + chunk_size + (chunk_size & 1U);
    }

    ESP_RETURN_ON_FALSE(have_fmt && have_data, ESP_ERR_NOT_FOUND, TAG, "missing WAV fmt/data chunk");
    ESP_RETURN_ON_FALSE(audio_format == 1, ESP_ERR_NOT_SUPPORTED, TAG, "only PCM WAV is supported");
    ESP_RETURN_ON_FALSE(out->bits_per_sample == 16, ESP_ERR_NOT_SUPPORTED, TAG, "only 16-bit WAV is supported");
    ESP_RETURN_ON_FALSE(out->channels == 1 || out->channels == 2, ESP_ERR_NOT_SUPPORTED,
                        TAG, "only mono/stereo WAV is supported");
    return ESP_OK;
}

static esp_err_t i2s_release(void)
{
    if (s_i2s_tx == NULL) {
        return ESP_OK;
    }

    i2s_chan_handle_t channel = s_i2s_tx;
    esp_err_t disable_err = i2s_channel_disable(channel);
    if (disable_err != ESP_OK && disable_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "disable I2S TX during cleanup failed: %s",
                 esp_err_to_name(disable_err));
    }
    esp_err_t delete_err = i2s_del_channel(channel);
    if (delete_err != ESP_OK) {
        ESP_LOGE(TAG, "delete I2S TX during cleanup failed: %s",
                 esp_err_to_name(delete_err));
        return delete_err;
    }
    s_i2s_tx = NULL;
    return disable_err == ESP_ERR_INVALID_STATE ? ESP_OK : disable_err;
}

static esp_err_t i2s_reconfigure_for_wav(const wav_view_t *wav)
{
    ESP_RETURN_ON_FALSE(wav, ESP_ERR_INVALID_ARG, TAG, "missing WAV view");
    ESP_RETURN_ON_ERROR(i2s_release(), TAG, "release previous I2S TX failed");

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(CONFIG_SPEECH_PLAYER_I2S_PORT,
                                                            I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    i2s_chan_handle_t channel = NULL;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &channel, NULL), TAG, "create I2S TX failed");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(wav->sample_rate),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                       I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_NC,
            .bclk = (gpio_num_t)CONFIG_SPEECH_PLAYER_I2S_BCLK_GPIO,
            .ws = (gpio_num_t)CONFIG_SPEECH_PLAYER_I2S_WS_GPIO,
            .dout = (gpio_num_t)CONFIG_SPEECH_PLAYER_I2S_DOUT_GPIO,
            .din = GPIO_NUM_NC,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };

    esp_err_t err = i2s_channel_init_std_mode(channel, &std_cfg);
    if (err != ESP_OK) {
        i2s_del_channel(channel);
        ESP_RETURN_ON_ERROR(err, TAG, "init I2S std mode failed");
    }
    err = i2s_channel_enable(channel);
    if (err != ESP_OK) {
        i2s_del_channel(channel);
        ESP_RETURN_ON_ERROR(err, TAG, "enable I2S TX failed");
    }
    s_i2s_tx = channel;
    ESP_LOGI(TAG, "I2S ready: port=%d bclk=%d ws=%d dout=%d rate=%" PRIu32 "Hz wav_channels=%u",
             CONFIG_SPEECH_PLAYER_I2S_PORT,
             CONFIG_SPEECH_PLAYER_I2S_BCLK_GPIO,
             CONFIG_SPEECH_PLAYER_I2S_WS_GPIO,
             CONFIG_SPEECH_PLAYER_I2S_DOUT_GPIO,
             wav->sample_rate,
             wav->channels);
    return ESP_OK;
}

static bool active_request_cancelled(speech_player_request_id_t request_id)
{
    bool cancelled;
    portENTER_CRITICAL(&s_state_lock);
    cancelled = s_active_request_id == request_id && s_cancel_active;
    portEXIT_CRITICAL(&s_state_lock);
    return cancelled;
}

static esp_err_t write_stereo_chunk(const int16_t *samples, size_t sample_count,
                                    uint16_t wav_channels, int volume,
                                    speech_player_request_id_t request_id,
                                    uint32_t dedup_key,
                                    uint32_t external_cancel_generation,
                                    int64_t enqueued_us,
                                    int64_t origin_timestamp_us,
                                    int64_t deadline_us)
{
    int16_t out[512];
    const size_t out_frames = sizeof(out) / (sizeof(out[0]) * 2);
    size_t frame_offset = 0;
    const size_t frame_count = sample_count / wav_channels;
    bool first_sample_recorded = false;

    while (frame_offset < frame_count) {
        if (deadline_us > 0 && esp_timer_get_time() >= deadline_us) {
            return ESP_ERR_TIMEOUT;
        }
        if (active_request_cancelled(request_id) ||
            external_generation_was_cancelled(dedup_key,
                                              external_cancel_generation)) {
            return ESP_ERR_NOT_FINISHED;
        }

        size_t frames = frame_count - frame_offset;
        if (frames > out_frames) {
            frames = out_frames;
        }
        for (size_t i = 0; i < frames; i++) {
            int16_t left;
            int16_t right;
            if (wav_channels == 1) {
                left = samples[frame_offset + i];
                right = left;
            } else {
                const size_t src = (frame_offset + i) * 2;
                left = samples[src];
                right = samples[src + 1];
            }
            if (volume < 100) {
                left = (int16_t)(((int32_t)left * volume) / 100);
                right = (int16_t)(((int32_t)right * volume) / 100);
            }
            out[i * 2] = left;
            out[i * 2 + 1] = right;
        }

        const uint8_t *bytes = (const uint8_t *)out;
        const size_t chunk_bytes = frames * 2 * sizeof(int16_t);
        size_t offset = 0;
        while (offset < chunk_bytes) {
            if (deadline_us > 0 && esp_timer_get_time() >= deadline_us) {
                return ESP_ERR_TIMEOUT;
            }
            if (active_request_cancelled(request_id) ||
                external_generation_was_cancelled(dedup_key,
                                                  external_cancel_generation)) {
                return ESP_ERR_NOT_FINISHED;
            }
            size_t written = 0;
            esp_err_t err = i2s_channel_write(s_i2s_tx,
                                              bytes + offset,
                                              chunk_bytes - offset,
                                              &written,
                                              pdMS_TO_TICKS(SPEECH_PLAYER_WRITE_TIMEOUT_MS));
            if (err == ESP_ERR_TIMEOUT) {
                offset += written;
                continue;
            }
            ESP_RETURN_ON_ERROR(err, TAG, "write I2S failed");
            ESP_RETURN_ON_FALSE(written > 0, ESP_ERR_TIMEOUT, TAG, "I2S write made no progress");
            if (!first_sample_recorded && enqueued_us > 0) {
                const int64_t now_us = esp_timer_get_time();
                runtime_metrics_record(RUNTIME_METRIC_SEMANTIC_TO_AUDIO_US,
                                       now_us >= enqueued_us ? (uint32_t)(now_us - enqueued_us) : 0);
                if (origin_timestamp_us > 0 && now_us >= origin_timestamp_us) {
                    const uint64_t distance_latency_us = (uint64_t)(now_us - origin_timestamp_us);
                    runtime_metrics_record(RUNTIME_METRIC_DISTANCE_TO_AUDIO_US,
                                           distance_latency_us > UINT32_MAX ? UINT32_MAX :
                                                                           (uint32_t)distance_latency_us);
                }
                first_sample_recorded = true;
            }
            offset += written;
        }
        frame_offset += frames;
    }
    return ESP_OK;
}

static esp_err_t play_wav_request(const uint8_t *wav_data, size_t wav_size,
                                  speech_player_request_id_t request_id,
                                  speech_player_priority_t priority,
                                  uint32_t dedup_key,
                                  uint32_t preempt_generation,
                                  uint32_t external_cancel_generation,
                                  int64_t enqueued_us,
                                  int64_t origin_timestamp_us,
                                  int64_t deadline_us)
{
    if (deadline_us <= 0) {
        deadline_us = esp_timer_get_time() +
                      (int64_t)SPEECH_PLAYER_MAX_UNBOUNDED_PLAY_MS * 1000;
    }
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "speech player is not initialized");
    ESP_RETURN_ON_FALSE(wav_data != NULL && wav_size > 0, ESP_ERR_INVALID_ARG, TAG, "invalid WAV data");
    ESP_RETURN_ON_FALSE(s_play_mutex != NULL, ESP_ERR_INVALID_STATE, TAG, "play mutex is not ready");
    while (true) {
        portENTER_CRITICAL(&s_state_lock);
        const bool input_capture_active = s_input_capture_active;
        portEXIT_CRITICAL(&s_state_lock);
        if (input_capture_active) {
            if (priority < SPEECH_PLAYER_PRIORITY_HIGH) {
                return ESP_ERR_NOT_FINISHED;
            }
            if (generation_was_preempted(priority, preempt_generation) ||
                is_cancelled_id(request_id) ||
                external_generation_was_cancelled(dedup_key,
                                                  external_cancel_generation) ||
                (dedup_key == 0 && local_request_blocks_external(priority))) {
                take_cancelled_id(request_id);
                return ESP_ERR_NOT_FINISHED;
            }
            if (esp_timer_get_time() >= deadline_us) {
                return ESP_ERR_TIMEOUT;
            }
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }

        while (xSemaphoreTake(s_play_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
            if (generation_was_preempted(priority, preempt_generation) ||
                is_cancelled_id(request_id) ||
                external_generation_was_cancelled(dedup_key,
                                                  external_cancel_generation) ||
                (dedup_key == 0 && local_request_blocks_external(priority))) {
                take_cancelled_id(request_id);
                return ESP_ERR_NOT_FINISHED;
            }
            if (deadline_us > 0 && esp_timer_get_time() >= deadline_us) {
                return ESP_ERR_TIMEOUT;
            }
        }

        /* Capture can reserve the I2S path after the first check but before
         * this mutex is acquired. Recheck while holding the output mutex so
         * either playback or capture wins the path, never both. */
        portENTER_CRITICAL(&s_state_lock);
        const bool capture_reserved_after_lock = s_input_capture_active;
        portEXIT_CRITICAL(&s_state_lock);
        if (!capture_reserved_after_lock) {
            break;
        }
        xSemaphoreGive(s_play_mutex);
        if (priority < SPEECH_PLAYER_PRIORITY_HIGH) {
            return ESP_ERR_NOT_FINISHED;
        }
    }
    bool cancelled_before_start = false;
    portENTER_CRITICAL(&s_state_lock);
    if (s_preempt_generation[priority] != preempt_generation ||
        (dedup_key == 0 &&
         s_external_cancel_generation != external_cancel_generation) ||
        (deadline_us > 0 && esp_timer_get_time() >= deadline_us)) {
        cancelled_before_start = true;
    }
    if (dedup_key == 0 && !cancelled_before_start) {
        for (size_t i = 0; i < SPEECH_PLAYER_QUEUE_DEPTH; i++) {
            if (s_pending_keys[i].key != 0 &&
                s_pending_keys[i].priority >= priority) {
                cancelled_before_start = true;
                break;
            }
        }
    }
    for (size_t i = 0; i < SPEECH_PLAYER_QUEUE_DEPTH; i++) {
        if (s_cancelled_ids[i] == request_id) {
            s_cancelled_ids[i] = 0;
            cancelled_before_start = true;
            break;
        }
    }
    if (!cancelled_before_start) {
        remove_pending_key_locked(request_id);
        s_active_request_id = request_id;
        s_active_priority = priority;
        s_active_dedup_key = dedup_key;
        s_cancel_active = false;
    }
    portEXIT_CRITICAL(&s_state_lock);
    if (cancelled_before_start) {
        xSemaphoreGive(s_play_mutex);
        return ESP_ERR_NOT_FINISHED;
    }

    wav_view_t wav;
    esp_err_t err = wav_parse(wav_data, wav_size, &wav);
    if (err == ESP_OK) {
        err = i2s_reconfigure_for_wav(&wav);
    }
    if (err == ESP_OK) {
        err = write_stereo_chunk((const int16_t *)wav.pcm,
                                 wav.pcm_size / sizeof(int16_t),
                                 wav.channels,
                                 CONFIG_SPEECH_PLAYER_VOLUME_PERCENT,
                                 request_id,
                                 dedup_key,
                                 external_cancel_generation,
                                 enqueued_us,
                                 origin_timestamp_us,
                                 deadline_us);
    }

    esp_err_t cleanup_err = i2s_release();
    if (err == ESP_OK && cleanup_err != ESP_OK) {
        err = cleanup_err;
    }

    portENTER_CRITICAL(&s_state_lock);
    if (s_active_request_id == request_id) {
        s_active_request_id = 0;
        s_active_priority = SPEECH_PLAYER_PRIORITY_BACKGROUND;
        s_active_dedup_key = 0;
        s_cancel_active = false;
    }
    portEXIT_CRITICAL(&s_state_lock);
    xSemaphoreGive(s_play_mutex);

    if (err == ESP_ERR_NOT_FINISHED) {
        ESP_LOGI(TAG, "playback preempted: request=%" PRIu32, request_id);
    } else if (err == ESP_OK) {
        ESP_LOGI(TAG, "played WAV: request=%" PRIu32 " pcm_bytes=%u",
                 request_id, (unsigned)wav.pcm_size);
    }
    return err;
}

static esp_err_t resolve_sample(speech_sample_t sample, const uint8_t **wav_data, size_t *wav_size)
{
    switch (sample) {
    case SPEECH_SAMPLE_HELLO_WORLD:
        speech_player_emit_event("hello_world", "{\"sample\":\"hello_world\"}");
        *wav_data = hello_world_wav_start;
        *wav_size = (size_t)(hello_world_wav_end - hello_world_wav_start);
        return ESP_OK;
    case SPEECH_SAMPLE_OBSTACLE_ALERT:
        speech_player_emit_event("obstacle_alert", "{\"sample\":\"obstacle_alert\"}");
        *wav_data = obstacle_alert_wav_start;
        *wav_size = (size_t)(obstacle_alert_wav_end - obstacle_alert_wav_start);
        return ESP_OK;
    default:
        return ESP_ERR_INVALID_ARG;
    }
}

static void speech_player_task(void *arg)
{
    (void)arg;
    runtime_metrics_register_task("speech_player", xTaskGetCurrentTaskHandle());
    speech_queue_item_t item;
    while (true) {
        if (xQueueReceive(s_sample_queue, &item, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (take_cancelled_id(item.request_id)) {
            portENTER_CRITICAL(&s_state_lock);
            remove_pending_key_locked(item.request_id);
            portEXIT_CRITICAL(&s_state_lock);
            complete_request(&item, SPEECH_PLAYER_CANCELLED);
            continue;
        }
        if (request_expired(&item)) {
            portENTER_CRITICAL(&s_state_lock);
            remove_pending_key_locked(item.request_id);
            portEXIT_CRITICAL(&s_state_lock);
            complete_request(&item, SPEECH_PLAYER_EXPIRED);
            continue;
        }

        const uint8_t *wav_data = NULL;
        size_t wav_size = 0;
        esp_err_t err = resolve_sample(item.request.sample, &wav_data, &wav_size);
        if (err == ESP_OK) {
            const int64_t playback_deadline_us =
                item.enqueued_us + (int64_t)item.request.ttl_ms * 1000;
            err = play_wav_request(wav_data,
                                   wav_size,
                                   item.request_id,
                                   item.request.priority,
                                   request_dedup_key(&item.request),
                                   item.preempt_generation,
                                   0,
                                   item.enqueued_us,
                                   item.request.origin_timestamp_us,
                                   playback_deadline_us);
        }
        portENTER_CRITICAL(&s_state_lock);
        remove_pending_key_locked(item.request_id);
        portEXIT_CRITICAL(&s_state_lock);
        complete_request(&item,
                         err == ESP_OK ? SPEECH_PLAYER_COMPLETED :
                         err == ESP_ERR_NOT_FINISHED ? SPEECH_PLAYER_CANCELLED :
                         SPEECH_PLAYER_FAILED);
        if (err != ESP_OK && err != ESP_ERR_NOT_FINISHED) {
            ESP_LOGW(TAG, "queued sample playback failed: %s", esp_err_to_name(err));
        }
    }
}

static void drain_lower_priority_requests(int priority)
{
    speech_queue_item_t retained[SPEECH_PLAYER_QUEUE_DEPTH];
    size_t retained_count = 0;
    speech_queue_item_t item;

    while (xQueueReceive(s_sample_queue, &item, 0) == pdTRUE) {
        portENTER_CRITICAL(&s_state_lock);
        remove_pending_key_locked(item.request_id);
        portEXIT_CRITICAL(&s_state_lock);
        if (item.request.priority >= priority && retained_count < SPEECH_PLAYER_QUEUE_DEPTH) {
            retained[retained_count++] = item;
        } else {
            complete_request(&item, SPEECH_PLAYER_CANCELLED);
        }
    }

    for (size_t i = 0; i < retained_count; i++) {
        const uint32_t key = request_dedup_key(&retained[i].request);
        portENTER_CRITICAL(&s_state_lock);
        bool tracked = add_pending_key_locked(key, retained[i].request_id,
                                              retained[i].request.priority);
        portEXIT_CRITICAL(&s_state_lock);
        if (!tracked || xQueueSend(s_sample_queue, &retained[i], 0) != pdTRUE) {
            portENTER_CRITICAL(&s_state_lock);
            remove_pending_key_locked(retained[i].request_id);
            portEXIT_CRITICAL(&s_state_lock);
            complete_request(&retained[i], SPEECH_PLAYER_DROPPED);
        }
    }
}

static void prepare_preemption(speech_player_priority_t priority)
{
    portENTER_CRITICAL(&s_state_lock);
    const bool local_safety_preempts_external =
        priority >= SPEECH_PLAYER_PRIORITY_HIGH &&
        s_active_dedup_key == 0 && s_active_priority <= priority;
    if (s_active_request_id != 0 &&
        (s_active_priority < priority || local_safety_preempts_external)) {
        s_cancel_active = true;
    }
    if (priority >= SPEECH_PLAYER_PRIORITY_HIGH) {
        s_external_cancel_generation++;
    }
    for (int candidate = SPEECH_PLAYER_PRIORITY_BACKGROUND; candidate < priority &&
         candidate <= SPEECH_PLAYER_PRIORITY_CRITICAL; candidate++) {
        s_preempt_generation[candidate]++;
    }
    portEXIT_CRITICAL(&s_state_lock);

    drain_lower_priority_requests(priority);
}

static void prepare_external_preemption(speech_player_priority_t priority)
{
    portENTER_CRITICAL(&s_state_lock);
    if (s_active_request_id != 0 && s_active_priority < priority) {
        s_cancel_active = true;
    }
    for (int candidate = SPEECH_PLAYER_PRIORITY_BACKGROUND; candidate < priority &&
         candidate <= SPEECH_PLAYER_PRIORITY_CRITICAL; candidate++) {
        s_preempt_generation[candidate]++;
    }
    portEXIT_CRITICAL(&s_state_lock);

    drain_lower_priority_requests(priority);
}

static void notify_preemption(speech_player_priority_t priority,
                              speech_player_request_id_t request_id)
{
    speech_player_preempt_handler_t handler = NULL;
    void *handler_ctx = NULL;
    portENTER_CRITICAL(&s_state_lock);
    handler = s_preempt_handler;
    handler_ctx = s_preempt_handler_ctx;
    portEXIT_CRITICAL(&s_state_lock);
    if (handler != NULL) {
        handler(priority, request_id, handler_ctx);
    }
}

static void speech_player_cleanup_failed_init(void)
{
    TaskHandle_t player_task = s_player_task;
    s_player_task = NULL;
    if (player_task != NULL) {
        vTaskSuspend(player_task);
        (void)runtime_metrics_unregister_task(player_task);
        vTaskDelete(player_task);
    }
    if (s_play_mutex != NULL) {
        vSemaphoreDelete(s_play_mutex);
        s_play_mutex = NULL;
    }
    if (s_sample_queue != NULL) {
        vQueueDelete(s_sample_queue);
        s_sample_queue = NULL;
    }
    (void)i2s_release();

    portENTER_CRITICAL(&s_state_lock);
    s_active_request_id = 0;
    s_active_priority = SPEECH_PLAYER_PRIORITY_BACKGROUND;
    s_active_dedup_key = 0;
    s_cancel_active = false;
    memset(s_pending_keys, 0, sizeof(s_pending_keys));
    memset(s_cancelled_ids, 0, sizeof(s_cancelled_ids));
    memset(s_preempt_generation, 0, sizeof(s_preempt_generation));
    s_external_cancel_generation = 0;
    s_cancelled_next = 0;
    s_input_capture_active = false;
    s_input_capture_owner = NULL;
    portEXIT_CRITICAL(&s_state_lock);
    s_initialized = false;
}

esp_err_t speech_player_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }
    if (s_sample_queue == NULL) {
        s_sample_queue = xQueueCreate(SPEECH_PLAYER_QUEUE_DEPTH, sizeof(speech_queue_item_t));
        if (s_sample_queue == NULL) {
            speech_player_cleanup_failed_init();
            ESP_LOGE(TAG, "create sample queue failed");
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_play_mutex == NULL) {
        s_play_mutex = xSemaphoreCreateMutex();
        if (s_play_mutex == NULL) {
            speech_player_cleanup_failed_init();
            ESP_LOGE(TAG, "create play mutex failed");
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_player_task == NULL) {
        BaseType_t task_ret = xTaskCreate(speech_player_task,
                                          "speech_player",
                                          SPEECH_PLAYER_TASK_STACK_SIZE,
                                          NULL,
                                          SPEECH_PLAYER_TASK_PRIORITY,
                                          &s_player_task);
        if (task_ret != pdPASS) {
            speech_player_cleanup_failed_init();
            ESP_LOGE(TAG, "create player task failed");
            return ESP_ERR_NO_MEM;
        }
    }
    s_initialized = true;
    return ESP_OK;
}

esp_err_t speech_player_submit_sample(const speech_player_sample_request_t *request,
                                      speech_player_request_id_t *request_id)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "speech player is not initialized");
    ESP_RETURN_ON_FALSE(request != NULL, ESP_ERR_INVALID_ARG, TAG, "missing sample request");
    ESP_RETURN_ON_FALSE(request->sample >= SPEECH_SAMPLE_HELLO_WORLD &&
                        request->sample <= SPEECH_SAMPLE_OBSTACLE_ALERT,
                        ESP_ERR_INVALID_ARG, TAG, "invalid sample");
    ESP_RETURN_ON_FALSE((unsigned)request->priority <= SPEECH_PLAYER_PRIORITY_CRITICAL,
                        ESP_ERR_INVALID_ARG, TAG, "invalid priority");

    speech_queue_item_t item = {
        .request = *request,
        .request_id = next_request_id(),
        .enqueued_us = esp_timer_get_time(),
    };
    if (item.request.ttl_ms == 0) {
        item.request.ttl_ms = item.request.priority == SPEECH_PLAYER_PRIORITY_CRITICAL
                                  ? SPEECH_PLAYER_CRITICAL_TTL_MS
                                  : SPEECH_PLAYER_DEFAULT_TTL_MS;
    }
    const uint32_t key = request_dedup_key(&item.request);

    portENTER_CRITICAL(&s_state_lock);
    speech_player_request_id_t duplicate_id = 0;
    bool duplicate = find_duplicate_locked(key, item.request.priority, &duplicate_id);
    portEXIT_CRITICAL(&s_state_lock);
    if (duplicate) {
        if (request_id != NULL) {
            *request_id = duplicate_id;
        }
        return ESP_OK;
    }

    if (item.request.interrupt) {
        prepare_preemption(item.request.priority);
    }
    item.preempt_generation = current_preempt_generation(item.request.priority);

    portENTER_CRITICAL(&s_state_lock);
    bool tracked = add_pending_key_locked(key, item.request_id, item.request.priority);
    portEXIT_CRITICAL(&s_state_lock);
    if (!tracked) {
        complete_request(&item, SPEECH_PLAYER_DROPPED);
        return ESP_ERR_NO_MEM;
    }

    BaseType_t queued = item.request.interrupt
                            ? xQueueSendToFront(s_sample_queue, &item, 0)
                            : xQueueSend(s_sample_queue, &item, 0);
    if (queued != pdTRUE) {
        portENTER_CRITICAL(&s_state_lock);
        remove_pending_key_locked(item.request_id);
        portEXIT_CRITICAL(&s_state_lock);
        complete_request(&item, SPEECH_PLAYER_DROPPED);
        ESP_LOGW(TAG, "speech queue full, dropping request=%" PRIu32, item.request_id);
        return ESP_ERR_NO_MEM;
    }
    if (request_id != NULL) {
        *request_id = item.request_id;
    }
    if (item.request.interrupt) {
        notify_preemption(item.request.priority, item.request_id);
    }
    return ESP_OK;
}

esp_err_t speech_player_cancel_request(speech_player_request_id_t request_id)
{
    ESP_RETURN_ON_FALSE(request_id != 0, ESP_ERR_INVALID_ARG, TAG, "invalid request id");
    portENTER_CRITICAL(&s_state_lock);
    if (s_active_request_id == request_id) {
        s_cancel_active = true;
    } else {
        s_cancelled_ids[s_cancelled_next] = request_id;
        s_cancelled_next = (s_cancelled_next + 1) % SPEECH_PLAYER_QUEUE_DEPTH;
    }
    portEXIT_CRITICAL(&s_state_lock);
    return ESP_OK;
}

esp_err_t speech_player_cancel_external_audio(void)
{
    portENTER_CRITICAL(&s_state_lock);
    s_external_cancel_generation++;
    if (s_active_request_id != 0 && s_active_dedup_key == 0) {
        s_cancel_active = true;
    }
    portEXIT_CRITICAL(&s_state_lock);
    return ESP_OK;
}

esp_err_t speech_player_preempt_below(speech_player_priority_t priority)
{
    ESP_RETURN_ON_FALSE((unsigned)priority <= SPEECH_PLAYER_PRIORITY_CRITICAL,
                        ESP_ERR_INVALID_ARG, TAG, "invalid preemption priority");
    prepare_preemption(priority);
    return ESP_OK;
}

esp_err_t speech_player_stop(void)
{
    portENTER_CRITICAL(&s_state_lock);
    if (s_active_request_id != 0) {
        s_cancel_active = true;
    }
    for (int priority = SPEECH_PLAYER_PRIORITY_BACKGROUND;
         priority <= SPEECH_PLAYER_PRIORITY_CRITICAL; priority++) {
        s_preempt_generation[priority]++;
    }
    s_external_cancel_generation++;
    portEXIT_CRITICAL(&s_state_lock);
    drain_lower_priority_requests(SPEECH_PLAYER_PRIORITY_CRITICAL + 1);
    return ESP_OK;
}

esp_err_t speech_player_play_sample(speech_sample_t sample)
{
    const uint8_t *wav_data = NULL;
    size_t wav_size = 0;
    ESP_RETURN_ON_ERROR(resolve_sample(sample, &wav_data, &wav_size), TAG, "resolve sample failed");
    return play_wav_request(wav_data,
                            wav_size,
                            next_request_id(),
                            SPEECH_PLAYER_PRIORITY_NORMAL,
                            (uint32_t)sample + 1U,
                            current_preempt_generation(SPEECH_PLAYER_PRIORITY_NORMAL),
                            0,
                            esp_timer_get_time(),
                            0,
                            0);
}

esp_err_t speech_player_play_sample_async(speech_sample_t sample)
{
    const speech_player_sample_request_t request = {
        .sample = sample,
        .priority = SPEECH_PLAYER_PRIORITY_NORMAL,
        .ttl_ms = SPEECH_PLAYER_DEFAULT_TTL_MS,
        .dedup_key = (uint32_t)sample + 1U,
        .interrupt = false,
    };
    return speech_player_submit_sample(&request, NULL);
}

esp_err_t speech_player_play_sample_priority_async(speech_sample_t sample)
{
    const speech_player_sample_request_t request = {
        .sample = sample,
        .priority = SPEECH_PLAYER_PRIORITY_CRITICAL,
        .ttl_ms = SPEECH_PLAYER_CRITICAL_TTL_MS,
        .dedup_key = (uint32_t)sample + 1U,
        .interrupt = true,
    };
    return speech_player_submit_sample(&request, NULL);
}

esp_err_t speech_player_play_wav_data(const uint8_t *wav_data, size_t wav_size)
{
    return speech_player_play_wav_data_until(wav_data, wav_size, 0);
}

esp_err_t speech_player_play_wav_data_until(const uint8_t *wav_data, size_t wav_size,
                                            int64_t deadline_us)
{
    return speech_player_play_wav_data_priority_until(wav_data, wav_size,
                                                      SPEECH_PLAYER_PRIORITY_NORMAL,
                                                      deadline_us);
}

esp_err_t speech_player_play_wav_data_priority_until(const uint8_t *wav_data,
                                                     size_t wav_size,
                                                     speech_player_priority_t priority,
                                                     int64_t deadline_us)
{
    return speech_player_play_external_wav_data_priority_until(
        wav_data, wav_size, priority, false, deadline_us);
}

esp_err_t speech_player_play_external_wav_data_priority_until(
    const uint8_t *wav_data,
    size_t wav_size,
    speech_player_priority_t priority,
    bool interrupt,
    int64_t deadline_us)
{
    ESP_RETURN_ON_FALSE((unsigned)priority <= SPEECH_PLAYER_PRIORITY_CRITICAL,
                        ESP_ERR_INVALID_ARG, TAG, "invalid WAV priority");
    const uint32_t external_generation = current_external_cancel_generation();
    if (interrupt) {
        prepare_external_preemption(priority);
    }
    return play_wav_request(wav_data,
                            wav_size,
                            next_request_id(),
                            priority,
                            0,
                            current_preempt_generation(priority),
                            external_generation,
                            esp_timer_get_time(),
                            0,
                            deadline_us);
}

esp_err_t speech_player_play_hello_world(void)
{
    return speech_player_play_sample(SPEECH_SAMPLE_HELLO_WORLD);
}

bool speech_player_is_busy(void)
{
    portENTER_CRITICAL(&s_state_lock);
    bool active = s_active_request_id != 0;
    portEXIT_CRITICAL(&s_state_lock);
    return active || (s_sample_queue != NULL && uxQueueMessagesWaiting(s_sample_queue) > 0);
}

esp_err_t speech_player_reserve_input_capture(void)
{
    ESP_RETURN_ON_FALSE(s_initialized && s_play_mutex != NULL,
                        ESP_ERR_INVALID_STATE, TAG,
                        "speech player is not ready for input capture");
    const TaskHandle_t owner = xTaskGetCurrentTaskHandle();
    bool reserved = false;
    bool safety_output_pending = false;
    portENTER_CRITICAL(&s_state_lock);
    safety_output_pending = safety_output_pending_locked();
    if (!safety_output_pending &&
        !s_input_capture_active && s_input_capture_owner == NULL) {
        s_input_capture_active = true;
        s_input_capture_owner = owner;
        reserved = true;
    }
    portEXIT_CRITICAL(&s_state_lock);
    if (reserved) {
        return ESP_OK;
    }
    return safety_output_pending ? ESP_ERR_NOT_FINISHED : ESP_ERR_INVALID_STATE;
}

esp_err_t speech_player_wait_output_idle(uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(s_initialized && s_play_mutex != NULL,
                        ESP_ERR_INVALID_STATE, TAG,
                        "speech player is not ready for input capture");
    const TaskHandle_t owner = xTaskGetCurrentTaskHandle();
    bool owns_reservation = false;
    portENTER_CRITICAL(&s_state_lock);
    owns_reservation = s_input_capture_active && s_input_capture_owner == owner;
    portEXIT_CRITICAL(&s_state_lock);
    ESP_RETURN_ON_FALSE(owns_reservation, ESP_ERR_INVALID_STATE, TAG,
                        "input capture reservation is not owned by this task");

    TickType_t wait_ticks = pdMS_TO_TICKS(timeout_ms);
    if (timeout_ms > 0 && wait_ticks == 0) {
        wait_ticks = 1;
    }
    if (xSemaphoreTake(s_play_mutex, wait_ticks) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    bool safety_output_pending = false;
    portENTER_CRITICAL(&s_state_lock);
    owns_reservation = s_input_capture_active && s_input_capture_owner == owner;
    safety_output_pending = safety_output_pending_locked();
    portEXIT_CRITICAL(&s_state_lock);
    xSemaphoreGive(s_play_mutex);
    if (!owns_reservation) {
        return ESP_ERR_INVALID_STATE;
    }
    return safety_output_pending ? ESP_ERR_NOT_FINISHED : ESP_OK;
}

esp_err_t speech_player_release_input_capture(void)
{
    const TaskHandle_t owner = xTaskGetCurrentTaskHandle();
    bool released = false;
    portENTER_CRITICAL(&s_state_lock);
    if (s_input_capture_active && s_input_capture_owner == owner) {
        s_input_capture_active = false;
        s_input_capture_owner = NULL;
        released = true;
    }
    portEXIT_CRITICAL(&s_state_lock);
    return released ? ESP_OK : ESP_ERR_INVALID_STATE;
}

void speech_player_register_event_handler(speech_player_event_handler_t handler, void *user_ctx)
{
    portENTER_CRITICAL(&s_state_lock);
    s_event_handler = handler;
    s_event_handler_ctx = user_ctx;
    portEXIT_CRITICAL(&s_state_lock);
}

void speech_player_register_preempt_handler(speech_player_preempt_handler_t handler, void *user_ctx)
{
    portENTER_CRITICAL(&s_state_lock);
    s_preempt_handler = handler;
    s_preempt_handler_ctx = user_ctx;
    portEXIT_CRITICAL(&s_state_lock);
}

#if CONFIG_SPEECH_PLAYER_ENABLE_SERIAL_EVENTS
static const char *serial_event_name(const char *event)
{
    static const char *const allowed_events[] = {
        "hello_world",
        "obstacle_alert",
        "scene_clear",
        "scene_update",
        "tts_request",
        "voice_upload_result",
    };

    for (size_t i = 0; i < sizeof(allowed_events) / sizeof(allowed_events[0]); i++) {
        if (strcmp(event, allowed_events[i]) == 0) {
            return allowed_events[i];
        }
    }
    return "unknown";
}
#endif

void speech_player_emit_event(const char *event, const char *detail_json)
{
    if (event == NULL || event[0] == '\0') {
        return;
    }
    if (detail_json == NULL || detail_json[0] == '\0') {
        detail_json = "{}";
    }
#if CONFIG_SPEECH_PLAYER_ENABLE_SERIAL_EVENTS
    printf("SPEECH_EVENT event=%s detail=REDACTED detail_bytes=%u\n",
           serial_event_name(event), (unsigned)strlen(detail_json));
#endif

    speech_player_event_handler_t handler;
    void *handler_ctx;
    portENTER_CRITICAL(&s_state_lock);
    handler = s_event_handler;
    handler_ctx = s_event_handler_ctx;
    portEXIT_CRITICAL(&s_state_lock);
    if (handler != NULL) {
        handler(event, detail_json, handler_ctx);
    }
}
