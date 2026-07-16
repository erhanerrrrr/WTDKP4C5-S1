#include "voice_input.h"

#include <stdlib.h>
#include <string.h>

#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "runtime_metrics.h"
#include "sdkconfig.h"

static const char *TAG = "voice_input";

static bool s_initialized;
static bool s_started;
static i2s_chan_handle_t s_i2s_rx;
static SemaphoreHandle_t s_io_mutex;
static portMUX_TYPE s_state_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_cancel_generation;
static TaskHandle_t s_session_owner;

#if CONFIG_VOICE_INPUT_BACKEND_I2S
static int s_debug_reads_remaining;
static int32_t *s_raw_samples;
static int s_selected_slot;
static int s_slot_probe_reads_remaining;
static uint64_t s_left_probe_peak_sum;
static uint64_t s_right_probe_peak_sum;
static int s_selected_slot_mismatch_reads;
static bool s_rx_needs_recovery;

#ifndef CONFIG_VOICE_INPUT_CONVERSION_FRAMES
#define CONFIG_VOICE_INPUT_CONVERSION_FRAMES 512
#endif

#define VOICE_INPUT_SLOT_PROBE_READS 3
#define VOICE_INPUT_SLOT_PROBE_MIN_RAW_PEAK (1U << 20)
#define VOICE_INPUT_SLOT_DOMINANCE_NUMERATOR 3U
#define VOICE_INPUT_SLOT_DOMINANCE_DENOMINATOR 2U
#define VOICE_INPUT_SLOT_SWITCH_READS 2

static uint32_t sample_magnitude(int32_t sample)
{
    if (sample == INT32_MIN) {
        return (uint32_t)INT32_MAX + 1U;
    }
    return (uint32_t)(sample < 0 ? -sample : sample);
}

static int16_t inmp441_sample_to_pcm16(int32_t sample)
{
    sample >>= 16;
    if (sample > INT16_MAX) {
        return INT16_MAX;
    }
    if (sample < INT16_MIN) {
        return INT16_MIN;
    }
    return (int16_t)sample;
}

static void reset_slot_probe(void)
{
    s_slot_probe_reads_remaining = VOICE_INPUT_SLOT_PROBE_READS;
    s_left_probe_peak_sum = 0;
    s_right_probe_peak_sum = 0;
}

static bool slot_peak_dominates(uint64_t stronger, uint64_t weaker)
{
    return stronger >= VOICE_INPUT_SLOT_PROBE_MIN_RAW_PEAK &&
           stronger * VOICE_INPUT_SLOT_DOMINANCE_DENOMINATOR >=
               weaker * VOICE_INPUT_SLOT_DOMINANCE_NUMERATOR;
}

static esp_err_t recreate_i2s_rx_channel(void)
{
    if (s_i2s_rx != NULL) {
        esp_err_t disable_err = i2s_channel_disable(s_i2s_rx);
        if (disable_err != ESP_OK && disable_err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "disable I2S RX during recovery failed: %s",
                     esp_err_to_name(disable_err));
        }
        esp_err_t delete_err = i2s_del_channel(s_i2s_rx);
        if (delete_err != ESP_OK) {
            return delete_err;
        }
        s_i2s_rx = NULL;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(CONFIG_VOICE_INPUT_I2S_PORT,
                                                            I2S_ROLE_MASTER);
    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_i2s_rx);
    if (err != ESP_OK) {
        return err;
    }
    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(CONFIG_VOICE_INPUT_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,
                                                       I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_NC,
            .bclk = (gpio_num_t)CONFIG_VOICE_INPUT_I2S_BCLK_GPIO,
            .ws = (gpio_num_t)CONFIG_VOICE_INPUT_I2S_WS_GPIO,
            .dout = GPIO_NUM_NC,
            .din = (gpio_num_t)CONFIG_VOICE_INPUT_I2S_DIN_GPIO,
        },
    };
    err = i2s_channel_init_std_mode(s_i2s_rx, &std_cfg);
    if (err != ESP_OK) {
        i2s_del_channel(s_i2s_rx);
        s_i2s_rx = NULL;
    }
    return err;
}
#endif

esp_err_t voice_input_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    if (s_io_mutex == NULL) {
        s_io_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_io_mutex != NULL, ESP_ERR_NO_MEM, TAG,
                            "allocate voice input mutex failed");
    }

