#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*cloud_audio_text_cb_t)(esp_err_t err, const char *text, void *user_ctx);

typedef enum {
    CLOUD_AUDIO_TTS_PRIORITY_UNSPECIFIED = 0,
    CLOUD_AUDIO_TTS_PRIORITY_BACKGROUND,
    CLOUD_AUDIO_TTS_PRIORITY_NORMAL,
    CLOUD_AUDIO_TTS_PRIORITY_USER,
} cloud_audio_tts_priority_t;

typedef struct {
    const char *text;
    bool voice_chain;
    cloud_audio_tts_priority_t priority;
    bool interrupt;
    uint32_t ttl_ms;
} cloud_audio_tts_request_t;

typedef struct {
    uint32_t duration_ms;
    /* Cancellation/newest-wins may suppress callback. Keep user_ctx alive until
     * callback completion or cloud_audio_cancel_recording_sync() succeeds. */
    cloud_audio_text_cb_t callback;
    void *user_ctx;
} cloud_audio_record_request_t;

esp_err_t cloud_audio_init(void);
esp_err_t cloud_audio_speak_text_async(const cloud_audio_tts_request_t *request);
esp_err_t cloud_audio_record_and_upload_async(const cloud_audio_record_request_t *request);
void cloud_audio_cancel_recording(void);
/* Cancels queued/active recording and waits until no record callback can still
 * use its user_ctx. Do not call from the record callback itself. */
esp_err_t cloud_audio_cancel_recording_sync(uint32_t timeout_ms);
void cloud_audio_cancel_tts(void);
void cloud_audio_cancel_all(void);

#ifdef __cplusplus
}
#endif
