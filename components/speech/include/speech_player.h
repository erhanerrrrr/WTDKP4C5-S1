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

typedef uint32_t speech_player_request_id_t;

typedef enum {
    SPEECH_PLAYER_PRIORITY_BACKGROUND = 0,
    SPEECH_PLAYER_PRIORITY_NORMAL,
    SPEECH_PLAYER_PRIORITY_HIGH,
    SPEECH_PLAYER_PRIORITY_CRITICAL,
} speech_player_priority_t;

typedef enum {
    SPEECH_PLAYER_COMPLETED = 0,
    SPEECH_PLAYER_CANCELLED,
    SPEECH_PLAYER_EXPIRED,
    SPEECH_PLAYER_FAILED,
    SPEECH_PLAYER_DROPPED,
} speech_player_completion_status_t;

typedef void (*speech_player_event_handler_t)(const char *event, const char *detail_json, void *user_ctx);
typedef void (*speech_player_preempt_handler_t)(speech_player_priority_t incoming_priority,
                                                speech_player_request_id_t request_id,
                                                void *user_ctx);
typedef void (*speech_player_completion_handler_t)(speech_player_request_id_t request_id,
                                                   speech_player_completion_status_t status,
                                                   void *user_ctx);

typedef struct {
    speech_sample_t sample;
    speech_player_priority_t priority;
    uint32_t ttl_ms;
    uint32_t dedup_key;
    bool interrupt;
    int64_t origin_timestamp_us;
    speech_player_completion_handler_t completion;
    void *user_ctx;
} speech_player_sample_request_t;

esp_err_t speech_player_init(void);
esp_err_t speech_player_play_sample(speech_sample_t sample);
esp_err_t speech_player_play_sample_async(speech_sample_t sample);
esp_err_t speech_player_play_sample_priority_async(speech_sample_t sample);
esp_err_t speech_player_submit_sample(const speech_player_sample_request_t *request,
                                      speech_player_request_id_t *request_id);
esp_err_t speech_player_cancel_request(speech_player_request_id_t request_id);
esp_err_t speech_player_cancel_external_audio(void);
esp_err_t speech_player_preempt_below(speech_player_priority_t priority);
esp_err_t speech_player_stop(void);
esp_err_t speech_player_play_hello_world(void);
esp_err_t speech_player_play_wav_data(const uint8_t *wav_data, size_t wav_size);
esp_err_t speech_player_play_wav_data_until(const uint8_t *wav_data, size_t wav_size,
                                            int64_t deadline_us);
esp_err_t speech_player_play_wav_data_priority_until(const uint8_t *wav_data,
                                                     size_t wav_size,
                                                     speech_player_priority_t priority,
                                                     int64_t deadline_us);
/* External/cloud audio is generation-cancellable while it waits for I2S. When
 * interrupt is true, lower-priority local audio is preempted only now, after
 * the caller has obtained a playable WAV. */
esp_err_t speech_player_play_external_wav_data_priority_until(
    const uint8_t *wav_data,
    size_t wav_size,
    speech_player_priority_t priority,
    bool interrupt,
    int64_t deadline_us);
bool speech_player_is_busy(void);
/* Reserve the shared I2S path before starting microphone RX. The same task
 * must wait for output idle and release the reservation. */
esp_err_t speech_player_reserve_input_capture(void);
esp_err_t speech_player_wait_output_idle(uint32_t timeout_ms);
esp_err_t speech_player_release_input_capture(void);
void speech_player_register_event_handler(speech_player_event_handler_t handler, void *user_ctx);
void speech_player_register_preempt_handler(speech_player_preempt_handler_t handler, void *user_ctx);
void speech_player_emit_event(const char *event, const char *detail_json);

#ifdef __cplusplus
}
#endif
