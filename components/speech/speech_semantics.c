#include "speech_semantics.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cloud_llm.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "observation_bus.h"
#include "speech_player.h"
#include "speech_policy.h"
#include "runtime_metrics.h"

static const char *TAG = "speech_semantics";

static const uint16_t DISTANCE_CRITICAL_MM = 300;
static const uint16_t DISTANCE_WARNING_MM = 500;
static const uint16_t DISTANCE_CAUTION_MM = 800;
static const uint16_t DISTANCE_CLEAR_RESET_MM = 1200;
static const uint32_t DISTANCE_CRITICAL_REPEAT_MS = 1500;
static const uint32_t DISTANCE_WARNING_REPEAT_MS = 10000;
static const uint32_t DISTANCE_CAUTION_REPEAT_MS = 20000;
static const uint32_t DISTANCE_EXIT_STABLE_MS = 3000;

typedef enum {
    DISTANCE_ZONE_CLEAR = 0,
    DISTANCE_ZONE_CAUTION,
    DISTANCE_ZONE_WARNING,
    DISTANCE_ZONE_CRITICAL,
} distance_zone_t;

#ifndef CONFIG_SPEECH_SEMANTICS_CLOUD_NAV_MAX_CHINESE_CHARS
#define CONFIG_SPEECH_SEMANTICS_CLOUD_NAV_MAX_CHINESE_CHARS 18
#endif

static speech_distance_observation_t s_distance;
static int64_t s_last_cloud_llm_us;
static char s_recent_context[4][192];
static uint8_t s_recent_context_next;
static uint8_t s_recent_context_count;
static uint8_t s_center_pedestrian_stability_mask;
static int64_t s_last_center_pedestrian_us;
static SemaphoreHandle_t s_context_lock;
static bool s_initialized;
static distance_zone_t s_distance_zone;
static int64_t s_last_distance_emit_us;
static int64_t s_distance_exit_candidate_us;

const char *speech_semantics_object_to_string(speech_object_t object)
{
    switch (object) {
    case SPEECH_OBJECT_PEDESTRIAN:
        return "pedestrian";
    case SPEECH_OBJECT_FACE:
        return "face";
    case SPEECH_OBJECT_VEHICLE:
        return "vehicle";
    case SPEECH_OBJECT_OBSTACLE:
        return "obstacle";
    case SPEECH_OBJECT_TRAFFIC_LIGHT:
        return "traffic_light";
    default:
        return "unknown";
    }
}

const char *speech_semantics_direction_to_string(speech_direction_t direction)
{
    switch (direction) {
    case SPEECH_DIRECTION_LEFT:
        return "left";
    case SPEECH_DIRECTION_CENTER:
        return "center";
    case SPEECH_DIRECTION_RIGHT:
        return "right";
    default:
        return "unknown";
    }
}

static const char *risk_to_string(const speech_distance_observation_t *distance)
{
    if (!distance || !distance->front_valid) {
        return "unknown";
    }
    if (distance->front_mm <= DISTANCE_CRITICAL_MM) {
        return "critical";
    }
    if (distance->front_mm <= DISTANCE_WARNING_MM) {
        return "warning";
    }
    if (distance->front_mm <= DISTANCE_CAUTION_MM) {
        return "caution";
    }
    return "clear";
}

static speech_direction_t choose_vision_direction(const speech_vision_observation_t *vision)
{
    if (!vision || vision->count == 0) {
        return SPEECH_DIRECTION_UNKNOWN;
    }
    if (vision->center_count >= vision->left_count && vision->center_count >= vision->right_count) {
        return SPEECH_DIRECTION_CENTER;
    }
    if (vision->left_count >= vision->right_count) {
        return SPEECH_DIRECTION_LEFT;
    }
    return SPEECH_DIRECTION_RIGHT;
}

static const char *choose_advice(const speech_distance_observation_t *distance)
{
    if (!distance || !distance->front_valid) {
        return "notice";
    }
    if (distance->front_mm > DISTANCE_CAUTION_MM) {
        return "continue";
    }
    if (distance->front_mm <= DISTANCE_CRITICAL_MM) {
        return "stop";
    }

    if (distance->left_valid && distance->right_valid) {
        if (distance->left_mm > distance->right_mm + 300) {
            return "turn_left";
        }
        if (distance->right_mm > distance->left_mm + 300) {
            return "turn_right";
        }
    } else if (distance->left_valid && distance->left_mm > DISTANCE_CAUTION_MM) {
        return "turn_left";
    } else if (distance->right_valid && distance->right_mm > DISTANCE_CAUTION_MM) {
        return "turn_right";
    }

    return "slow_down";
}

