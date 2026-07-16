#include "cloud_llm.h"

#include <stdbool.h>
#include <stdint.h>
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
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "runtime_gate.h"
#include "runtime_metrics.h"
#include "sdkconfig.h"

static const char *TAG = "cloud_llm";
static const EventBits_t CLOUD_LLM_GOT_IP_BIT = BIT0;
static const EventBits_t CLOUD_LLM_NETWORK_CANCEL_BIT = BIT1;
static const EventBits_t CLOUD_LLM_WORKERS_START_BIT = BIT2;
#define CLOUD_LLM_QUEUE_LENGTH 3
#define CLOUD_LLM_JOB_GRACE_MS 5000
#define CLOUD_LLM_REQUEST_BODY_BYTES (16 * 1024)
#define CLOUD_LLM_AUTH_HEADER_BYTES 512
static EventGroupHandle_t s_event_group;
static QueueHandle_t s_request_queue;
static SemaphoreHandle_t s_client_mutex;
static SemaphoreHandle_t s_non_user_dispatch_mutex;
static esp_http_client_handle_t s_active_client;
static uint32_t s_active_client_network_generation;
static uint32_t s_active_client_cancel_generation;
static uint32_t s_active_client_all_cancel_generation;
static cloud_llm_priority_t s_active_client_priority;
static TaskHandle_t s_cancel_worker_task;
static TaskHandle_t s_request_worker_task;
static bool s_initialized;
static bool s_ip_handler_registered;
static bool s_boot_test_queued;
static uint32_t s_network_generation;
static uint32_t s_non_user_cancel_generation;
static uint32_t s_all_cancel_generation;
static bool s_worker_busy;
static bool s_worker_callback_active;
static int64_t s_worker_deadline_us;
static uint32_t s_worker_network_generation;
static uint32_t s_worker_cancel_generation;
static uint32_t s_worker_all_cancel_generation;
static cloud_llm_priority_t s_worker_priority;

typedef struct {
    char *data;
    int len;
    int capacity;
    bool overflowed;
} response_buffer_t;

typedef struct {
    char prompt[1536];
    cloud_llm_response_cb_t callback;
    void *user_ctx;
    int64_t deadline_us;
    uint32_t network_generation;
    uint32_t cancel_generation;
    uint32_t all_cancel_generation;
    cloud_llm_priority_t priority;
} queued_request_t;

typedef struct {
    int64_t deadline_us;
    uint32_t network_generation;
    cloud_llm_priority_t priority;
    uint32_t cancel_generation;
    uint32_t all_cancel_generation;
} llm_gate_cancel_ctx_t;

static uint32_t network_generation_get(void)
{
    return __atomic_load_n(&s_network_generation, __ATOMIC_RELAXED);
}

static uint32_t non_user_cancel_generation_get(void)
{
    return __atomic_load_n(&s_non_user_cancel_generation, __ATOMIC_ACQUIRE);
}

static uint32_t all_cancel_generation_get(void)
{
    return __atomic_load_n(&s_all_cancel_generation, __ATOMIC_ACQUIRE);
}

static bool llm_request_is_current(cloud_llm_priority_t priority,
                                   uint32_t cancel_generation,
                                   uint32_t all_cancel_generation)
{
    return all_cancel_generation == all_cancel_generation_get() &&
           (priority == CLOUD_LLM_PRIORITY_USER ||
            cancel_generation == non_user_cancel_generation_get());
}

static bool llm_gate_cancelled(void *user_ctx)
{
    const llm_gate_cancel_ctx_t *ctx = (const llm_gate_cancel_ctx_t *)user_ctx;
    const EventBits_t bits = s_event_group != NULL
                                 ? xEventGroupGetBits(s_event_group) : 0;
    return ctx == NULL || ctx->deadline_us <= 0 ||
           esp_timer_get_time() >= ctx->deadline_us ||
           ctx->network_generation != network_generation_get() ||
           !llm_request_is_current(ctx->priority, ctx->cancel_generation,
                                   ctx->all_cancel_generation) ||
           (bits & CLOUD_LLM_GOT_IP_BIT) == 0 ||
           (bits & CLOUD_LLM_NETWORK_CANCEL_BIT) != 0;
}