#if CONFIG_VOICE_INPUT_BACKEND_I2S
    const size_t raw_count = (size_t)CONFIG_VOICE_INPUT_CONVERSION_FRAMES * 2;
    s_raw_samples = (int32_t *)heap_caps_malloc(raw_count * sizeof(int32_t),
                                                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(s_raw_samples != NULL, ESP_ERR_NO_MEM, TAG,
                        "allocate persistent I2S conversion buffer failed");

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(CONFIG_VOICE_INPUT_I2S_PORT, I2S_ROLE_MASTER);
    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_i2s_rx);
    if (err != ESP_OK) {
        free(s_raw_samples);
        s_raw_samples = NULL;
        ESP_RETURN_ON_ERROR(err, TAG, "create I2S RX failed");
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(CONFIG_VOICE_INPUT_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_NC,
            .bclk = (gpio_num_t)CONFIG_VOICE_INPUT_I2S_BCLK_GPIO,
            .ws = (gpio_num_t)CONFIG_VOICE_INPUT_I2S_WS_GPIO,
            .dout = GPIO_NUM_NC,
            .din = (gpio_num_t)CONFIG_VOICE_INPUT_I2S_DIN_GPIO,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    err = i2s_channel_init_std_mode(s_i2s_rx, &std_cfg);
    if (err != ESP_OK) {
        i2s_del_channel(s_i2s_rx);
        s_i2s_rx = NULL;
        free(s_raw_samples);
        s_raw_samples = NULL;
        ESP_RETURN_ON_ERROR(err, TAG, "init I2S RX failed");
    }
#if CONFIG_VOICE_INPUT_I2S_SLOT_LEFT
    s_selected_slot = 0;
#elif CONFIG_VOICE_INPUT_I2S_SLOT_RIGHT
    s_selected_slot = 1;
#else
    s_selected_slot = -1;
    reset_slot_probe();
#endif
    s_selected_slot_mismatch_reads = 0;
    ESP_LOGI(TAG, "I2S microphone ready: port=%d bclk=%d ws=%d din=%d rate=%d rx_slot=32bit-stereo pcm=16bit-mono",
             CONFIG_VOICE_INPUT_I2S_PORT,
             CONFIG_VOICE_INPUT_I2S_BCLK_GPIO,
             CONFIG_VOICE_INPUT_I2S_WS_GPIO,
             CONFIG_VOICE_INPUT_I2S_DIN_GPIO,
             CONFIG_VOICE_INPUT_SAMPLE_RATE);
#else
    ESP_LOGI(TAG, "mock microphone ready: silent PCM source");
#endif

    s_initialized = true;
    return ESP_OK;
}

void voice_input_cancel_read(void)
{
    portENTER_CRITICAL(&s_state_lock);
    s_cancel_generation++;
    portEXIT_CRITICAL(&s_state_lock);
}

esp_err_t voice_input_start(void)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "voice input is not initialized");
    ESP_RETURN_ON_FALSE(s_io_mutex != NULL, ESP_ERR_INVALID_STATE, TAG, "voice input mutex is not ready");
    TaskHandle_t current_task = xTaskGetCurrentTaskHandle();
    xSemaphoreTake(s_io_mutex, portMAX_DELAY);
    if (s_started) {
        const bool same_owner = s_session_owner == current_task;
        xSemaphoreGive(s_io_mutex);
        return same_owner ? ESP_OK : ESP_ERR_INVALID_STATE;
    }

#if CONFIG_VOICE_INPUT_BACKEND_I2S
    if (s_rx_needs_recovery) {
        esp_err_t recovery_err = recreate_i2s_rx_channel();
        if (recovery_err != ESP_OK) {
            xSemaphoreGive(s_io_mutex);
            ESP_LOGE(TAG, "recover I2S RX failed: %s", esp_err_to_name(recovery_err));
            return recovery_err;
        }
        s_rx_needs_recovery = false;
    }
    esp_err_t err = i2s_channel_enable(s_i2s_rx);
    if (err != ESP_OK) {
        s_rx_needs_recovery = true;
        xSemaphoreGive(s_io_mutex);
        ESP_LOGE(TAG, "enable I2S RX failed: %s", esp_err_to_name(err));
        return err;
    }
    s_debug_reads_remaining = 3;
#endif
    s_started = true;
    s_session_owner = current_task;
    xSemaphoreGive(s_io_mutex);
    return ESP_OK;
}

