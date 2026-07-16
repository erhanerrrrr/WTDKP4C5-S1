#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SPEECH_POLICY_MODE_SAFETY = 0,
    SPEECH_POLICY_MODE_EXPLORE,
    SPEECH_POLICY_MODE_QA,
} speech_policy_mode_t;

typedef enum {
    SPEECH_POLICY_PRIORITY_LOW = 0,
    SPEECH_POLICY_PRIORITY_NORMAL,
    SPEECH_POLICY_PRIORITY_HIGH,
    SPEECH_POLICY_PRIORITY_CRITICAL,
} speech_policy_priority_t;

typedef enum {
    SPEECH_POLICY_ROUTE_LOCAL_WAV = 0,
    SPEECH_POLICY_ROUTE_CLOUD_TTS,
} speech_policy_route_t;

typedef struct {
    const char *source;
    const char *object;
    const char *direction;
    const char *risk;
    const char *advice;
    uint16_t count;
    uint16_t left_count;
    uint16_t center_count;
    uint16_t right_count;
    int front_distance_mm;
    int left_distance_mm;
    int right_distance_mm;
    uint32_t nearest_area;
} speech_policy_scene_t;

typedef struct {
    bool should_emit;
    bool interrupt;
    speech_policy_priority_t priority;
    speech_policy_route_t route;
    const char *speak_style;
    const char *state_hint;
    const char *suppression_reason;
} speech_policy_decision_t;

esp_err_t speech_policy_init(void);
void speech_policy_set_mode(speech_policy_mode_t mode);
speech_policy_mode_t speech_policy_get_mode(void);
speech_policy_decision_t speech_policy_evaluate_scene(const speech_policy_scene_t *scene);
void speech_policy_clear_hazard(const char *source, const char *object);

const char *speech_policy_mode_to_string(speech_policy_mode_t mode);
const char *speech_policy_priority_to_string(speech_policy_priority_t priority);
const char *speech_policy_route_to_string(speech_policy_route_t route);

#ifdef __cplusplus
}
#endif
