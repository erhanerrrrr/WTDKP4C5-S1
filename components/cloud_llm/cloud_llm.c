#include "cloud_llm.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "runtime_gate.h"
#include "sdkconfig.h"

static const char *TAG = "cloud_llm";
static const EventBits_t CLOUD_LLM_GOT_IP_BIT = BIT0;
static const TickType_t CLOUD_LLM_STARTUP_DELAY = pdMS_TO_TICKS(30000);
static EventGroupHandle_t s_event_group;
static SemaphoreHandle_t s_request_mutex;
static bool s_initialized;
static bool s_ip_handler_registered;
static bool s_startup_delay_done;
static bool s_boot_test_queued;

typedef struct {
    char *data;
    int len;
    int capacity;
} response_buffer_t;

typedef struct {
    char prompt[1536];
    cloud_llm_response_cb_t callback;
    void *user_ctx;
} queued_request_t;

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
    for (size_t i = 0; input[i] != '\0' && out + 1 < output_size;) {
        const unsigned char c = (unsigned char)input[i];
        if ((c == '"' || c == '\\') && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = (char)c;
            i++;
        } else if (c == '\n' && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = 'n';
            i++;
        } else if (c == '\r' && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = 'r';
            i++;
        } else if (c == '\t' && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = 't';
            i++;
        } else if (c >= 0x20 && c < 0x80) {
            output[out++] = (char)c;
            i++;
        } else if (c >= 0xc2 && c <= 0xf4) {
            const size_t len = c <= 0xdf ? 2 : (c <= 0xef ? 3 : 4);
            bool valid = true;
            for (size_t j = 1; j < len; j++) {
                const unsigned char next = (unsigned char)input[i + j];
                if (next == '\0' || (next & 0xc0) != 0x80) {
                    valid = false;
                    break;
                }
            }
            if (valid && ((c == 0xe0 && (unsigned char)input[i + 1] < 0xa0) ||
                          (c == 0xed && (unsigned char)input[i + 1] >= 0xa0) ||
                          (c == 0xf0 && (unsigned char)input[i + 1] < 0x90) ||
                          (c == 0xf4 && (unsigned char)input[i + 1] > 0x8f))) {
                valid = false;
            }
            if (valid && out + len < output_size) {
                memcpy(output + out, input + i, len);
                out += len;
            }
            i += len;
        } else {
            i++;
        }
    }
    output[out] = '\0';
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    response_buffer_t *buffer = (response_buffer_t *)evt->user_data;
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

static const char *extract_answer_text(char *raw_response)
{
    cJSON *root = cJSON_Parse(raw_response);
    if (root == NULL) {
        return raw_response;
    }

    const char *answer = find_string_field_recursive(root, "output_text");
    if (answer == NULL) {
        answer = find_string_field_recursive(root, "content");
    }
    if (answer != NULL) {
        char *copy = strdup(answer);
        cJSON_Delete(root);
        return copy;
    }

    cJSON_Delete(root);
    return raw_response;
}

