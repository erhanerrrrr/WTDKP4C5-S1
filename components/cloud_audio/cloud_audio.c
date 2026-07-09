#include "cloud_audio.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "cloud_llm.h"
#include "cloud_vision.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "sdkconfig.h"
#include "speech_player.h"
#include "speech_semantics.h"
#include "runtime_gate.h"
#include "voice_assistant.h"
#include "voice_input.h"

static const char *TAG = "cloud_audio";
static const EventBits_t CLOUD_AUDIO_GOT_IP_BIT = BIT0;
static bool s_initialized;
static bool s_ip_handler_registered;
static EventGroupHandle_t s_event_group;
static QueueHandle_t s_tts_queue;
static TaskHandle_t s_tts_worker_task;
static volatile bool s_voice_chain_active;
static volatile bool s_microphone_capture_active;
static volatile int s_tts_pending_count;
static volatile int s_voice_chain_tts_pending_count;
static bool s_auto_wake_listen_task_started;

#define CLOUD_AUDIO_TTS_QUEUE_DEPTH 10
#define CLOUD_AUDIO_TTS_TASK_STACK_SIZE 8192
#define CLOUD_AUDIO_TTS_TASK_PRIORITY 4

#ifndef CONFIG_CLOUD_AUDIO_HTTP_TIMEOUT_MS
#define CONFIG_CLOUD_AUDIO_HTTP_TIMEOUT_MS 45000
#endif
#ifndef CONFIG_CLOUD_AUDIO_MAX_RESPONSE_BYTES
#define CONFIG_CLOUD_AUDIO_MAX_RESPONSE_BYTES 262144
#endif
#ifndef CONFIG_CLOUD_AUDIO_MIC_RECORD_MS
#define CONFIG_CLOUD_AUDIO_MIC_RECORD_MS 3000
#endif
#ifndef CONFIG_CLOUD_AUDIO_MIC_ASR_MODEL
#define CONFIG_CLOUD_AUDIO_MIC_ASR_MODEL "mimo-v2.5-asr"
#endif
#ifndef CONFIG_CLOUD_AUDIO_WAKE_PHRASE
#define CONFIG_CLOUD_AUDIO_WAKE_PHRASE "\u6211\u60f3\u95ee"
#endif
#ifndef CONFIG_CLOUD_AUDIO_ENABLE_AUTO_WAKE_LISTEN
#define CONFIG_CLOUD_AUDIO_ENABLE_AUTO_WAKE_LISTEN 1
#endif
#ifndef CONFIG_CLOUD_AUDIO_WAKE_LISTEN_INTERVAL_MS
#define CONFIG_CLOUD_AUDIO_WAKE_LISTEN_INTERVAL_MS 1000
#endif
#ifndef CONFIG_CLOUD_AUDIO_WAKE_LISTEN_RECORD_MS
#define CONFIG_CLOUD_AUDIO_WAKE_LISTEN_RECORD_MS CONFIG_CLOUD_AUDIO_MIC_RECORD_MS
#endif
#ifndef CONFIG_CLOUD_AUDIO_WAKE_LISTEN_SILENCE_MS
#define CONFIG_CLOUD_AUDIO_WAKE_LISTEN_SILENCE_MS 1000
#endif
#ifndef CONFIG_CLOUD_AUDIO_WAKE_LISTEN_MAX_EXTRA_MS
#define CONFIG_CLOUD_AUDIO_WAKE_LISTEN_MAX_EXTRA_MS 10000
#endif
#ifndef CONFIG_CLOUD_AUDIO_WAKE_LISTEN_SILENCE_THRESHOLD
#define CONFIG_CLOUD_AUDIO_WAKE_LISTEN_SILENCE_THRESHOLD 700
#endif

typedef struct {
    char *data;
    int len;
    int capacity;
} http_buffer_t;

typedef struct {
    int16_t *data;
    size_t samples;
    size_t capacity;
} pcm_buffer_t;

typedef struct {
    char text[384];
} tts_task_arg_t;

typedef struct {
    uint32_t duration_ms;
    cloud_audio_text_cb_t callback;
    void *user_ctx;
    bool prompt_on_missing_wake;
} record_task_arg_t;

static void voice_chain_release(void)
{
    s_voice_chain_tts_pending_count = 0;
    s_voice_chain_active = false;
}

static void wait_for_speech_idle_before_capture(void)
{
    while (speech_player_is_busy() || s_microphone_capture_active) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static void wait_for_microphone_capture_idle(void)
{
    while (s_microphone_capture_active) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

static void *cloud_audio_malloc(size_t size)
{
    void *ptr = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ptr == NULL) {
        ptr = malloc(size);
    }
    return ptr;
}

static void *cloud_audio_calloc(size_t count, size_t size)
{
    void *ptr = heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ptr == NULL) {
        ptr = calloc(count, size);
    }
    return ptr;
}

static void *cloud_audio_realloc(void *ptr, size_t size)
{
    void *new_ptr = heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (new_ptr == NULL) {
        new_ptr = realloc(ptr, size);
    }
    return new_ptr;
}

static bool mimo_voice_alias_to_json_escape(const char *configured_voice,
                                            char *output,
                                            size_t output_size)
{
    if (configured_voice == NULL || output == NULL || output_size == 0) {
        return false;
    }
    if (strcmp(configured_voice, "bingtang") == 0) {
        strlcpy(output, "\\u51b0\\u7cd6", output_size);
        return true;
    }
    if (strcmp(configured_voice, "moli") == 0 || strcmp(configured_voice, "jasmine") == 0) {
        strlcpy(output, "\\u8309\\u8389", output_size);
        return true;
    }
    return false;
}

static void ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)event_data;
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP && s_event_group != NULL) {
        xEventGroupSetBits(s_event_group, CLOUD_AUDIO_GOT_IP_BIT);
        ESP_LOGI(TAG, "network is ready for cloud audio requests");
    }
}

static esp_err_t cloud_audio_register_ip_handler(void)
{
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
    ESP_LOGI(TAG, "cloud audio IP event handler registered");
    return ESP_OK;
}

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

