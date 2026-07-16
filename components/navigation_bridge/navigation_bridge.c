#include "navigation_bridge.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#if CONFIG_NAVIGATION_BRIDGE_TRANSPORT_HTTPS
#include "esp_https_server.h"
#endif
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "observation_bus.h"
#include "runtime_metrics.h"
#include "sdkconfig.h"
#include "speech_player.h"
#include "voice_assistant.h"

static const char *TAG = "navigation_bridge";
static const EventBits_t NAV_GOT_IP_BIT = BIT0;

#if CONFIG_NAVIGATION_BRIDGE_TRANSPORT_HTTPS
extern const uint8_t nav_server_cert_pem_start[] asm("_binary_nav_server_cert_pem_start");
extern const uint8_t nav_server_cert_pem_end[] asm("_binary_nav_server_cert_pem_end");
extern const uint8_t nav_server_key_pem_start[] asm("_binary_nav_server_key_pem_start");
extern const uint8_t nav_server_key_pem_end[] asm("_binary_nav_server_key_pem_end");
#endif

static bool s_initialized;
static bool s_ip_handler_registered;
static EventGroupHandle_t s_event_group;
static SemaphoreHandle_t s_mutex;
static httpd_handle_t s_server;
static navigation_bridge_state_t s_state;
static uint32_t s_state_generation;
static int64_t s_state_timestamp_us;
static uint32_t s_state_ttl_ms;
static observation_health_t s_state_health;
static bool s_accept_updates;
static portMUX_TYPE s_state_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_last_nav_speak_us;
static int64_t s_last_off_route_us;
static bool s_connected_announced;
static char s_last_action_signature[160];
static portMUX_TYPE s_rate_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_rate_window_start_us;
static uint32_t s_rate_window_requests;
static TaskHandle_t s_httpd_task;
static portMUX_TYPE s_httpd_task_lock = portMUX_INITIALIZER_UNLOCKED;

#define NAVIGATION_QUESTION_MAX_BYTES 120

static bool auth_token_is_usable(void)
{
    const size_t token_len = strlen(CONFIG_NAVIGATION_BRIDGE_AUTH_TOKEN);
    return token_len >= 16 && token_len <= 128;
}

static bool constant_time_equal(const char *left, const char *right, size_t len)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= (uint8_t)left[i] ^ (uint8_t)right[i];
    }
    return diff == 0;
}

static bool request_is_authenticated(httpd_req_t *req)
{
    static const char prefix[] = "Bearer ";
    const size_t token_len = strlen(CONFIG_NAVIGATION_BRIDGE_AUTH_TOKEN);
    const size_t expected_len = sizeof(prefix) - 1 + token_len;
    const size_t header_len = httpd_req_get_hdr_value_len(req, "Authorization");
    if (header_len != expected_len || header_len >= 160) {
        return false;
    }

    char header[160];
    if (httpd_req_get_hdr_value_str(req, "Authorization", header, sizeof(header)) != ESP_OK) {
        return false;
    }
    const bool prefix_ok = constant_time_equal(header, prefix, sizeof(prefix) - 1);
    const bool token_ok = constant_time_equal(header + sizeof(prefix) - 1,
                                              CONFIG_NAVIGATION_BRIDGE_AUTH_TOKEN,
                                              token_len);
    memset(header, 0, sizeof(header));
    return prefix_ok && token_ok;
}

static bool request_rate_allowed(void)
{
    const int64_t now_us = esp_timer_get_time();
    const int64_t window_us = (int64_t)CONFIG_NAVIGATION_BRIDGE_RATE_LIMIT_WINDOW_MS * 1000;
    bool allowed = false;

    taskENTER_CRITICAL(&s_rate_lock);
    if (s_rate_window_start_us == 0 || now_us - s_rate_window_start_us >= window_us) {
        s_rate_window_start_us = now_us;
        s_rate_window_requests = 0;
    }
    if (s_rate_window_requests < CONFIG_NAVIGATION_BRIDGE_RATE_LIMIT_REQUESTS) {
        s_rate_window_requests++;
        allowed = true;
    }
    taskEXIT_CRITICAL(&s_rate_lock);
    return allowed;
}

static bool guard_request(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
#if CONFIG_NAVIGATION_BRIDGE_TRANSPORT_HTTPS
    httpd_resp_set_hdr(req, "Strict-Transport-Security", "max-age=31536000");
#endif
    if (!auth_token_is_usable()) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "navigation pairing token is not configured");
        return false;
    }
    if (!request_is_authenticated(req)) {
        httpd_resp_set_hdr(req, "WWW-Authenticate", "Bearer");
        httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "authentication required");
        return false;
    }
    if (!request_rate_allowed()) {
        char retry_after[12];
        const int retry_seconds =
            (CONFIG_NAVIGATION_BRIDGE_RATE_LIMIT_WINDOW_MS + 999) / 1000;
        snprintf(retry_after, sizeof(retry_after), "%d", retry_seconds);
        httpd_resp_set_status(req, "429 Too Many Requests");
        httpd_resp_set_hdr(req, "Retry-After", retry_after);
        httpd_resp_sendstr(req, "rate limit exceeded");
        return false;
    }
    return true;
}

