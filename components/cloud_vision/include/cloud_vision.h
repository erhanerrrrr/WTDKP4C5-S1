#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*cloud_vision_answer_cb_t)(esp_err_t err, const char *answer, void *user_ctx);

/* Cancellation/deadline may suppress callbacks. Keep callback user_ctx alive
 * until callback completion or cloud_vision_cancel_all_requests_sync() succeeds. */

esp_err_t cloud_vision_init(void);
/* Reports configuration presence only; it never logs or returns credential data. */
bool cloud_vision_is_configured(void);
/* Prepare the local camera snapshot store before network/cloud workers start. */
esp_err_t cloud_vision_prepare_frame_store(void);
esp_err_t cloud_vision_prepare_frame_router_rgb565(uint32_t width, uint32_t height);
esp_err_t cloud_vision_submit_frame_rgb565(const uint16_t *pixels, uint32_t width,
                                           uint32_t height, size_t len);
esp_err_t cloud_vision_notify_network_stack_ready(void);
esp_err_t cloud_vision_update_frame_rgb565(const uint16_t *pixels, uint32_t width, uint32_t height, size_t len);
esp_err_t cloud_vision_ask_current_frame_async(const char *question);
esp_err_t cloud_vision_ask_current_frame_callback_async(const char *question,
                                                        cloud_vision_answer_cb_t callback,
                                                        void *user_ctx);
void cloud_vision_cancel_proactive_requests(void);
/* True only while the current vision worker may commit user-visible output. */
bool cloud_vision_output_context_is_current(void);
void cloud_vision_cancel_all_requests_async(void);
void cloud_vision_cancel_all_requests(void);
esp_err_t cloud_vision_cancel_all_requests_sync(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
