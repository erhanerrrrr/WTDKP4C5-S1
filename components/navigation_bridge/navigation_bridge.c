#include "navigation_bridge.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"
#include "speech_player.h"
#include "voice_assistant.h"

static const char *TAG = "navigation_bridge";
static const EventBits_t NAV_GOT_IP_BIT = BIT0;

static bool s_initialized;
static bool s_ip_handler_registered;
static EventGroupHandle_t s_event_group;
static SemaphoreHandle_t s_mutex;
static httpd_handle_t s_server;
static navigation_bridge_state_t s_state;
static int64_t s_last_nav_speak_us;
static int64_t s_last_off_route_us;
static bool s_connected_announced;
static char s_last_action_signature[160];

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

static const char *json_string(const cJSON *root, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(item) && item->valuestring ? item->valuestring : NULL;
}

static int json_int(const cJSON *root, const char *key, int fallback)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsNumber(item) ? (int)(item->valuedouble >= 0 ? item->valuedouble + 0.5 : item->valuedouble - 0.5) : fallback;
}

static double json_double(const cJSON *root, const char *key, double fallback)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsNumber(item) ? item->valuedouble : fallback;
}

static void copy_json_string(const cJSON *root, const char *key, char *out, size_t out_size)
{
    const char *value = json_string(root, key);
    if (value) {
        strlcpy(out, value, out_size);
    }
}

static const char *route_state_or_default(const navigation_bridge_state_t *state)
{
    return state && state->route_state[0] != '\0' ? state->route_state : "unknown";
}

static bool route_state_is(const navigation_bridge_state_t *state, const char *value)
{
    return state && value && strcmp(route_state_or_default(state), value) == 0;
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
    cJSON *root = cJSON_Parse(json);
    ESP_RETURN_ON_FALSE(root != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid nav json");

    navigation_bridge_state_t next = {0};
    if (s_mutex && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        next = s_state;
        xSemaphoreGive(s_mutex);
    }
    next.valid = true;
    next.lat = json_double(root, "lat", next.lat);
    next.lng = json_double(root, "lng", next.lng);
    next.accuracy_m = json_int(root, "accuracy_m", next.accuracy_m);
    next.heading_deg = json_int(root, "heading_deg", next.heading_deg);
    const int speed_mps_100 = json_int(root, "speed_cmps", -1);
    if (speed_mps_100 >= 0) {
        next.speed_cmps = speed_mps_100;
    } else {
        const cJSON *speed = cJSON_GetObjectItemCaseSensitive(root, "speed_mps");
        if (cJSON_IsNumber(speed)) {
            const double cmps = speed->valuedouble * 100.0;
            next.speed_cmps = (int)(cmps >= 0 ? cmps + 0.5 : cmps - 0.5);
        }
    }
    next.distance_to_next_m = json_int(root, "distance_to_next_m", next.distance_to_next_m);
    next.distance_to_destination_m =
        json_int(root, "distance_to_destination_m", next.distance_to_destination_m);
    copy_json_string(root, "destination", next.destination, sizeof(next.destination));
    copy_json_string(root, "street", next.street, sizeof(next.street));
    copy_json_string(root, "next_action", next.next_action, sizeof(next.next_action));
    copy_json_string(root, "next_action_text", next.next_action_text, sizeof(next.next_action_text));
    copy_json_string(root, "route_state", next.route_state, sizeof(next.route_state));
    cJSON_Delete(root);

    if (next.route_state[0] == '\0') {
        strlcpy(next.route_state, "on_route", sizeof(next.route_state));
    }

    ESP_RETURN_ON_FALSE(s_mutex != NULL, ESP_ERR_INVALID_STATE, TAG, "navigation mutex not ready");
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_state = next;
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "nav update: state=%s street=%s action=%s dist_next=%d dist_dest=%d heading=%d",
             next.route_state, next.street, next.next_action_text,
             next.distance_to_next_m, next.distance_to_destination_m, next.heading_deg);
    evaluate_navigation_speech(&next);
    return ESP_OK;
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
    *out = s_state;
    xSemaphoreGive(s_mutex);
    return out->valid;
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

    char *body = (char *)calloc(1, req->content_len + 1);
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
    body[received] = '\0';
    *out = body;
    return ESP_OK;
}

static esp_err_t nav_update_handler(httpd_req_t *req)
{
    char *body = NULL;
    esp_err_t err = read_request_body(req, &body);
    if (err == ESP_OK) {
        err = navigation_bridge_update_from_json(body);
    }
    free(body);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, esp_err_to_name(err));
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

static esp_err_t ask_handler(httpd_req_t *req)
{
    char *body = NULL;
    esp_err_t err = read_request_body(req, &body);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, esp_err_to_name(err));
        return ESP_OK;
    }
    cJSON *root = cJSON_Parse(body);
    free(body);
    const char *question = root ? json_string(root, "question") : NULL;
    if (!question || question[0] == '\0') {
        if (root) {
            cJSON_Delete(root);
        }
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing question");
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
    navigation_bridge_state_t state;
    char response[512];
    if (!navigation_bridge_get_state(&state)) {
        snprintf(response, sizeof(response), "{\"valid\":false}");
    } else {
        char dest[128];
        char street[128];
        char action[128];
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
        return ESP_OK;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = CONFIG_NAVIGATION_BRIDGE_HTTP_PORT;
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.lru_purge_enable = true;

    ESP_RETURN_ON_ERROR(httpd_start(&s_server, &config), TAG, "start HTTP server failed");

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
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &nav_uri), TAG, "register nav_update failed");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &ask_uri), TAG, "register ask failed");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &status_uri), TAG, "register nav_status failed");
    ESP_LOGI(TAG, "navigation HTTP server started on port %d", CONFIG_NAVIGATION_BRIDGE_HTTP_PORT);
    return ESP_OK;
}

static void ip_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        if (event != NULL) {
            ESP_LOGI(TAG, "navigation endpoint: http://" IPSTR ":%d/nav_update",
                     IP2STR(&event->ip_info.ip), CONFIG_NAVIGATION_BRIDGE_HTTP_PORT);
            ESP_LOGI(TAG, "question endpoint: http://" IPSTR ":%d/ask",
                     IP2STR(&event->ip_info.ip), CONFIG_NAVIGATION_BRIDGE_HTTP_PORT);
        }
        xEventGroupSetBits(s_event_group, NAV_GOT_IP_BIT);
        esp_err_t ret = start_server();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "failed to start navigation server: %s", esp_err_to_name(ret));
        }
    }
}

esp_err_t navigation_bridge_notify_network_stack_ready(void)
{
#if CONFIG_NAVIGATION_BRIDGE_ENABLE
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
    ESP_LOGI(TAG, "navigation IP event handler registered");
#endif
    return ESP_OK;
}

esp_err_t navigation_bridge_init(void)
{
#if CONFIG_NAVIGATION_BRIDGE_ENABLE
    if (s_initialized) {
        return ESP_OK;
    }
    s_event_group = xEventGroupCreate();
    ESP_RETURN_ON_FALSE(s_event_group != NULL, ESP_ERR_NO_MEM, TAG, "event group allocation failed");
    s_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_mutex != NULL, ESP_ERR_NO_MEM, TAG, "mutex allocation failed");
    s_state.distance_to_next_m = -1;
    s_state.distance_to_destination_m = -1;
    s_last_action_signature[0] = '\0';

    esp_err_t ret = navigation_bridge_notify_network_stack_ready();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        return ret;
    }
    s_initialized = true;
    ESP_LOGI(TAG, "outdoor navigation bridge ready");
#endif
    return ESP_OK;
}
