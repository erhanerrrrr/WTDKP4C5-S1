#pragma once

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*cloud_audio_text_cb_t)(esp_err_t err, const char *text, void *user_ctx);

typedef struct {
    const char *text;
} cloud_audio_tts_request_t;

typedef struct {
    uint32_t duration_ms;
    cloud_audio_text_cb_t callback;
    void *user_ctx;
} cloud_audio_record_request_t;

esp_err_t cloud_audio_init(void);
esp_err_t cloud_audio_speak_text_async(const cloud_audio_tts_request_t *request);
esp_err_t cloud_audio_record_and_upload_async(const cloud_audio_record_request_t *request);

#ifdef __cplusplus
}
#endif