#if CONFIG_SPEECH_SEMANTICS_ENABLE_CLOUD_LLM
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

static void cloud_scene_answer_cb(esp_err_t err, const char *answer, void *user_ctx)
{
    (void)user_ctx;
    if (err != ESP_OK || answer == NULL || answer[0] == '\0') {
        ESP_LOGW(TAG, "cloud scene prompt failed: %s", esp_err_to_name(err));
        return;
    }

    char escaped[384];
    json_escape(answer, escaped, sizeof(escaped));
    char detail[512];
    snprintf(detail, sizeof(detail),
             "{\"text\":\"%s\",\"source\":\"cloud_llm\",\"route\":\"cloud_tts\","
             "\"priority\":\"normal\",\"interrupt\":false,\"speak_style\":\"brief_context\"}",
             escaped);
    ESP_LOGI(TAG, "cloud scene answer received: bytes=%u", (unsigned)strlen(answer));
    speech_player_emit_event("tts_request", detail);
}
#endif

static void remember_scene_context(const speech_policy_scene_t *scene,
                                   const speech_policy_decision_t *decision)
{
    if (!scene || !decision) {
        return;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000;
    if (s_context_lock != NULL) {
        xSemaphoreTake(s_context_lock, portMAX_DELAY);
    }
    snprintf(s_recent_context[s_recent_context_next],
             sizeof(s_recent_context[s_recent_context_next]),
             "t=%lldms source=%s object=%s count=%u direction=%s risk=%s advice=%s distance_mm=%d priority=%s state=%s",
             (long long)now_ms,
             scene->source ? scene->source : "unknown",
             scene->object ? scene->object : "unknown",
             scene->count,
             scene->direction ? scene->direction : "unknown",
             scene->risk ? scene->risk : "unknown",
             scene->advice ? scene->advice : "notice",
             scene->front_distance_mm,
             speech_policy_priority_to_string(decision->priority),
             decision->state_hint ? decision->state_hint : "unknown");
    s_recent_context_next = (s_recent_context_next + 1) % 4;
    if (s_recent_context_count < 4) {
        s_recent_context_count++;
    }
    if (s_context_lock != NULL) {
        xSemaphoreGive(s_context_lock);
    }
}

static void remember_context_line(const char *line)
{
    if (!line || line[0] == '\0') {
        return;
    }
    if (s_context_lock != NULL) {
        xSemaphoreTake(s_context_lock, portMAX_DELAY);
    }
    strlcpy(s_recent_context[s_recent_context_next],
            line,
            sizeof(s_recent_context[s_recent_context_next]));
    s_recent_context_next = (s_recent_context_next + 1) % 4;
    if (s_recent_context_count < 4) {
        s_recent_context_count++;
    }
    if (s_context_lock != NULL) {
        xSemaphoreGive(s_context_lock);
    }
}

static uint8_t count_low_bits(uint8_t value)
{
    uint8_t count = 0;
    while (value) {
        count += value & 1;
        value >>= 1;
    }
    return count;
}

static bool filter_pedestrian_vision_for_speech(const speech_vision_observation_t *vision)
{
    if (!vision || vision->object != SPEECH_OBJECT_PEDESTRIAN || vision->count == 0) {
        return true;
    }

    const int64_t now_ms = esp_timer_get_time() / 1000;
    const bool has_center = vision->center_count > 0;
    const bool has_front_distance = s_distance.front_valid;
    const uint16_t front_mm = has_front_distance ? s_distance.front_mm : 0;

    if (!has_center) {
        s_center_pedestrian_stability_mask = (uint8_t)((s_center_pedestrian_stability_mask << 1) & 0x07);
        return true;
    }

    s_center_pedestrian_stability_mask =
        (uint8_t)(((s_center_pedestrian_stability_mask << 1) | 1U) & 0x07);
    const uint32_t frame_area = (uint32_t)vision->frame_width * vision->frame_height;
    const bool large_nearby_target = frame_area > 0 && vision->nearest_area >= frame_area / 12;
    if (large_nearby_target) {
        s_last_center_pedestrian_us = esp_timer_get_time();
        return true;
    }
    if (count_low_bits(s_center_pedestrian_stability_mask) < 2) {
        char line[192];
        snprintf(line, sizeof(line),
                 "t=%lldms source=vision object=pedestrian count=%u direction=center risk=pending_stability distance_mm=%d state=kept_context_only",
                 (long long)now_ms,
                 vision->count,
                 has_front_distance ? (int)front_mm : -1);
        remember_context_line(line);
        ESP_LOGI(TAG, "center pedestrian waiting for stable frames: mask=0x%02x distance_mm=%d",
                 s_center_pedestrian_stability_mask,
                 has_front_distance ? (int)front_mm : -1);
        return false;
    }

    s_last_center_pedestrian_us = esp_timer_get_time();
    return true;
}

static void maybe_queue_cloud_scene_prompt(const speech_policy_scene_t *scene,
                                           const speech_policy_decision_t *decision)
{
#if CONFIG_SPEECH_SEMANTICS_ENABLE_CLOUD_LLM
    if (!scene || !decision || decision->priority < SPEECH_POLICY_PRIORITY_NORMAL ||
        decision->route != SPEECH_POLICY_ROUTE_CLOUD_TTS) {
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    const int64_t min_interval_us = (int64_t)CONFIG_SPEECH_SEMANTICS_CLOUD_MIN_INTERVAL_MS * 1000;
    if (s_last_cloud_llm_us != 0 && now_us - s_last_cloud_llm_us < min_interval_us) {
        return;
    }

    char prompt[512];
    snprintf(prompt, sizeof(prompt),
             "You are an assistant for a blind traveler. Reply in natural Chinese. "
             "Output only one short paragraph. Do not use quotes, markdown, lists, explanations, or alternatives. "
             "Mode: navigation_alert. Aim for about %d Chinese characters. Prefer direction + object + action. "
             "For dangerous scenes, give the action first and do not ramble. "
             "If you do not understand, ask the user in Chinese to repeat the question. "
             "Never mention model failures, empty model output, JSON, HTTP, or other internal errors. "
             "Scene: source=%s, object=%s, count=%u, direction=%s, risk=%s, advice=%s, "
             "front_distance_mm=%d, left_distance_mm=%d, right_distance_mm=%d.",
             CONFIG_SPEECH_SEMANTICS_CLOUD_NAV_MAX_CHINESE_CHARS,
             scene->source ? scene->source : "unknown",
             scene->object ? scene->object : "unknown",
             scene->count,
             scene->direction ? scene->direction : "unknown",
             scene->risk ? scene->risk : "unknown",
             scene->advice ? scene->advice : "notice",
             scene->front_distance_mm,
             scene->left_distance_mm,
             scene->right_distance_mm);

    const cloud_llm_request_t request = {
        .prompt = prompt,
        .callback = cloud_scene_answer_cb,
        .user_ctx = NULL,
    };
    esp_err_t ret = cloud_llm_submit_text_async(&request);
    if (ret == ESP_OK) {
        s_last_cloud_llm_us = now_us;
    } else {
        ESP_LOGW(TAG, "queue cloud scene prompt failed: %s", esp_err_to_name(ret));
    }
#else
    (void)scene;
    (void)decision;
#endif
}

static bool emit_distance_template_if_needed(const speech_policy_scene_t *scene,
                                             const speech_policy_decision_t *decision,
                                             int64_t origin_timestamp_us)
{
    if (!scene || !decision || strcmp(scene->source ? scene->source : "", "distance") != 0) {
        return false;
    }

    if (scene->front_distance_mm <= 0 || scene->front_distance_mm > 800) {
        return true;
    }

    speech_player_priority_t priority = SPEECH_PLAYER_PRIORITY_NORMAL;
    if (decision->priority == SPEECH_POLICY_PRIORITY_CRITICAL) {
        priority = SPEECH_PLAYER_PRIORITY_CRITICAL;
    } else if (decision->priority == SPEECH_POLICY_PRIORITY_HIGH) {
        priority = SPEECH_PLAYER_PRIORITY_HIGH;
    }
    const speech_player_sample_request_t request = {
        .sample = SPEECH_SAMPLE_OBSTACLE_ALERT,
        .priority = priority,
        .ttl_ms = priority == SPEECH_PLAYER_PRIORITY_CRITICAL ? 1000 : 3000,
        .dedup_key = 0xd100U + (uint32_t)priority,
        .interrupt = decision->interrupt,
        .origin_timestamp_us = origin_timestamp_us,
    };
    esp_err_t ret = speech_player_submit_sample(&request, NULL);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "queue local distance alert failed: %s", esp_err_to_name(ret));
    }
    return true;
}
static bool emit_fused_vision_template_if_needed(const speech_policy_scene_t *scene,
                                                 const speech_policy_decision_t *decision)
{
    if (!scene || !decision || strcmp(scene->source ? scene->source : "", "vision") != 0) {
        return false;
    }
    if (decision->route != SPEECH_POLICY_ROUTE_CLOUD_TTS) {
        return false;
    }
    if (scene->front_distance_mm <= 0 || strcmp(scene->object ? scene->object : "", "pedestrian") != 0) {
        return false;
    }
    if (strcmp(decision->state_hint ? decision->state_hint : "", "still_present") == 0) {
        return true;
    }

    const int meters = scene->front_distance_mm / 1000;
    const int decimeter = (scene->front_distance_mm % 1000) / 100;
    char detail[256];
    snprintf(detail, sizeof(detail),
             "{\"text\":\"\\u524d\\u65b9%d.%d\\u7c73\\u6709\\u884c\\u4eba\\uff0c\\u8bf7\\u51cf\\u901f\\u3002\","
             "\"source\":\"vision_distance_template\",\"route\":\"cloud_tts\","
             "\"priority\":\"%s\",\"interrupt\":%s,\"speak_style\":\"short_action\"}",
             meters,
             decimeter,
             speech_policy_priority_to_string(decision->priority),
             decision->interrupt ? "true" : "false");
    speech_player_emit_event("tts_request", detail);
    return true;
}

