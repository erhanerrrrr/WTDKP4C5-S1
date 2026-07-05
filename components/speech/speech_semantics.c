#include "speech_semantics.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "speech_player.h"

static const char *TAG = "speech_semantics";

static const int64_t NORMAL_EVENT_INTERVAL_US = 3000000;
static const int64_t URGENT_EVENT_INTERVAL_US = 800000;
static const uint16_t DISTANCE_CRITICAL_MM = 600;
static const uint16_t DISTANCE_WARNING_MM = 1200;
static const uint16_t DISTANCE_CAUTION_MM = 2000;

static speech_distance_observation_t s_distance;
static int64_t s_last_normal_event_us;
static int64_t s_last_urgent_event_us;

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

static bool should_emit(bool urgent)
{
    const int64_t now_us = esp_timer_get_time();
    int64_t *last_event_us = urgent ? &s_last_urgent_event_us : &s_last_normal_event_us;
    const int64_t interval_us = urgent ? URGENT_EVENT_INTERVAL_US : NORMAL_EVENT_INTERVAL_US;
    if (now_us - *last_event_us < interval_us) {
        return false;
    }
    *last_event_us = now_us;
    return true;
}

static void emit_scene_update(const speech_vision_observation_t *vision,
                              const speech_distance_observation_t *distance,
                              const char *source)
{
    const speech_direction_t direction = choose_vision_direction(vision);
    const char *risk = risk_to_string(distance);
    const char *advice = choose_advice(distance);
    const bool urgent = (strcmp(risk, "critical") == 0 || strcmp(risk, "warning") == 0);
    if (!should_emit(urgent)) {
        return;
    }

    char detail[384];
    snprintf(detail, sizeof(detail),
             "{\"source\":\"%s\",\"object\":\"%s\",\"count\":%u,\"direction\":\"%s\","
             "\"left_count\":%u,\"center_count\":%u,\"right_count\":%u,"
             "\"front_distance_mm\":%d,\"left_distance_mm\":%d,\"right_distance_mm\":%d,"
             "\"risk\":\"%s\",\"advice\":\"%s\",\"nearest_area\":%" PRIu32 "}",
             source ? source : "unknown",
             vision ? speech_semantics_object_to_string(vision->object) : "unknown",
             vision ? vision->count : 0,
             speech_semantics_direction_to_string(direction),
             vision ? vision->left_count : 0,
             vision ? vision->center_count : 0,
             vision ? vision->right_count : 0,
             distance && distance->front_valid ? distance->front_mm : -1,
             distance && distance->left_valid ? distance->left_mm : -1,
             distance && distance->right_valid ? distance->right_mm : -1,
             risk,
             advice,
             vision ? vision->nearest_area : 0);

    ESP_LOGI(TAG, "scene update: %s", detail);
    speech_player_emit_event("scene_update", detail);
}

esp_err_t speech_semantics_init(void)
{
    memset(&s_distance, 0, sizeof(s_distance));
    s_last_normal_event_us = 0;
    s_last_urgent_event_us = 0;
    return ESP_OK;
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
