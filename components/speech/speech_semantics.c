#include "speech_semantics.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "cloud_llm.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "speech_player.h"
#include "speech_policy.h"

static const char *TAG = "speech_semantics";

static const uint16_t DISTANCE_CRITICAL_MM = 300;
static const uint16_t DISTANCE_WARNING_MM = 500;
static const uint16_t DISTANCE_CAUTION_MM = 800;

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
    ESP_LOGI(TAG, "cloud scene answer: %s", escaped);
    speech_player_emit_event("tts_request", detail);
}

static void remember_scene_context(const speech_policy_scene_t *scene,
                                   const speech_policy_decision_t *decision)
{
    if (!scene || !decision) {
        return;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000;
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
}

static void remember_context_line(const char *line)
{
    if (!line || line[0] == '\0') {
        return;
    }
    strlcpy(s_recent_context[s_recent_context_next],
            line,
            sizeof(s_recent_context[s_recent_context_next]));
    s_recent_context_next = (s_recent_context_next + 1) % 4;
    if (s_recent_context_count < 4) {
        s_recent_context_count++;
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
        char line[192];
        snprintf(line, sizeof(line),
                 "t=%lldms source=vision object=pedestrian count=%u direction=side risk=filtered_side distance_mm=%d state=kept_context_only",
                 (long long)now_ms,
                 vision->count,
                 has_front_distance ? (int)front_mm : -1);
        remember_context_line(line);
        ESP_LOGI(TAG, "side pedestrian kept as context only: count=%u distance_mm=%d",
                 vision->count,
                 has_front_distance ? (int)front_mm : -1);
        s_center_pedestrian_stability_mask = (uint8_t)((s_center_pedestrian_stability_mask << 1) & 0x07);
        return false;
    }

    s_center_pedestrian_stability_mask =
        (uint8_t)(((s_center_pedestrian_stability_mask << 1) | 1U) & 0x07);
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
    if (!scene || !decision || decision->priority < SPEECH_POLICY_PRIORITY_NORMAL) {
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
                                             const speech_policy_decision_t *decision)
{
    if (!scene || !decision || strcmp(scene->source ? scene->source : "", "distance") != 0) {
        return false;
    }

    if (scene->front_distance_mm <= 0 || scene->front_distance_mm > 800) {
        return true;
    }

    const bool recent_center_pedestrian =
        s_last_center_pedestrian_us != 0 &&
        esp_timer_get_time() - s_last_center_pedestrian_us <= 5000000;
    char detail[256];
    if (scene->front_distance_mm < 300) {
        if (recent_center_pedestrian) {
            snprintf(detail, sizeof(detail),
                     "{\"text\":\"\\u524d\\u65b90.3\\u7c73\\u5185\\u6709\\u884c\\u4eba\\uff0c\\u8bf7\\u505c\\u4e0b\\u786e\\u8ba4\\u3002\","
                     "\"source\":\"distance_template\",\"route\":\"cloud_tts\","
                     "\"priority\":\"%s\",\"interrupt\":%s,\"speak_style\":\"urgent_short\"}",
                     speech_policy_priority_to_string(decision->priority),
                     decision->interrupt ? "true" : "false");
        } else {
            snprintf(detail, sizeof(detail),
                     "{\"text\":\"\\u5f53\\u524d\\u8ddd\\u79bb\\u5df2\\u7ecf\\u5c0f\\u4e8e0.3\\u7c73\\u3002\","
                     "\"source\":\"distance_template\",\"route\":\"cloud_tts\","
                     "\"priority\":\"%s\",\"interrupt\":%s,\"speak_style\":\"urgent_short\"}",
                     speech_policy_priority_to_string(decision->priority),
                     decision->interrupt ? "true" : "false");
        }
        speech_player_emit_event("tts_request", detail);
        return true;
    }

    const int meters = scene->front_distance_mm / 1000;
    const int decimeter = (scene->front_distance_mm % 1000) / 100;
    if (recent_center_pedestrian) {
        snprintf(detail, sizeof(detail),
                 "{\"text\":\"\\u524d\\u65b9%d.%d\\u7c73\\u6709\\u884c\\u4eba\\uff0c\\u8bf7\\u6162\\u884c\\u3002\","
                 "\"source\":\"distance_template\",\"route\":\"cloud_tts\","
                 "\"priority\":\"%s\",\"interrupt\":%s,\"speak_style\":\"short_action\"}",
                 meters,
                 decimeter,
                 speech_policy_priority_to_string(decision->priority),
                 decision->interrupt ? "true" : "false");
    } else {
        snprintf(detail, sizeof(detail),
                 "{\"text\":\"\\u524d\\u65b9%d.%d\\u7c73\\u6709\\u969c\\u788d\\uff0c\\u8bf7\\u6162\\u884c\\u3002\","
                 "\"source\":\"distance_template\",\"route\":\"cloud_tts\","
                 "\"priority\":\"%s\",\"interrupt\":%s,\"speak_style\":\"short_action\"}",
                 meters,
                 decimeter,
                 speech_policy_priority_to_string(decision->priority),
                 decision->interrupt ? "true" : "false");
    }
    speech_player_emit_event("tts_request", detail);
    return true;
}
static bool emit_fused_vision_template_if_needed(const speech_policy_scene_t *scene,
                                                 const speech_policy_decision_t *decision)
{
    if (!scene || !decision || strcmp(scene->source ? scene->source : "", "vision") != 0) {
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
    const char *risk = risk_to_string(distance);
    const char *advice = choose_advice(distance);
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
        .front_distance_mm = distance && distance->front_valid ? distance->front_mm : -1,
        .left_distance_mm = distance && distance->left_valid ? distance->left_mm : -1,
        .right_distance_mm = distance && distance->right_valid ? distance->right_mm : -1,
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
    if (emit_distance_template_if_needed(&scene, &decision)) {
        return;
    }
    if (emit_fused_vision_template_if_needed(&scene, &decision)) {
        return;
    }
    if (decision.route == SPEECH_POLICY_ROUTE_LOCAL_WAV) {
        esp_err_t play_ret = speech_player_play_sample_async(SPEECH_SAMPLE_OBSTACLE_ALERT);
        if (play_ret != ESP_OK) {
            ESP_LOGW(TAG, "queue local scene WAV failed: %s", esp_err_to_name(play_ret));
        }
    }
    maybe_queue_cloud_scene_prompt(&scene, &decision);
}

esp_err_t speech_semantics_init(void)
{
    memset(&s_distance, 0, sizeof(s_distance));
    s_last_cloud_llm_us = 0;
    memset(s_recent_context, 0, sizeof(s_recent_context));
    s_recent_context_next = 0;
    s_recent_context_count = 0;
    s_center_pedestrian_stability_mask = 0;
    s_last_center_pedestrian_us = 0;
    return speech_policy_init();
}

void speech_semantics_get_recent_context(char *out, size_t out_size)
{
    if (out == NULL || out_size == 0) {
        return;
    }
    out[0] = '\0';
    if (s_recent_context_count == 0) {
        strlcpy(out, "no recent scene context", out_size);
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
}

void speech_semantics_submit_vision(const speech_vision_observation_t *vision)
{
    if (!vision || vision->count == 0) {
        return;
    }
    if (!filter_pedestrian_vision_for_speech(vision)) {
        return;
    }
    emit_scene_update(vision, &s_distance, "vision");
}

void speech_semantics_submit_distance(const speech_distance_observation_t *distance)
{
    if (!distance) {
        return;
    }
    s_distance = *distance;
    if (!s_distance.front_valid || s_distance.front_mm == 0 || s_distance.front_mm > 800) {
        s_distance.front_valid = false;
        return;
    }

    speech_vision_observation_t obstacle = {
        .object = SPEECH_OBJECT_OBSTACLE,
        .count = distance->front_valid ? 1 : 0,
        .center_count = distance->front_valid ? 1 : 0,
    };
    emit_scene_update(&obstacle, &s_distance, "distance");
}

void speech_semantics_submit_front_distance_mm(uint16_t front_mm)
{
    speech_distance_observation_t distance = {
        .front_valid = front_mm > 0,
        .front_mm = front_mm,
    };
    speech_semantics_submit_distance(&distance);
}