static esp_err_t post_json(const char *url, const char *api_key, const char *api_key_header,
                           const char *body, http_buffer_t *response)
{
    ESP_RETURN_ON_FALSE(url && url[0] != '\0', ESP_ERR_INVALID_STATE, TAG, "missing URL");
    ESP_RETURN_ON_FALSE(body && response, ESP_ERR_INVALID_ARG, TAG, "invalid post args");

    runtime_gate_wait_cloud_allowed();

    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = CONFIG_CLOUD_AUDIO_HTTP_TIMEOUT_MS,
        .event_handler = http_event_handler,
        .user_data = response,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    ESP_RETURN_ON_FALSE(client != NULL, ESP_FAIL, TAG, "http client init failed");

    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    if (api_key && api_key[0] != '\0') {
        if (api_key_header && strcmp(api_key_header, "api-key") == 0) {
            esp_http_client_set_header(client, "api-key", api_key);
        } else {
            char auth[256];
            snprintf(auth, sizeof(auth), "Bearer %s", api_key);
            esp_http_client_set_header(client, "Authorization", auth);
        }
    }
    esp_http_client_set_post_field(client, body, strlen(body));
    esp_err_t err = runtime_gate_enter_cloud_http("cloud_audio");
    if (err == ESP_OK) {
        err = esp_http_client_perform(client);
        runtime_gate_leave_cloud_http("cloud_audio");
    }
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP request failed: %s", esp_err_to_name(err));
        return err;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGE(TAG, "HTTP status=%d body=%s", status, response->data ? response->data : "");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t base64_decode_alloc(const char *input, uint8_t **out, size_t *out_len)
{
    ESP_RETURN_ON_FALSE(input && out && out_len, ESP_ERR_INVALID_ARG, TAG, "invalid base64 args");
    *out = NULL;
    *out_len = 0;

    size_t needed = 0;
    int ret = mbedtls_base64_decode(NULL, 0, &needed, (const unsigned char *)input, strlen(input));
    if (ret != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL || needed == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t *buffer = (uint8_t *)cloud_audio_malloc(needed);
    ESP_RETURN_ON_FALSE(buffer != NULL, ESP_ERR_NO_MEM, TAG, "base64 decode allocation failed");
    ret = mbedtls_base64_decode(buffer, needed, out_len, (const unsigned char *)input, strlen(input));
    if (ret != 0) {
        free(buffer);
        return ESP_ERR_INVALID_ARG;
    }
    *out = buffer;
    return ESP_OK;
}

static esp_err_t append_string(char **out, size_t *len, size_t *capacity, const char *value)
{
    ESP_RETURN_ON_FALSE(out && len && capacity && value, ESP_ERR_INVALID_ARG, TAG, "invalid append args");
    const size_t add_len = strlen(value);
    if (add_len == 0) {
        return ESP_OK;
    }
    const size_t needed = *len + add_len + 1;
    if (needed > *capacity) {
        size_t new_capacity = *capacity > 0 ? *capacity : 4096;
        while (new_capacity < needed) {
            new_capacity *= 2;
        }
        char *new_buffer = (char *)cloud_audio_realloc(*out, new_capacity);
        ESP_RETURN_ON_FALSE(new_buffer != NULL, ESP_ERR_NO_MEM, TAG, "audio base64 allocation failed");
        *out = new_buffer;
        *capacity = new_capacity;
    }
    memcpy(*out + *len, value, add_len);
    *len += add_len;
    (*out)[*len] = '\0';
    return ESP_OK;
}

static const char *find_string_field_recursive(const cJSON *node, const char *key)
{
    if (!node || !key) {
        return NULL;
    }
    const cJSON *field = cJSON_GetObjectItemCaseSensitive(node, key);
    if (cJSON_IsString(field) && field->valuestring) {
        return field->valuestring;
    }
    const cJSON *child = NULL;
    cJSON_ArrayForEach(child, node) {
        const char *found = find_string_field_recursive(child, key);
        if (found) {
            return found;
        }
    }
    return NULL;
}

static const char *find_audio_data_recursive(const cJSON *node)
{
    if (!node) {
        return NULL;
    }
    const cJSON *audio = cJSON_GetObjectItemCaseSensitive(node, "audio");
    const cJSON *data = audio ? cJSON_GetObjectItemCaseSensitive(audio, "data") : NULL;
    if (cJSON_IsString(data) && data->valuestring) {
        return data->valuestring;
    }
    const cJSON *child = NULL;
    cJSON_ArrayForEach(child, node) {
        const char *found = find_audio_data_recursive(child);
        if (found) {
            return found;
        }
    }
    return NULL;
}

static const char *find_audio_format_recursive(const cJSON *node)
{
    if (!node) {
        return NULL;
    }
    const cJSON *audio = cJSON_GetObjectItemCaseSensitive(node, "audio");
    const cJSON *format = audio ? cJSON_GetObjectItemCaseSensitive(audio, "format") : NULL;
    if (cJSON_IsString(format) && format->valuestring) {
        return format->valuestring;
    }
    const cJSON *child = NULL;
    cJSON_ArrayForEach(child, node) {
        const char *found = find_audio_format_recursive(child);
        if (found) {
            return found;
        }
    }
    return NULL;
}

static esp_err_t append_audio_data_recursive(const cJSON *node, char **audio_b64,
                                             size_t *audio_b64_len, size_t *audio_b64_capacity)
{
    if (!node) {
        return ESP_OK;
    }
    const cJSON *audio = cJSON_GetObjectItemCaseSensitive(node, "audio");
    const cJSON *data = audio ? cJSON_GetObjectItemCaseSensitive(audio, "data") : NULL;
    if (cJSON_IsString(data) && data->valuestring) {
        ESP_RETURN_ON_ERROR(append_string(audio_b64, audio_b64_len, audio_b64_capacity, data->valuestring),
                            TAG, "append TTS audio chunk failed");
    }
    const cJSON *child = NULL;
    cJSON_ArrayForEach(child, node) {
        ESP_RETURN_ON_ERROR(append_audio_data_recursive(child, audio_b64, audio_b64_len, audio_b64_capacity),
                            TAG, "scan TTS audio chunk failed");
    }
    return ESP_OK;
}

static void speech_event_handler(const char *event, const char *detail_json, void *user_ctx)
{
    (void)user_ctx;
    if (!event || strcmp(event, "tts_request") != 0 || !detail_json) {
        return;
    }
    cJSON *root = cJSON_Parse(detail_json);
    if (!root) {
        return;
    }
    const cJSON *text = cJSON_GetObjectItemCaseSensitive(root, "text");
    if (cJSON_IsString(text) && text->valuestring && text->valuestring[0] != '\0') {
        const cloud_audio_tts_request_t request = {
            .text = text->valuestring,
        };
        esp_err_t ret = cloud_audio_speak_text_async(&request);
        if (ret != ESP_OK && ret != ESP_ERR_NOT_SUPPORTED && ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "queue board TTS playback failed: %s", esp_err_to_name(ret));
        }
    }
    cJSON_Delete(root);
}

static const char *find_mimo_audio_data(const cJSON *root)
{
    const cJSON *choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
    const cJSON *first = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : NULL;
    const cJSON *message = first ? cJSON_GetObjectItemCaseSensitive(first, "message") : NULL;
    const cJSON *audio = message ? cJSON_GetObjectItemCaseSensitive(message, "audio") : NULL;
    const cJSON *data = audio ? cJSON_GetObjectItemCaseSensitive(audio, "data") : NULL;
    if (cJSON_IsString(data) && data->valuestring) {
        return data->valuestring;
    }
    return NULL;
}

static esp_err_t wrap_pcm16_as_wav(uint8_t *pcm, size_t pcm_len, uint32_t sample_rate,
                                   uint8_t **wav_out, size_t *wav_len_out);

static esp_err_t decode_tts_audio_base64(const char *audio_b64, const char *audio_format,
                                         uint8_t **wav_out, size_t *wav_len_out)
{
    uint8_t *decoded = NULL;
    size_t decoded_len = 0;
    esp_err_t err = audio_b64 ? base64_decode_alloc(audio_b64, &decoded, &decoded_len) : ESP_ERR_NOT_FOUND;
    ESP_RETURN_ON_ERROR(err, TAG, "decode TTS audio failed");
    if (decoded_len >= 44 && memcmp(decoded, "RIFF", 4) == 0) {
        *wav_out = decoded;
        *wav_len_out = decoded_len;
        return ESP_OK;
    }
    if (audio_format && strcmp(audio_format, "pcm16") == 0) {
        err = wrap_pcm16_as_wav(decoded, decoded_len, 24000, wav_out, wav_len_out);
        free(decoded);
        return err;
    }
    free(decoded);
    *wav_out = NULL;
    *wav_len_out = 0;
    return ESP_ERR_INVALID_ARG;
}

static void log_response_preview(const http_buffer_t *response)
{
    if (!response || !response->data) {
        return;
    }
    const int preview_len = response->len < 160 ? response->len : 160;
    char preview[161];
    for (int i = 0; i < preview_len; i++) {
        const char c = response->data[i];
        preview[i] = (c >= 0x20 && c <= 0x7e) ? c : '.';
    }
    preview[preview_len] = '\0';
    ESP_LOGW(TAG, "TTS response len=%d preview=%s", response->len, preview);
}

static const char *trim_leading_spaces(const char *line)
{
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    return line;
}

static char *copy_json_string_after_key(const char *start, const char *key)
{
    const char *key_pos = strstr(start, key);
    if (!key_pos) {
        return NULL;
    }

    const char *colon = strchr(key_pos + strlen(key), ':');
    if (!colon) {
        return NULL;
    }
    const char *value = trim_leading_spaces(colon + 1);
    if (*value != '"') {
        return NULL;
    }
    value++;

    const char *end = value;
    bool escaped = false;
    while (*end) {
        if (escaped) {
            escaped = false;
        } else if (*end == '\\') {
            escaped = true;
        } else if (*end == '"') {
            break;
        }
        end++;
    }
    if (*end != '"') {
        return NULL;
    }

    const size_t len = (size_t)(end - value);
    char *copy = (char *)cloud_audio_malloc(len + 1);
    if (!copy) {
        return NULL;
    }
    memcpy(copy, value, len);
    copy[len] = '\0';
    return copy;
}

static esp_err_t extract_audio_by_string_scan(const http_buffer_t *response,
                                              uint8_t **wav_out, size_t *wav_len_out)
{
    const char *audio = strstr(response->data, "\"audio\"");
    if (!audio) {
        return ESP_ERR_NOT_FOUND;
    }

    char *audio_b64 = copy_json_string_after_key(audio, "\"data\"");
    if (!audio_b64) {
        return ESP_ERR_NOT_FOUND;
    }

    char *audio_format = copy_json_string_after_key(audio, "\"format\"");
    const char *format = audio_format ? audio_format : "wav";
    esp_err_t err = decode_tts_audio_base64(audio_b64, format, wav_out, wav_len_out);
    free(audio_format);
    free(audio_b64);
    return err;
}

static esp_err_t extract_wav_from_sse_response(const http_buffer_t *response,
                                               uint8_t **wav_out, size_t *wav_len_out)
{
    char *audio_b64 = NULL;
    size_t audio_b64_len = 0;
    size_t audio_b64_capacity = 0;
    const char *cursor = response->data;
    bool saw_sse_line = false;
    bool saw_pcm16_format = false;

    while (cursor && *cursor != '\0') {
        const char *line_end = strchr(cursor, '\n');
        const size_t line_len = line_end ? (size_t)(line_end - cursor) : strlen(cursor);
        char *line = (char *)cloud_audio_malloc(line_len + 1);
        if (!line) {
            free(audio_b64);
            return ESP_ERR_NO_MEM;
        }
        memcpy(line, cursor, line_len);
        line[line_len] = '\0';
        if (line_len > 0 && line[line_len - 1] == '\r') {
            line[line_len - 1] = '\0';
        }

        const char *payload = trim_leading_spaces(line);
        if (strncmp(payload, "data:", 5) == 0) {
            saw_sse_line = true;
            payload = trim_leading_spaces(payload + 5);
        }
        if (payload[0] == '{') {
            cJSON *root = cJSON_Parse(payload);
            if (root) {
                const char *format = find_audio_format_recursive(root);
                if (format && strcmp(format, "pcm16") == 0) {
                    saw_pcm16_format = true;
                }
                esp_err_t append_err = append_audio_data_recursive(root, &audio_b64,
                                                                   &audio_b64_len,
                                                                   &audio_b64_capacity);
                cJSON_Delete(root);
                if (append_err != ESP_OK) {
                    free(line);
                    free(audio_b64);
                    return append_err;
                }
            }
        }

        free(line);
        if (!line_end) {
            break;
        }
        cursor = line_end + 1;
    }

    if (audio_b64_len == 0) {
        free(audio_b64);
        return saw_sse_line ? ESP_ERR_NOT_FOUND : ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = decode_tts_audio_base64(audio_b64, saw_pcm16_format ? "pcm16" : "wav",
                                           wav_out, wav_len_out);
    free(audio_b64);
    return err;
}

static esp_err_t extract_wav_from_response(http_buffer_t *response, uint8_t **wav_out, size_t *wav_len_out)
{
    ESP_RETURN_ON_FALSE(response && response->data && wav_out && wav_len_out, ESP_ERR_INVALID_ARG, TAG, "invalid response");
    *wav_out = NULL;
    *wav_len_out = 0;

    if (response->len >= 44 && memcmp(response->data, "RIFF", 4) == 0) {
        uint8_t *copy = (uint8_t *)cloud_audio_malloc(response->len);
        ESP_RETURN_ON_FALSE(copy != NULL, ESP_ERR_NO_MEM, TAG, "raw WAV allocation failed");
        memcpy(copy, response->data, response->len);
        *wav_out = copy;
        *wav_len_out = response->len;
        return ESP_OK;
    }

    cJSON *root = cJSON_Parse(response->data);
    if (root == NULL) {
        esp_err_t scan_err = extract_audio_by_string_scan(response, wav_out, wav_len_out);
        if (scan_err == ESP_OK) {
            return ESP_OK;
        }
        esp_err_t sse_err = extract_wav_from_sse_response(response, wav_out, wav_len_out);
        if (sse_err == ESP_OK) {
            return ESP_OK;
        }
        log_response_preview(response);
        ESP_RETURN_ON_FALSE(false, sse_err, TAG, "TTS response is not WAV, JSON, or supported SSE audio");
    }
    const char *audio_b64 = find_mimo_audio_data(root);
    if (audio_b64 == NULL) {
        audio_b64 = find_audio_data_recursive(root);
    }
    if (audio_b64 == NULL) {
        audio_b64 = find_string_field_recursive(root, "audio");
    }
    const char *audio_format = find_audio_format_recursive(root);
    esp_err_t err = decode_tts_audio_base64(audio_b64, audio_format ? audio_format : "wav",
                                           wav_out, wav_len_out);
    cJSON_Delete(root);
    if (err != ESP_OK) {
        log_response_preview(response);
        ESP_RETURN_ON_ERROR(err, TAG, "extract TTS WAV failed");
    }
    return ESP_OK;
}

static esp_err_t perform_tts_request(const char *text, uint8_t **wav_out, size_t *wav_len_out)
{
    ESP_RETURN_ON_FALSE(text && text[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty TTS text");
    ESP_RETURN_ON_FALSE(wav_out && wav_len_out, ESP_ERR_INVALID_ARG, TAG, "missing WAV output");

    if (CONFIG_CLOUD_AUDIO_TTS_API_KEY[0] == '\0') {
        ESP_LOGW(TAG, "CLOUD_AUDIO_TTS_API_KEY is empty; configure it locally with idf.py menuconfig");
        return ESP_ERR_INVALID_STATE;
    }

    char escaped_text[768];
    char escaped_style[256];
    char escaped_voice[128];
    json_escape(text, escaped_text, sizeof(escaped_text));
    json_escape(CONFIG_CLOUD_AUDIO_TTS_STYLE, escaped_style, sizeof(escaped_style));
    if (!mimo_voice_alias_to_json_escape(CONFIG_CLOUD_AUDIO_TTS_VOICE,
                                         escaped_voice,
                                         sizeof(escaped_voice))) {
        json_escape(CONFIG_CLOUD_AUDIO_TTS_VOICE, escaped_voice, sizeof(escaped_voice));
    }

#if CONFIG_CLOUD_AUDIO_TTS_PROVIDER_RAW_WAV
    int body_len = snprintf(NULL, 0,
                            "{\"text\":\"%s\",\"voice\":\"%s\",\"format\":\"wav\",\"sample_rate\":16000}",
                            escaped_text, escaped_voice);
#else
    int body_len = snprintf(NULL, 0,
                            "{\"model\":\"%s\",\"messages\":[{\"role\":\"user\",\"content\":\"%s\"},"
                            "{\"role\":\"assistant\",\"content\":\"%s\"}],"
                            "\"audio\":{\"format\":\"wav\",\"voice\":\"%s\"},\"stream\":false}",
                            CONFIG_CLOUD_AUDIO_TTS_MODEL, escaped_style, escaped_text, escaped_voice);
#endif
    char *body = (char *)cloud_audio_malloc(body_len + 1);
    ESP_RETURN_ON_FALSE(body != NULL, ESP_ERR_NO_MEM, TAG, "TTS body allocation failed");
#if CONFIG_CLOUD_AUDIO_TTS_PROVIDER_RAW_WAV
    snprintf(body, body_len + 1,
             "{\"text\":\"%s\",\"voice\":\"%s\",\"format\":\"wav\",\"sample_rate\":16000}",
             escaped_text, escaped_voice);
#else
    snprintf(body, body_len + 1,
             "{\"model\":\"%s\",\"messages\":[{\"role\":\"user\",\"content\":\"%s\"},"
             "{\"role\":\"assistant\",\"content\":\"%s\"}],"
             "\"audio\":{\"format\":\"wav\",\"voice\":\"%s\"},\"stream\":false}",
             CONFIG_CLOUD_AUDIO_TTS_MODEL, escaped_style, escaped_text, escaped_voice);
#endif

    http_buffer_t response = {
        .data = (char *)cloud_audio_calloc(1, CONFIG_CLOUD_AUDIO_MAX_RESPONSE_BYTES),
        .len = 0,
        .capacity = CONFIG_CLOUD_AUDIO_MAX_RESPONSE_BYTES,
    };
    if (response.data == NULL) {
        free(body);
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "calling cloud TTS: %s", CONFIG_CLOUD_AUDIO_TTS_URL);
#if CONFIG_CLOUD_AUDIO_TTS_PROVIDER_MIMO
    esp_err_t err = post_json(CONFIG_CLOUD_AUDIO_TTS_URL, CONFIG_CLOUD_AUDIO_TTS_API_KEY, "api-key", body, &response);
#else
    esp_err_t err = post_json(CONFIG_CLOUD_AUDIO_TTS_URL, CONFIG_CLOUD_AUDIO_TTS_API_KEY, "Authorization", body, &response);
#endif
    free(body);
    if (err == ESP_OK) {
        err = extract_wav_from_response(&response, wav_out, wav_len_out);
    }
    free(response.data);
    return err;
}

static void finish_tts_queue_item(void)
{
    if (s_voice_chain_tts_pending_count > 0) {
        s_voice_chain_tts_pending_count--;
    }
    if (s_voice_chain_tts_pending_count == 0 && s_voice_chain_active) {
        voice_chain_release();
    }
    if (s_tts_pending_count > 0) {
        s_tts_pending_count--;
    }
}

static void tts_worker_task(void *arg)
{
    (void)arg;
    if (s_event_group != NULL) {
        xEventGroupWaitBits(s_event_group, CLOUD_AUDIO_GOT_IP_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    }

    ESP_LOGI(TAG, "TTS queue worker started");
    tts_task_arg_t item;
    while (true) {
        if (xQueueReceive(s_tts_queue, &item, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        uint8_t *wav = NULL;
        size_t wav_len = 0;
        ESP_LOGI(TAG, "TTS queue item started: pending=%d", s_tts_pending_count);
        esp_err_t err = perform_tts_request(item.text, &wav, &wav_len);
        if (err == ESP_OK) {
            wait_for_microphone_capture_idle();
            err = speech_player_play_wav_data(wav, wav_len);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "cloud TTS playback failed: %s", esp_err_to_name(err));
        }
        free(wav);
        finish_tts_queue_item();
    }
}

static void write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)(v >> 8);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static esp_err_t wrap_pcm16_as_wav(uint8_t *pcm, size_t pcm_len, uint32_t sample_rate,
                                   uint8_t **wav_out, size_t *wav_len_out)
{
    ESP_RETURN_ON_FALSE(pcm && pcm_len > 0 && wav_out && wav_len_out, ESP_ERR_INVALID_ARG,
                        TAG, "invalid PCM WAV wrap args");
    const size_t wav_len = 44 + pcm_len;
    uint8_t *wav = (uint8_t *)cloud_audio_malloc(wav_len);
    ESP_RETURN_ON_FALSE(wav != NULL, ESP_ERR_NO_MEM, TAG, "PCM WAV allocation failed");

    memcpy(wav, "RIFF", 4);
    write_le32(wav + 4, (uint32_t)(36 + pcm_len));
    memcpy(wav + 8, "WAVEfmt ", 8);
    write_le32(wav + 16, 16);
    write_le16(wav + 20, 1);
    write_le16(wav + 22, 1);
    write_le32(wav + 24, sample_rate);
    write_le32(wav + 28, sample_rate * 2);
    write_le16(wav + 32, 2);
    write_le16(wav + 34, 16);
    memcpy(wav + 36, "data", 4);
    write_le32(wav + 40, (uint32_t)pcm_len);
    memcpy(wav + 44, pcm, pcm_len);

    *wav_out = wav;
    *wav_len_out = wav_len;
    return ESP_OK;
}

static esp_err_t build_wav_from_pcm(const int16_t *pcm, size_t samples, uint8_t **wav_out, size_t *wav_len_out)
{
    ESP_RETURN_ON_FALSE(pcm && samples > 0 && wav_out && wav_len_out, ESP_ERR_INVALID_ARG, TAG, "invalid PCM");
    const uint32_t data_bytes = samples * sizeof(int16_t);
    const size_t wav_len = 44 + data_bytes;
    uint8_t *wav = (uint8_t *)cloud_audio_malloc(wav_len);
    ESP_RETURN_ON_FALSE(wav != NULL, ESP_ERR_NO_MEM, TAG, "WAV allocation failed");
    memcpy(wav, "RIFF", 4);
    write_le32(wav + 4, 36 + data_bytes);
    memcpy(wav + 8, "WAVEfmt ", 8);
    write_le32(wav + 16, 16);
    write_le16(wav + 20, 1);
    write_le16(wav + 22, 1);
    write_le32(wav + 24, CONFIG_VOICE_INPUT_SAMPLE_RATE);
    write_le32(wav + 28, CONFIG_VOICE_INPUT_SAMPLE_RATE * 2);
    write_le16(wav + 32, 2);
    write_le16(wav + 34, 16);
    memcpy(wav + 36, "data", 4);
    write_le32(wav + 40, data_bytes);
    memcpy(wav + 44, pcm, data_bytes);
    *wav_out = wav;
    *wav_len_out = wav_len;
    return ESP_OK;
}

static esp_err_t base64_encode_alloc(const uint8_t *input, size_t input_len, char **out)
{
    ESP_RETURN_ON_FALSE(input && input_len > 0 && out, ESP_ERR_INVALID_ARG, TAG, "invalid base64 encode args");
    *out = NULL;
    size_t needed = 0;
    int ret = mbedtls_base64_encode(NULL, 0, &needed, input, input_len);
    if (ret != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL || needed == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    char *buffer = (char *)cloud_audio_malloc(needed + 1);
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

static esp_err_t extract_mimo_asr_text(const http_buffer_t *response, char **text_out)
{
    ESP_RETURN_ON_FALSE(response && response->data && text_out, ESP_ERR_INVALID_ARG, TAG, "invalid ASR response args");
    *text_out = NULL;

    cJSON *root = cJSON_Parse(response->data);
    if (root == NULL) {
        ESP_LOGW(TAG, "ASR response is not JSON");
        return ESP_ERR_INVALID_RESPONSE;
    }

    const cJSON *choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
    const cJSON *first = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : NULL;
    const cJSON *message = first ? cJSON_GetObjectItemCaseSensitive(first, "message") : NULL;
    const cJSON *content = message ? cJSON_GetObjectItemCaseSensitive(message, "content") : NULL;
    const char *text = cJSON_IsString(content) ? content->valuestring : NULL;
    if (text == NULL) {
        text = find_string_field_recursive(root, "text");
    }
    if (text == NULL) {
        text = find_string_field_recursive(root, "transcript");
    }
    if (text == NULL) {
        ESP_LOGW(TAG, "ASR response JSON has no recognized text");
        cJSON_Delete(root);
        return ESP_ERR_NOT_FOUND;
    }

    *text_out = strdup(text);
    cJSON_Delete(root);
    return *text_out ? ESP_OK : ESP_ERR_NO_MEM;
}

static const char *find_wake_phrase(const char *text)
{
    if (text == NULL || text[0] == '\0' || CONFIG_CLOUD_AUDIO_WAKE_PHRASE[0] == '\0') {
        return NULL;
    }
    return strstr(text, CONFIG_CLOUD_AUDIO_WAKE_PHRASE);
}

typedef enum {
    MIC_TRANSCRIPT_IGNORE = 0,
    MIC_TRANSCRIPT_STRONG_WAKE,
    MIC_TRANSCRIPT_QUESTION,
} mic_transcript_intent_t;

static bool contains_token(const char *text, const char *token)
{
    return text && token && token[0] != '\0' && strstr(text, token) != NULL;
}

static const char *find_strong_question_phrase(const char *text, size_t *phrase_len)
{
    if (phrase_len) {
        *phrase_len = 0;
    }
    if (text == NULL || text[0] == '\0') {
        return NULL;
    }

    const char *configured = find_wake_phrase(text);
    if (configured) {
        if (phrase_len) {
            *phrase_len = strlen(CONFIG_CLOUD_AUDIO_WAKE_PHRASE);
        }
        return configured;
    }

    static const char *const phrases[] = {
        "\u6211\u60f3\u95ee",
        "\u8bf7\u95ee",
        "\u95ee\u4e00\u4e0b",
        "\u5e2e\u6211\u770b\u770b",
        "\u5e2e\u6211\u770b\u4e00\u4e0b",
    };
    for (size_t i = 0; i < sizeof(phrases) / sizeof(phrases[0]); i++) {
        const char *pos = strstr(text, phrases[i]);
        if (pos) {
            if (phrase_len) {
                *phrase_len = strlen(phrases[i]);
            }
            return pos;
        }
    }
    return NULL;
}

static bool transcript_is_short_casual_noise(const char *text)
{
    if (text == NULL) {
        return true;
    }
    const size_t len = strlen(text);
    if (len == 0) {
        return true;
    }
    if (len > 18) {
        return false;
    }

    static const char *const noises[] = {
        "\u55ef",
        "\u554a",
        "\u54e6",
        "\u597d\u5427",
        "\u7b97\u4e86",
        "\u6ca1\u4e8b",
        "yeah",
        "ok",
        "okay",
    };
    for (size_t i = 0; i < sizeof(noises) / sizeof(noises[0]); i++) {
        if (contains_token(text, noises[i])) {
            return true;
        }
    }
    return false;
}

static mic_transcript_intent_t classify_mic_transcript(const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return MIC_TRANSCRIPT_IGNORE;
    }
    if (find_strong_question_phrase(text, NULL) != NULL) {
        return MIC_TRANSCRIPT_STRONG_WAKE;
    }
    if (transcript_is_short_casual_noise(text)) {
        return MIC_TRANSCRIPT_IGNORE;
    }

    static const char *const question_tokens[] = {
        "\u4ec0\u4e48",
        "\u4e3a\u4ec0\u4e48",
        "\u600e\u4e48",
        "\u54ea\u91cc",
        "\u54ea\u4e2a",
        "\u80fd\u4e0d\u80fd",
        "\u53ef\u4ee5\u5417",
        "\u662f\u4e0d\u662f",
        "\u600e\u4e48\u529e",
        "\u591a\u5c11",
        "\u51e0",
        "\u5417",
        "\u5462",
        "?",
        "\uff1f",
        "\u4e3a\u6211\u4ecb\u7ecd",
        "\u7ed9\u6211\u4ecb\u7ecd",
        "\u5e2e\u6211\u4ecb\u7ecd",
        "\u8bf7\u4ecb\u7ecd",
        "\u4ecb\u7ecd\u4e0b",
        "\u4ecb\u7ecd\u4e00\u4e0b",
        "\u4ecb\u7ecd\u4ecb\u7ecd",
        "\u8bf4\u660e\u4e00\u4e0b",
        "\u8bf4\u660e\u4e0b",
        "\u8bf7\u8bf4\u660e",
        "\u8bb2\u89e3\u4e00\u4e0b",
        "\u8bb2\u89e3\u4e0b",
        "\u89e3\u91ca\u4e00\u4e0b",
        "\u89e3\u91ca\u4e0b",
        "\u8bb2\u8bb2",
        "\u8bf4\u8bf4",
        "\u770b\u770b",
        "\u5e2e\u6211\u770b",
        "\u5e2e\u6211\u770b\u770b",
        "\u5e2e\u6211\u770b\u4e00\u4e0b",
        "\u770b\u4e00\u4e0b",
        "\u5e2e\u6211\u5224\u65ad",
    };
    for (size_t i = 0; i < sizeof(question_tokens) / sizeof(question_tokens[0]); i++) {
        if (contains_token(text, question_tokens[i])) {
            return MIC_TRANSCRIPT_QUESTION;
        }
    }
    return MIC_TRANSCRIPT_IGNORE;
}

static char *copy_question_from_transcript(const char *text, mic_transcript_intent_t *intent_out)
{
    mic_transcript_intent_t intent = classify_mic_transcript(text);
    if (intent_out) {
        *intent_out = intent;
    }
    if (intent == MIC_TRANSCRIPT_IGNORE) {
        return NULL;
    }

    size_t phrase_len = 0;
    const char *wake = find_strong_question_phrase(text, &phrase_len);
    const char *question = (wake != NULL) ? wake + phrase_len : text;
    while (*question == ' ' || *question == '\t' || *question == ':' || *question == ',' ||
           *question == '?' || *question == '!') {
        question++;
    }
    if (question[0] == '\0') {
        question = text;
    }
    return strdup(question);
}

static bool mic_question_needs_vision(const char *question)
{
    if (question == NULL || question[0] == '\0') {
        return false;
    }

    static const char *const vision_tokens[] = {
        "\u524d\u9762",
        "\u524d\u65b9",
        "\u5468\u56f4",
        "\u56db\u5468",
        "\u753b\u9762",
        "\u73af\u5883",
        "\u8fd9\u662f\u4ec0\u4e48",
        "\u90a3\u662f\u4ec0\u4e48",
        "\u6709\u6ca1\u6709",
        "\u6709\u4ec0\u4e48",
        "\u770b\u5230",
        "\u770b\u89c1",
        "\u770b\u770b",
        "\u770b\u4e00\u4e0b",
        "\u5e2e\u6211\u770b",
        "\u5e2e\u6211\u770b\u770b",
        "\u5e2e\u6211\u770b\u4e00\u4e0b",
        "\u4ecb\u7ecd",
        "\u4ecb\u7ecd\u4e00\u4e0b",
        "\u8bf4\u660e",
        "\u8bb2\u89e3",
        "\u969c\u788d",
        "\u884c\u4eba",
        "\u8f66\u8f86",
        "\u7ea2\u7eff\u706f",
        "\u8def\u51b5",
    };
    for (size_t i = 0; i < sizeof(vision_tokens) / sizeof(vision_tokens[0]); i++) {
        if (contains_token(question, vision_tokens[i])) {
            return true;
        }
    }
    return false;
}

static void queue_voice_chain_tts_and_finish(const char *text)
{
    const cloud_audio_tts_request_t request = {
        .text = text && text[0] ? text : "\u6211\u6ca1\u6709\u7406\u89e3\u60a8\u7684\u610f\u601d\uff0c\u80fd\u518d\u8bf4\u4e00\u904d\u5417",
    };
    esp_err_t speak_ret = cloud_audio_speak_text_async(&request);
    if (speak_ret != ESP_OK) {
        ESP_LOGW(TAG, "queue voice chain TTS failed: %s", esp_err_to_name(speak_ret));
        voice_chain_release();
    } else {
        s_voice_chain_tts_pending_count++;
    }
}

static void mic_llm_response_cb(esp_err_t err, const char *answer, void *user_ctx)
{
    (void)user_ctx;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "microphone LLM answer failed: %s", esp_err_to_name(err));
        queue_voice_chain_tts_and_finish("\u62b1\u6b49\uff0c\u6211\u73b0\u5728\u6ca1\u80fd\u751f\u6210\u56de\u7b54\uff0c\u8bf7\u518d\u95ee\u4e00\u6b21\u3002");
        return;
    }

    ESP_LOGI(TAG, "microphone LLM answer: %s", answer && answer[0] ? answer : "(empty)");
    queue_voice_chain_tts_and_finish(answer && answer[0] ? answer : "\u6211\u8fd8\u6ca1\u6709\u60f3\u597d\u600e\u4e48\u56de\u7b54\uff0c\u8bf7\u518d\u95ee\u4e00\u6b21\u3002");
}

static void mic_vision_response_cb(esp_err_t err, const char *answer, void *user_ctx)
{
    (void)user_ctx;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "microphone vision answer failed: %s", esp_err_to_name(err));
        queue_voice_chain_tts_and_finish("\u6211\u73b0\u5728\u8fd8\u770b\u4e0d\u5230\u6e05\u6670\u753b\u9762\uff0c\u8bf7\u7a0d\u540e\u518d\u8bd5\u3002");
        return;
    }

    ESP_LOGI(TAG, "microphone vision answer: %s", answer && answer[0] ? answer : "(empty)");
    queue_voice_chain_tts_and_finish(answer && answer[0] ? answer : "\u6211\u770b\u5230\u4e86\u753b\u9762\uff0c\u4f46\u6ca1\u6709\u5f97\u5230\u6709\u6548\u56de\u7b54\u3002");
}

static void submit_mic_transcript_to_llm(const char *text, bool prompt_on_missing_wake)
{
    if (text == NULL || text[0] == '\0') {
        return;
    }

    mic_transcript_intent_t intent = MIC_TRANSCRIPT_IGNORE;
    char *question = copy_question_from_transcript(text, &intent);
    if (question == NULL) {
        ESP_LOGI(TAG, "microphone transcript ignored because it is not a question");
        if (prompt_on_missing_wake) {
            queue_voice_chain_tts_and_finish("\u6211\u542c\u5230\u4e86\uff0c\u4f46\u4e0d\u786e\u5b9a\u4f60\u60f3\u95ee\u4ec0\u4e48\u3002\u8bf7\u8bf4\u6211\u60f3\u95ee\uff0c\u7136\u540e\u8bf4\u95ee\u9898\u3002");
        } else {
            voice_chain_release();
        }
        return;
    }
    ESP_LOGI(TAG, "microphone transcript accepted: intent=%s",
             intent == MIC_TRANSCRIPT_STRONG_WAKE ? "strong_wake" : "question");

    if (mic_question_needs_vision(question)) {
        char vision_question[512];
        snprintf(vision_question, sizeof(vision_question),
                 "%s\n\n"
                 "Please answer based on the current camera image. If safety is involved, "
                 "give a clear action first, then briefly describe key objects or obstacles.",
                 question);
        esp_err_t vision_ret =
            cloud_vision_ask_current_frame_callback_async(vision_question, mic_vision_response_cb, NULL);
        free(question);
        if (vision_ret != ESP_OK) {
            ESP_LOGW(TAG, "queue microphone vision question failed: %s", esp_err_to_name(vision_ret));
            queue_voice_chain_tts_and_finish("\u73b0\u5728\u8fd8\u6ca1\u6709\u53ef\u7528\u7684\u76f8\u673a\u753b\u9762\uff0c\u8bf7\u7a0d\u540e\u518d\u8bd5\u3002");
        }
        return;
    }

    char context[640];
    speech_semantics_get_recent_context(context, sizeof(context));
    char prompt[1280];
    snprintf(prompt, sizeof(prompt),
             "User voice question: %s\n\n"
             "Recent device observation log: %s\n\n"
             "Please infer the user environment from the observation log. If the log is unrelated, answer the user question first. "
             "If travel safety is involved, give a clear action first, then briefly explain. "
             "If you do not understand, ask the user in Chinese to repeat the question. "
             "Never mention model failures, empty model output, JSON, HTTP, or internal errors.",
             question,
             context);

    const cloud_llm_request_t request = {
        .prompt = prompt,
        .callback = mic_llm_response_cb,
        .user_ctx = NULL,
    };
    esp_err_t ret = cloud_llm_submit_text_async(&request);
    free(question);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "queue microphone transcript to LLM failed: %s", esp_err_to_name(ret));
        queue_voice_chain_tts_and_finish("\u95ee\u9898\u5df2\u6536\u5230\uff0c\u4f46\u6682\u65f6\u65e0\u6cd5\u63d0\u4ea4\u7ed9\u5927\u6a21\u578b\uff0c\u8bf7\u518d\u8bd5\u4e00\u6b21\u3002");
    }
}