static void emit_scene_update(const speech_vision_observation_t *vision,
                              const speech_distance_observation_t *distance,
                              const char *source)
{
    const speech_direction_t direction = choose_vision_direction(vision);
    const bool side_vision = vision != NULL && source != NULL &&
                             strcmp(source, "vision") == 0 &&
                             direction != SPEECH_DIRECTION_CENTER;
    const speech_distance_observation_t *scene_distance = side_vision ? NULL : distance;
    const char *risk = risk_to_string(scene_distance);
    const char *advice = choose_advice(scene_distance);
    speech_policy_scene_t scene = {
        .source = source ? source : "unknown",
        .object = vision ? speech_semantics_object_to_string(vision->object) : "unknown",
        .direction = speech_semantics_direction_to_string(direction),
        .risk = risk,
        .advice = advice,
        .count = vision ? vision->count : 0,
        .left_count = vision ? vision->left_count : 0,
        .center_count = vision ? vision->center_count : 0,
        .right_count = vision ? vision->right_count : 0,
        .front_distance_mm = scene_distance && scene_distance->front_valid
                                 ? scene_distance->front_mm : -1,
        .left_distance_mm = scene_distance && scene_distance->left_valid
                                ? scene_distance->left_mm : -1,
        .right_distance_mm = scene_distance && scene_distance->right_valid
                                 ? scene_distance->right_mm : -1,
        .nearest_area = vision ? vision->nearest_area : 0,
    };
    speech_policy_decision_t decision = speech_policy_evaluate_scene(&scene);
    if (decision.should_emit) {
        remember_scene_context(&scene, &decision);
    }
    if (!decision.should_emit) {
        if (decision.suppression_reason) {
            ESP_LOGD(TAG, "scene update suppressed: %s", decision.suppression_reason);
        }
        return;
    }

    char detail[640];
    snprintf(detail, sizeof(detail),
             "{\"source\":\"%s\",\"object\":\"%s\",\"count\":%u,\"direction\":\"%s\","
             "\"left_count\":%u,\"center_count\":%u,\"right_count\":%u,"
             "\"front_distance_mm\":%d,\"left_distance_mm\":%d,\"right_distance_mm\":%d,"
             "\"risk\":\"%s\",\"advice\":\"%s\",\"nearest_area\":%" PRIu32 ","
             "\"policy_mode\":\"%s\",\"priority\":\"%s\",\"interrupt\":%s,"
             "\"route\":\"%s\",\"speak_style\":\"%s\",\"state_hint\":\"%s\"}",
             scene.source,
             scene.object,
             scene.count,
             scene.direction,
             scene.left_count,
             scene.center_count,
             scene.right_count,
             scene.front_distance_mm,
             scene.left_distance_mm,
             scene.right_distance_mm,
             scene.risk,
             scene.advice,
             scene.nearest_area,
             speech_policy_mode_to_string(speech_policy_get_mode()),
             speech_policy_priority_to_string(decision.priority),
             decision.interrupt ? "true" : "false",
             speech_policy_route_to_string(decision.route),
             decision.speak_style,
             decision.state_hint);

    ESP_LOGI(TAG, "scene update: %s", detail);
    speech_player_emit_event("scene_update", detail);
    if (emit_distance_template_if_needed(&scene, &decision,
                                         scene_distance ? scene_distance->timestamp_us : 0)) {
        return;
    }
    if (emit_fused_vision_template_if_needed(&scene, &decision)) {
        return;
    }
    if (decision.route == SPEECH_POLICY_ROUTE_LOCAL_WAV) {
        speech_player_priority_t priority =
            decision.priority == SPEECH_POLICY_PRIORITY_CRITICAL ? SPEECH_PLAYER_PRIORITY_CRITICAL :
            decision.priority == SPEECH_POLICY_PRIORITY_HIGH ? SPEECH_PLAYER_PRIORITY_HIGH :
            SPEECH_PLAYER_PRIORITY_NORMAL;
        const speech_player_sample_request_t request = {
            .sample = SPEECH_SAMPLE_OBSTACLE_ALERT,
            .priority = priority,
            .ttl_ms = priority >= SPEECH_PLAYER_PRIORITY_HIGH ? 2000 : 5000,
            .dedup_key = 0x5100U + ((uint32_t)priority << 8),
            .interrupt = decision.interrupt,
        };
        esp_err_t play_ret = speech_player_submit_sample(&request, NULL);
        if (play_ret != ESP_OK) {
            ESP_LOGW(TAG, "queue local scene WAV failed: %s", esp_err_to_name(play_ret));
        }
        return;
    }
    maybe_queue_cloud_scene_prompt(&scene, &decision);
}

