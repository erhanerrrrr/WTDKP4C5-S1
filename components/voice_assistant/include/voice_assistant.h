#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*voice_assistant_event_handler_t)(const char *event, const char *detail_json, void *user_ctx);

esp_err_t voice_assistant_init(void);
void voice_assistant_register_event_handler(voice_assistant_event_handler_t handler, void *user_ctx);
void voice_assistant_emit_ready(void);
void voice_assistant_emit_wake_word(const char *source);
void voice_assistant_submit_text_question(const char *question);
void voice_assistant_request_photo_for_question(const char *question);
void voice_assistant_emit_answer(const char *answer);

#ifdef __cplusplus
}
#endif