static esp_err_t pcm_buffer_reserve(pcm_buffer_t *buffer, size_t needed)
{
    ESP_RETURN_ON_FALSE(buffer, ESP_ERR_INVALID_ARG, TAG, "missing PCM buffer");
    if (needed <= buffer->capacity) {
        return ESP_OK;
    }
    size_t new_capacity = buffer->capacity > 0 ? buffer->capacity : 1024;
    while (new_capacity < needed) {
        new_capacity *= 2;
    }
    int16_t *new_data = (int16_t *)cloud_audio_realloc(buffer->data, new_capacity * sizeof(int16_t));
    ESP_RETURN_ON_FALSE(new_data != NULL, ESP_ERR_NO_MEM, TAG, "PCM buffer allocation failed");
    buffer->data = new_data;
    buffer->capacity = new_capacity;
    return ESP_OK;
}

static uint32_t pcm_mean_abs(const int16_t *samples, size_t sample_count)
{
    if (samples == NULL || sample_count == 0) {
        return 0;
    }
    uint64_t sum = 0;
    for (size_t i = 0; i < sample_count; i++) {
        int32_t v = samples[i];
        sum += (uint32_t)(v < 0 ? -v : v);
    }
    return (uint32_t)(sum / sample_count);
}

static esp_err_t record_pcm_fixed(uint32_t duration_ms, pcm_buffer_t *buffer)
{
    ESP_RETURN_ON_FALSE(buffer, ESP_ERR_INVALID_ARG, TAG, "missing PCM output");
    const size_t sample_count = ((size_t)CONFIG_VOICE_INPUT_SAMPLE_RATE * duration_ms) / 1000;
    ESP_RETURN_ON_ERROR(pcm_buffer_reserve(buffer, buffer->samples + sample_count), TAG, "reserve fixed PCM failed");

    size_t total_read = 0;
    while (total_read < sample_count) {
        size_t samples_read = 0;
        size_t remaining = sample_count - total_read;
        size_t chunk = remaining > 512 ? 512 : remaining;
        esp_err_t err = voice_input_read(buffer->data + buffer->samples + total_read,
                                         chunk,
                                         &samples_read,
                                         1000);
        if (err != ESP_OK) {
            return err;
        }
        total_read += samples_read;
    }
    buffer->samples += total_read;
    return ESP_OK;
}

