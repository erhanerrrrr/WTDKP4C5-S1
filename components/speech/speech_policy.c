#include "speech_policy.h"

#include <stdio.h>
#include <string.h>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"

#define SPEECH_POLICY_TRACK_COUNT 8

typedef struct {
    bool used;
    char key[64];
    char signature[160];
    int64_t last_emit_us;
    int64_t last_critical_us;
} speech_policy_track_t;

static portMUX_TYPE s_mode_lock = portMUX_INITIALIZER_UNLOCKED;
static speech_policy_mode_t s_mode = SPEECH_POLICY_MODE_EXPLORE;
static speech_policy_track_t s_tracks[SPEECH_POLICY_TRACK_COUNT];

static speech_policy_priority_t classify_priority(const speech_policy_scene_t *scene)
{
    if (!scene) {
        return SPEECH_POLICY_PRIORITY_LOW;
    }
    if (strcmp(scene->risk ? scene->risk : "", "critical") == 0) {
        return SPEECH_POLICY_PRIORITY_CRITICAL;
    }
    if (strcmp(scene->risk ? scene->risk : "", "warning") == 0) {
        return SPEECH_POLICY_PRIORITY_HIGH;
    }
    if (strcmp(scene->advice ? scene->advice : "", "turn_left") == 0 ||
        strcmp(scene->advice ? scene->advice : "", "turn_right") == 0 ||
        strcmp(scene->advice ? scene->advice : "", "slow_down") == 0) {
        return SPEECH_POLICY_PRIORITY_HIGH;
    }
    if (strcmp(scene->risk ? scene->risk : "", "caution") == 0 || scene->count > 0) {
        return SPEECH_POLICY_PRIORITY_NORMAL;
    }
    return SPEECH_POLICY_PRIORITY_LOW;
}

static speech_policy_route_t choose_route(const speech_policy_scene_t *scene,
                                          speech_policy_priority_t priority)
{
    if (!scene) {
        return SPEECH_POLICY_ROUTE_CLOUD_TTS;
    }
    if (priority >= SPEECH_POLICY_PRIORITY_HIGH ||
        strcmp(scene->object ? scene->object : "", "pedestrian") == 0 ||
        strcmp(scene->object ? scene->object : "", "face") == 0 ||
        strcmp(scene->object ? scene->object : "", "obstacle") == 0) {
        return SPEECH_POLICY_ROUTE_LOCAL_WAV;
    }
    return SPEECH_POLICY_ROUTE_CLOUD_TTS;
}

static const char *choose_speak_style(speech_policy_priority_t priority)
{
    switch (priority) {
    case SPEECH_POLICY_PRIORITY_CRITICAL:
        return "urgent_short";
    case SPEECH_POLICY_PRIORITY_HIGH:
        return "short_action";
    case SPEECH_POLICY_PRIORITY_NORMAL:
        return speech_policy_get_mode() == SPEECH_POLICY_MODE_EXPLORE ? "brief_context" : "short_notice";
    default:
        return "quiet";
    }
}

static void build_key(const speech_policy_scene_t *scene, char *out, size_t out_size)
{
    snprintf(out, out_size, "%s|%s",
             scene->source ? scene->source : "unknown",
             scene->object ? scene->object : "unknown");
}

static void build_signature(const speech_policy_scene_t *scene, char *out, size_t out_size)
{
    int distance_bucket = scene->front_distance_mm > 0 ? scene->front_distance_mm / 250 : -1;
    snprintf(out, out_size, "%s|%s|%s|%u|%d|%s|%s",
             scene->source ? scene->source : "unknown",
             scene->object ? scene->object : "unknown",
             scene->direction ? scene->direction : "unknown",
             scene->count,
             distance_bucket,
             scene->risk ? scene->risk : "unknown",
             scene->advice ? scene->advice : "notice");
}

static speech_policy_track_t *find_track(const char *key, bool create)
{
    speech_policy_track_t *oldest = &s_tracks[0];
    for (size_t i = 0; i < SPEECH_POLICY_TRACK_COUNT; i++) {
        if (s_tracks[i].used && strcmp(s_tracks[i].key, key) == 0) {
            return &s_tracks[i];
        }
        if (!s_tracks[i].used) {
            oldest = &s_tracks[i];
            if (create) {
                break;
            }
        } else if (s_tracks[i].last_emit_us < oldest->last_emit_us) {
            oldest = &s_tracks[i];
        }
    }
    if (!create) {
        return NULL;
    }
    memset(oldest, 0, sizeof(*oldest));
    oldest->used = true;
    strlcpy(oldest->key, key, sizeof(oldest->key));
    return oldest;
}

