#pragma once

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SPEECH_SAMPLE_HELLO_WORLD = 0,
    SPEECH_SAMPLE_OBSTACLE_ALERT,
} speech_sample_t;

typedef void (*speech_player_event_handler_t)(const char *event, const char *detail_json, void *user_ctx);

esp_err_t speech_player_init(void);
esp_err_t speech_player_play_sample(speech_sample_t sample);
esp_err_t speech_player_play_sample_async(speech_sample_t sample);
esp_err_t speech_player_play_sample_priority_async(speech_sample_t sample);
esp_err_t speech_player_play_hello_world(void);
esp_err_t speech_player_play_wav_data(const uint8_t *wav_data, size_t wav_size);
bool speech_player_is_busy(void);
void speech_player_register_event_handler(speech_player_event_handler_t handler, void *user_ctx);
void speech_player_emit_event(const char *event, const char *detail_json);

#ifdef __cplusplus
}
#endif