static esp_err_t record_pcm_until_silence(pcm_buffer_t *buffer)
{
    ESP_RETURN_ON_FALSE(buffer, ESP_ERR_INVALID_ARG, TAG, "missing PCM output");
    const size_t chunk_samples = 512;
    const uint32_t chunk_ms = (uint32_t)((chunk_samples * 1000U) / CONFIG_VOICE_INPUT_SAMPLE_RATE);
    uint32_t silence_ms = 0;
    uint32_t recorded_ms = 0;

    while (recorded_ms < CONFIG_CLOUD_AUDIO_WAKE_LISTEN_MAX_EXTRA_MS) {
        ESP_RETURN_ON_ERROR(pcm_buffer_reserve(buffer, buffer->samples + chunk_samples),
                            TAG, "reserve silence PCM failed");
        size_t samples_read = 0;
        esp_err_t err = voice_input_read(buffer->data + buffer->samples,
                                         chunk_samples,
                                         &samples_read,
                                         1000);
        if (err != ESP_OK) {
            return err;
        }
        uint32_t mean_abs = pcm_mean_abs(buffer->data + buffer->samples, samples_read);
        buffer->samples += samples_read;
        uint32_t elapsed_ms = samples_read > 0
                                  ? (uint32_t)((samples_read * 1000U) / CONFIG_VOICE_INPUT_SAMPLE_RATE)
                                  : chunk_ms;
        recorded_ms += elapsed_ms;
        if (mean_abs < CONFIG_CLOUD_AUDIO_WAKE_LISTEN_SILENCE_THRESHOLD) {
            silence_ms += elapsed_ms;
            if (silence_ms >= CONFIG_CLOUD_AUDIO_WAKE_LISTEN_SILENCE_MS) {
                ESP_LOGI(TAG, "auto wake continuation stopped after silence: extra_ms=%u", (unsigned)recorded_ms);
                return ESP_OK;
            }
        } else {
            silence_ms = 0;
        }
    }
    ESP_LOGI(TAG, "auto wake continuation reached max extra duration: extra_ms=%u", (unsigned)recorded_ms);
    return ESP_OK;
}