static bool request_has_json_content_type(httpd_req_t *req)
{
    const size_t header_len = httpd_req_get_hdr_value_len(req, "Content-Type");
    if (header_len == 0 || header_len >= 64) {
        return false;
    }
    char content_type[64];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", content_type, sizeof(content_type)) != ESP_OK) {
        return false;
    }
    static const char media_type[] = "application/json";
    return strncasecmp(content_type, media_type, sizeof(media_type) - 1) == 0 &&
           (content_type[sizeof(media_type) - 1] == '\0' ||
            content_type[sizeof(media_type) - 1] == ';');
}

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

static void emit_tts(const char *text, const char *priority, bool interrupt)
{
    if (!text || text[0] == '\0') {
        return;
    }
    char escaped[512];
    json_escape(text, escaped, sizeof(escaped));
    char detail[768];
    snprintf(detail, sizeof(detail),
             "{\"text\":\"%s\",\"source\":\"navigation_bridge\",\"route\":\"cloud_tts\","
             "\"priority\":\"%s\",\"interrupt\":%s,\"speak_style\":\"short_navigation\"}",
             escaped, priority ? priority : "normal", interrupt ? "true" : "false");
    speech_player_emit_event("tts_request", detail);
}

static bool json_object_keys_are_unique(const cJSON *root)
{
    if (!cJSON_IsObject(root)) {
        return false;
    }
    for (const cJSON *left = root->child; left != NULL; left = left->next) {
        if (left->string == NULL) {
            return false;
        }
        for (const cJSON *right = left->next; right != NULL; right = right->next) {
            if (right->string != NULL && strcmp(left->string, right->string) == 0) {
                return false;
            }
        }
    }
    return true;
}

static bool json_object_has_only_keys(const cJSON *root,
                                      const char *const *allowed_keys,
                                      size_t allowed_key_count)
{
    if (!cJSON_IsObject(root) || allowed_keys == NULL) {
        return false;
    }
    for (const cJSON *item = root->child; item != NULL; item = item->next) {
        bool allowed = false;
        for (size_t i = 0; i < allowed_key_count; i++) {
            if (item->string != NULL && strcmp(item->string, allowed_keys[i]) == 0) {
                allowed = true;
                break;
            }
        }
        if (!allowed) {
            return false;
        }
    }
    return true;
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
        if (strncmp(cursor, "u0000", 5) == 0) {
            return true;
        }
    }
    return false;
}

static void register_httpd_task_metrics(void)
{
    TaskHandle_t current = xTaskGetCurrentTaskHandle();
    bool should_register = false;
    taskENTER_CRITICAL(&s_httpd_task_lock);
    if (s_httpd_task == NULL) {
        s_httpd_task = current;
        should_register = true;
    }
    taskEXIT_CRITICAL(&s_httpd_task_lock);
    if (!should_register) {
        return;
    }

    esp_err_t err = runtime_metrics_register_task("navigation_http", current);
    if (err != ESP_OK) {
        taskENTER_CRITICAL(&s_httpd_task_lock);
        if (s_httpd_task == current) {
            s_httpd_task = NULL;
        }
        taskEXIT_CRITICAL(&s_httpd_task_lock);
        ESP_LOGW(TAG, "failed to register HTTP worker metrics: %s", esp_err_to_name(err));
    }
}

static void unregister_httpd_task_metrics(void)
{
    TaskHandle_t task = NULL;
    taskENTER_CRITICAL(&s_httpd_task_lock);
    task = s_httpd_task;
    s_httpd_task = NULL;
    taskEXIT_CRITICAL(&s_httpd_task_lock);
    if (task != NULL) {
        esp_err_t err = runtime_metrics_unregister_task(task);
        if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
            ESP_LOGW(TAG, "failed to unregister HTTP worker metrics: %s", esp_err_to_name(err));
        }
    }
}

static bool valid_utf8_without_controls(const char *value, size_t len)
{
    for (size_t i = 0; i < len;) {
        const unsigned char c = (unsigned char)value[i];
        if (c < 0x20 || c == 0x7f) {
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

static bool json_optional_double(const cJSON *root,
                                 const char *key,
                                 double minimum,
                                 double maximum,
                                 double *out,
                                 bool *present)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    *present = item != NULL;
    if (item == NULL) {
        return true;
    }
    if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) ||
        item->valuedouble < minimum || item->valuedouble > maximum) {
        return false;
    }
    *out = item->valuedouble;
    return true;
}

static bool json_optional_int(const cJSON *root,
                              const char *key,
                              int minimum,
                              int maximum,
                              int *out,
                              bool *present)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    *present = item != NULL;
    if (item == NULL) {
        return true;
    }
    double integer_part = 0;
    if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) ||
        item->valuedouble < minimum || item->valuedouble > maximum ||
        modf(item->valuedouble, &integer_part) != 0.0) {
        return false;
    }
    *out = (int)integer_part;
    return true;
}

static bool json_optional_string(const cJSON *root,
                                 const char *key,
                                 char *out,
                                 size_t out_size,
                                 bool *present)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    *present = item != NULL;
    if (item == NULL) {
        return true;
    }
    if (!cJSON_IsString(item) || item->valuestring == NULL) {
        return false;
    }
    const size_t len = strnlen(item->valuestring, out_size);
    if (len >= out_size || !valid_utf8_without_controls(item->valuestring, len)) {
        return false;
    }
    memcpy(out, item->valuestring, len + 1);
    return true;
}

static const char *route_state_or_default(const navigation_bridge_state_t *state)
{
    return state && state->route_state[0] != '\0' ? state->route_state : "unknown";
}

static bool route_state_is(const navigation_bridge_state_t *state, const char *value)
{
    return state && value && strcmp(route_state_or_default(state), value) == 0;
}

