#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*cloud_llm_response_cb_t)(esp_err_t err, const char *answer, void *user_ctx);

typedef struct {
    const char *prompt;
    cloud_llm_response_cb_t callback;
    void *user_ctx;
} cloud_llm_request_t;

esp_err_t cloud_llm_init(void);
esp_err_t cloud_llm_notify_network_stack_ready(void);
esp_err_t cloud_llm_submit_text_async(const cloud_llm_request_t *request);

#ifdef __cplusplus
}
#endif