static esp_err_t perform_asr_from_pcm(const int16_t *pcm, size_t samples, char **text_out)
{
    ESP_RETURN_ON_FALSE(text_out, ESP_ERR_INVALID_ARG, TAG, "missing text_out");
    *text_out = NULL;
    if (CONFIG_CLOUD_AUDIO_MIC_UPLOAD_URL[0] == '\0') {
        ESP_LOGW(TAG, "CLOUD_AUDIO_MIC_UPLOAD_URL is empty; configure it locally with idf.py menuconfig");
        return ESP_ERR_INVALID_STATE;
    }
    if (CONFIG_CLOUD_AUDIO_MIC_UPLOAD_API_KEY[0] == '\0') {
        ESP_LOGW(TAG, "CLOUD_AUDIO_MIC_UPLOAD_API_KEY is empty; configure it locally with idf.py menuconfig");
        return ESP_ERR_INVALID_STATE;
    }

    runtime_gate_wait_cloud_allowed();

    uint8_t *wav = NULL;
    size_t wav_len = 0;
    esp_err_t err = build_wav_from_pcm(pcm, samples, &wav, &wav_len);
    ESP_RETURN_ON_ERROR(err, TAG, "build WAV failed");

    char *audio_b64 = NULL;
    err = base64_encode_alloc(wav, wav_len, &audio_b64);
    free(wav);
    ESP_RETURN_ON_ERROR(err, TAG, "encode WAV failed");

    int body_len = snprintf(NULL, 0,
                            "{\"model\":\"%s\",\"messages\":[{\"role\":\"user\",\"content\":["
                            "{\"type\":\"input_audio\",\"input_audio\":{\"data\":\"%s\",\"format\":\"wav\"}}]}],"
                            "\"stream\":false}",
                            CONFIG_CLOUD_AUDIO_MIC_ASR_MODEL, audio_b64);
    char *body = (char *)cloud_audio_malloc(body_len + 1);
    if (!body) {
        free(audio_b64);
        return ESP_ERR_NO_MEM;
    }
    snprintf(body, body_len + 1,
             "{\"model\":\"%s\",\"messages\":[{\"role\":\"user\",\"content\":["
             "{\"type\":\"input_audio\",\"input_audio\":{\"data\":\"%s\",\"format\":\"wav\"}}]}],"
             "\"stream\":false}",
             CONFIG_CLOUD_AUDIO_MIC_ASR_MODEL, audio_b64);
    free(audio_b64);

    http_buffer_t response = {
        .data = (char *)cloud_audio_calloc(1, CONFIG_CLOUD_AUDIO_MAX_RESPONSE_BYTES),
        .len = 0,
        .capacity = CONFIG_CLOUD_AUDIO_MAX_RESPONSE_BYTES,
    };
    if (!response.data) {
        free(body);
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "calling cloud ASR: %s model=%s samples=%u", CONFIG_CLOUD_AUDIO_MIC_UPLOAD_URL,
             CONFIG_CLOUD_AUDIO_MIC_ASR_MODEL, (unsigned)samples);
    err = post_json(CONFIG_CLOUD_AUDIO_MIC_UPLOAD_URL, CONFIG_CLOUD_AUDIO_MIC_UPLOAD_API_KEY, "api-key", body, &response);
    free(body);
    if (err == ESP_OK) {
        err = extract_mimo_asr_text(&response, text_out);
    }
    free(response.data);
    return err;
}

