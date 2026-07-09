#include "cloud_vision.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "driver/jpeg_encode.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "navigation_bridge.h"
#include "runtime_gate.h"
#include "sdkconfig.h"
#include "speech_player.h"
#include "voice_assistant.h"

static const char *TAG = "cloud_vision";
static const EventBits_t CLOUD_VISION_GOT_IP_BIT = BIT0;
#define CLOUD_VISION_SNAPSHOT_WAIT_MS 3000
#define CLOUD_VISION_SNAPSHOT_WAIT_STEP_MS 100

typedef struct {
    char *data;
    int len;
    int capacity;
} http_buffer_t;

typedef struct {
    char question[384];
    cloud_vision_answer_cb_t callback;
    void *user_ctx;
    bool emit_tts;
} vision_task_arg_t;

static bool s_initialized;
static bool s_ip_handler_registered;
static EventGroupHandle_t s_event_group;
static SemaphoreHandle_t s_frame_mutex;
static uint16_t *s_snapshot;
static uint32_t s_snapshot_width;
static uint32_t s_snapshot_height;
static bool s_have_snapshot;
static int64_t s_last_snapshot_us;
static int64_t s_last_snapshot_error_log_us;
static volatile bool s_vision_request_active;
static bool s_proactive_scan_started;

static void json_escape(const char *input, char *output, size_t output_size)
{
    if (output == NULL || output_size == 0) {
        return;
    }
    if (input == NULL) {
        output[0] = '\0';
        return;
    }

    size_t out = 0;
    for (size_t i = 0; input[i] != '\0' && out + 1 < output_size; i++) {
        const unsigned char c = (unsigned char)input[i];
        if ((c == '"' || c == '\\') && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = (char)c;
        } else if (c == '\n' && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = 'n';
        } else if (c == '\r' && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = 'r';
        } else if (c == '\t' && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = 't';
        } else if (c >= 0x20) {
            output[out++] = (char)c;
        }
    }
    output[out] = '\0';
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    http_buffer_t *buffer = (http_buffer_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && buffer != NULL && evt->data != NULL && evt->data_len > 0) {
        int copy_len = evt->data_len;
        if (buffer->len + copy_len >= buffer->capacity) {
            copy_len = buffer->capacity - buffer->len - 1;
        }
        if (copy_len > 0) {
            memcpy(buffer->data + buffer->len, evt->data, copy_len);
            buffer->len += copy_len;
            buffer->data[buffer->len] = '\0';
        }
    }
    return ESP_OK;
}

static const char *find_string_field_recursive(const cJSON *node, const char *key)
{
    if (node == NULL || key == NULL) {
        return NULL;
    }
    const cJSON *field = cJSON_GetObjectItemCaseSensitive(node, key);
    if (cJSON_IsString(field) && field->valuestring != NULL) {
        return field->valuestring;
    }
    const cJSON *child = NULL;
    cJSON_ArrayForEach(child, node) {
        const char *found = find_string_field_recursive(child, key);
        if (found != NULL) {
            return found;
        }
    }
    return NULL;
}

static char *extract_answer_text(char *raw_response)
{
    cJSON *root = cJSON_Parse(raw_response);
    if (root == NULL) {
        return strdup(raw_response);
    }

    const char *answer = find_string_field_recursive(root, "output_text");
    if (answer == NULL) {
        answer = find_string_field_recursive(root, "content");
    }
    if (answer == NULL) {
        answer = find_string_field_recursive(root, "text");
    }

    char *copy = answer ? strdup(answer) : strdup(raw_response);
    cJSON_Delete(root);
    return copy;
}