esp_err_t voice_input_stop(void)
{
    ESP_RETURN_ON_FALSE(s_io_mutex != NULL, ESP_ERR_INVALID_STATE, TAG, "voice input mutex is not ready");
    xSemaphoreTake(s_io_mutex, portMAX_DELAY);
    if (!s_started) {
        xSemaphoreGive(s_io_mutex);
        return ESP_OK;
    }
    if (s_session_owner != xTaskGetCurrentTaskHandle()) {
        xSemaphoreGive(s_io_mutex);
        return ESP_ERR_INVALID_STATE;
    }

#if CONFIG_VOICE_INPUT_BACKEND_I2S
    esp_err_t err = i2s_channel_disable(s_i2s_rx);
    const bool disable_failed = err != ESP_OK && err != ESP_ERR_INVALID_STATE;
    s_rx_needs_recovery = s_rx_needs_recovery || disable_failed;
#endif
    s_started = false;
    s_session_owner = NULL;
    xSemaphoreGive(s_io_mutex);
#if CONFIG_VOICE_INPUT_BACKEND_I2S
    if (disable_failed) {
        ESP_LOGE(TAG, "disable I2S RX failed; next start will rebuild channel: %s",
                 esp_err_to_name(err));
        return err;
    }
#endif
    return ESP_OK;
}