static esp_err_t perform_record_upload(uint32_t duration_ms, char **text_out)
{
    ESP_RETURN_ON_FALSE(text_out, ESP_ERR_INVALID_ARG, TAG, "missing text_out");
    *text_out = NULL;

    runtime_gate_wait_yolo_warmup_done();

    pcm_buffer_t pcm = {0};
    wait_for_speech_idle_before_capture();
    ESP_RETURN_ON_ERROR(voice_input_start(), TAG, "start microphone failed");
    s_microphone_capture_active = true;
    esp_err_t err = record_pcm_fixed(duration_ms, &pcm);
    voice_input_stop();
    s_microphone_capture_active = false;
    if (err != ESP_OK) {
        free(pcm.data);
        return err;
    }

    err = perform_asr_from_pcm(pcm.data, pcm.samples, text_out);
    free(pcm.data);
    return err;
}

static esp_err_t perform_auto_wake_record_upload(char **text_out)
{
    ESP_RETURN_ON_FALSE(text_out, ESP_ERR_INVALID_ARG, TAG, "missing text_out");
    *text_out = NULL;

    runtime_gate_wait_yolo_warmup_done();

    pcm_buffer_t pcm = {0};
    char *probe_text = NULL;
    wait_for_speech_idle_before_capture();
    ESP_RETURN_ON_ERROR(voice_input_start(), TAG, "start microphone failed");
    s_microphone_capture_active = true;
    esp_err_t err = record_pcm_fixed(CONFIG_CLOUD_AUDIO_WAKE_LISTEN_RECORD_MS, &pcm);
    voice_input_stop();
    s_microphone_capture_active = false;
    if (err != ESP_OK) {
        free(pcm.data);
        return err;
    }

    err = perform_asr_from_pcm(pcm.data, pcm.samples, &probe_text);
    if (err != ESP_OK) {
        free(pcm.data);
        return err;
    }
    ESP_LOGI(TAG, "auto wake probe transcript: %s", probe_text && probe_text[0] ? probe_text : "(empty)");
    const mic_transcript_intent_t probe_intent = classify_mic_transcript(probe_text);
    if (probe_intent == MIC_TRANSCRIPT_QUESTION) {
        ESP_LOGI(TAG, "question detected without wake phrase; submitting directly");
        *text_out = probe_text;
        free(pcm.data);
        return ESP_OK;
    }
    if (probe_intent != MIC_TRANSCRIPT_STRONG_WAKE) {
        free(probe_text);
        *text_out = NULL;
        free(pcm.data);
        return ESP_OK;
    }
    free(probe_text);

    ESP_LOGI(TAG, "wake phrase detected; continuing recording until %d ms silence",
             CONFIG_CLOUD_AUDIO_WAKE_LISTEN_SILENCE_MS);
    wait_for_speech_idle_before_capture();
    ESP_RETURN_ON_ERROR(voice_input_start(), TAG, "restart microphone for wake continuation failed");
    s_microphone_capture_active = true;
    err = record_pcm_until_silence(&pcm);
    voice_input_stop();
    s_microphone_capture_active = false;
    if (err != ESP_OK) {
        free(pcm.data);
        return err;
    }

    err = perform_asr_from_pcm(pcm.data, pcm.samples, text_out);
    free(pcm.data);
    return err;
}

