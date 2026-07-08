#include "voice_input.h"

#include <string.h>

#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "sdkconfig.h"

static const char *TAG = "voice_input";

static bool s_initialized;
static bool s_started;
static i2s_chan_handle_t s_i2s_rx;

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
        .slot_cfg = I2S_STD_PHILIP_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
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
    ESP_LOGI(TAG, "I2S microphone ready: port=%d bclk=%d ws=%d din=%d rate=%d",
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
    size_t bytes_read = 0;
    ESP_RETURN_ON_ERROR(i2s_channel_read(s_i2s_rx,
                                         samples,
                                         sample_count * sizeof(int16_t),
                                         &bytes_read,
                                         pdMS_TO_TICKS(timeout_ms)),
                        TAG, "I2S read failed");
    if (samples_read) {
        *samples_read = bytes_read / sizeof(int16_t);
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
