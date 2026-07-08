#include "cloud_audio.h"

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
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "sdkconfig.h"
#include "speech_player.h"
#include "voice_assistant.h"
#include "voice_input.h"

static const char *TAG = "cloud_audio";
static const EventBits_t CLOUD_AUDIO_GOT_IP_BIT = BIT0;
static bool s_initialized;
static bool s_ip_handler_registered;
static EventGroupHandle_t s_event_group;

#ifndef CONFIG_CLOUD_AUDIO_HTTP_TIMEOUT_MS
#define CONFIG_CLOUD_AUDIO_HTTP_TIMEOUT_MS 45000
#endif
#ifndef CONFIG_CLOUD_AUDIO_MAX_RESPONSE_BYTES
#define CONFIG_CLOUD_AUDIO_MAX_RESPONSE_BYTES 262144
#endif
#ifndef CONFIG_CLOUD_AUDIO_MIC_RECORD_MS
#define CONFIG_CLOUD_AUDIO_MIC_RECORD_MS 3000
#endif

typedef struct {
    char *data;
    int len;
    int capacity;
} http_buffer_t;

typedef struct {
    char text[384];
} tts_task_arg_t;

typedef struct {
    uint32_t duration_ms;
    cloud_audio_text_cb_t callback;
    void *user_ctx;
} record_task_arg_t;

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
    esp_err_t err = esp_http_client_perform(client);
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

