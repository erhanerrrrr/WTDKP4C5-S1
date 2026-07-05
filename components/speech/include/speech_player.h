#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SPEECH_SAMPLE_HELLO_WORLD = 0,
} speech_sample_t;

esp_err_t speech_player_init(void);
esp_err_t speech_player_play_sample(speech_sample_t sample);
esp_err_t speech_player_play_hello_world(void);
void speech_player_emit_event(const char *event, const char *detail_json);

#ifdef __cplusplus
}
#endif