static observation_health_t to_observation_health(speech_observation_health_t health)
{
    switch (health) {
    case SPEECH_OBSERVATION_HEALTH_OK:
        return OBSERVATION_HEALTH_OK;
    case SPEECH_OBSERVATION_HEALTH_DEGRADED:
        return OBSERVATION_HEALTH_DEGRADED;
    case SPEECH_OBSERVATION_HEALTH_UNAVAILABLE:
        return OBSERVATION_HEALTH_UNAVAILABLE;
    case SPEECH_OBSERVATION_HEALTH_STALE:
        return OBSERVATION_HEALTH_STALE;
    default:
        return OBSERVATION_HEALTH_UNKNOWN;
    }
}

static speech_observation_health_t from_observation_health(observation_health_t health)
{
    switch (health) {
    case OBSERVATION_HEALTH_OK:
        return SPEECH_OBSERVATION_HEALTH_OK;
    case OBSERVATION_HEALTH_DEGRADED:
        return SPEECH_OBSERVATION_HEALTH_DEGRADED;
    case OBSERVATION_HEALTH_UNAVAILABLE:
        return SPEECH_OBSERVATION_HEALTH_UNAVAILABLE;
    case OBSERVATION_HEALTH_STALE:
        return SPEECH_OBSERVATION_HEALTH_STALE;
    default:
        return SPEECH_OBSERVATION_HEALTH_UNKNOWN;
    }
}

