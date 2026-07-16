#include "voice_assistant.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"
#include "voice_input.h"

static const char *TAG = "voice_assistant";
static bool s_initialized;
static voice_assistant_event_handler_t s_event_handler;
static void *s_event_handler_ctx;
static portMUX_TYPE s_event_lock = portMUX_INITIALIZER_UNLOCKED;

static void json_escape(const char *input, char *output, size_t output_size)
{
    if (!output || output_size == 0) {
        return;
    }
    if (!input) {
        output[0] = '\0';
        return;
    }

    size_t out = 0;
    for (size_t i = 0; input[i] != '\0' && out + 1 < output_size; i++) {
        const char c = input[i];
        if ((c == '"' || c == '\\') && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = c;
        } else if ((unsigned char)c >= 0x20) {
            output[out++] = c;
        }
    }
    output[out] = '\0';
}

#if CONFIG_VOICE_ASSISTANT_ENABLE && CONFIG_VOICE_ASSISTANT_ENABLE_SERIAL_EVENT_OUTPUT
static const char *serial_event_name(const char *event)
{
    static const char *const allowed_events[] = {
        "answer_text",
        "assistant_ready",
        "capture_photo_request",
        "question_text",
        "wake_word_detected",
    };

    for (size_t i = 0; i < sizeof(allowed_events) / sizeof(allowed_events[0]); i++) {
        if (strcmp(event, allowed_events[i]) == 0) {
            return allowed_events[i];
        }
    }
    return "unknown";
}
#endif

static void emit_event(const char *event, const char *detail_json)
{
#if CONFIG_VOICE_ASSISTANT_ENABLE
    if (!event || event[0] == '\0') {
        return;
    }
    if (!detail_json || detail_json[0] == '\0') {
        detail_json = "{}";
    }
#if CONFIG_VOICE_ASSISTANT_ENABLE_SERIAL_EVENT_OUTPUT
    printf("VOICE_QA_EVENT event=%s detail=REDACTED detail_bytes=%u\n",
           serial_event_name(event), (unsigned)strlen(detail_json));
#endif
    voice_assistant_event_handler_t handler;
    void *handler_ctx;
    portENTER_CRITICAL(&s_event_lock);
    handler = s_event_handler;
    handler_ctx = s_event_handler_ctx;
    portEXIT_CRITICAL(&s_event_lock);
    if (handler != NULL) {
        handler(event, detail_json, handler_ctx);
    }
#else
    (void)event;
    (void)detail_json;
#endif
}

void voice_assistant_register_event_handler(voice_assistant_event_handler_t handler, void *user_ctx)
{
    portENTER_CRITICAL(&s_event_lock);
    s_event_handler = handler;
    s_event_handler_ctx = user_ctx;
    portEXIT_CRITICAL(&s_event_lock);
}

esp_err_t voice_assistant_init(void)
{
#if CONFIG_VOICE_ASSISTANT_ENABLE
    if (s_initialized) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(voice_input_init(), TAG, "voice input init failed");
    s_initialized = true;
    ESP_LOGI(TAG, "voice assistant event pipeline ready");
#if CONFIG_VOICE_ASSISTANT_ENABLE_BOOT_READY_EVENT
    voice_assistant_emit_ready();
#endif
#endif
    return ESP_OK;
}

void voice_assistant_emit_ready(void)
{
    char detail[160];
    snprintf(detail, sizeof(detail),
             "{\"wake_word\":\"%s\",\"mic_backend\":\"%s\"}",
             CONFIG_VOICE_ASSISTANT_DEFAULT_WAKE_WORD,
#if CONFIG_VOICE_INPUT_BACKEND_I2S
             "i2s"
#else
             "mock"
#endif
    );
    emit_event("assistant_ready", detail);
}

void voice_assistant_emit_wake_word(const char *source)
{
    char source_escaped[64];
    char detail[128];
    json_escape(source ? source : "unknown", source_escaped, sizeof(source_escaped));
    snprintf(detail, sizeof(detail), "{\"source\":\"%s\"}", source_escaped);
    emit_event("wake_word_detected", detail);
}

void voice_assistant_submit_text_question(const char *question)
{
    char question_escaped[256];
    char detail[320];
    json_escape(question ? question : "", question_escaped, sizeof(question_escaped));
    snprintf(detail, sizeof(detail), "{\"text\":\"%s\"}", question_escaped);
    emit_event("question_text", detail);
    voice_assistant_request_photo_for_question(question);
}

void voice_assistant_request_photo_for_question(const char *question)
{
    char question_escaped[256];
    char detail[384];
    json_escape(question ? question : "", question_escaped, sizeof(question_escaped));
    snprintf(detail, sizeof(detail),
             "{\"question\":\"%s\",\"preferred_format\":\"jpeg\",\"max_width\":640,\"max_height\":480}",
             question_escaped);
    emit_event("capture_photo_request", detail);
}

void voice_assistant_emit_answer(const char *answer)
{
    char answer_escaped[256];
    char detail[320];
    json_escape(answer ? answer : "", answer_escaped, sizeof(answer_escaped));
    snprintf(detail, sizeof(detail), "{\"answer\":\"%s\"}", answer_escaped);
    emit_event("answer_text", detail);
}
