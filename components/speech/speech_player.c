#include "speech_player.h"

#include <stddef.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "driver/i2s_std.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "speech_player";

#define SPEECH_PLAYER_QUEUE_DEPTH 4
#define SPEECH_PLAYER_TASK_STACK_SIZE 6144
#define SPEECH_PLAYER_TASK_PRIORITY 5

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

static i2s_chan_handle_t s_i2s_tx;
static bool s_initialized;
static speech_player_event_handler_t s_event_handler;
static void *s_event_handler_ctx;
static QueueHandle_t s_sample_queue;
static SemaphoreHandle_t s_play_mutex;
static TaskHandle_t s_player_task;
static volatile bool s_playing;

static void speech_player_task(void *arg)
{
    (void)arg;
    speech_sample_t sample;
    while (true) {
        if (xQueueReceive(s_sample_queue, &sample, portMAX_DELAY) == pdTRUE) {
            esp_err_t ret = speech_player_play_sample(sample);
            if (ret != ESP_OK) {
                ESP_LOGW(TAG, "queued sample playback failed: %s", esp_err_to_name(ret));
            }
        }
    }
}

void speech_player_register_event_handler(speech_player_event_handler_t handler, void *user_ctx)
{
    s_event_handler = handler;
    s_event_handler_ctx = user_ctx;
}

void speech_player_emit_event(const char *event, const char *detail_json)
{
#if CONFIG_SPEECH_PLAYER_ENABLE_SERIAL_EVENTS
    if (event == NULL || event[0] == '\0') {
        return;
    }
    if (detail_json == NULL || detail_json[0] == '\0') {
        detail_json = "{}";
    }

    printf("SPEECH_EVENT {\"event\":\"%s\",\"detail\":%s}\n", event, detail_json);
#else
#endif
    if (s_event_handler != NULL) {
        s_event_handler(event, detail_json, s_event_handler_ctx);
    }
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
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

        pos = payload + chunk_size + (chunk_size & 1);
    }

    ESP_RETURN_ON_FALSE(have_fmt && have_data, ESP_ERR_NOT_FOUND, TAG, "missing WAV fmt/data chunk");
    ESP_RETURN_ON_FALSE(audio_format == 1, ESP_ERR_NOT_SUPPORTED, TAG, "only PCM WAV is supported");
    ESP_RETURN_ON_FALSE(out->bits_per_sample == 16, ESP_ERR_NOT_SUPPORTED, TAG, "only 16-bit WAV is supported");
    ESP_RETURN_ON_FALSE(out->channels == 1 || out->channels == 2, ESP_ERR_NOT_SUPPORTED,
                        TAG, "only mono/stereo WAV is supported");

    return ESP_OK;
}

static esp_err_t i2s_reconfigure_for_wav(const wav_view_t *wav)
{
    ESP_RETURN_ON_FALSE(wav, ESP_ERR_INVALID_ARG, TAG, "missing WAV view");

    if (s_i2s_tx) {
        ESP_RETURN_ON_ERROR(i2s_channel_disable(s_i2s_tx), TAG, "disable I2S TX failed");
        ESP_RETURN_ON_ERROR(i2s_del_channel(s_i2s_tx), TAG, "delete I2S TX failed");
        s_i2s_tx = NULL;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(CONFIG_SPEECH_PLAYER_I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_i2s_tx, NULL), TAG, "create I2S TX failed");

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

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_i2s_tx, &std_cfg), TAG, "init I2S std mode failed");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_i2s_tx), TAG, "enable I2S TX failed");

    ESP_LOGI(TAG, "I2S ready: port=%d bclk=%d ws=%d dout=%d rate=%" PRIu32 "Hz wav_channels=%u i2s_channels=2",
             CONFIG_SPEECH_PLAYER_I2S_PORT,
             CONFIG_SPEECH_PLAYER_I2S_BCLK_GPIO,
             CONFIG_SPEECH_PLAYER_I2S_WS_GPIO,
             CONFIG_SPEECH_PLAYER_I2S_DOUT_GPIO,
             wav->sample_rate,
             wav->channels);
    return ESP_OK;
}