static distance_zone_t classify_distance_zone(uint16_t distance_mm)
{
    if (distance_mm == 0 || distance_mm > DISTANCE_CAUTION_MM) {
        return DISTANCE_ZONE_CLEAR;
    }
    if (distance_mm <= DISTANCE_CRITICAL_MM) {
        return DISTANCE_ZONE_CRITICAL;
    }
    if (distance_mm <= DISTANCE_WARNING_MM) {
        return DISTANCE_ZONE_WARNING;
    }
    return DISTANCE_ZONE_CAUTION;
}

static uint32_t distance_repeat_ms(distance_zone_t zone)
{
    switch (zone) {
    case DISTANCE_ZONE_CRITICAL:
        return DISTANCE_CRITICAL_REPEAT_MS;
    case DISTANCE_ZONE_WARNING:
        return DISTANCE_WARNING_REPEAT_MS;
    case DISTANCE_ZONE_CAUTION:
        return DISTANCE_CAUTION_REPEAT_MS;
    default:
        return 0;
    }
}

static void emit_distance_clear_event(observation_health_t health, uint32_t sequence,
                                      bool invalidate_distance)
{
    const bool had_hazard = s_distance_zone != DISTANCE_ZONE_CLEAR;
    s_distance_zone = DISTANCE_ZONE_CLEAR;
    s_last_distance_emit_us = 0;
    s_distance_exit_candidate_us = 0;
    speech_policy_clear_hazard("distance", "obstacle");
    if (invalidate_distance) {
        memset(&s_distance, 0, sizeof(s_distance));
        s_distance.health = from_observation_health(health);
    }
    if (had_hazard) {
        char detail[192];
        snprintf(detail, sizeof(detail),
                 "{\"source\":\"distance\",\"state\":\"clear\",\"health\":%d,"
                 "\"sequence\":%" PRIu32 ",\"distance_valid\":%s}",
                 (int)health,
                 sequence,
                 invalidate_distance ? "false" : "true");
        speech_player_emit_event("scene_clear", detail);
        ESP_LOGI(TAG, "distance hazard cleared: health=%d sequence=%" PRIu32,
                 (int)health, sequence);
    }
}

