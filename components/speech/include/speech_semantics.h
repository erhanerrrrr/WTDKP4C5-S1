#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SPEECH_OBJECT_UNKNOWN = 0,
    SPEECH_OBJECT_PEDESTRIAN,
    SPEECH_OBJECT_FACE,
    SPEECH_OBJECT_VEHICLE,
    SPEECH_OBJECT_OBSTACLE,
    SPEECH_OBJECT_TRAFFIC_LIGHT,
} speech_object_t;

typedef enum {
    SPEECH_DIRECTION_UNKNOWN = 0,
    SPEECH_DIRECTION_LEFT,
    SPEECH_DIRECTION_CENTER,
    SPEECH_DIRECTION_RIGHT,
} speech_direction_t;

typedef struct {
    speech_object_t object;
    uint16_t count;
    uint16_t left_count;
    uint16_t center_count;
    uint16_t right_count;
    uint32_t nearest_area;
    uint16_t frame_width;
    uint16_t frame_height;
} speech_vision_observation_t;

typedef struct {
    bool front_valid;
    bool left_valid;
    bool right_valid;
    uint16_t front_mm;
    uint16_t left_mm;
    uint16_t right_mm;
} speech_distance_observation_t;

esp_err_t speech_semantics_init(void);
void speech_semantics_submit_vision(const speech_vision_observation_t *vision);
void speech_semantics_submit_distance(const speech_distance_observation_t *distance);
void speech_semantics_submit_front_distance_mm(uint16_t front_mm);
void speech_semantics_get_recent_context(char *out, size_t out_size);

const char *speech_semantics_object_to_string(speech_object_t object);
const char *speech_semantics_direction_to_string(speech_direction_t direction);

#ifdef __cplusplus
}
#endif
