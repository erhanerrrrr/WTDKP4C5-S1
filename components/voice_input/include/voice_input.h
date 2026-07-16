#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t sample_rate;
    uint16_t bits_per_sample;
    uint8_t channels;
    bool hardware_present;
} voice_input_info_t;

esp_err_t voice_input_init(void);
esp_err_t voice_input_start(void);
esp_err_t voice_input_stop(void);
void voice_input_cancel_read(void);
esp_err_t voice_input_read(int16_t *samples, size_t sample_count, size_t *samples_read, uint32_t timeout_ms);
esp_err_t voice_input_get_info(voice_input_info_t *info);

#ifdef __cplusplus
}
#endif