static bool stored_distance_is_fresh(void)
{
    if (!s_distance.front_valid || s_distance.timestamp_us <= 0 || s_distance.ttl_ms == 0) {
        return false;
    }
    const int64_t now_us = esp_timer_get_time();
    return now_us < s_distance.timestamp_us ||
           now_us - s_distance.timestamp_us < (int64_t)s_distance.ttl_ms * 1000;
}

static void process_distance_observation(const observation_t *observation)
{
    const int64_t semantic_us = esp_timer_get_time();
    if (observation->timestamp_us > 0 && semantic_us >= observation->timestamp_us) {
        runtime_metrics_record(RUNTIME_METRIC_TINYF_FRAME_TO_SEMANTIC_US,
                               (uint32_t)(semantic_us - observation->timestamp_us));
    }
    if (observation->kind != OBSERVATION_KIND_UPDATE ||
        observation->health == OBSERVATION_HEALTH_UNAVAILABLE ||
        observation->health == OBSERVATION_HEALTH_STALE ||
        !observation->data.distance.front_valid ||
        observation->data.distance.front_mm == 0 ||
        observation->data.distance.front_mm > UINT16_MAX) {
        emit_distance_clear_event(observation->health, observation->sequence, true);
        return;
    }

    s_distance = (speech_distance_observation_t) {
        .front_valid = observation->data.distance.front_valid,
        .left_valid = observation->data.distance.left_valid,
        .right_valid = observation->data.distance.right_valid,
        .front_mm = (uint16_t)observation->data.distance.front_mm,
        .left_mm = observation->data.distance.left_mm <= UINT16_MAX
                       ? (uint16_t)observation->data.distance.left_mm : 0,
        .right_mm = observation->data.distance.right_mm <= UINT16_MAX
                        ? (uint16_t)observation->data.distance.right_mm : 0,
        .confidence = observation->data.distance.confidence,
        .timestamp_us = observation->timestamp_us,
        .ttl_ms = observation->ttl_ms,
        .health = from_observation_health(observation->health),
    };

    const distance_zone_t zone = classify_distance_zone(s_distance.front_mm);
    if (zone == DISTANCE_ZONE_CLEAR) {
        if (s_distance_zone == DISTANCE_ZONE_CLEAR) {
            return;
        }
        if (s_distance.front_mm <= DISTANCE_CLEAR_RESET_MM) {
            s_distance_exit_candidate_us = 0;
            return;
        }
        const int64_t now_us = esp_timer_get_time();
        if (s_distance_exit_candidate_us == 0) {
            s_distance_exit_candidate_us = now_us;
            return;
        }
        if (now_us - s_distance_exit_candidate_us <
            (int64_t)DISTANCE_EXIT_STABLE_MS * 1000) {
            return;
        }
        emit_distance_clear_event(observation->health, observation->sequence, false);
        return;
    }
    s_distance_exit_candidate_us = 0;

    const int64_t now_us = esp_timer_get_time();
    const bool zone_changed = zone != s_distance_zone;
    const uint32_t repeat_ms = distance_repeat_ms(zone);
    if (!zone_changed && s_last_distance_emit_us != 0 &&
        now_us - s_last_distance_emit_us < (int64_t)repeat_ms * 1000) {
        return;
    }

    ESP_LOGI(TAG, "distance hazard %s: zone=%d distance=%u mm sequence=%" PRIu32,
             s_distance_zone == DISTANCE_ZONE_CLEAR ? "entered" :
             zone_changed ? "changed" : "repeated",
             (int)zone,
             (unsigned)s_distance.front_mm,
             observation->sequence);
    s_distance_zone = zone;
    s_last_distance_emit_us = now_us;
    speech_vision_observation_t obstacle = {
        .object = SPEECH_OBJECT_OBSTACLE,
        .count = 1,
        .center_count = 1,
        .timestamp_us = observation->timestamp_us,
        .ttl_ms = observation->ttl_ms,
        .health = from_observation_health(observation->health),
    };
    emit_scene_update(&obstacle, &s_distance, "distance");
}