static esp_err_t base64_encode_alloc(const uint8_t *input, size_t input_len, char **out)
{
    ESP_RETURN_ON_FALSE(input && input_len > 0 && out, ESP_ERR_INVALID_ARG, TAG, "invalid base64 args");
    *out = NULL;

    size_t needed = 0;
    int ret = mbedtls_base64_encode(NULL, 0, &needed, input, input_len);
    if (ret != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL || needed == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    char *buffer = (char *)heap_caps_malloc(needed + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buffer == NULL) {
        buffer = (char *)malloc(needed + 1);
    }
    ESP_RETURN_ON_FALSE(buffer != NULL, ESP_ERR_NO_MEM, TAG, "base64 allocation failed");

    ret = mbedtls_base64_encode((unsigned char *)buffer, needed, &needed, input, input_len);
    if (ret != 0) {
        free(buffer);
        return ESP_ERR_INVALID_ARG;
    }
    buffer[needed] = '\0';
    *out = buffer;
    return ESP_OK;
}

static void emit_tts_answer(const char *answer)
{
    if (answer == NULL || answer[0] == '\0') {
        return;
    }

    char escaped[768];
    json_escape(answer, escaped, sizeof(escaped));
    int len = snprintf(NULL, 0,
                       "{\"text\":\"%s\",\"source\":\"cloud_vision\",\"route\":\"cloud_tts\",\"priority\":\"normal\"}",
                       escaped);
    char *detail = (char *)malloc(len + 1);
    if (detail == NULL) {
        return;
    }
    snprintf(detail, len + 1,
             "{\"text\":\"%s\",\"source\":\"cloud_vision\",\"route\":\"cloud_tts\",\"priority\":\"normal\"}",
             escaped);
    speech_player_emit_event("tts_request", detail);
    free(detail);
}

static esp_err_t copy_snapshot(uint16_t **pixels_out, uint32_t *width_out, uint32_t *height_out)
{
    ESP_RETURN_ON_FALSE(pixels_out && width_out && height_out, ESP_ERR_INVALID_ARG, TAG, "invalid snapshot output");
    *pixels_out = NULL;
    *width_out = 0;
    *height_out = 0;

    ESP_RETURN_ON_FALSE(s_frame_mutex != NULL, ESP_ERR_INVALID_STATE, TAG, "frame mutex is not ready");
    if (xSemaphoreTake(s_frame_mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (!s_have_snapshot || s_snapshot == NULL || s_snapshot_width == 0 || s_snapshot_height == 0) {
        xSemaphoreGive(s_frame_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    const size_t bytes = (size_t)s_snapshot_width * s_snapshot_height * sizeof(uint16_t);
    uint16_t *copy = (uint16_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy == NULL) {
        copy = (uint16_t *)malloc(bytes);
    }
    if (copy == NULL) {
        xSemaphoreGive(s_frame_mutex);
        return ESP_ERR_NO_MEM;
    }
    memcpy(copy, s_snapshot, bytes);
    *pixels_out = copy;
    *width_out = s_snapshot_width;
    *height_out = s_snapshot_height;
    xSemaphoreGive(s_frame_mutex);
    return ESP_OK;
}

static esp_err_t copy_snapshot_wait(uint16_t **pixels_out, uint32_t *width_out, uint32_t *height_out)
{
    const int64_t deadline_us =
        esp_timer_get_time() + (int64_t)CLOUD_VISION_SNAPSHOT_WAIT_MS * 1000;
    esp_err_t last_err = ESP_ERR_INVALID_STATE;
    do {
        last_err = copy_snapshot(pixels_out, width_out, height_out);
        if (last_err == ESP_OK || last_err == ESP_ERR_NO_MEM || last_err == ESP_ERR_TIMEOUT) {
            return last_err;
        }
        vTaskDelay(pdMS_TO_TICKS(CLOUD_VISION_SNAPSHOT_WAIT_STEP_MS));
    } while (esp_timer_get_time() < deadline_us);
    return last_err;
}

static esp_err_t encode_rgb565_to_jpeg(const uint16_t *pixels, uint32_t width, uint32_t height,
                                       uint8_t **jpeg_out, size_t *jpeg_len_out)
{
    ESP_RETURN_ON_FALSE(pixels && width > 0 && height > 0 && jpeg_out && jpeg_len_out,
                        ESP_ERR_INVALID_ARG, TAG, "invalid jpeg args");
    *jpeg_out = NULL;
    *jpeg_len_out = 0;

    jpeg_encoder_handle_t jpeg = NULL;
    jpeg_encode_engine_cfg_t engine_cfg = {
        .intr_priority = 0,
        .timeout_ms = 2000,
    };
    ESP_RETURN_ON_ERROR(jpeg_new_encoder_engine(&engine_cfg, &jpeg), TAG, "new jpeg encoder failed");

    const size_t input_size = (size_t)width * height * sizeof(uint16_t);
    jpeg_encode_memory_alloc_cfg_t out_cfg = {
        .buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER,
    };
    size_t output_capacity = 0;
    uint8_t *output = (uint8_t *)jpeg_alloc_encoder_mem(input_size, &out_cfg, &output_capacity);
    if (output == NULL) {
        jpeg_del_encoder_engine(jpeg);
        return ESP_ERR_NO_MEM;
    }

    jpeg_encode_cfg_t cfg = {
        .height = height,
        .width = width,
        .src_type = JPEG_ENCODE_IN_FORMAT_RGB565,
        .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
        .image_quality = CONFIG_CLOUD_VISION_JPEG_QUALITY,
    };

    uint32_t out_size = 0;
    esp_err_t err = jpeg_encoder_process(jpeg, &cfg, (const uint8_t *)pixels, input_size,
                                         output, output_capacity, &out_size);
    jpeg_del_encoder_engine(jpeg);
    if (err != ESP_OK) {
        free(output);
        return err;
    }

    *jpeg_out = output;
    *jpeg_len_out = out_size;
    return ESP_OK;
}

static esp_err_t perform_vision_request(const char *question, char **answer_out)
{
    ESP_RETURN_ON_FALSE(question && question[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty question");
    ESP_RETURN_ON_FALSE(answer_out, ESP_ERR_INVALID_ARG, TAG, "missing answer output");
    *answer_out = NULL;

    if (CONFIG_CLOUD_VISION_API_KEY[0] == '\0') {
        ESP_LOGW(TAG, "CLOUD_VISION_API_KEY is empty; configure it locally with idf.py menuconfig");
        return ESP_ERR_INVALID_STATE;
    }

    runtime_gate_wait_cloud_allowed();

    uint16_t *snapshot = NULL;
    uint32_t width = 0;
    uint32_t height = 0;
    ESP_RETURN_ON_ERROR(copy_snapshot_wait(&snapshot, &width, &height), TAG, "no camera snapshot is ready");

    uint8_t *jpeg = NULL;
    size_t jpeg_len = 0;
    esp_err_t err = encode_rgb565_to_jpeg(snapshot, width, height, &jpeg, &jpeg_len);
    free(snapshot);
    ESP_RETURN_ON_ERROR(err, TAG, "encode snapshot to JPEG failed");

    char *image_b64 = NULL;
    err = base64_encode_alloc(jpeg, jpeg_len, &image_b64);
    free(jpeg);
    ESP_RETURN_ON_ERROR(err, TAG, "base64 encode jpeg failed");

    char nav_context[512];
    char combined_question[1152];
    navigation_bridge_build_prompt_context(nav_context, sizeof(nav_context));
    snprintf(combined_question, sizeof(combined_question),
             "%s User question: %s", nav_context, question);

    char escaped_question[1536];
    char escaped_prompt[1024];
    json_escape(combined_question, escaped_question, sizeof(escaped_question));
    json_escape(CONFIG_CLOUD_VISION_SYSTEM_PROMPT, escaped_prompt, sizeof(escaped_prompt));

    const int body_len = snprintf(NULL, 0,
                                  "{\"model\":\"%s\",\"messages\":["
                                  "{\"role\":\"system\",\"content\":\"%s\"},"
                                  "{\"role\":\"user\",\"content\":["
                                  "{\"type\":\"text\",\"text\":\"%s\"},"
                                  "{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:image/jpeg;base64,%s\"}}"
                                  "]}],\"stream\":false,\"max_completion_tokens\":512}",
                                  CONFIG_CLOUD_VISION_MODEL, escaped_prompt, escaped_question, image_b64);
    char *body = (char *)heap_caps_malloc(body_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (body == NULL) {
        body = (char *)malloc(body_len + 1);
    }
    if (body == NULL) {
        free(image_b64);
        return ESP_ERR_NO_MEM;
    }
    snprintf(body, body_len + 1,
             "{\"model\":\"%s\",\"messages\":["
             "{\"role\":\"system\",\"content\":\"%s\"},"
             "{\"role\":\"user\",\"content\":["
             "{\"type\":\"text\",\"text\":\"%s\"},"
             "{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:image/jpeg;base64,%s\"}}"
             "]}],\"stream\":false,\"max_completion_tokens\":512}",
             CONFIG_CLOUD_VISION_MODEL, escaped_prompt, escaped_question, image_b64);
    free(image_b64);

    http_buffer_t response = {
        .data = (char *)calloc(1, CONFIG_CLOUD_VISION_MAX_RESPONSE_BYTES),
        .len = 0,
        .capacity = CONFIG_CLOUD_VISION_MAX_RESPONSE_BYTES,
    };
    if (response.data == NULL) {
        free(body);
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_config_t config = {
        .url = CONFIG_CLOUD_VISION_API_BASE_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = CONFIG_CLOUD_VISION_HTTP_TIMEOUT_MS,
        .event_handler = http_event_handler,
        .user_data = &response,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        free(body);
        free(response.data);
        return ESP_FAIL;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    esp_http_client_set_header(client, "api-key", CONFIG_CLOUD_VISION_API_KEY);
    esp_http_client_set_post_field(client, body, body_len);

    ESP_LOGI(TAG, "calling vision endpoint: %s model=%s snapshot=%" PRIu32 "x%" PRIu32 " jpeg=%u bytes",
             CONFIG_CLOUD_VISION_API_BASE_URL, CONFIG_CLOUD_VISION_MODEL, width, height, (unsigned)jpeg_len);
    err = runtime_gate_enter_cloud_http("cloud_vision");
    if (err == ESP_OK) {
        err = esp_http_client_perform(client);
        runtime_gate_leave_cloud_http("cloud_vision");
    }
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    free(body);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "vision HTTP request failed: %s", esp_err_to_name(err));
        free(response.data);
        return err;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGE(TAG, "vision HTTP status=%d body=%s", status, response.data ? response.data : "");
        free(response.data);
        return ESP_FAIL;
    }

    *answer_out = extract_answer_text(response.data);
    free(response.data);
    return *answer_out ? ESP_OK : ESP_ERR_NO_MEM;
}

static void vision_task(void *arg)
{
    vision_task_arg_t *task_arg = (vision_task_arg_t *)arg;
    xEventGroupWaitBits(s_event_group, CLOUD_VISION_GOT_IP_BIT, pdFALSE, pdTRUE, portMAX_DELAY);

    char *answer = NULL;
    esp_err_t err = perform_vision_request(task_arg->question, &answer);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "vision answer: %s", answer ? answer : "");
        voice_assistant_emit_answer(answer ? answer : "");
        if (task_arg->callback) {
            task_arg->callback(ESP_OK, answer ? answer : "", task_arg->user_ctx);
        }
        if (task_arg->emit_tts) {
            emit_tts_answer(answer);
        }
    } else {
        ESP_LOGW(TAG, "vision request failed: %s", esp_err_to_name(err));
        if (task_arg->callback) {
            task_arg->callback(err, NULL, task_arg->user_ctx);
        }
    }

    free(answer);
    free(task_arg);
    s_vision_request_active = false;
    vTaskDelete(NULL);
}

#if CONFIG_CLOUD_VISION_ENABLE_PROACTIVE_SCAN
static bool cloud_vision_has_snapshot(void)
{
    if (s_frame_mutex == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_frame_mutex, pdMS_TO_TICKS(20)) != pdTRUE) {
        return false;
    }
    bool ready = s_have_snapshot && s_snapshot != NULL && s_snapshot_width > 0 && s_snapshot_height > 0;
    xSemaphoreGive(s_frame_mutex);
    return ready;
}

static void proactive_scan_task(void *arg)
{
    (void)arg;
    bool warned_missing_key = false;

    xEventGroupWaitBits(s_event_group, CLOUD_VISION_GOT_IP_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    runtime_gate_wait_yolo_warmup_done();
    ESP_LOGI(TAG, "proactive street scan started: interval_ms=%d",
             CONFIG_CLOUD_VISION_PROACTIVE_SCAN_INTERVAL_MS);

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(CONFIG_CLOUD_VISION_PROACTIVE_SCAN_INTERVAL_MS));

        if (CONFIG_CLOUD_VISION_API_KEY[0] == '\0') {
            if (!warned_missing_key) {
                ESP_LOGW(TAG, "proactive street scan disabled until CLOUD_VISION_API_KEY is configured");
                warned_missing_key = true;
            }
            continue;
        }
        if (s_vision_request_active || speech_player_is_busy()) {
            ESP_LOGI(TAG, "proactive street scan skipped because audio or vision is busy");
            continue;
        }
        if (!cloud_vision_has_snapshot()) {
            ESP_LOGI(TAG, "proactive street scan skipped because no camera snapshot is ready");
            continue;
        }

        esp_err_t ret = cloud_vision_ask_current_frame_async(
            "Proactive street scan: describe the most important environment information in the current camera image. "
            "If there is travel risk, clearly say what to do, such as slow down, keep left, or stop and confirm. "
            "If there is no obvious risk, still give the user a sense of the scene. "
            "Keep the answer short, in Chinese, and do not use a bullet list.");
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "queue proactive street scan failed: %s", esp_err_to_name(ret));
        }
    }
}

static void start_proactive_scan_task(void)
{
    if (s_proactive_scan_started) {
        return;
    }
    if (xTaskCreate(proactive_scan_task, "vision_scan", 4096, NULL, 2, NULL) == pdPASS) {
        s_proactive_scan_started = true;
    } else {
        ESP_LOGW(TAG, "failed to create proactive street scan task");
    }
}
#endif

static char *extract_question_from_detail(const char *detail_json)
{
    if (detail_json == NULL) {
        return NULL;
    }
    cJSON *root = cJSON_Parse(detail_json);
    if (root == NULL) {
        return NULL;
    }
    const cJSON *question = cJSON_GetObjectItemCaseSensitive(root, "question");
    if (!cJSON_IsString(question) || question->valuestring == NULL || question->valuestring[0] == '\0') {
        question = cJSON_GetObjectItemCaseSensitive(root, "text");
    }
    char *copy = (cJSON_IsString(question) && question->valuestring) ? strdup(question->valuestring) : NULL;
    cJSON_Delete(root);
    return copy;
}

static void voice_event_handler(const char *event, const char *detail_json, void *user_ctx)
{
    (void)user_ctx;
    if (event == NULL || strcmp(event, "capture_photo_request") != 0) {
        return;
    }
    char *question = extract_question_from_detail(detail_json);
    esp_err_t ret = cloud_vision_ask_current_frame_async(question ? question : "Please briefly describe the current camera image in Chinese, focusing on obstacles, people, vehicles, signs, and safe walking direction.");
    if (ret != ESP_OK && ret != ESP_ERR_NOT_SUPPORTED && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "queue vision question failed: %s", esp_err_to_name(ret));
    }
    free(question);
}

static void ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_data;
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_event_group, CLOUD_VISION_GOT_IP_BIT);
        ESP_LOGI(TAG, "network is ready for cloud vision requests");
    }
}