static void record_task(void *arg)
{
    record_task_arg_t *task_arg = (record_task_arg_t *)arg;
    char *text = NULL;
    esp_err_t err = perform_record_upload(task_arg->duration_ms, &text);
    if (task_arg->callback) {
        task_arg->callback(err, text, task_arg->user_ctx);
    }
#if CONFIG_CLOUD_AUDIO_FORWARD_TRANSCRIPT_TO_LLM
    if (err == ESP_OK && text != NULL && text[0] != '\0') {
        submit_mic_transcript_to_llm(text, task_arg->prompt_on_missing_wake);
    } else if (err == ESP_OK) {
        queue_voice_chain_tts_and_finish("\u6211\u6ca1\u6709\u542c\u6e05\uff0c\u8bf7\u518d\u8bf4\u4e00\u904d\u3002");
    } else {
        queue_voice_chain_tts_and_finish("\u5f55\u97f3\u8bc6\u522b\u5931\u8d25\uff0c\u8bf7\u518d\u8bd5\u4e00\u6b21\u3002");
    }
#elif CONFIG_CLOUD_AUDIO_FORWARD_TRANSCRIPT_TO_ASSISTANT
    if (err == ESP_OK && text != NULL && text[0] != '\0') {
        voice_assistant_submit_text_question(text);
    }
    voice_chain_release();
#else
    voice_chain_release();
#endif
    free(text);
    free(task_arg);
    vTaskDelete(NULL);
}


#if CONFIG_CLOUD_AUDIO_ENABLE_MIC_UPLOAD && CONFIG_CLOUD_AUDIO_ENABLE_AUTO_WAKE_LISTEN
static bool try_begin_voice_chain(void)
{
    if (s_voice_chain_active) {
        return false;
    }
    s_voice_chain_active = true;
    return true;
}