static void clear_vision_hazards(void)
{
    s_center_pedestrian_stability_mask = 0;
    s_last_center_pedestrian_us = 0;
    speech_policy_clear_hazard("vision", "pedestrian");
    speech_policy_clear_hazard("vision", "face");
    speech_policy_clear_hazard("vision", "vehicle");
    speech_policy_clear_hazard("vision", "obstacle");
    speech_policy_clear_hazard("vision", "traffic_light");
}

static void speech_observation_handler(const observation_t *observation, void *user_ctx)
{
    (void)user_ctx;
    if (observation == NULL) {
        return;
    }
    if (observation->source == OBSERVATION_SOURCE_DISTANCE) {
        process_distance_observation(observation);
        return;
    }
    if (observation->source != OBSERVATION_SOURCE_VISION) {
        return;
    }
    if (observation->kind != OBSERVATION_KIND_UPDATE ||
        observation->health == OBSERVATION_HEALTH_STALE ||
        observation->health == OBSERVATION_HEALTH_UNAVAILABLE ||
        observation->data.vision.count == 0) {
        clear_vision_hazards();
        return;
    }

    if (s_distance.front_valid && !stored_distance_is_fresh()) {
        emit_distance_clear_event(OBSERVATION_HEALTH_STALE, 0, true);
    }
    const observation_vision_t *source = &observation->data.vision;
    speech_vision_observation_t vision = {
        .object = (speech_object_t)source->object,
        .count = source->count,
        .left_count = source->left_count,
        .center_count = source->center_count,
        .right_count = source->right_count,
        .nearest_area = source->nearest_area,
        .frame_width = source->frame_width,
        .frame_height = source->frame_height,
        .timestamp_us = observation->timestamp_us,
        .ttl_ms = observation->ttl_ms,
        .health = from_observation_health(observation->health),
    };
    if (filter_pedestrian_vision_for_speech(&vision)) {
        emit_scene_update(&vision, &s_distance, "vision");
    }
}