static bool route_state_is_supported(const char *state)
{
    return state == NULL || state[0] == '\0' ||
           strcmp(state, "on_route") == 0 ||
           strcmp(state, "off_route") == 0 ||
           strcmp(state, "arrived") == 0 ||
           strcmp(state, "paused") == 0 ||
           strcmp(state, "unknown") == 0;
}

static bool navigation_state_is_valid(const navigation_bridge_state_t *state)
{
    return state != NULL &&
           isfinite(state->lat) && isfinite(state->lng) &&
           state->lat >= -90.0 && state->lat <= 90.0 &&
           state->lng >= -180.0 && state->lng <= 180.0 &&
           state->accuracy_m >= 0 && state->accuracy_m <= 10000 &&
           state->heading_deg >= 0 && state->heading_deg < 360 &&
           state->speed_cmps >= 0 && state->speed_cmps <= 20000 &&
           state->distance_to_next_m >= -1 && state->distance_to_next_m <= 2000000 &&
           state->distance_to_destination_m >= -1 && state->distance_to_destination_m <= 2000000 &&
           route_state_is_supported(state->route_state);
}

static uint32_t advance_state_generation_locked(void)
{
    s_state_generation++;
    if (s_state_generation == 0) {
        s_state_generation++;
    }
    return s_state_generation;
}

static void reset_navigation_state_locked(observation_health_t health)
{
    memset(&s_state, 0, sizeof(s_state));
    s_state.distance_to_next_m = -1;
    s_state.distance_to_destination_m = -1;
    s_state_timestamp_us = 0;
    s_state_ttl_ms = 0;
    s_state_health = health;
    advance_state_generation_locked();
}

static bool navigation_state_is_fresh_locked(int64_t now_us)
{
    if (!s_state.valid || s_state_timestamp_us <= 0 || s_state_ttl_ms == 0 ||
        (s_state_health != OBSERVATION_HEALTH_OK &&
         s_state_health != OBSERVATION_HEALTH_DEGRADED)) {
        return false;
    }
    if (now_us < s_state_timestamp_us) {
        return true;
    }
    return now_us - s_state_timestamp_us < (int64_t)s_state_ttl_ms * 1000;
}

static observation_navigation_route_t navigation_route_from_state(
    const navigation_bridge_state_t *state)
{
    if (route_state_is(state, "on_route")) {
        return OBSERVATION_NAVIGATION_ROUTE_ON_ROUTE;
    }
    if (route_state_is(state, "off_route")) {
        return OBSERVATION_NAVIGATION_ROUTE_OFF_ROUTE;
    }
    if (route_state_is(state, "arrived")) {
        return OBSERVATION_NAVIGATION_ROUTE_ARRIVED;
    }
    if (route_state_is(state, "paused")) {
        return OBSERVATION_NAVIGATION_ROUTE_PAUSED;
    }
    return OBSERVATION_NAVIGATION_ROUTE_UNKNOWN;
}

static observation_navigation_t navigation_observation_payload(
    const navigation_bridge_state_t *state, uint32_t state_generation)
{
    observation_navigation_t payload = {
        .state_generation = state_generation,
        .distance_to_next_m = -1,
        .distance_to_destination_m = -1,
        .route = OBSERVATION_NAVIGATION_ROUTE_UNKNOWN,
    };
    if (state == NULL) {
        return payload;
    }
    payload.distance_to_next_m = state->distance_to_next_m;
    payload.distance_to_destination_m = state->distance_to_destination_m;
    payload.heading_deg = state->heading_deg;
    payload.accuracy_m = state->accuracy_m;
    payload.route = navigation_route_from_state(state);
    payload.has_next_action = state->next_action[0] != '\0' ||
                              state->next_action_text[0] != '\0';
    return payload;
}

static void navigation_observation_handler(const observation_t *observation, void *user_ctx)
{
    (void)user_ctx;
    if (observation == NULL || observation->source != OBSERVATION_SOURCE_NAVIGATION ||
        (observation->kind != OBSERVATION_KIND_CLEAR &&
         observation->health != OBSERVATION_HEALTH_STALE &&
         observation->health != OBSERVATION_HEALTH_UNAVAILABLE)) {
        return;
    }

    taskENTER_CRITICAL(&s_state_lock);
    if (s_state.valid &&
        s_state_generation == observation->data.navigation.state_generation) {
        reset_navigation_state_locked(observation->health);
    }
    taskEXIT_CRITICAL(&s_state_lock);
}

static void set_navigation_updates_allowed(bool allowed)
{
    const bool mutex_acquired = s_mutex != NULL &&
                                xSemaphoreTake(s_mutex, portMAX_DELAY) == pdTRUE;
    taskENTER_CRITICAL(&s_state_lock);
    s_accept_updates = allowed;
    taskEXIT_CRITICAL(&s_state_lock);
    if (mutex_acquired) {
        xSemaphoreGive(s_mutex);
    }
}

