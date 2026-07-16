#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*cloud_llm_response_cb_t)(esp_err_t err, const char *answer, void *user_ctx);

typedef enum {
    CLOUD_LLM_PRIORITY_UNSPECIFIED = 0,
    CLOUD_LLM_PRIORITY_BACKGROUND,
    CLOUD_LLM_PRIORITY_NORMAL,
    CLOUD_LLM_PRIORITY_USER,
} cloud_llm_priority_t;

typedef struct {
    const char *prompt;
    /* Cancellation/deadline may suppress callback. Keep user_ctx alive until
     * callback completion or cloud_llm_cancel_all_requests_sync() succeeds. */
    cloud_llm_response_cb_t callback;
    void *user_ctx;
    cloud_llm_priority_t priority;
} cloud_llm_request_t;

esp_err_t cloud_llm_init(void);
esp_err_t cloud_llm_notify_network_stack_ready(void);
esp_err_t cloud_llm_submit_text_async(const cloud_llm_request_t *request);
/* True only while the current LLM worker callback may commit user-visible output. */
bool cloud_llm_output_context_is_current(void);
void cloud_llm_cancel_non_user_requests(void);
/* Non-blocking cancellation for event callbacks and critical paths. */
void cloud_llm_cancel_all_requests(void);
/* Bounded callback/worker barrier. Do not call from an LLM callback or while
 * holding an audio mutex. */
esp_err_t cloud_llm_cancel_all_requests_sync(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