static void auto_wake_listen_task(void *arg)
{
    (void)arg;
    if (s_event_group != NULL) {
        xEventGroupWaitBits(s_event_group, CLOUD_AUDIO_GOT_IP_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    }
    runtime_gate_wait_yolo_warmup_done();
    ESP_LOGI(TAG, "auto wake listening started: phrase=%s record_ms=%d interval_ms=%d",
             CONFIG_CLOUD_AUDIO_WAKE_PHRASE,
             CONFIG_CLOUD_AUDIO_WAKE_LISTEN_RECORD_MS,
             CONFIG_CLOUD_AUDIO_WAKE_LISTEN_INTERVAL_MS);

    while (true) {
        if (CONFIG_CLOUD_AUDIO_MIC_UPLOAD_API_KEY[0] == '\0' || CONFIG_CLOUD_AUDIO_MIC_UPLOAD_URL[0] == '\0') {
            ESP_LOGW(TAG, "auto wake listening disabled until ASR URL/API key is configured");
            vTaskDelay(pdMS_TO_TICKS(10000));
            continue;
        }
        if (!try_begin_voice_chain()) {
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        char *text = NULL;
        esp_err_t err = perform_auto_wake_record_upload(&text);
        if (err == ESP_OK && text != NULL && text[0] != '\0') {
            ESP_LOGI(TAG, "auto wake ASR transcript: %s", text);
            if (classify_mic_transcript(text) != MIC_TRANSCRIPT_IGNORE) {
                submit_mic_transcript_to_llm(text, false);
            } else {
                ESP_LOGI(TAG, "auto wake transcript ignored because it is not a question");
                voice_chain_release();
            }
        } else {
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "auto wake ASR failed: %s", esp_err_to_name(err));
            }
            voice_chain_release();
        }
        free(text);
        vTaskDelay(pdMS_TO_TICKS(CONFIG_CLOUD_AUDIO_WAKE_LISTEN_INTERVAL_MS));
    }
}

static void start_auto_wake_listen_task(void)
{
    if (s_auto_wake_listen_task_started) {
        return;
    }
    BaseType_t ret = xTaskCreate(auto_wake_listen_task, "auto_wake_asr", 8192, NULL, 3, NULL);
    if (ret == pdPASS) {
        s_auto_wake_listen_task_started = true;
    } else {
        ESP_LOGW(TAG, "failed to create auto wake listening task");
    }
}
#endif

#if CONFIG_CLOUD_AUDIO_ENABLE_MIC_BOOT_TEST
static void boot_record_cb(esp_err_t err, const char *text, void *user_ctx)
{
    (void)user_ctx;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "microphone boot upload failed: %s", esp_err_to_name(err));
        return;
    }
    char escaped[384];
    char detail[448];
    json_escape(text ? text : "", escaped, sizeof(escaped));
    snprintf(detail, sizeof(detail), "{\"text\":\"%s\",\"source\":\"mic_upload_boot_test\"}", escaped);
    ESP_LOGI(TAG, "microphone boot upload text: %s", escaped);
    speech_player_emit_event("voice_upload_result", detail);
}
#endif

esp_err_t cloud_audio_init(void)
{
#if CONFIG_CLOUD_AUDIO_ENABLE
    s_initialized = true;
    if (s_event_group == NULL) {
        s_event_group = xEventGroupCreate();
        ESP_RETURN_ON_FALSE(s_event_group != NULL, ESP_ERR_NO_MEM, TAG, "event group allocation failed");
    }
    if (s_tts_queue == NULL) {
        s_tts_queue = xQueueCreate(CLOUD_AUDIO_TTS_QUEUE_DEPTH, sizeof(tts_task_arg_t));
        ESP_RETURN_ON_FALSE(s_tts_queue != NULL, ESP_ERR_NO_MEM, TAG, "TTS queue allocation failed");
    }
    if (s_tts_worker_task == NULL) {
        BaseType_t task_ret = xTaskCreate(tts_worker_task,
                                          "cloud_tts_q",
                                          CLOUD_AUDIO_TTS_TASK_STACK_SIZE,
                                          NULL,
                                          CLOUD_AUDIO_TTS_TASK_PRIORITY,
                                          &s_tts_worker_task);
        ESP_RETURN_ON_FALSE(task_ret == pdPASS, ESP_ERR_NO_MEM, TAG, "create TTS queue worker failed");
    }
    esp_err_t register_ret = cloud_audio_register_ip_handler();
    if (register_ret != ESP_OK && register_ret != ESP_ERR_INVALID_STATE) {
        return register_ret;
    }
    speech_player_register_event_handler(speech_event_handler, NULL);
    ESP_LOGI(TAG, "cloud audio client ready");
#if CONFIG_CLOUD_AUDIO_ENABLE_TTS_BOOT_TEST
    const cloud_audio_tts_request_t tts_request = {
        .text = CONFIG_CLOUD_AUDIO_TTS_BOOT_TEST_TEXT,
    };
    esp_err_t tts_ret = cloud_audio_speak_text_async(&tts_request);
    if (tts_ret != ESP_OK) {
        ESP_LOGW(TAG, "failed to queue boot TTS test: %s", esp_err_to_name(tts_ret));
    }
#endif

#if CONFIG_CLOUD_AUDIO_ENABLE_MIC_BOOT_TEST
    const cloud_audio_record_request_t request = {
        .duration_ms = CONFIG_CLOUD_AUDIO_MIC_RECORD_MS,
        .callback = boot_record_cb,
        .user_ctx = NULL,
    };
    esp_err_t ret = cloud_audio_record_and_upload_async(&request);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "failed to queue microphone boot upload: %s", esp_err_to_name(ret));
    }
#endif
#if CONFIG_CLOUD_AUDIO_ENABLE_MIC_UPLOAD && CONFIG_CLOUD_AUDIO_ENABLE_AUTO_WAKE_LISTEN
    start_auto_wake_listen_task();
#endif
#endif
    return ESP_OK;
}

esp_err_t cloud_audio_speak_text_async(const cloud_audio_tts_request_t *request)
{
#if CONFIG_CLOUD_AUDIO_ENABLE_TTS_PLAYBACK
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "cloud audio is not initialized");
    ESP_RETURN_ON_FALSE(request && request->text && request->text[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty TTS request");
    ESP_RETURN_ON_FALSE(s_tts_queue != NULL, ESP_ERR_INVALID_STATE, TAG, "TTS queue is not ready");
    tts_task_arg_t item = {0};
    strlcpy(item.text, request->text, sizeof(item.text));
    s_tts_pending_count++;
    if (xQueueSend(s_tts_queue, &item, 0) != pdTRUE) {
        if (s_tts_pending_count > 0) {
            s_tts_pending_count--;
        }
        ESP_LOGW(TAG, "TTS queue full, dropping newest request");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "queued cloud TTS: pending=%d", s_tts_pending_count);
    return ESP_OK;
#else
    (void)request;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t cloud_audio_record_and_upload_async(const cloud_audio_record_request_t *request)
{
#if CONFIG_CLOUD_AUDIO_ENABLE_MIC_UPLOAD
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "cloud audio is not initialized");
    if (s_voice_chain_active || speech_player_is_busy()) {
        ESP_LOGW(TAG, "voice chain is busy or speech playback is active; ignoring new microphone request");
        return ESP_ERR_INVALID_RESPONSE;
    }
    s_voice_chain_active = true;
    record_task_arg_t *task_arg = (record_task_arg_t *)calloc(1, sizeof(record_task_arg_t));
    if (task_arg == NULL) {
        voice_chain_release();
        return ESP_ERR_NO_MEM;
    }
    task_arg->duration_ms = request && request->duration_ms > 0 ? request->duration_ms : CONFIG_CLOUD_AUDIO_MIC_RECORD_MS;
    task_arg->callback = request ? request->callback : NULL;
    task_arg->user_ctx = request ? request->user_ctx : NULL;
    task_arg->prompt_on_missing_wake = true;
    if (xTaskCreate(record_task, "cloud_mic", 8192, task_arg, 4, NULL) != pdPASS) {
        free(task_arg);
        voice_chain_release();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
#else
    (void)request;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}