static esp_err_t write_stereo_chunk(const int16_t *samples, size_t sample_count,
                                    uint16_t wav_channels, int volume)
{
    int16_t out[512];
    const size_t out_frames = sizeof(out) / (sizeof(out[0]) * 2);
    size_t frame_offset = 0;
    const size_t frame_count = sample_count / wav_channels;

    while (frame_offset < frame_count) {
        size_t frames = frame_count - frame_offset;
        if (frames > out_frames) {
            frames = out_frames;
        }

        for (size_t i = 0; i < frames; i++) {
            int16_t left = 0;
            int16_t right = 0;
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

        size_t written = 0;
        ESP_RETURN_ON_ERROR(i2s_channel_write(s_i2s_tx,
                                              out,
                                              frames * 2 * sizeof(int16_t),
                                              &written,
                                              portMAX_DELAY),
                            TAG, "write I2S failed");
        frame_offset += frames;
    }

    return ESP_OK;
}

esp_err_t speech_player_init(void)
{
    if (s_sample_queue == NULL) {
        s_sample_queue = xQueueCreate(SPEECH_PLAYER_QUEUE_DEPTH, sizeof(speech_sample_t));
        ESP_RETURN_ON_FALSE(s_sample_queue != NULL, ESP_ERR_NO_MEM, TAG, "create sample queue failed");
    }

    if (s_play_mutex == NULL) {
        s_play_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_play_mutex != NULL, ESP_ERR_NO_MEM, TAG, "create play mutex failed");
    }

    if (s_player_task == NULL) {
        BaseType_t task_ret = xTaskCreate(speech_player_task,
                                          "speech_player",
                                          SPEECH_PLAYER_TASK_STACK_SIZE,
                                          NULL,
                                          SPEECH_PLAYER_TASK_PRIORITY,
                                          &s_player_task);
        ESP_RETURN_ON_FALSE(task_ret == pdPASS, ESP_ERR_NO_MEM, TAG, "create player task failed");
    }

    s_initialized = true;
    return ESP_OK;
}

esp_err_t speech_player_play_sample(speech_sample_t sample)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "speech player is not initialized");

    const uint8_t *wav_data = NULL;
    size_t wav_size = 0;

    switch (sample) {
    case SPEECH_SAMPLE_HELLO_WORLD:
        speech_player_emit_event("hello_world", "{\"sample\":\"hello_world\"}");
        wav_data = hello_world_wav_start;
        wav_size = (size_t)(hello_world_wav_end - hello_world_wav_start);
        break;
    case SPEECH_SAMPLE_OBSTACLE_ALERT:
        speech_player_emit_event("obstacle_alert", "{\"sample\":\"obstacle_alert\"}");
        wav_data = obstacle_alert_wav_start;
        wav_size = (size_t)(obstacle_alert_wav_end - obstacle_alert_wav_start);
        break;
    default:
        return ESP_ERR_INVALID_ARG;
    }

    return speech_player_play_wav_data(wav_data, wav_size);
}

esp_err_t speech_player_play_sample_async(speech_sample_t sample)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "speech player is not initialized");
    ESP_RETURN_ON_FALSE(s_sample_queue != NULL, ESP_ERR_INVALID_STATE, TAG, "speech queue is not ready");

    if (xQueueSend(s_sample_queue, &sample, 0) != pdTRUE) {
        ESP_LOGW(TAG, "speech sample queue full, dropping sample=%d", (int)sample);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t speech_player_play_sample_priority_async(speech_sample_t sample)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "speech player is not initialized");
    ESP_RETURN_ON_FALSE(s_sample_queue != NULL, ESP_ERR_INVALID_STATE, TAG, "speech queue is not ready");

    if (xQueueSendToFront(s_sample_queue, &sample, 0) != pdTRUE) {
        ESP_LOGW(TAG, "priority speech sample queue failed, dropping sample=%d", (int)sample);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool speech_player_is_busy(void)
{
    return s_playing || (s_sample_queue != NULL && uxQueueMessagesWaiting(s_sample_queue) > 0);
}

esp_err_t speech_player_play_wav_data(const uint8_t *wav_data, size_t wav_size)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "speech player is not initialized");
    ESP_RETURN_ON_FALSE(wav_data != NULL && wav_size > 0, ESP_ERR_INVALID_ARG, TAG, "invalid WAV data");
    ESP_RETURN_ON_FALSE(s_play_mutex != NULL, ESP_ERR_INVALID_STATE, TAG, "play mutex is not ready");

    ESP_RETURN_ON_FALSE(xSemaphoreTake(s_play_mutex, portMAX_DELAY) == pdTRUE,
                        ESP_ERR_TIMEOUT,
                        TAG,
                        "take play mutex failed");
    s_playing = true;
    wav_view_t wav;
    esp_err_t err = wav_parse(wav_data, wav_size, &wav);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "parse WAV failed: %s", esp_err_to_name(err));
        goto done;
    }
    err = i2s_reconfigure_for_wav(&wav);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "configure I2S failed: %s", esp_err_to_name(err));
        goto done;
    }

    const int volume = CONFIG_SPEECH_PLAYER_VOLUME_PERCENT;
    err = write_stereo_chunk((const int16_t *)wav.pcm,
                             wav.pcm_size / sizeof(int16_t),
                             wav.channels,
                             volume);
done:
    s_playing = false;
    xSemaphoreGive(s_play_mutex);
    ESP_RETURN_ON_ERROR(err, TAG, "play WAV failed");

    ESP_LOGI(TAG, "played WAV, %u PCM bytes", (unsigned)wav.pcm_size);
    return ESP_OK;
}

esp_err_t speech_player_play_hello_world(void)
{
    return speech_player_play_sample(SPEECH_SAMPLE_HELLO_WORLD);
}