static void clear_navigation_state(observation_health_t health)
{
    uint32_t cleared_generation = 0;

    taskENTER_CRITICAL(&s_state_lock);
    cleared_generation = s_state_generation;
    reset_navigation_state_locked(health);
    taskEXIT_CRITICAL(&s_state_lock);

    const bool mutex_acquired = s_mutex != NULL &&
                                xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE;
    if (!mutex_acquired) {
        ESP_LOGW(TAG, "navigation state cleared without publication barrier");
    }

    observation_t clear = {
        .source = OBSERVATION_SOURCE_NAVIGATION,
        .kind = OBSERVATION_KIND_CLEAR,
        .health = health,
        .timestamp_us = esp_timer_get_time(),
        .data.navigation = navigation_observation_payload(NULL, cleared_generation),
    };
    esp_err_t ret = observation_bus_publish(&clear);
    if (mutex_acquired) {
        xSemaphoreGive(s_mutex);
    }
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "publish navigation clear failed: %s", esp_err_to_name(ret));
    }
}

static int action_bucket(int distance_m)
{
    if (distance_m < 0) {
        return -1;
    }
    if (distance_m <= CONFIG_NAVIGATION_BRIDGE_ACTION_NEAR_M) {
        return 0;
    }
    if (distance_m <= CONFIG_NAVIGATION_BRIDGE_ACTION_PREPARE_M) {
        return 1;
    }
    return 2;
}