static esp_err_t decode_wav_base64(const char *audio_b64, uint8_t **wav_out, size_t *wav_len_out)
{
    esp_err_t err = audio_b64 ? base64_decode_alloc(audio_b64, wav_out, wav_len_out) : ESP_ERR_NOT_FOUND;
    ESP_RETURN_ON_ERROR(err, TAG, "decode TTS audio failed");
    if (*wav_len_out < 44 || memcmp(*wav_out, "RIFF", 4) != 0) {
        free(*wav_out);
        *wav_out = NULL;
        *wav_len_out = 0;
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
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

static esp_err_t extract_wav_from_sse_response(const http_buffer_t *response,
                                               uint8_t **wav_out, size_t *wav_len_out)
{
    char *audio_b64 = NULL;
    size_t audio_b64_len = 0;
    size_t audio_b64_capacity = 0;
    const char *cursor = response->data;
    bool saw_sse_line = false;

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

    esp_err_t err = decode_wav_base64(audio_b64, wav_out, wav_len_out);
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
    esp_err_t err = decode_wav_base64(audio_b64, wav_out, wav_len_out);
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
                            "\"audio\":{\"format\":\"wav\",\"voice\":\"%s\"}}",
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
             "\"audio\":{\"format\":\"wav\",\"voice\":\"%s\"}}",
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

static void tts_task(void *arg)
{
    tts_task_arg_t *task_arg = (tts_task_arg_t *)arg;
    if (s_event_group != NULL) {
        xEventGroupWaitBits(s_event_group, CLOUD_AUDIO_GOT_IP_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
    }

    uint8_t *wav = NULL;
    size_t wav_len = 0;
    esp_err_t err = perform_tts_request(task_arg->text, &wav, &wav_len);
    if (err == ESP_OK) {
        err = speech_player_play_wav_data(wav, wav_len);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "cloud TTS playback failed: %s", esp_err_to_name(err));
    }
    free(wav);
    free(task_arg);
    vTaskDelete(NULL);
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

static esp_err_t perform_record_upload(uint32_t duration_ms, char **text_out)
{
    ESP_RETURN_ON_FALSE(text_out, ESP_ERR_INVALID_ARG, TAG, "missing text_out");
    *text_out = NULL;
    if (CONFIG_CLOUD_AUDIO_MIC_UPLOAD_URL[0] == '\0') {
        ESP_LOGW(TAG, "CLOUD_AUDIO_MIC_UPLOAD_URL is empty; configure it locally with idf.py menuconfig");
        return ESP_ERR_INVALID_STATE;
    }

    const size_t sample_count = ((size_t)CONFIG_VOICE_INPUT_SAMPLE_RATE * duration_ms) / 1000;
    int16_t *pcm = (int16_t *)cloud_audio_calloc(sample_count, sizeof(int16_t));
    ESP_RETURN_ON_FALSE(pcm != NULL, ESP_ERR_NO_MEM, TAG, "PCM allocation failed");

    ESP_RETURN_ON_ERROR(voice_input_start(), TAG, "start microphone failed");
    size_t total_read = 0;
    while (total_read < sample_count) {
        size_t samples_read = 0;
        size_t remaining = sample_count - total_read;
        size_t chunk = remaining > 512 ? 512 : remaining;
        esp_err_t err = voice_input_read(pcm + total_read, chunk, &samples_read, 1000);
        if (err != ESP_OK) {
            voice_input_stop();
            free(pcm);
            return err;
        }
        total_read += samples_read;
    }
    voice_input_stop();

    uint8_t *wav = NULL;
    size_t wav_len = 0;
    esp_err_t err = build_wav_from_pcm(pcm, total_read, &wav, &wav_len);
    free(pcm);
    ESP_RETURN_ON_ERROR(err, TAG, "build WAV failed");

    char *audio_b64 = NULL;
    err = base64_encode_alloc(wav, wav_len, &audio_b64);
    free(wav);
    ESP_RETURN_ON_ERROR(err, TAG, "encode WAV failed");

    int body_len = snprintf(NULL, 0,
                            "{\"format\":\"wav\",\"sample_rate\":%d,\"channels\":1,\"audio\":\"%s\"}",
                            CONFIG_VOICE_INPUT_SAMPLE_RATE, audio_b64);
    char *body = (char *)cloud_audio_malloc(body_len + 1);
    if (!body) {
        free(audio_b64);
        return ESP_ERR_NO_MEM;
    }
    snprintf(body, body_len + 1,
             "{\"format\":\"wav\",\"sample_rate\":%d,\"channels\":1,\"audio\":\"%s\"}",
             CONFIG_VOICE_INPUT_SAMPLE_RATE, audio_b64);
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
    err = post_json(CONFIG_CLOUD_AUDIO_MIC_UPLOAD_URL, CONFIG_CLOUD_AUDIO_MIC_UPLOAD_API_KEY, "Authorization", body, &response);
    free(body);
    if (err == ESP_OK) {
        cJSON *root = cJSON_Parse(response.data);
        const char *text = root ? find_string_field_recursive(root, "text") : NULL;
        if (text == NULL && root) {
            text = find_string_field_recursive(root, "transcript");
        }
        *text_out = text ? strdup(text) : strdup(response.data);
        if (root) {
            cJSON_Delete(root);
        }
        if (*text_out == NULL) {
            err = ESP_ERR_NO_MEM;
        }
    }
    free(response.data);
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
#if CONFIG_CLOUD_AUDIO_FORWARD_TRANSCRIPT_TO_ASSISTANT
    if (err == ESP_OK && text != NULL && text[0] != '\0') {
        voice_assistant_submit_text_question(text);
    }
#endif
    free(text);
    free(task_arg);
    vTaskDelete(NULL);
}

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
#endif
    return ESP_OK;
}

esp_err_t cloud_audio_speak_text_async(const cloud_audio_tts_request_t *request)
{
#if CONFIG_CLOUD_AUDIO_ENABLE_TTS_PLAYBACK
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE, TAG, "cloud audio is not initialized");
    ESP_RETURN_ON_FALSE(request && request->text && request->text[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty TTS request");
    tts_task_arg_t *task_arg = (tts_task_arg_t *)calloc(1, sizeof(tts_task_arg_t));
    ESP_RETURN_ON_FALSE(task_arg != NULL, ESP_ERR_NO_MEM, TAG, "TTS task allocation failed");
    strlcpy(task_arg->text, request->text, sizeof(task_arg->text));
    if (xTaskCreate(tts_task, "cloud_tts", 8192, task_arg, 4, NULL) != pdPASS) {
        free(task_arg);
        return ESP_ERR_NO_MEM;
    }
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
    record_task_arg_t *task_arg = (record_task_arg_t *)calloc(1, sizeof(record_task_arg_t));
    ESP_RETURN_ON_FALSE(task_arg != NULL, ESP_ERR_NO_MEM, TAG, "record task allocation failed");
    task_arg->duration_ms = request && request->duration_ms > 0 ? request->duration_ms : CONFIG_CLOUD_AUDIO_MIC_RECORD_MS;
    task_arg->callback = request ? request->callback : NULL;
    task_arg->user_ctx = request ? request->user_ctx : NULL;
    if (xTaskCreate(record_task, "cloud_mic", 8192, task_arg, 4, NULL) != pdPASS) {
        free(task_arg);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
#else
    (void)request;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}