static esp_err_t perform_text_request(const char *prompt, char **answer_out)
{
    ESP_RETURN_ON_FALSE(prompt != NULL && prompt[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty prompt");
    ESP_RETURN_ON_FALSE(answer_out != NULL, ESP_ERR_INVALID_ARG, TAG, "answer_out is null");
    *answer_out = NULL;

    if (CONFIG_CLOUD_LLM_API_KEY[0] == '\0') {
        ESP_LOGW(TAG, "CLOUD_LLM_API_KEY is empty; configure it locally with idf.py menuconfig");
        return ESP_ERR_INVALID_STATE;
    }

    runtime_gate_wait_cloud_allowed();

    char escaped_prompt[3072];
    json_escape(prompt, escaped_prompt, sizeof(escaped_prompt));

#if CONFIG_CLOUD_LLM_API_FORMAT_CHAT_COMPLETIONS
    char escaped_system_prompt[4096];
    json_escape(CONFIG_CLOUD_LLM_SYSTEM_PROMPT, escaped_system_prompt, sizeof(escaped_system_prompt));

    char escaped_thinking_type[32];
    json_escape(CONFIG_CLOUD_LLM_CHAT_THINKING_TYPE, escaped_thinking_type, sizeof(escaped_thinking_type));
    const bool include_thinking = escaped_thinking_type[0] != '\0';

    const int request_len = snprintf(NULL, 0,
                                     "{\"model\":\"%s\",\"messages\":["
                                     "{\"role\":\"system\",\"content\":\"%s\"},"
                                     "{\"role\":\"user\",\"content\":\"%s\"}"
                                     "],\"max_tokens\":%d,\"stream\":false%s%s%s}",
                                     CONFIG_CLOUD_LLM_MODEL,
                                     escaped_system_prompt,
                                     escaped_prompt,
                                     CONFIG_CLOUD_LLM_MAX_TOKENS,
                                     include_thinking ? ",\"thinking\":{\"type\":\"" : "",
                                     include_thinking ? escaped_thinking_type : "",
                                     include_thinking ? "\"}" : "");
    char *request_body = (char *)heap_caps_malloc(request_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (request_body == NULL) {
        request_body = (char *)malloc(request_len + 1);
    }
    ESP_RETURN_ON_FALSE(request_body != NULL, ESP_ERR_NO_MEM, TAG, "request body allocation failed");
    snprintf(request_body, request_len + 1,
             "{\"model\":\"%s\",\"messages\":["
             "{\"role\":\"system\",\"content\":\"%s\"},"
             "{\"role\":\"user\",\"content\":\"%s\"}"
             "],\"max_tokens\":%d,\"stream\":false%s%s%s}",
             CONFIG_CLOUD_LLM_MODEL,
             escaped_system_prompt,
             escaped_prompt,
             CONFIG_CLOUD_LLM_MAX_TOKENS,
             include_thinking ? ",\"thinking\":{\"type\":\"" : "",
             include_thinking ? escaped_thinking_type : "",
             include_thinking ? "\"}" : "");
#else
    char escaped_system_prompt[4096];
    json_escape(CONFIG_CLOUD_LLM_SYSTEM_PROMPT, escaped_system_prompt, sizeof(escaped_system_prompt));

    const int request_len = snprintf(NULL, 0,
                                     "{\"model\":\"%s\",\"input\":\"%s\\n\\nUser question: %s\",\"max_output_tokens\":%d}",
                                     CONFIG_CLOUD_LLM_MODEL,
                                     escaped_system_prompt,
                                     escaped_prompt,
                                     CONFIG_CLOUD_LLM_MAX_TOKENS);
    char *request_body = (char *)heap_caps_malloc(request_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (request_body == NULL) {
        request_body = (char *)malloc(request_len + 1);
    }
    ESP_RETURN_ON_FALSE(request_body != NULL, ESP_ERR_NO_MEM, TAG, "request body allocation failed");
    snprintf(request_body, request_len + 1,
             "{\"model\":\"%s\",\"input\":\"%s\\n\\nUser question: %s\",\"max_output_tokens\":%d}",
             CONFIG_CLOUD_LLM_MODEL,
             escaped_system_prompt,
             escaped_prompt,
             CONFIG_CLOUD_LLM_MAX_TOKENS);
#endif

    response_buffer_t response = {
        .data = (char *)heap_caps_calloc(1, CONFIG_CLOUD_LLM_MAX_RESPONSE_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT),
        .len = 0,
        .capacity = CONFIG_CLOUD_LLM_MAX_RESPONSE_BYTES,
    };
    if (response.data == NULL) {
        response.data = (char *)calloc(1, CONFIG_CLOUD_LLM_MAX_RESPONSE_BYTES);
    }
    if (response.data == NULL) {
        free(request_body);
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_config_t config = {
        .url = CONFIG_CLOUD_LLM_API_BASE_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = CONFIG_CLOUD_LLM_HTTP_TIMEOUT_MS,
        .event_handler = http_event_handler,
        .user_data = &response,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        free(request_body);
        free(response.data);
        return ESP_FAIL;
    }

    char auth_header[256];
    snprintf(auth_header, sizeof(auth_header), "Bearer %s", CONFIG_CLOUD_LLM_API_KEY);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Authorization", auth_header);
    esp_http_client_set_post_field(client, request_body, request_len);

    ESP_LOGI(TAG, "calling LLM endpoint: %s model=%s", CONFIG_CLOUD_LLM_API_BASE_URL, CONFIG_CLOUD_LLM_MODEL);
    esp_err_t err = runtime_gate_enter_cloud_http("cloud_llm");
    if (err == ESP_OK) {
        err = esp_http_client_perform(client);
        runtime_gate_leave_cloud_http("cloud_llm");
    }
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    free(request_body);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LLM HTTP request failed: %s", esp_err_to_name(err));
        free(response.data);
        return err;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGE(TAG, "LLM HTTP status=%d body=%s", status, response.data);
        free(response.data);
        return ESP_FAIL;
    }

    const char *extracted = extract_answer_text(response.data);
    if (extracted == response.data) {
        *answer_out = response.data;
    } else {
        *answer_out = (char *)extracted;
        free(response.data);
    }
    return ESP_OK;
}

static void request_task(void *arg)
{
    queued_request_t *request = (queued_request_t *)arg;
    xEventGroupWaitBits(s_event_group, CLOUD_LLM_GOT_IP_BIT, pdFALSE, pdTRUE, portMAX_DELAY);

    char *answer = NULL;
    esp_err_t err = ESP_OK;
    if (s_request_mutex != NULL) {
        xSemaphoreTake(s_request_mutex, portMAX_DELAY);
    }
    if (!s_startup_delay_done) {
        ESP_LOGI(TAG, "delaying first cloud LLM request for camera/model warmup");
        vTaskDelay(CLOUD_LLM_STARTUP_DELAY);
        s_startup_delay_done = true;
    }
    err = perform_text_request(request->prompt, &answer);
    if (s_request_mutex != NULL) {
        xSemaphoreGive(s_request_mutex);
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "LLM answer: %s", answer ? answer : "");
    }
    if (request->callback != NULL) {
        request->callback(err, answer, request->user_ctx);
    }

    free(answer);
    free(request);
    vTaskDelete(NULL);
}

static void ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_data;
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_event_group, CLOUD_LLM_GOT_IP_BIT);
        ESP_LOGI(TAG, "network is ready for cloud LLM requests");
#if CONFIG_CLOUD_LLM_ENABLE_BOOT_TEST
        if (!s_boot_test_queued && s_initialized) {
            const cloud_llm_request_t request = {
                .prompt = CONFIG_CLOUD_LLM_BOOT_TEST_PROMPT,
                .callback = NULL,
                .user_ctx = NULL,
            };
            esp_err_t ret = cloud_llm_submit_text_async(&request);
            if (ret == ESP_OK) {
                s_boot_test_queued = true;
            } else {
                ESP_LOGW(TAG, "failed to queue boot LLM test: %s", esp_err_to_name(ret));
            }
        }
#endif
    }
}

