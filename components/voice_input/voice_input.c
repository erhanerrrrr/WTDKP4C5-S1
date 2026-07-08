#include "voice_input.h"

#include <stdlib.h>
#include <string.h>

#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"

static const char *TAG = "voice_input";

static bool s_initialized;
static bool s_started;
static i2s_chan_handle_t s_i2s_rx;

#if CONFIG_VOICE_INPUT_BACKEND_I2S
static int s_debug_reads_remaining;

static uint32_t sample_magnitude(int32_t sample)
{
    if (sample == INT32_MIN) {
        return (uint32_t)INT32_MAX + 1U;
    }
    return (uint32_t)(sample < 0 ? -sample : sample);
}

static int16_t inmp441_sample_to_pcm16(int32_t sample)
{
    sample >>= 14;
    if (sample > INT16_MAX) {
        return INT16_MAX;
    }
    if (sample < INT16_MIN) {
        return INT16_MIN;
    }
    return (int16_t)sample;
}
#endif

esp_err_t voice_input_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

#if CONFIG_VOICE_INPUT_BACKEND_I2S
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(CONFIG_VOICE_INPUT_I2S_PORT, I2S_ROLE_MASTER);
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, NULL, &s_i2s_rx), TAG, "create I2S RX failed");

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
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_i2s_rx, &std_cfg), TAG, "init I2S RX failed");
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

esp_err_t voice_input_start(void)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "voice input is not initialized");
    if (s_started) {
        return ESP_OK;
    }

#if CONFIG_VOICE_INPUT_BACKEND_I2S
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_i2s_rx), TAG, "enable I2S RX failed");
    s_debug_reads_remaining = 3;
#endif
    s_started = true;
    return ESP_OK;
}

esp_err_t voice_input_stop(void)
{
    if (!s_started) {
        return ESP_OK;
    }

#if CONFIG_VOICE_INPUT_BACKEND_I2S
    ESP_RETURN_ON_ERROR(i2s_channel_disable(s_i2s_rx), TAG, "disable I2S RX failed");
#endif
    s_started = false;
    return ESP_OK;
}

esp_err_t voice_input_read(int16_t *samples, size_t sample_count, size_t *samples_read, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(samples && sample_count > 0, ESP_ERR_INVALID_ARG, TAG, "invalid read buffer");
    ESP_RETURN_ON_FALSE(s_initialized && s_started, ESP_ERR_INVALID_STATE, TAG, "voice input is not started");

#if CONFIG_VOICE_INPUT_BACKEND_I2S
    const size_t raw_count = sample_count * 2;
    int32_t *raw_samples = (int32_t *)malloc(raw_count * sizeof(int32_t));
    ESP_RETURN_ON_FALSE(raw_samples, ESP_ERR_NO_MEM, TAG, "allocate I2S conversion buffer failed");

    size_t bytes_read = 0;
    esp_err_t err = i2s_channel_read(s_i2s_rx,
                                     raw_samples,
                                     raw_count * sizeof(int32_t),
                                     &bytes_read,
                                     pdMS_TO_TICKS(timeout_ms));
    if (err != ESP_OK) {
        free(raw_samples);
        ESP_LOGE(TAG, "I2S read failed: %s", esp_err_to_name(err));
        return err;
    }
    const size_t raw_samples_read = bytes_read / sizeof(int32_t);
    const size_t frames_read = raw_samples_read / 2;
    size_t out_count = frames_read < sample_count ? frames_read : sample_count;
    uint32_t left_peak = 0;
    uint32_t right_peak = 0;
    for (size_t i = 0; i < out_count; i++) {
        int32_t left = raw_samples[i * 2];
        int32_t right = raw_samples[i * 2 + 1];
        uint32_t left_mag = sample_magnitude(left);
        uint32_t right_mag = sample_magnitude(right);
        if (left_mag > left_peak) {
            left_peak = left_mag;
        }
        if (right_mag > right_peak) {
            right_peak = right_mag;
        }
        int32_t selected = left_mag >= right_mag ? left : right;
        samples[i] = inmp441_sample_to_pcm16(selected);
    }
    if (s_debug_reads_remaining > 0) {
        ESP_LOGI(TAG, "I2S raw read: frames=%u left_peak=%u right_peak=%u first_left=%ld first_right=%ld",
                 (unsigned)out_count,
                 (unsigned)left_peak,
                 (unsigned)right_peak,
                 (long)(raw_samples_read > 0 ? raw_samples[0] : 0),
                 (long)(raw_samples_read > 1 ? raw_samples[1] : 0));
        s_debug_reads_remaining--;
    }
    free(raw_samples);
    if (samples_read) {
        *samples_read = out_count;
    }
#else
    (void)timeout_ms;
    memset(samples, 0, sample_count * sizeof(int16_t));
    if (samples_read) {
        *samples_read = sample_count;
    }
#endif
    return ESP_OK;
}

esp_err_t voice_input_get_info(voice_input_info_t *info)
{
    ESP_RETURN_ON_FALSE(info, ESP_ERR_INVALID_ARG, TAG, "missing info");
    info->sample_rate = CONFIG_VOICE_INPUT_SAMPLE_RATE;
    info->bits_per_sample = CONFIG_VOICE_INPUT_BITS_PER_SAMPLE;
    info->channels = 1;
#if CONFIG_VOICE_INPUT_BACKEND_I2S
    info->hardware_present = true;
#else
    info->hardware_present = false;
#endif
    return ESP_OK;
}