esp_err_t cloud_vision_notify_network_stack_ready(void)
{
#if CONFIG_CLOUD_VISION_ENABLE
    if (s_ip_handler_registered) {
        return ESP_OK;
    }
    if (s_event_group == NULL) {
        s_event_group = xEventGroupCreate();
        ESP_RETURN_ON_FALSE(s_event_group != NULL, ESP_ERR_NO_MEM, TAG, "event group allocation failed");
    }
    esp_err_t ret = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        ip_event_handler, NULL, NULL);
    if (ret == ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "default event loop is not ready; IP handler registration deferred");
        return ret;
    }
    ESP_RETURN_ON_ERROR(ret, TAG, "register IP event handler failed");
    s_ip_handler_registered = true;
    ESP_LOGI(TAG, "cloud vision IP event handler registered");
#endif
    return ESP_OK;
}

esp_err_t cloud_vision_update_frame_rgb565(const uint16_t *pixels, uint32_t width, uint32_t height, size_t len)
{
#if CONFIG_CLOUD_VISION_ENABLE
    ESP_RETURN_ON_FALSE(pixels && width > 0 && height > 0, ESP_ERR_INVALID_ARG, TAG, "invalid frame");
    ESP_RETURN_ON_FALSE(len >= (size_t)width * height * sizeof(uint16_t), ESP_ERR_INVALID_SIZE, TAG, "frame too small");

    const int64_t now = esp_timer_get_time();
    if (s_last_snapshot_us != 0 &&
        now - s_last_snapshot_us < (int64_t)CONFIG_CLOUD_VISION_SNAPSHOT_MIN_INTERVAL_MS * 1000) {
        return ESP_OK;
    }

    if (s_frame_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t out_w = width;
    uint32_t out_h = height;
    if (out_w > CONFIG_CLOUD_VISION_MAX_WIDTH || out_h > CONFIG_CLOUD_VISION_MAX_HEIGHT) {
        const uint32_t scale_w = (width + CONFIG_CLOUD_VISION_MAX_WIDTH - 1) / CONFIG_CLOUD_VISION_MAX_WIDTH;
        const uint32_t scale_h = (height + CONFIG_CLOUD_VISION_MAX_HEIGHT - 1) / CONFIG_CLOUD_VISION_MAX_HEIGHT;
        const uint32_t scale = scale_w > scale_h ? scale_w : scale_h;
        out_w = width / scale;
        out_h = height / scale;
    }
    out_w &= ~1U;
    out_h &= ~1U;
    ESP_RETURN_ON_FALSE(out_w > 0 && out_h > 0, ESP_ERR_INVALID_SIZE, TAG, "snapshot dimensions are invalid");

    const size_t out_bytes = (size_t)out_w * out_h * sizeof(uint16_t);
    if (xSemaphoreTake(s_frame_mutex, 0) != pdTRUE) {
        return ESP_OK;
    }
    if (s_snapshot == NULL || s_snapshot_width != out_w || s_snapshot_height != out_h) {
        uint16_t *new_snapshot = (uint16_t *)heap_caps_malloc(out_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (new_snapshot == NULL) {
            new_snapshot = (uint16_t *)malloc(out_bytes);
        }
        if (new_snapshot == NULL) {
            xSemaphoreGive(s_frame_mutex);
            const int64_t log_now = esp_timer_get_time();
            if (log_now - s_last_snapshot_error_log_us > 5000000) {
                ESP_LOGW(TAG, "camera snapshot allocation failed: %" PRIu32 "x%" PRIu32
                              " bytes=%u free_internal=%u free_spiram=%u",
                         out_w,
                         out_h,
                         (unsigned)out_bytes,
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                s_last_snapshot_error_log_us = log_now;
            }
            return ESP_ERR_NO_MEM;
        }
        free(s_snapshot);
        s_snapshot = new_snapshot;
        s_snapshot_width = out_w;
        s_snapshot_height = out_h;
    }

    for (uint32_t y = 0; y < out_h; y++) {
        const uint32_t src_y = (uint32_t)(((uint64_t)y * height) / out_h);
        for (uint32_t x = 0; x < out_w; x++) {
            const uint32_t src_x = (uint32_t)(((uint64_t)x * width) / out_w);
            s_snapshot[(size_t)y * out_w + x] = pixels[(size_t)src_y * width + src_x];
        }
    }
    s_have_snapshot = true;
    s_last_snapshot_us = now;
    xSemaphoreGive(s_frame_mutex);
    return ESP_OK;
#else
    (void)pixels;
    (void)width;
    (void)height;
    (void)len;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t cloud_vision_ask_current_frame_async(const char *question)
{
#if CONFIG_CLOUD_VISION_ENABLE
    return cloud_vision_ask_current_frame_callback_async(question, NULL, NULL);
#else
    (void)question;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t cloud_vision_ask_current_frame_callback_async(const char *question,
                                                        cloud_vision_answer_cb_t callback,
                                                        void *user_ctx)
{
#if CONFIG_CLOUD_VISION_ENABLE
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "cloud vision is not initialized");
    ESP_RETURN_ON_FALSE(question && question[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty question");
    ESP_RETURN_ON_FALSE(!s_vision_request_active, ESP_ERR_INVALID_STATE, TAG, "cloud vision request is busy");

    vision_task_arg_t *task_arg = (vision_task_arg_t *)calloc(1, sizeof(vision_task_arg_t));
    ESP_RETURN_ON_FALSE(task_arg != NULL, ESP_ERR_NO_MEM, TAG, "vision task allocation failed");
    strlcpy(task_arg->question, question, sizeof(task_arg->question));
    task_arg->callback = callback;
    task_arg->user_ctx = user_ctx;
    task_arg->emit_tts = callback == NULL;
    s_vision_request_active = true;
    if (xTaskCreate(vision_task, "cloud_vision", 12288, task_arg, 4, NULL) != pdPASS) {
        s_vision_request_active = false;
        free(task_arg);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
#else
    (void)question;
    (void)callback;
    (void)user_ctx;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t cloud_vision_init(void)
{
#if CONFIG_CLOUD_VISION_ENABLE
    if (s_initialized) {
        return ESP_OK;
    }
    s_event_group = xEventGroupCreate();
    ESP_RETURN_ON_FALSE(s_event_group != NULL, ESP_ERR_NO_MEM, TAG, "event group allocation failed");
    s_frame_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_frame_mutex != NULL, ESP_ERR_NO_MEM, TAG, "frame mutex allocation failed");

    esp_err_t register_ret = cloud_vision_notify_network_stack_ready();
    if (register_ret != ESP_OK && register_ret != ESP_ERR_INVALID_STATE) {
        return register_ret;
    }

    voice_assistant_register_event_handler(voice_event_handler, NULL);
    s_initialized = true;
#if CONFIG_CLOUD_VISION_ENABLE_PROACTIVE_SCAN
    start_proactive_scan_task();
#endif
    ESP_LOGI(TAG, "cloud vision client ready");
#endif
    return ESP_OK;
}
