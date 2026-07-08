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

static const uint16_t DISTANCE_CRITICAL_MM = 600;
static const uint16_t DISTANCE_WARNING_MM = 1200;
static const uint16_t DISTANCE_CAUTION_MM = 2000;

#ifndef CONFIG_SPEECH_SEMANTICS_CLOUD_NAV_MAX_CHINESE_CHARS
#define CONFIG_SPEECH_SEMANTICS_CLOUD_NAV_MAX_CHINESE_CHARS 18
#endif

static speech_distance_observation_t s_distance;
static int64_t s_last_cloud_llm_us;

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
    return speech_policy_init();
}

void speech_semantics_submit_vision(const speech_vision_observation_t *vision)
{
    if (!vision || vision->count == 0) {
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
        .front_valid = true,
        .front_mm = front_mm,
    };
    speech_semantics_submit_distance(&distance);
}