static bool mode_allows(speech_policy_priority_t priority)
{
    const speech_policy_mode_t mode = speech_policy_get_mode();
    if (mode == SPEECH_POLICY_MODE_SAFETY || mode == SPEECH_POLICY_MODE_QA) {
        return priority >= SPEECH_POLICY_PRIORITY_HIGH;
    }
    return priority >= SPEECH_POLICY_PRIORITY_NORMAL;
}

esp_err_t speech_policy_init(void)
{
#if CONFIG_SPEECH_POLICY_DEFAULT_MODE_SAFETY
    speech_policy_set_mode(SPEECH_POLICY_MODE_SAFETY);
#elif CONFIG_SPEECH_POLICY_DEFAULT_MODE_QA
    speech_policy_set_mode(SPEECH_POLICY_MODE_QA);
#else
    speech_policy_set_mode(SPEECH_POLICY_MODE_EXPLORE);
#endif
    memset(s_tracks, 0, sizeof(s_tracks));
    return ESP_OK;
}

void speech_policy_set_mode(speech_policy_mode_t mode)
{
    portENTER_CRITICAL(&s_mode_lock);
    s_mode = mode;
    portEXIT_CRITICAL(&s_mode_lock);
}

speech_policy_mode_t speech_policy_get_mode(void)
{
    portENTER_CRITICAL(&s_mode_lock);
    speech_policy_mode_t mode = s_mode;
    portEXIT_CRITICAL(&s_mode_lock);
    return mode;
}

speech_policy_decision_t speech_policy_evaluate_scene(const speech_policy_scene_t *scene)
{
    speech_policy_decision_t decision = {
        .should_emit = false,
        .interrupt = false,
        .priority = SPEECH_POLICY_PRIORITY_LOW,
        .route = SPEECH_POLICY_ROUTE_CLOUD_TTS,
        .speak_style = "quiet",
        .state_hint = "new",
        .suppression_reason = NULL,
    };
    if (!scene) {
        decision.suppression_reason = "invalid_scene";
        return decision;
    }

    char key[64];
    char signature[160];
    build_key(scene, key, sizeof(key));
    build_signature(scene, signature, sizeof(signature));
    speech_policy_track_t *track = find_track(key, true);

    decision.priority = classify_priority(scene);
    decision.route = choose_route(scene, decision.priority);
    decision.interrupt = decision.priority >= SPEECH_POLICY_PRIORITY_HIGH;
    decision.speak_style = choose_speak_style(decision.priority);
    const bool same = track->signature[0] != '\0' && strcmp(signature, track->signature) == 0;
    decision.state_hint = same ? "still_present" : "new";

    if (!mode_allows(decision.priority)) {
        decision.suppression_reason = "mode_filter";
        return decision;
    }

    const int64_t now_us = esp_timer_get_time();
    const int64_t min_interval_us =
        decision.priority == SPEECH_POLICY_PRIORITY_CRITICAL ? 600000 : 10000000;
    if (same && now_us - track->last_emit_us < min_interval_us) {
        decision.suppression_reason = "duplicate";
        return decision;
    }
    if (same && decision.priority == SPEECH_POLICY_PRIORITY_CRITICAL &&
        now_us - track->last_critical_us < 500000) {
        decision.suppression_reason = "critical_rate_limit";
        return decision;
    }

    decision.should_emit = true;
    strlcpy(track->signature, signature, sizeof(track->signature));
    track->last_emit_us = now_us;
    if (decision.priority == SPEECH_POLICY_PRIORITY_CRITICAL) {
        track->last_critical_us = now_us;
    }
    return decision;
}

void speech_policy_clear_hazard(const char *source, const char *object)
{
    speech_policy_scene_t scene = {
        .source = source,
        .object = object,
    };
    char key[64];
    build_key(&scene, key, sizeof(key));
    speech_policy_track_t *track = find_track(key, false);
    if (track != NULL) {
        memset(track, 0, sizeof(*track));
    }
}

const char *speech_policy_mode_to_string(speech_policy_mode_t mode)
{
    switch (mode) {
    case SPEECH_POLICY_MODE_SAFETY:
        return "safety";
    case SPEECH_POLICY_MODE_QA:
        return "qa";
    case SPEECH_POLICY_MODE_EXPLORE:
    default:
        return "explore";
    }
}

const char *speech_policy_priority_to_string(speech_policy_priority_t priority)
{
    switch (priority) {
    case SPEECH_POLICY_PRIORITY_CRITICAL:
        return "critical";
    case SPEECH_POLICY_PRIORITY_HIGH:
        return "high";
    case SPEECH_POLICY_PRIORITY_NORMAL:
        return "normal";
    default:
        return "low";
    }
}

const char *speech_policy_route_to_string(speech_policy_route_t route)
{
    return route == SPEECH_POLICY_ROUTE_LOCAL_WAV ? "local_wav" : "cloud_tts";
}