esp_err_t voice_input_read(int16_t *samples, size_t sample_count, size_t *samples_read, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(samples && sample_count > 0, ESP_ERR_INVALID_ARG, TAG, "invalid read buffer");
    ESP_RETURN_ON_FALSE(s_initialized && s_io_mutex != NULL, ESP_ERR_INVALID_STATE, TAG,
                        "voice input is not initialized");
    if (samples_read) {
        *samples_read = 0;
    }

    const TickType_t started = xTaskGetTickCount();
    const TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);
    if (xSemaphoreTake(s_io_mutex, timeout_ticks) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (!s_started) {
        xSemaphoreGive(s_io_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_session_owner != xTaskGetCurrentTaskHandle()) {
        xSemaphoreGive(s_io_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t result = ESP_OK;

    uint32_t cancel_generation;
    portENTER_CRITICAL(&s_state_lock);
    cancel_generation = s_cancel_generation;
    portEXIT_CRITICAL(&s_state_lock);

#if CONFIG_VOICE_INPUT_BACKEND_I2S
    size_t out_count = 0;
    while (out_count < sample_count) {
        portENTER_CRITICAL(&s_state_lock);
        const bool cancelled = cancel_generation != s_cancel_generation;
        portEXIT_CRITICAL(&s_state_lock);
        if (cancelled) {
            result = ESP_ERR_INVALID_STATE;
            goto done;
        }

        const size_t frames_requested = (sample_count - out_count) < CONFIG_VOICE_INPUT_CONVERSION_FRAMES
                                            ? (sample_count - out_count)
                                            : CONFIG_VOICE_INPUT_CONVERSION_FRAMES;
        size_t bytes_read = 0;
        const int64_t read_start_us = esp_timer_get_time();
        const TickType_t elapsed = xTaskGetTickCount() - started;
        const TickType_t remaining_ticks = elapsed < timeout_ticks ? timeout_ticks - elapsed : 0;
        esp_err_t err = i2s_channel_read(s_i2s_rx,
                                         s_raw_samples,
                                         frames_requested * 2 * sizeof(int32_t),
                                         &bytes_read,
                                         remaining_ticks);
        runtime_metrics_record(RUNTIME_METRIC_MIC_READ_US,
                               (uint32_t)(esp_timer_get_time() - read_start_us));
        portENTER_CRITICAL(&s_state_lock);
        const bool cancelled_after_read = cancel_generation != s_cancel_generation;
        portEXIT_CRITICAL(&s_state_lock);
        if (cancelled_after_read) {
            result = ESP_ERR_INVALID_STATE;
            goto done;
        }
        if (err != ESP_OK) {
            s_rx_needs_recovery = true;
            ESP_LOGE(TAG, "I2S read failed: %s", esp_err_to_name(err));
            result = err;
            goto done;
        }

        const size_t raw_samples_read = bytes_read / sizeof(int32_t);
        const size_t frames_read = raw_samples_read / 2;
        uint32_t left_peak = 0;
        uint32_t right_peak = 0;
        for (size_t i = 0; i < frames_read; i++) {
            const uint32_t left_mag = sample_magnitude(s_raw_samples[i * 2]);
            const uint32_t right_mag = sample_magnitude(s_raw_samples[i * 2 + 1]);
            if (left_mag > left_peak) {
                left_peak = left_mag;
            }
            if (right_mag > right_peak) {
                right_peak = right_mag;
            }
        }
        runtime_metrics_record(RUNTIME_METRIC_MIC_LEFT_PEAK, left_peak);
        runtime_metrics_record(RUNTIME_METRIC_MIC_RIGHT_PEAK, right_peak);

        int slot = s_selected_slot;
        if (slot < 0) {
            const uint32_t stronger_peak = left_peak > right_peak ? left_peak : right_peak;
            if (stronger_peak >= VOICE_INPUT_SLOT_PROBE_MIN_RAW_PEAK &&
                s_slot_probe_reads_remaining > 0) {
                s_left_probe_peak_sum += left_peak;
                s_right_probe_peak_sum += right_peak;
                s_slot_probe_reads_remaining--;
            }
            slot = right_peak > left_peak ? 1 : 0;
            if (s_slot_probe_reads_remaining == 0) {
                if (slot_peak_dominates(s_left_probe_peak_sum, s_right_probe_peak_sum)) {
                    s_selected_slot = 0;
                } else if (slot_peak_dominates(s_right_probe_peak_sum,
                                               s_left_probe_peak_sum)) {
                    s_selected_slot = 1;
                } else {
                    reset_slot_probe();
                }
                if (s_selected_slot >= 0) {
                    slot = s_selected_slot;
                    ESP_LOGI(TAG, "I2S microphone slot selected: %s",
                             slot == 0 ? "left" : "right");
                }
            }
        } else {
            const uint32_t selected_peak = slot == 0 ? left_peak : right_peak;
            const uint32_t alternate_peak = slot == 0 ? right_peak : left_peak;
            if (slot_peak_dominates(alternate_peak, selected_peak)) {
                s_selected_slot_mismatch_reads++;
                if (s_selected_slot_mismatch_reads >= VOICE_INPUT_SLOT_SWITCH_READS) {
                    s_selected_slot = slot == 0 ? 1 : 0;
                    slot = s_selected_slot;
                    s_selected_slot_mismatch_reads = 0;
                    ESP_LOGW(TAG, "I2S microphone slot switched after sustained signal: %s",
                             slot == 0 ? "left" : "right");
                }
            } else {
                s_selected_slot_mismatch_reads = 0;
            }
        }

        for (size_t i = 0; i < frames_read && out_count < sample_count; i++) {
            samples[out_count++] = inmp441_sample_to_pcm16(s_raw_samples[i * 2 + slot]);
        }
        if (s_debug_reads_remaining > 0) {
            ESP_LOGI(TAG, "I2S raw read: frames=%u left_peak=%u right_peak=%u slot=%s",
                     (unsigned)frames_read,
                     (unsigned)left_peak,
                     (unsigned)right_peak,
                     slot == 0 ? "left" : "right");
            s_debug_reads_remaining--;
        }
        if (frames_read == 0) {
            break;
        }
    }
    if (samples_read) {
        *samples_read = out_count;
    }
#else
    (void)timeout_ms;
    portENTER_CRITICAL(&s_state_lock);
    const bool cancelled = cancel_generation != s_cancel_generation;
    portEXIT_CRITICAL(&s_state_lock);
    if (cancelled) {
        result = ESP_ERR_INVALID_STATE;
        goto done;
    }
    memset(samples, 0, sample_count * sizeof(int16_t));
    if (samples_read) {
        *samples_read = sample_count;
    }
#endif
done:
    xSemaphoreGive(s_io_mutex);
    return result;
}

esp_err_t voice_input_get_info(voice_input_info_t *info)
{
    ESP_RETURN_ON_FALSE(info, ESP_ERR_INVALID_ARG, TAG, "missing info");
    info->sample_rate = CONFIG_VOICE_INPUT_SAMPLE_RATE;
    info->bits_per_sample = sizeof(int16_t) * 8;
    info->channels = 1;
#if CONFIG_VOICE_INPUT_BACKEND_I2S
    info->hardware_present = true;
#else
    info->hardware_present = false;
#endif
    return ESP_OK;
}