static void evaluate_navigation_speech(const navigation_bridge_state_t *state)
{
    if (!state || !state->valid) {
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    const int64_t min_nav_us = (int64_t)CONFIG_NAVIGATION_BRIDGE_MIN_NAV_SPEAK_MS * 1000;
    if (!s_connected_announced) {
        char text[192];
        if (state->destination[0] != '\0') {
            snprintf(text, sizeof(text), "室外导航已连接，目的地是%s。", state->destination);
        } else {
            snprintf(text, sizeof(text), "室外导航已连接。");
        }
        emit_tts(text, "normal", false);
        s_connected_announced = true;
        s_last_nav_speak_us = now_us;
        return;
    }

    if (route_state_is(state, "off_route")) {
        if (s_last_off_route_us == 0 ||
            now_us - s_last_off_route_us >= (int64_t)CONFIG_NAVIGATION_BRIDGE_OFF_ROUTE_REPEAT_MS * 1000) {
            emit_tts("你可能偏离路线了，建议先停下，等待手机重新规划。", "high", true);
            s_last_off_route_us = now_us;
            s_last_nav_speak_us = now_us;
        }
        return;
    }

    if (route_state_is(state, "arrived") ||
        (state->distance_to_destination_m >= 0 &&
         state->distance_to_destination_m <= CONFIG_NAVIGATION_BRIDGE_ARRIVAL_M)) {
        if (now_us - s_last_nav_speak_us >= min_nav_us) {
            emit_tts("已接近目的地，请放慢速度并确认入口位置。", "normal", false);
            s_last_nav_speak_us = now_us;
        }
        return;
    }

    if (state->next_action_text[0] == '\0' || state->distance_to_next_m < 0) {
        return;
    }

    const int bucket = action_bucket(state->distance_to_next_m);
    if (bucket > 1) {
        return;
    }

    char signature[sizeof(s_last_action_signature)];
    snprintf(signature, sizeof(signature), "%s|%s|%d",
             state->next_action[0] ? state->next_action : "unknown",
             state->next_action_text,
             bucket);
    if (strcmp(signature, s_last_action_signature) == 0) {
        return;
    }
    if (now_us - s_last_nav_speak_us < min_nav_us) {
        return;
    }

    char text[192];
    if (bucket == 0) {
        snprintf(text, sizeof(text), "即将%s，请减速确认路口。", state->next_action_text);
    } else {
        snprintf(text, sizeof(text), "继续前进，约%d米后%s。", state->distance_to_next_m, state->next_action_text);
    }
    emit_tts(text, bucket == 0 ? "high" : "normal", bucket == 0);
    strlcpy(s_last_action_signature, signature, sizeof(s_last_action_signature));
    s_last_nav_speak_us = now_us;
}

esp_err_t navigation_bridge_update_from_json(const char *json)
{
#if CONFIG_NAVIGATION_BRIDGE_ENABLE
    ESP_RETURN_ON_FALSE(json && json[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "empty nav json");
    taskENTER_CRITICAL(&s_state_lock);
    const bool accepting_updates = s_accept_updates;
    taskEXIT_CRITICAL(&s_state_lock);
    ESP_RETURN_ON_FALSE(accepting_updates, ESP_ERR_INVALID_STATE, TAG,
                        "navigation server is not accepting updates");
    const size_t json_len = strnlen(json, CONFIG_NAVIGATION_BRIDGE_MAX_BODY_BYTES + 1);
    ESP_RETURN_ON_FALSE(json_len <= CONFIG_NAVIGATION_BRIDGE_MAX_BODY_BYTES,
                        ESP_ERR_INVALID_SIZE, TAG, "navigation JSON exceeds configured limit");
    ESP_RETURN_ON_FALSE(!json_contains_nul_escape(json),
                        ESP_ERR_INVALID_ARG, TAG, "navigation JSON contains a NUL escape");
    cJSON *root = cJSON_ParseWithOpts(json, NULL, true);
    static const char *const allowed_keys[] = {
        "lat",
        "lng",
        "accuracy_m",
        "heading_deg",
        "speed_cmps",
        "speed_mps",
        "distance_to_next_m",
        "distance_to_destination_m",
        "destination",
        "street",
        "next_action",
        "next_action_text",
        "route_state",
    };
    if (!cJSON_IsObject(root) || !json_object_keys_are_unique(root) ||
        !json_object_has_only_keys(root, allowed_keys,
                                   sizeof(allowed_keys) / sizeof(allowed_keys[0]))) {
        cJSON_Delete(root);
        ESP_LOGW(TAG, "navigation update rejected: invalid JSON object");
        return ESP_ERR_INVALID_ARG;
    }

    navigation_bridge_state_t next = {0};
    uint32_t state_generation = 0;
    if (s_mutex == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        cJSON_Delete(root);
        return ESP_ERR_TIMEOUT;
    }
    const int64_t snapshot_us = esp_timer_get_time();
    taskENTER_CRITICAL(&s_state_lock);
    bool had_valid_state = navigation_state_is_fresh_locked(snapshot_us);
    if (!had_valid_state && s_state.valid) {
        reset_navigation_state_locked(OBSERVATION_HEALTH_STALE);
    }
    if (had_valid_state) {
        next = s_state;
    } else {
        next.distance_to_next_m = -1;
        next.distance_to_destination_m = -1;
    }
    state_generation = s_state_generation;
    const bool still_accepting_updates = s_accept_updates;
    taskEXIT_CRITICAL(&s_state_lock);
    xSemaphoreGive(s_mutex);
    if (!still_accepting_updates) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_STATE;
    }

    bool any_field = false;
    bool lat_present = false;
    bool lng_present = false;
    bool present = false;

    if (!json_optional_double(root, "lat", -90.0, 90.0, &next.lat, &lat_present) ||
        !json_optional_double(root, "lng", -180.0, 180.0, &next.lng, &lng_present)) {
        goto invalid_fields;
    }
    any_field = lat_present || lng_present;

    if (!json_optional_int(root, "accuracy_m", 0, 10000, &next.accuracy_m, &present)) {
        goto invalid_fields;
    }
    any_field = any_field || present;
    if (!json_optional_int(root, "heading_deg", 0, 359, &next.heading_deg, &present)) {
        goto invalid_fields;
    }
    any_field = any_field || present;

    bool speed_cmps_present = false;
    bool speed_mps_present = false;
    int speed_cmps = next.speed_cmps;
    double speed_mps = (double)next.speed_cmps / 100.0;
    if (!json_optional_int(root, "speed_cmps", 0, 20000, &speed_cmps, &speed_cmps_present) ||
        !json_optional_double(root, "speed_mps", 0.0, 200.0, &speed_mps, &speed_mps_present) ||
        (speed_cmps_present && speed_mps_present)) {
        goto invalid_fields;
    }
    if (speed_cmps_present) {
        next.speed_cmps = speed_cmps;
    } else if (speed_mps_present) {
        next.speed_cmps = (int)(speed_mps * 100.0 + 0.5);
    }
    any_field = any_field || speed_cmps_present || speed_mps_present;

    if (!json_optional_int(root, "distance_to_next_m", -1, 2000000,
                           &next.distance_to_next_m, &present)) {
        goto invalid_fields;
    }
    any_field = any_field || present;
    if (!json_optional_int(root, "distance_to_destination_m", -1, 2000000,
                           &next.distance_to_destination_m, &present)) {
        goto invalid_fields;
    }
    any_field = any_field || present;

    if (!json_optional_string(root, "destination", next.destination, sizeof(next.destination), &present)) {
        goto invalid_fields;
    }
    any_field = any_field || present;
    if (!json_optional_string(root, "street", next.street, sizeof(next.street), &present)) {
        goto invalid_fields;
    }
    any_field = any_field || present;
    if (!json_optional_string(root, "next_action", next.next_action, sizeof(next.next_action), &present)) {
        goto invalid_fields;
    }
    any_field = any_field || present;
    if (!json_optional_string(root, "next_action_text", next.next_action_text,
                              sizeof(next.next_action_text), &present)) {
        goto invalid_fields;
    }
    any_field = any_field || present;
    if (!json_optional_string(root, "route_state", next.route_state,
                              sizeof(next.route_state), &present)) {
        goto invalid_fields;
    }
    any_field = any_field || present;

    if (!any_field || (!had_valid_state && (!lat_present || !lng_present))) {
        goto invalid_fields;
    }

    next.valid = true;

    if (next.route_state[0] == '\0') {
        strlcpy(next.route_state, "on_route", sizeof(next.route_state));
    }
    if (!navigation_state_is_valid(&next)) {
        goto invalid_fields;
    }

    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        cJSON_Delete(root);
        return ESP_ERR_TIMEOUT;
    }
    const int64_t timestamp_us = esp_timer_get_time();
    const uint32_t ttl_ms = observation_bus_default_ttl_ms(OBSERVATION_SOURCE_NAVIGATION);
    taskENTER_CRITICAL(&s_state_lock);
    if (s_state_generation != state_generation || !s_accept_updates) {
        taskEXIT_CRITICAL(&s_state_lock);
        xSemaphoreGive(s_mutex);
        cJSON_Delete(root);
        return ESP_ERR_INVALID_STATE;
    }
    s_state = next;
    const uint32_t committed_generation = advance_state_generation_locked();
    s_state_timestamp_us = timestamp_us;
    s_state_ttl_ms = ttl_ms;
    s_state_health = OBSERVATION_HEALTH_OK;
    taskEXIT_CRITICAL(&s_state_lock);

    observation_t observation = {
        .source = OBSERVATION_SOURCE_NAVIGATION,
        .kind = OBSERVATION_KIND_UPDATE,
        .health = OBSERVATION_HEALTH_OK,
        .timestamp_us = timestamp_us,
        .ttl_ms = ttl_ms,
        .data.navigation = navigation_observation_payload(&next, committed_generation),
    };
    esp_err_t publish_ret = observation_bus_publish(&observation);
    if (publish_ret != ESP_OK) {
        taskENTER_CRITICAL(&s_state_lock);
        if (s_state_generation == committed_generation) {
            reset_navigation_state_locked(OBSERVATION_HEALTH_UNAVAILABLE);
        }
        taskEXIT_CRITICAL(&s_state_lock);
    }
    if (publish_ret != ESP_OK) {
        xSemaphoreGive(s_mutex);
        cJSON_Delete(root);
        ESP_LOGW(TAG, "publish navigation observation failed: %s",
                 esp_err_to_name(publish_ret));
        return publish_ret;
    }

    taskENTER_CRITICAL(&s_state_lock);
    const bool state_still_current = s_accept_updates &&
                                     s_state_generation == committed_generation &&
                                     navigation_state_is_fresh_locked(esp_timer_get_time());
    taskEXIT_CRITICAL(&s_state_lock);

    if (!state_still_current) {
        xSemaphoreGive(s_mutex);
        cJSON_Delete(root);
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "navigation update accepted: state=%s dist_next=%d dist_dest=%d",
             next.route_state,
             next.distance_to_next_m,
             next.distance_to_destination_m);
    if (!had_valid_state) {
        s_connected_announced = false;
        s_last_nav_speak_us = 0;
        s_last_off_route_us = 0;
        s_last_action_signature[0] = '\0';
    }
    evaluate_navigation_speech(&next);
    xSemaphoreGive(s_mutex);
    cJSON_Delete(root);
    return ESP_OK;

invalid_fields:
    cJSON_Delete(root);
    ESP_LOGW(TAG, "navigation update rejected: invalid or incomplete fields");
    return ESP_ERR_INVALID_ARG;
#else
    (void)json;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

bool navigation_bridge_get_state(navigation_bridge_state_t *out)
{
    if (!out || !s_mutex) {
        return false;
    }
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;
    }
    const int64_t now_us = esp_timer_get_time();
    bool valid = false;
    taskENTER_CRITICAL(&s_state_lock);
    valid = navigation_state_is_fresh_locked(now_us);
    if (valid) {
        *out = s_state;
    } else {
        if (s_state.valid) {
            reset_navigation_state_locked(OBSERVATION_HEALTH_STALE);
        }
        memset(out, 0, sizeof(*out));
        out->distance_to_next_m = -1;
        out->distance_to_destination_m = -1;
    }
    taskEXIT_CRITICAL(&s_state_lock);
    xSemaphoreGive(s_mutex);
    return valid;
}