esp_err_t cloud_llm_submit_text_async(const cloud_llm_request_t *request)
{
#if CONFIG_CLOUD_LLM_ENABLE
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "cloud LLM is not initialized");
    ESP_RETURN_ON_FALSE(request != NULL && request->prompt != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid request");
    ESP_RETURN_ON_FALSE(s_event_group != NULL &&
                            (xEventGroupGetBits(s_event_group) & CLOUD_LLM_GOT_IP_BIT),
                        ESP_ERR_INVALID_STATE, TAG, "cloud LLM network is not ready");

    queued_request_t *queued = (queued_request_t *)calloc(1, sizeof(queued_request_t));
    ESP_RETURN_ON_FALSE(queued != NULL, ESP_ERR_NO_MEM, TAG, "queued request allocation failed");
    strlcpy(queued->prompt, request->prompt, sizeof(queued->prompt));
    queued->callback = request->callback;
    queued->user_ctx = request->user_ctx;

    BaseType_t task_ret = xTaskCreate(request_task, "cloud_llm_req", 16384, queued, 4, NULL);
    if (task_ret != pdPASS) {
        free(queued);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
#else
    (void)request;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t cloud_llm_notify_network_stack_ready(void)
{
#if CONFIG_CLOUD_LLM_ENABLE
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
    ESP_LOGI(TAG, "cloud LLM IP event handler registered");
#endif
    return ESP_OK;
}

esp_err_t cloud_llm_init(void)
{
#if CONFIG_CLOUD_LLM_ENABLE
    if (s_initialized) {
        return ESP_OK;
    }
    s_event_group = xEventGroupCreate();
    ESP_RETURN_ON_FALSE(s_event_group != NULL, ESP_ERR_NO_MEM, TAG, "event group allocation failed");
    s_request_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_request_mutex != NULL, ESP_ERR_NO_MEM, TAG, "request mutex allocation failed");

    esp_err_t register_ret = cloud_llm_notify_network_stack_ready();
    if (register_ret != ESP_OK && register_ret != ESP_ERR_INVALID_STATE) {
        return register_ret;
    }
    s_initialized = true;
    ESP_LOGI(TAG, "cloud LLM client ready");

#endif
    return ESP_OK;
}