static esp_err_t llm_memory_budget(size_t *peak_bytes,
                                   size_t *largest_allocation_bytes)
{
    if (peak_bytes == NULL || largest_allocation_bytes == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t response_bytes = (size_t)CONFIG_CLOUD_LLM_MAX_RESPONSE_BYTES;
    if (response_bytes > (SIZE_MAX - CLOUD_LLM_REQUEST_BODY_BYTES - 16384U) / 2U) {
        return ESP_ERR_INVALID_SIZE;
    }
    *peak_bytes = CLOUD_LLM_REQUEST_BODY_BYTES + response_bytes * 2U + 16384U;
    *largest_allocation_bytes = response_bytes > CLOUD_LLM_REQUEST_BODY_BYTES
                                    ? response_bytes : CLOUD_LLM_REQUEST_BODY_BYTES;
    return ESP_OK;
}

static void active_client_set(esp_http_client_handle_t client, uint32_t network_generation,
                              cloud_llm_priority_t priority,
                              uint32_t cancel_generation,
                              uint32_t all_cancel_generation)
{
    if (s_client_mutex != NULL && xSemaphoreTake(s_client_mutex, portMAX_DELAY) == pdTRUE) {
        s_active_client = client;
        s_active_client_network_generation = network_generation;
        s_active_client_priority = priority;
        s_active_client_cancel_generation = cancel_generation;
        s_active_client_all_cancel_generation = all_cancel_generation;
        xSemaphoreGive(s_client_mutex);
    }
}

static void active_client_clear(esp_http_client_handle_t client)
{
    if (s_client_mutex != NULL && xSemaphoreTake(s_client_mutex, portMAX_DELAY) == pdTRUE) {
        if (s_active_client == client) {
            s_active_client = NULL;
            s_active_client_network_generation = 0;
            s_active_client_priority = CLOUD_LLM_PRIORITY_UNSPECIFIED;
            s_active_client_cancel_generation = 0;
            s_active_client_all_cancel_generation = 0;
        }
        xSemaphoreGive(s_client_mutex);
    }
}

static bool cancel_active_client_for_generation(uint32_t network_generation)
{
    if (s_client_mutex == NULL || xSemaphoreTake(s_client_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    bool completed = true;
    if (s_active_client != NULL &&
        (s_active_client_network_generation != network_generation ||
         !llm_request_is_current(s_active_client_priority,
                                 s_active_client_cancel_generation,
                                 s_active_client_all_cancel_generation))) {
        const esp_err_t err = esp_http_client_cancel_request(s_active_client);
        if (err == ESP_ERR_INVALID_STATE) {
            completed = false;
        } else if (err != ESP_OK) {
            ESP_LOGW(TAG, "failed to cancel stale LLM request: %s", esp_err_to_name(err));
        }
    }
    xSemaphoreGive(s_client_mutex);
    return completed;
}

static void cancel_worker_task(void *arg)
{
    (void)arg;
    xEventGroupWaitBits(s_event_group,
                        CLOUD_LLM_WORKERS_START_BIT,
                        pdFALSE,
                        pdTRUE,
                        portMAX_DELAY);
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const uint32_t generation = network_generation_get();
        while (!cancel_active_client_for_generation(generation)) {
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
}

static void notify_cancel_worker(void)
{
    TaskHandle_t task = __atomic_load_n(&s_cancel_worker_task, __ATOMIC_ACQUIRE);
    if (task != NULL) {
        xTaskNotifyGive(task);
    }
}

static esp_err_t deadline_remaining_ms(int64_t deadline_us, uint32_t *remaining_ms)
{
    if (remaining_ms == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const int64_t remaining_us = deadline_us - esp_timer_get_time();
    if (remaining_us <= 0) {
        *remaining_ms = 0;
        return ESP_ERR_TIMEOUT;
    }
    const uint64_t rounded_ms = ((uint64_t)remaining_us + 999U) / 1000U;
    *remaining_ms = rounded_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)rounded_ms;
    return ESP_OK;
}

static bool add_string_reference(cJSON *object, const char *name, const char *value)
{
    cJSON *string = cJSON_CreateStringReference(value ? value : "");
    if (string == NULL) {
        return false;
    }
    if (!cJSON_AddItemToObject(object, name, string)) {
        cJSON_Delete(string);
        return false;
    }
    return true;
}

static const cJSON *get_unique_object_item(const cJSON *object, const char *name)
{
    if (!cJSON_IsObject(object) || name == NULL) {
        return NULL;
    }
    const cJSON *match = NULL;
    for (const cJSON *item = object->child; item != NULL; item = item->next) {
        if (item->string != NULL && strcmp(item->string, name) == 0) {
            if (match != NULL) {
                return NULL;
            }
            match = item;
        }
    }
    return match;
}

static bool json_contains_nul_escape(const char *json)
{
    if (json == NULL) {
        return false;
    }
    for (const char *cursor = json; *cursor != '\0'; cursor++) {
        if (*cursor != '\\') {
            continue;
        }
        cursor++;
        if (*cursor == '\0') {
            break;
        }
        if (*cursor == 'u' && cursor[1] == '0' && cursor[2] == '0' &&
            cursor[3] == '0' && cursor[4] == '0') {
            return true;
        }
    }
    return false;
}

static bool valid_utf8_text(const char *value, size_t len)
{
    for (size_t i = 0; i < len;) {
        const unsigned char c = (unsigned char)value[i];
        if ((c < 0x20 && c != '\n' && c != '\r' && c != '\t') || c == 0x7f) {
            return false;
        }
        if (c < 0x80) {
            i++;
            continue;
        }
        if (c < 0xc2 || c > 0xf4) {
            return false;
        }
        const size_t sequence_len = c <= 0xdf ? 2 : (c <= 0xef ? 3 : 4);
        if (sequence_len > len - i) {
            return false;
        }
        for (size_t j = 1; j < sequence_len; j++) {
            if (((unsigned char)value[i + j] & 0xc0) != 0x80) {
                return false;
            }
        }
        if ((c == 0xe0 && (unsigned char)value[i + 1] < 0xa0) ||
            (c == 0xed && (unsigned char)value[i + 1] >= 0xa0) ||
            (c == 0xf0 && (unsigned char)value[i + 1] < 0x90) ||
            (c == 0xf4 && (unsigned char)value[i + 1] > 0x8f)) {
            return false;
        }
        i += sequence_len;
    }
    return true;
}

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    response_buffer_t *buffer = (response_buffer_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && buffer != NULL && evt->data != NULL && evt->data_len > 0) {
        const int available = buffer->capacity > buffer->len
                                  ? buffer->capacity - buffer->len - 1
                                  : 0;
        int copy_len = evt->data_len < available ? evt->data_len : available;
        if (copy_len < evt->data_len) {
            buffer->overflowed = true;
        }
        if (copy_len > 0) {
            memcpy(buffer->data + buffer->len, evt->data, copy_len);
            buffer->len += copy_len;
            buffer->data[buffer->len] = '\0';
        }
    }
    return ESP_OK;
}

#if CONFIG_CLOUD_LLM_API_FORMAT_CHAT_COMPLETIONS
static const char *extract_chat_completion_text(const cJSON *root)
{
    const cJSON *choices = get_unique_object_item(root, "choices");
    if (!cJSON_IsArray(choices) || cJSON_GetArraySize(choices) < 1) {
        return NULL;
    }
    const cJSON *choice = cJSON_GetArrayItem(choices, 0);
    const cJSON *message = get_unique_object_item(choice, "message");
    const cJSON *content = get_unique_object_item(message, "content");
    return cJSON_IsString(content) ? content->valuestring : NULL;
}
#else
static const char *extract_responses_text(const cJSON *root)
{
    const cJSON *output_text = get_unique_object_item(root, "output_text");
    if (cJSON_IsString(output_text) && output_text->valuestring != NULL) {
        return output_text->valuestring;
    }

    const cJSON *output = get_unique_object_item(root, "output");
    if (!cJSON_IsArray(output)) {
        return NULL;
    }
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, output) {
        if (!cJSON_IsObject(item)) {
            continue;
        }
        const cJSON *type = get_unique_object_item(item, "type");
        const cJSON *content = get_unique_object_item(item, "content");
        if (!cJSON_IsString(type) || strcmp(type->valuestring, "message") != 0 ||
            !cJSON_IsArray(content)) {
            continue;
        }
        const cJSON *part = NULL;
        cJSON_ArrayForEach(part, content) {
            const cJSON *part_type = get_unique_object_item(part, "type");
            const cJSON *text = get_unique_object_item(part, "text");
            if (cJSON_IsString(part_type) && strcmp(part_type->valuestring, "output_text") == 0 &&
                cJSON_IsString(text) && text->valuestring != NULL) {
                return text->valuestring;
            }
        }
    }
    return NULL;
}
#endif

static esp_err_t extract_answer_text(const char *raw_response, char **answer_out)
{
    if (raw_response == NULL || answer_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *answer_out = NULL;
    if (json_contains_nul_escape(raw_response)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    cJSON *root = cJSON_ParseWithOpts(raw_response, NULL, true);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

#if CONFIG_CLOUD_LLM_API_FORMAT_CHAT_COMPLETIONS
    const char *answer = extract_chat_completion_text(root);
#else
    const char *answer = extract_responses_text(root);
#endif
    if (answer == NULL || answer[0] == '\0') {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    const size_t answer_len = strnlen(answer, CONFIG_CLOUD_LLM_MAX_RESPONSE_BYTES);
    if (answer_len == 0 || answer_len >= CONFIG_CLOUD_LLM_MAX_RESPONSE_BYTES ||
        !valid_utf8_text(answer, answer_len)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_SIZE;
    }
    char *copy = (char *)heap_caps_malloc(answer_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    memcpy(copy, answer, answer_len);
    copy[answer_len] = '\0';
    cJSON_Delete(root);
    *answer_out = copy;
    return ESP_OK;
}

static esp_err_t build_request_body(const char *prompt, char **body_out, int *body_len_out)
{
    ESP_RETURN_ON_FALSE(prompt != NULL && body_out != NULL && body_len_out != NULL,
                        ESP_ERR_INVALID_ARG, TAG, "invalid request body output");
    *body_out = NULL;
    *body_len_out = 0;

    cJSON *root = cJSON_CreateObject();
    if (root == NULL || !add_string_reference(root, "model", CONFIG_CLOUD_LLM_MODEL)) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    bool valid = true;
#if CONFIG_CLOUD_LLM_API_FORMAT_CHAT_COMPLETIONS
    cJSON *messages = cJSON_AddArrayToObject(root, "messages");
    cJSON *system = cJSON_CreateObject();
    cJSON *user = cJSON_CreateObject();
    valid = messages != NULL && system != NULL && user != NULL &&
            add_string_reference(system, "role", "system") &&
            add_string_reference(system, "content", CONFIG_CLOUD_LLM_SYSTEM_PROMPT) &&
            add_string_reference(user, "role", "user") &&
            add_string_reference(user, "content", prompt);
    if (valid) {
        cJSON_AddItemToArray(messages, system);
        system = NULL;
        cJSON_AddItemToArray(messages, user);
        user = NULL;
    }
    cJSON_Delete(system);
    cJSON_Delete(user);
    valid = valid && cJSON_AddNumberToObject(root, "max_tokens", CONFIG_CLOUD_LLM_MAX_TOKENS) != NULL &&
            cJSON_AddBoolToObject(root, "stream", false) != NULL;
    if (valid && CONFIG_CLOUD_LLM_CHAT_THINKING_TYPE[0] != '\0') {
        cJSON *thinking = cJSON_AddObjectToObject(root, "thinking");
        valid = thinking != NULL &&
                add_string_reference(thinking, "type", CONFIG_CLOUD_LLM_CHAT_THINKING_TYPE);
    }
#else
    valid = add_string_reference(root, "instructions", CONFIG_CLOUD_LLM_SYSTEM_PROMPT) &&
            add_string_reference(root, "input", prompt) &&
            cJSON_AddNumberToObject(root, "max_output_tokens", CONFIG_CLOUD_LLM_MAX_TOKENS) != NULL;
#endif
    if (!valid) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    char *body = (char *)heap_caps_malloc(CLOUD_LLM_REQUEST_BODY_BYTES,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (body == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    if (!cJSON_PrintPreallocated(root, body, CLOUD_LLM_REQUEST_BODY_BYTES, false)) {
        cJSON_Delete(root);
        free(body);
        return ESP_ERR_INVALID_SIZE;
    }
    cJSON_Delete(root);

    const size_t body_len = strnlen(body, CLOUD_LLM_REQUEST_BODY_BYTES);
    if (body_len == 0 || body_len >= CLOUD_LLM_REQUEST_BODY_BYTES || body_len > INT32_MAX) {
        free(body);
        return ESP_ERR_INVALID_SIZE;
    }
    *body_out = body;
    *body_len_out = (int)body_len;
    return ESP_OK;
}

static runtime_gate_cloud_priority_t runtime_gate_priority_for_llm(cloud_llm_priority_t priority)
{
    if (priority == CLOUD_LLM_PRIORITY_USER) {
        return RUNTIME_GATE_CLOUD_PRIORITY_USER;
    }
    if (priority == CLOUD_LLM_PRIORITY_BACKGROUND) {
        return RUNTIME_GATE_CLOUD_PRIORITY_BACKGROUND;
    }
    return RUNTIME_GATE_CLOUD_PRIORITY_NORMAL;
}

static esp_err_t perform_text_request(const char *prompt,
                                      int64_t deadline_us,
                                      uint32_t network_generation,
                                      cloud_llm_priority_t priority,
                                      uint32_t cancel_generation,
                                      uint32_t all_cancel_generation,
                                      char **answer_out)
{
    ESP_RETURN_ON_FALSE(prompt != NULL && prompt[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty prompt");
    ESP_RETURN_ON_FALSE(answer_out != NULL, ESP_ERR_INVALID_ARG, TAG, "answer_out is null");
    *answer_out = NULL;

    if (CONFIG_CLOUD_LLM_API_KEY[0] == '\0') {
        ESP_LOGW(TAG, "CLOUD_LLM_API_KEY status=EMPTY; configure it locally with idf.py menuconfig");
        return ESP_ERR_INVALID_STATE;
    }
    if (!llm_request_is_current(priority, cancel_generation,
                                all_cancel_generation)) {
        return ESP_ERR_INVALID_STATE;
    }

    char *request_body = NULL;
    int request_len = 0;
    response_buffer_t response = {0};
    uint32_t remaining_ms = 0;
    esp_err_t err = deadline_remaining_ms(deadline_us, &remaining_ms);
    if (err != ESP_OK) {
        return err;
    }
    size_t peak_bytes = 0;
    size_t largest_allocation_bytes = 0;
    err = llm_memory_budget(&peak_bytes, &largest_allocation_bytes);
    if (err != ESP_OK) {
        return err;
    }
    llm_gate_cancel_ctx_t cancel_ctx = {
        .deadline_us = deadline_us,
        .network_generation = network_generation,
        .priority = priority,
        .cancel_generation = cancel_generation,
        .all_cancel_generation = all_cancel_generation,
    };
    err = runtime_gate_enter_cloud_http_priority_memory_cancellable(
        "cloud_llm", runtime_gate_priority_for_llm(priority), remaining_ms,
        peak_bytes, largest_allocation_bytes, llm_gate_cancelled, &cancel_ctx);
    if (err != ESP_OK) {
        return err;
    }
    bool gate_acquired = true;
    if ((xEventGroupGetBits(s_event_group) & CLOUD_LLM_GOT_IP_BIT) == 0 ||
        network_generation_get() != network_generation ||
        !llm_request_is_current(priority, cancel_generation,
                                all_cancel_generation)) {
        err = ESP_ERR_INVALID_STATE;
        goto cleanup;
    }
    err = deadline_remaining_ms(deadline_us, &remaining_ms);
    if (err != ESP_OK) {
        goto cleanup;
    }

    err = build_request_body(prompt, &request_body, &request_len);
    if (err != ESP_OK) {
        goto cleanup;
    }
    response.data = (char *)heap_caps_calloc(1, CONFIG_CLOUD_LLM_MAX_RESPONSE_BYTES,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    response.capacity = CONFIG_CLOUD_LLM_MAX_RESPONSE_BYTES;
    if (response.data == NULL) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    esp_http_client_config_t config = {
        .url = CONFIG_CLOUD_LLM_API_BASE_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = (int)remaining_ms,
        .event_handler = http_event_handler,
        .user_data = &response,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        err = ESP_FAIL;
        goto cleanup;
    }

    char auth_header[CLOUD_LLM_AUTH_HEADER_BYTES] = {0};
    int status = 0;
    const int auth_len = snprintf(auth_header, sizeof(auth_header), "Bearer %s", CONFIG_CLOUD_LLM_API_KEY);
    if (auth_len <= 0 || auth_len >= (int)sizeof(auth_header)) {
        err = ESP_ERR_INVALID_SIZE;
        goto cleanup_client;
    }
    err = esp_http_client_set_header(client, "Content-Type", "application/json");
    if (err == ESP_OK) {
        err = esp_http_client_set_header(client, "Authorization", auth_header);
    }
    if (err == ESP_OK) {
        err = esp_http_client_set_post_field(client, request_body, request_len);
    }
    if (err != ESP_OK) {
        goto cleanup_client;
    }

    ESP_LOGI(TAG, "calling configured LLM endpoint");
    active_client_set(client, network_generation, priority, cancel_generation,
                      all_cancel_generation);
    if ((xEventGroupGetBits(s_event_group) & CLOUD_LLM_GOT_IP_BIT) == 0 ||
        network_generation_get() != network_generation ||
        !llm_request_is_current(priority, cancel_generation,
                                all_cancel_generation)) {
        err = ESP_ERR_INVALID_STATE;
    } else {
        err = esp_http_client_perform(client);
    }
    active_client_clear(client);
    status = esp_http_client_get_status_code(client);

cleanup_client:
    memset(auth_header, 0, sizeof(auth_header));
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LLM HTTP request failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    if (network_generation_get() != network_generation ||
        !llm_request_is_current(priority, cancel_generation,
                                all_cancel_generation)) {
        err = ESP_ERR_INVALID_STATE;
        goto cleanup;
    }
    if (esp_timer_get_time() >= deadline_us) {
        err = ESP_ERR_TIMEOUT;
        goto cleanup;
    }
    if (response.overflowed) {
        ESP_LOGE(TAG, "LLM response exceeded configured limit=%d", CONFIG_CLOUD_LLM_MAX_RESPONSE_BYTES);
        err = ESP_ERR_INVALID_SIZE;
        goto cleanup;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGE(TAG, "LLM HTTP status=%d", status);
        err = ESP_FAIL;
        goto cleanup;
    }

    err = extract_answer_text(response.data, answer_out);
    if (err == ESP_OK &&
        (esp_timer_get_time() >= deadline_us ||
         network_generation_get() != network_generation ||
         !llm_request_is_current(priority, cancel_generation,
                                 all_cancel_generation))) {
        free(*answer_out);
        *answer_out = NULL;
        err = esp_timer_get_time() >= deadline_us
                  ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;
    }

cleanup:
    free(request_body);
    free(response.data);
    if (gate_acquired) {
        runtime_gate_leave_cloud_http("cloud_llm");
    }
    return err;
}

static void request_worker_task(void *arg)
{
    (void)arg;
    xEventGroupWaitBits(s_event_group,
                        CLOUD_LLM_WORKERS_START_BIT,
                        pdFALSE,
                        pdTRUE,
                        portMAX_DELAY);
    queued_request_t request;
    while (true) {
        if (xQueueReceive(s_request_queue, &request, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        s_worker_deadline_us = request.deadline_us;
        s_worker_network_generation = request.network_generation;
        s_worker_cancel_generation = request.cancel_generation;
        s_worker_priority = request.priority;
        __atomic_store_n(&s_worker_all_cancel_generation,
                         request.all_cancel_generation,
                         __ATOMIC_RELAXED);
        __atomic_store_n(&s_worker_busy, true, __ATOMIC_RELEASE);

        int64_t remaining_us = request.deadline_us - esp_timer_get_time();
        esp_err_t err = ESP_OK;
        char *answer = NULL;
        if (remaining_us <= 0) {
            err = ESP_ERR_TIMEOUT;
        } else {
            TickType_t wait_ticks = pdMS_TO_TICKS((remaining_us + 999) / 1000);
            EventBits_t bits = xEventGroupWaitBits(s_event_group,
                                                   CLOUD_LLM_GOT_IP_BIT |
                                                       CLOUD_LLM_NETWORK_CANCEL_BIT,
                                                   pdFALSE,
                                                   pdFALSE,
                                                   wait_ticks);
            if ((bits & CLOUD_LLM_NETWORK_CANCEL_BIT) != 0 ||
                request.network_generation != network_generation_get() ||
                !llm_request_is_current(request.priority,
                                        request.cancel_generation,
                                        request.all_cancel_generation)) {
                err = ESP_ERR_INVALID_STATE;
            } else if ((bits & CLOUD_LLM_GOT_IP_BIT) == 0 ||
                       esp_timer_get_time() >= request.deadline_us) {
                err = ESP_ERR_TIMEOUT;
            } else {
                err = perform_text_request(request.prompt,
                                           request.deadline_us,
                                           request.network_generation,
                                           request.priority,
                                           request.cancel_generation,
                                           request.all_cancel_generation,
                                           &answer);
            }
        }

        bool delivery_lock_held = false;
        uint32_t delivery_remaining_ms = 0;
        if (s_non_user_dispatch_mutex != NULL &&
            deadline_remaining_ms(request.deadline_us,
                                  &delivery_remaining_ms) == ESP_OK) {
            TickType_t delivery_wait_ticks =
                pdMS_TO_TICKS(delivery_remaining_ms);
            if (delivery_wait_ticks == 0) {
                delivery_wait_ticks = 1;
            }
            delivery_lock_held =
                xSemaphoreTake(s_non_user_dispatch_mutex,
                               delivery_wait_ticks) == pdTRUE;
        }
        const EventBits_t delivery_bits = s_event_group != NULL
                                              ? xEventGroupGetBits(s_event_group) : 0;
        const bool deliver_callback = delivery_lock_held &&
            esp_timer_get_time() < request.deadline_us &&
            (delivery_bits & CLOUD_LLM_GOT_IP_BIT) != 0 &&
            (delivery_bits & CLOUD_LLM_NETWORK_CANCEL_BIT) == 0 &&
            request.network_generation == network_generation_get() &&
            llm_request_is_current(request.priority,
                                   request.cancel_generation,
                                   request.all_cancel_generation);
        if (!deliver_callback && err == ESP_OK) {
            free(answer);
            answer = NULL;
            err = esp_timer_get_time() >= request.deadline_us
                      ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;
        }
        if (delivery_lock_held) {
            xSemaphoreGive(s_non_user_dispatch_mutex);
        }
        if (deliver_callback && request.callback != NULL) {
            __atomic_store_n(&s_worker_callback_active, true, __ATOMIC_RELEASE);
            if (cloud_llm_output_context_is_current()) {
                request.callback(err, answer, request.user_ctx);
            }
            __atomic_store_n(&s_worker_callback_active, false, __ATOMIC_RELEASE);
        }
        free(answer);
        __atomic_store_n(&s_worker_busy, false, __ATOMIC_RELEASE);
        memset(&request, 0, sizeof(request));
    }
}

static void ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_data;
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        xEventGroupClearBits(s_event_group, CLOUD_LLM_NETWORK_CANCEL_BIT);
        xEventGroupSetBits(s_event_group, CLOUD_LLM_GOT_IP_BIT);
        ESP_LOGI(TAG, "network is ready for cloud LLM requests");
#if CONFIG_CLOUD_LLM_ENABLE_BOOT_TEST
        if (!s_boot_test_queued && s_initialized) {
            const cloud_llm_request_t request = {
                .prompt = CONFIG_CLOUD_LLM_BOOT_TEST_PROMPT,
                .callback = NULL,
                .user_ctx = NULL,
                .priority = CLOUD_LLM_PRIORITY_BACKGROUND,
            };
            esp_err_t ret = cloud_llm_submit_text_async(&request);
            if (ret == ESP_OK) {
                s_boot_test_queued = true;
            } else {
                ESP_LOGW(TAG, "failed to queue boot LLM test: %s", esp_err_to_name(ret));
            }
        }
#endif
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_LOST_IP) {
        xEventGroupClearBits(s_event_group, CLOUD_LLM_GOT_IP_BIT);
        if (s_request_queue != NULL) {
            xQueueReset(s_request_queue);
        }
        __atomic_add_fetch(&s_network_generation, 1, __ATOMIC_RELEASE);
        xEventGroupSetBits(s_event_group, CLOUD_LLM_NETWORK_CANCEL_BIT);
        notify_cancel_worker();
        ESP_LOGW(TAG, "network lost; active and queued LLM jobs cancelled");
    }
}

esp_err_t cloud_llm_submit_text_async(const cloud_llm_request_t *request)
{
#if CONFIG_CLOUD_LLM_ENABLE
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "cloud LLM is not initialized");
    ESP_RETURN_ON_FALSE(request != NULL && request->prompt != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid request");
    ESP_RETURN_ON_FALSE(s_request_queue != NULL, ESP_ERR_INVALID_STATE, TAG, "cloud LLM queue is not ready");

    const size_t prompt_len = strnlen(request->prompt, sizeof(((queued_request_t *)0)->prompt));
    ESP_RETURN_ON_FALSE(prompt_len > 0 && prompt_len < sizeof(((queued_request_t *)0)->prompt),
                        ESP_ERR_INVALID_SIZE, TAG, "prompt exceeds queue limit");

    queued_request_t queued = {0};
    memcpy(queued.prompt, request->prompt, prompt_len + 1);
    queued.callback = request->callback;
    queued.user_ctx = request->user_ctx;
    queued.deadline_us = esp_timer_get_time() +
                         (int64_t)(CONFIG_CLOUD_LLM_HTTP_TIMEOUT_MS + CLOUD_LLM_JOB_GRACE_MS) * 1000;
    queued.network_generation = network_generation_get();
    queued.priority = request->priority == CLOUD_LLM_PRIORITY_UNSPECIFIED
                          ? CLOUD_LLM_PRIORITY_NORMAL : request->priority;
    ESP_RETURN_ON_FALSE(queued.priority >= CLOUD_LLM_PRIORITY_BACKGROUND &&
                            queued.priority <= CLOUD_LLM_PRIORITY_USER,
                        ESP_ERR_INVALID_ARG, TAG, "invalid LLM priority");
    queued.cancel_generation = non_user_cancel_generation_get();
    queued.all_cancel_generation = all_cancel_generation_get();

    const BaseType_t queued_result = queued.priority == CLOUD_LLM_PRIORITY_USER
                                         ? xQueueSendToFront(s_request_queue, &queued, 0)
                                         : xQueueSend(s_request_queue, &queued, 0);
    if (queued_result != pdTRUE) {
        ESP_LOGW(TAG, "cloud LLM queue is full; dropping request");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
#else
    (void)request;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

void cloud_llm_cancel_non_user_requests(void)
{
#if CONFIG_CLOUD_LLM_ENABLE
    __atomic_add_fetch(&s_non_user_cancel_generation, 1, __ATOMIC_RELEASE);
    notify_cancel_worker();
#endif
}

bool cloud_llm_output_context_is_current(void)
{
#if CONFIG_CLOUD_LLM_ENABLE
    TaskHandle_t worker =
        __atomic_load_n(&s_request_worker_task, __ATOMIC_ACQUIRE);
    if (worker == NULL || xTaskGetCurrentTaskHandle() != worker ||
        !__atomic_load_n(&s_worker_busy, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&s_worker_callback_active, __ATOMIC_ACQUIRE)) {
        return false;
    }
    return esp_timer_get_time() < s_worker_deadline_us &&
           s_worker_network_generation == network_generation_get() &&
           llm_request_is_current(
               s_worker_priority, s_worker_cancel_generation,
               __atomic_load_n(&s_worker_all_cancel_generation,
                               __ATOMIC_ACQUIRE));
#else
    return false;
#endif
}

void cloud_llm_cancel_all_requests(void)
{
#if CONFIG_CLOUD_LLM_ENABLE
    if (s_request_queue != NULL) {
        xQueueReset(s_request_queue);
    }
    __atomic_add_fetch(&s_all_cancel_generation, 1, __ATOMIC_RELEASE);
    notify_cancel_worker();
#endif
}

esp_err_t cloud_llm_cancel_all_requests_sync(uint32_t timeout_ms)
{
#if CONFIG_CLOUD_LLM_ENABLE
    if (__atomic_load_n(&s_request_worker_task, __ATOMIC_ACQUIRE) ==
            xTaskGetCurrentTaskHandle() &&
        __atomic_load_n(&s_worker_busy, __ATOMIC_ACQUIRE)) {
        cloud_llm_cancel_all_requests();
        return ESP_ERR_INVALID_STATE;
    }
    if (s_request_queue != NULL) {
        xQueueReset(s_request_queue);
    }
    const uint32_t generation =
        __atomic_add_fetch(&s_all_cancel_generation, 1, __ATOMIC_RELEASE);
    notify_cancel_worker();

    const int64_t deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (__atomic_load_n(&s_worker_busy, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&s_worker_all_cancel_generation, __ATOMIC_ACQUIRE) != generation) {
        if (timeout_ms == 0 || esp_timer_get_time() >= deadline_us) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }

    if (s_non_user_dispatch_mutex != NULL) {
        const int64_t remaining_us = deadline_us - esp_timer_get_time();
        if (remaining_us <= 0) {
            return ESP_ERR_TIMEOUT;
        }
        TickType_t wait_ticks = pdMS_TO_TICKS((remaining_us + 999) / 1000);
        if (wait_ticks == 0) {
            wait_ticks = 1;
        }
        if (xSemaphoreTake(s_non_user_dispatch_mutex, wait_ticks) != pdTRUE) {
            return ESP_ERR_TIMEOUT;
        }
        xSemaphoreGive(s_non_user_dispatch_mutex);
    }
    return ESP_OK;
#else
    (void)timeout_ms;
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
    esp_err_t ret = esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID,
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

    bool created_event_group = false;
    bool created_request_queue = false;
    bool created_client_mutex = false;
    bool created_non_user_dispatch_mutex = false;
    TaskHandle_t cancel_worker = NULL;
    TaskHandle_t request_worker = NULL;
    esp_err_t err = ESP_OK;

    if (s_event_group == NULL) {
        s_event_group = xEventGroupCreate();
        if (s_event_group == NULL) {
            return ESP_ERR_NO_MEM;
        }
        created_event_group = true;
    }
    if (s_request_queue == NULL) {
        s_request_queue = xQueueCreate(CLOUD_LLM_QUEUE_LENGTH, sizeof(queued_request_t));
        if (s_request_queue == NULL) {
            err = ESP_ERR_NO_MEM;
            goto cleanup;
        }
        created_request_queue = true;
    }
    if (s_client_mutex == NULL) {
        s_client_mutex = xSemaphoreCreateMutex();
        if (s_client_mutex == NULL) {
            err = ESP_ERR_NO_MEM;
            goto cleanup;
        }
        created_client_mutex = true;
    }
    if (s_non_user_dispatch_mutex == NULL) {
        s_non_user_dispatch_mutex = xSemaphoreCreateMutex();
        if (s_non_user_dispatch_mutex == NULL) {
            err = ESP_ERR_NO_MEM;
            goto cleanup;
        }
        created_non_user_dispatch_mutex = true;
    }
    xEventGroupClearBits(s_event_group, CLOUD_LLM_WORKERS_START_BIT);
    __atomic_store_n(&s_worker_busy, false, __ATOMIC_RELEASE);
    __atomic_store_n(&s_worker_callback_active, false, __ATOMIC_RELEASE);
    __atomic_store_n(&s_worker_all_cancel_generation, 0, __ATOMIC_RELEASE);

    if (xTaskCreate(cancel_worker_task,
                    "llm_cancel",
                    4096,
                    NULL,
                    4,
                    &cancel_worker) != pdPASS) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    if (xTaskCreate(request_worker_task,
                    "cloud_llm_worker",
                    16384,
                    NULL,
                    3,
                    &request_worker) != pdPASS) {
        err = ESP_ERR_NO_MEM;
        goto cleanup;
    }
    __atomic_store_n(&s_request_worker_task, request_worker, __ATOMIC_RELEASE);
    esp_err_t register_ret = cloud_llm_notify_network_stack_ready();
    if (register_ret != ESP_OK && register_ret != ESP_ERR_INVALID_STATE) {
        err = register_ret;
        goto cleanup;
    }

    esp_err_t metrics_ret = runtime_metrics_register_task("llm_cancel", cancel_worker);
    if (metrics_ret != ESP_OK) {
        ESP_LOGW(TAG, "failed to register cancel worker metrics: %s", esp_err_to_name(metrics_ret));
    }
    metrics_ret = runtime_metrics_register_task("cloud_llm", request_worker);
    if (metrics_ret != ESP_OK) {
        ESP_LOGW(TAG, "failed to register request worker metrics: %s", esp_err_to_name(metrics_ret));
    }

    __atomic_store_n(&s_cancel_worker_task, cancel_worker, __ATOMIC_RELEASE);
    s_initialized = true;
    xEventGroupSetBits(s_event_group, CLOUD_LLM_WORKERS_START_BIT);
    ESP_LOGI(TAG, "cloud LLM client ready: workers=1 queue=%d response_limit=%d",
             CLOUD_LLM_QUEUE_LENGTH,
             CONFIG_CLOUD_LLM_MAX_RESPONSE_BYTES);

    return ESP_OK;

cleanup:
    __atomic_store_n(&s_cancel_worker_task, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_request_worker_task, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_worker_busy, false, __ATOMIC_RELEASE);
    __atomic_store_n(&s_worker_callback_active, false, __ATOMIC_RELEASE);
    __atomic_store_n(&s_worker_all_cancel_generation, 0, __ATOMIC_RELEASE);
    if (request_worker != NULL) {
        vTaskDelete(request_worker);
    }
    if (cancel_worker != NULL) {
        vTaskDelete(cancel_worker);
    }
    if (created_client_mutex) {
        vSemaphoreDelete(s_client_mutex);
        s_client_mutex = NULL;
    }
    if (created_non_user_dispatch_mutex) {
        vSemaphoreDelete(s_non_user_dispatch_mutex);
        s_non_user_dispatch_mutex = NULL;
    }
    if (created_request_queue) {
        vQueueDelete(s_request_queue);
        s_request_queue = NULL;
    }
    if (created_event_group) {
        vEventGroupDelete(s_event_group);
        s_event_group = NULL;
    }
    ESP_LOGE(TAG, "cloud LLM initialization failed: %s", esp_err_to_name(err));
    return err;

#endif
    return ESP_OK;
}