void navigation_bridge_build_prompt_context(char *out, size_t out_size)
{
    if (!out || out_size == 0) {
        return;
    }
    out[0] = '\0';
    navigation_bridge_state_t state;
    if (!navigation_bridge_get_state(&state)) {
        strlcpy(out, "手机导航上下文：暂无。", out_size);
        return;
    }

    snprintf(out, out_size,
             "手机导航上下文：路线状态=%s，当前位置街道=%s，目的地=%s，"
             "下一步=%s，距离下一动作约%d米，距离目的地约%d米，朝向=%d度，定位精度约%d米。",
             state.route_state[0] ? state.route_state : "unknown",
             state.street[0] ? state.street : "未知",
             state.destination[0] ? state.destination : "未知",
             state.next_action_text[0] ? state.next_action_text : "暂无",
             state.distance_to_next_m,
             state.distance_to_destination_m,
             state.heading_deg,
             state.accuracy_m);
}

static esp_err_t read_request_body(httpd_req_t *req, char **out)
{
    ESP_RETURN_ON_FALSE(req && out, ESP_ERR_INVALID_ARG, TAG, "invalid request");
    *out = NULL;
    ESP_RETURN_ON_FALSE(req->content_len > 0, ESP_ERR_INVALID_SIZE, TAG, "empty request body");
    ESP_RETURN_ON_FALSE(req->content_len <= CONFIG_NAVIGATION_BRIDGE_MAX_BODY_BYTES,
                        ESP_ERR_INVALID_SIZE, TAG, "request body too large");

    char *body = (char *)heap_caps_calloc(1,
                                          req->content_len + 1,
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(body != NULL, ESP_ERR_NO_MEM, TAG, "body allocation failed");
    int received = 0;
    while (received < req->content_len) {
        int ret = httpd_req_recv(req, body + received, req->content_len - received);
        if (ret <= 0) {
            free(body);
            return ESP_FAIL;
        }
        received += ret;
    }
    if (memchr(body, '\0', req->content_len) != NULL) {
        free(body);
        return ESP_ERR_INVALID_ARG;
    }
    body[received] = '\0';
    if (json_contains_nul_escape(body)) {
        free(body);
        return ESP_ERR_INVALID_ARG;
    }
    *out = body;
    return ESP_OK;
}

static esp_err_t nav_update_handler(httpd_req_t *req)
{
    register_httpd_task_metrics();
    if (!guard_request(req)) {
        return ESP_OK;
    }
    if (!request_has_json_content_type(req)) {
        httpd_resp_set_status(req, "415 Unsupported Media Type");
        httpd_resp_sendstr(req, "Content-Type must be application/json");
        return ESP_OK;
    }
    char *body = NULL;
    esp_err_t err = read_request_body(req, &body);
    if (err == ESP_OK) {
        err = navigation_bridge_update_from_json(body);
    }
    free(body);
    if (err != ESP_OK) {
        if (req->content_len > CONFIG_NAVIGATION_BRIDGE_MAX_BODY_BYTES) {
            httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "request body too large");
        } else {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, esp_err_to_name(err));
        }
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t ask_handler(httpd_req_t *req)
{
    register_httpd_task_metrics();
    if (!guard_request(req)) {
        return ESP_OK;
    }
    if (!request_has_json_content_type(req)) {
        httpd_resp_set_status(req, "415 Unsupported Media Type");
        httpd_resp_sendstr(req, "Content-Type must be application/json");
        return ESP_OK;
    }
    char *body = NULL;
    esp_err_t err = read_request_body(req, &body);
    if (err != ESP_OK) {
        if (req->content_len > CONFIG_NAVIGATION_BRIDGE_MAX_BODY_BYTES) {
            httpd_resp_send_err(req, HTTPD_413_CONTENT_TOO_LARGE, "request body too large");
        } else {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, esp_err_to_name(err));
        }
        return ESP_OK;
    }
    cJSON *root = cJSON_ParseWithOpts(body, NULL, true);
    free(body);
    static const char *const allowed_keys[] = {"question"};
    const cJSON *question_item = cJSON_IsObject(root) && json_object_keys_are_unique(root) &&
                                         json_object_has_only_keys(root, allowed_keys, 1)
                                     ? cJSON_GetObjectItemCaseSensitive(root, "question")
                                     : NULL;
    const char *question = cJSON_IsString(question_item) ? question_item->valuestring : NULL;
    const size_t question_len = question != NULL
                                    ? strnlen(question, NAVIGATION_QUESTION_MAX_BYTES + 1)
                                    : 0;
    if (question_len == 0 || question_len > NAVIGATION_QUESTION_MAX_BYTES ||
        !valid_utf8_without_controls(question, question_len)) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid question");
        return ESP_OK;
    }
    voice_assistant_submit_text_question(question);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t status_handler(httpd_req_t *req)
{
    register_httpd_task_metrics();
    if (!guard_request(req)) {
        return ESP_OK;
    }
    navigation_bridge_state_t state;
    char response[1024];
    if (!navigation_bridge_get_state(&state)) {
        snprintf(response, sizeof(response), "{\"valid\":false}");
    } else {
        char dest[sizeof(state.destination) * 2 + 1];
        char street[sizeof(state.street) * 2 + 1];
        char action[sizeof(state.next_action_text) * 2 + 1];
        json_escape(state.destination, dest, sizeof(dest));
        json_escape(state.street, street, sizeof(street));
        json_escape(state.next_action_text, action, sizeof(action));
        snprintf(response, sizeof(response),
                 "{\"valid\":true,\"route_state\":\"%s\",\"street\":\"%s\","
                 "\"destination\":\"%s\",\"next_action_text\":\"%s\","
                 "\"distance_to_next_m\":%d,\"distance_to_destination_m\":%d}",
                 state.route_state, street, dest, action,
                 state.distance_to_next_m, state.distance_to_destination_m);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, response);
    return ESP_OK;
}