esp_err_t speech_semantics_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }
    if (s_context_lock == NULL) {
        s_context_lock = xSemaphoreCreateMutex();
        if (s_context_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    memset(&s_distance, 0, sizeof(s_distance));
    s_last_cloud_llm_us = 0;
    memset(s_recent_context, 0, sizeof(s_recent_context));
    s_recent_context_next = 0;
    s_recent_context_count = 0;
    s_center_pedestrian_stability_mask = 0;
    s_last_center_pedestrian_us = 0;
    s_distance_zone = DISTANCE_ZONE_CLEAR;
    s_last_distance_emit_us = 0;
    s_distance_exit_candidate_us = 0;

    esp_err_t ret = speech_policy_init();
    if (ret == ESP_OK) {
        ret = observation_bus_init();
    }
    if (ret == ESP_OK) {
        ret = observation_bus_subscribe(speech_observation_handler, NULL);
    }
    if (ret == ESP_OK) {
        s_initialized = true;
    }
    return ret;
}

void speech_semantics_get_recent_context(char *out, size_t out_size)
{
    if (out == NULL || out_size == 0) {
        return;
    }
    out[0] = '\0';
    if (s_context_lock != NULL) {
        xSemaphoreTake(s_context_lock, portMAX_DELAY);
    }
    if (s_recent_context_count == 0) {
        strlcpy(out, "no recent scene context", out_size);
        if (s_context_lock != NULL) {
            xSemaphoreGive(s_context_lock);
        }
        return;
    }
    size_t used = 0;
    for (uint8_t i = 0; i < s_recent_context_count; i++) {
        const uint8_t idx = (s_recent_context_next + 4 - s_recent_context_count + i) % 4;
        int written = snprintf(out + used, out_size - used, "%s%s",
                               used == 0 ? "" : " | ",
                               s_recent_context[idx]);
        if (written < 0) {
            break;
        }
        if ((size_t)written >= out_size - used) {
            used = out_size - 1;
            break;
        }
        used += (size_t)written;
    }
    if (s_context_lock != NULL) {
        xSemaphoreGive(s_context_lock);
    }
}

void speech_semantics_submit_vision(const speech_vision_observation_t *vision)
{
    if (!vision) {
        return;
    }
    observation_t observation = {
        .source = OBSERVATION_SOURCE_VISION,
        .kind = vision->count > 0 ? OBSERVATION_KIND_UPDATE : OBSERVATION_KIND_CLEAR,
        .health = to_observation_health(vision->health),
        .timestamp_us = vision->timestamp_us,
        .ttl_ms = vision->ttl_ms,
        .data.vision = {
            .object = (uint8_t)vision->object,
            .count = vision->count,
            .left_count = vision->left_count,
            .center_count = vision->center_count,
            .right_count = vision->right_count,
            .nearest_area = vision->nearest_area,
            .frame_width = vision->frame_width,
            .frame_height = vision->frame_height,
        },
    };
    if (observation.health == OBSERVATION_HEALTH_UNKNOWN) {
        observation.health = OBSERVATION_HEALTH_OK;
    }
    esp_err_t ret = observation_bus_publish(&observation);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "publish vision observation failed: %s", esp_err_to_name(ret));
    }
}

void speech_semantics_submit_distance(const speech_distance_observation_t *distance)
{
    if (!distance) {
        return;
    }
    const bool valid = distance->front_valid && distance->front_mm > 0;
    observation_t observation = {
        .source = OBSERVATION_SOURCE_DISTANCE,
        .kind = valid ? OBSERVATION_KIND_UPDATE : OBSERVATION_KIND_CLEAR,
        .health = to_observation_health(distance->health),
        .timestamp_us = distance->timestamp_us,
        .ttl_ms = distance->ttl_ms,
        .data.distance = {
            .front_mm = distance->front_mm,
            .left_mm = distance->left_mm,
            .right_mm = distance->right_mm,
            .confidence = distance->confidence,
            .front_valid = distance->front_valid,
            .left_valid = distance->left_valid,
            .right_valid = distance->right_valid,
        },
    };
    if (observation.health == OBSERVATION_HEALTH_UNKNOWN) {
        observation.health = valid ? OBSERVATION_HEALTH_OK : OBSERVATION_HEALTH_UNAVAILABLE;
    }
    esp_err_t ret = observation_bus_publish(&observation);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "publish distance observation failed: %s", esp_err_to_name(ret));
    }
}

void speech_semantics_submit_front_distance_mm(uint16_t front_mm)
{
    speech_distance_observation_t distance = {
        .front_valid = front_mm > 0,
        .front_mm = front_mm,
        .timestamp_us = esp_timer_get_time(),
        .ttl_ms = observation_bus_default_ttl_ms(OBSERVATION_SOURCE_DISTANCE),
        .health = front_mm > 0 ? SPEECH_OBSERVATION_HEALTH_OK :
                                SPEECH_OBSERVATION_HEALTH_UNAVAILABLE,
    };
    speech_semantics_submit_distance(&distance);
}

void speech_semantics_clear_distance(speech_observation_health_t health, int64_t timestamp_us)
{
    speech_distance_observation_t distance = {
        .timestamp_us = timestamp_us,
        .health = health,
    };
    speech_semantics_submit_distance(&distance);
}