static esp_err_t start_server(void)
{
    if (s_server != NULL) {
        set_navigation_updates_allowed(true);
        return ESP_OK;
    }
#if CONFIG_NAVIGATION_BRIDGE_TRANSPORT_DISABLED
    ESP_LOGW(TAG, "navigation server disabled: secure transport is not configured");
    return ESP_ERR_NOT_SUPPORTED;
#endif
    if (!auth_token_is_usable()) {
        ESP_LOGW(TAG,
                 "navigation server disabled: pairing token status=%s",
                 CONFIG_NAVIGATION_BRIDGE_AUTH_TOKEN[0] == '\0' ? "EMPTY" : "SET");
        return ESP_ERR_INVALID_STATE;
    }

    taskENTER_CRITICAL(&s_rate_lock);
    s_rate_window_start_us = 0;
    s_rate_window_requests = 0;
    taskEXIT_CRITICAL(&s_rate_lock);

    esp_err_t err = ESP_ERR_NOT_SUPPORTED;
    const char *transport_name = NULL;
#if CONFIG_NAVIGATION_BRIDGE_TRANSPORT_HTTPS
    httpd_ssl_config_t config = HTTPD_SSL_CONFIG_DEFAULT();
    config.httpd.task_priority = 2;
    config.httpd.uri_match_fn = httpd_uri_match_wildcard;
    config.httpd.lru_purge_enable = true;
    config.httpd.max_open_sockets = 4;
    config.httpd.recv_wait_timeout = 5;
    config.httpd.send_wait_timeout = 5;
    config.port_secure = CONFIG_NAVIGATION_BRIDGE_HTTP_PORT;
    config.servercert = nav_server_cert_pem_start;
    config.servercert_len = nav_server_cert_pem_end - nav_server_cert_pem_start;
    config.prvtkey_pem = nav_server_key_pem_start;
    config.prvtkey_len = nav_server_key_pem_end - nav_server_key_pem_start;
    config.tls_handshake_timeout_ms = CONFIG_NAVIGATION_BRIDGE_TLS_HANDSHAKE_TIMEOUT_MS;
    err = httpd_ssl_start(&s_server, &config);
    ESP_RETURN_ON_ERROR(err, TAG, "start HTTPS server failed");
    transport_name = "HTTPS";
#elif CONFIG_NAVIGATION_BRIDGE_TRANSPORT_INSECURE_HTTP
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.task_priority = 2;
    config.server_port = CONFIG_NAVIGATION_BRIDGE_HTTP_PORT;
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.lru_purge_enable = true;
    config.max_open_sockets = 4;
    config.recv_wait_timeout = 5;
    config.send_wait_timeout = 5;
    err = httpd_start(&s_server, &config);
    ESP_RETURN_ON_ERROR(err, TAG, "start development HTTP server failed");
    transport_name = "INSECURE_HTTP";
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif

    const httpd_uri_t nav_uri = {
        .uri = "/nav_update",
        .method = HTTP_POST,
        .handler = nav_update_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t ask_uri = {
        .uri = "/ask",
        .method = HTTP_POST,
        .handler = ask_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t status_uri = {
        .uri = "/nav_status",
        .method = HTTP_GET,
        .handler = status_handler,
        .user_ctx = NULL,
    };
    err = httpd_register_uri_handler(s_server, &nav_uri);
    if (err == ESP_OK) {
        err = httpd_register_uri_handler(s_server, &ask_uri);
    }
    if (err == ESP_OK) {
        err = httpd_register_uri_handler(s_server, &status_uri);
    }
    if (err != ESP_OK) {
        set_navigation_updates_allowed(false);
        clear_navigation_state(OBSERVATION_HEALTH_UNAVAILABLE);
        httpd_handle_t server = s_server;
        s_server = NULL;
#if CONFIG_NAVIGATION_BRIDGE_TRANSPORT_HTTPS
        httpd_ssl_stop(server);
#elif CONFIG_NAVIGATION_BRIDGE_TRANSPORT_INSECURE_HTTP
        httpd_stop(server);
#endif
        ESP_LOGE(TAG, "register navigation URI failed: %s", esp_err_to_name(err));
        return err;
    }
    set_navigation_updates_allowed(true);
    ESP_LOGI(TAG,
             "navigation server started: transport=%s port=%d auth=SET rate=%d/%dms",
             transport_name,
             CONFIG_NAVIGATION_BRIDGE_HTTP_PORT,
             CONFIG_NAVIGATION_BRIDGE_RATE_LIMIT_REQUESTS,
             CONFIG_NAVIGATION_BRIDGE_RATE_LIMIT_WINDOW_MS);
    return ESP_OK;
}

static void stop_server(void)
{
    set_navigation_updates_allowed(false);
    clear_navigation_state(OBSERVATION_HEALTH_UNAVAILABLE);
    if (s_server != NULL) {
        unregister_httpd_task_metrics();
        httpd_handle_t server = s_server;
#if CONFIG_NAVIGATION_BRIDGE_TRANSPORT_HTTPS
        esp_err_t ret = httpd_ssl_stop(server);
#elif CONFIG_NAVIGATION_BRIDGE_TRANSPORT_INSECURE_HTTP
        esp_err_t ret = httpd_stop(server);
#else
        esp_err_t ret = ESP_ERR_NOT_SUPPORTED;
#endif
        if (ret == ESP_OK) {
            s_server = NULL;
        } else {
            ESP_LOGW(TAG, "failed to stop navigation server: %s", esp_err_to_name(ret));
        }
    }
}

static void ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        (void)event_data;
        xEventGroupSetBits(s_event_group, NAV_GOT_IP_BIT);
        esp_err_t ret = start_server();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "failed to start navigation server: %s", esp_err_to_name(ret));
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_LOST_IP) {
        xEventGroupClearBits(s_event_group, NAV_GOT_IP_BIT);
        stop_server();
        ESP_LOGW(TAG, "network lost; navigation server stopped");
    }
}

esp_err_t navigation_bridge_notify_network_stack_ready(void)
{
#if CONFIG_NAVIGATION_BRIDGE_ENABLE && !CONFIG_NAVIGATION_BRIDGE_TRANSPORT_DISABLED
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
    ESP_LOGI(TAG, "navigation IP event handler registered");
#endif
    return ESP_OK;
}

esp_err_t navigation_bridge_init(void)
{
#if CONFIG_NAVIGATION_BRIDGE_ENABLE && !CONFIG_NAVIGATION_BRIDGE_TRANSPORT_DISABLED
    if (s_initialized) {
        return ESP_OK;
    }
    if (s_event_group == NULL) {
        s_event_group = xEventGroupCreate();
        ESP_RETURN_ON_FALSE(s_event_group != NULL, ESP_ERR_NO_MEM, TAG, "event group allocation failed");
    }
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_mutex != NULL, ESP_ERR_NO_MEM, TAG, "mutex allocation failed");
    }
    taskENTER_CRITICAL(&s_state_lock);
    reset_navigation_state_locked(OBSERVATION_HEALTH_UNKNOWN);
    taskEXIT_CRITICAL(&s_state_lock);
    s_last_action_signature[0] = '\0';

    esp_err_t ret = observation_bus_init();
    ESP_RETURN_ON_ERROR(ret, TAG, "initialize observation bus failed");
    ret = observation_bus_subscribe(navigation_observation_handler, NULL);
    ESP_RETURN_ON_ERROR(ret, TAG, "subscribe navigation observations failed");

    ret = navigation_bridge_notify_network_stack_ready();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        return ret;
    }
    s_initialized = true;
    ESP_LOGI(TAG,
             "outdoor navigation bridge ready: pairing_token=%s",
             CONFIG_NAVIGATION_BRIDGE_AUTH_TOKEN[0] == '\0' ? "EMPTY" : "SET");
#endif
    return ESP_OK;
}
