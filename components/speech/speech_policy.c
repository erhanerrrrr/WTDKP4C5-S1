#include "speech_policy.h"

#include <stdio.h>
#include <string.h>

#include "esp_timer.h"
#include "sdkconfig.h"

static speech_policy_mode_t s_mode = SPEECH_POLICY_MODE_EXPLORE;
static char s_last_signature[160];
static int64_t s_last_emit_us;
static int64_t s_last_critical_us;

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
    if (strcmp(scene->risk ? scene->risk : "", "caution") == 0) {
        return SPEECH_POLICY_PRIORITY_NORMAL;
    }
    if (scene->count > 0) {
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
    if (priority >= SPEECH_POLICY_PRIORITY_HIGH) {
        return SPEECH_POLICY_ROUTE_LOCAL_WAV;
    }
    if (strcmp(scene->object ? scene->object : "", "pedestrian") == 0 ||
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
        return s_mode == SPEECH_POLICY_MODE_EXPLORE ? "brief_context" : "short_notice";
    default:
        return "quiet";
    }
}

static const char *choose_state_hint(const speech_policy_scene_t *scene, const char *signature)
{
    if (!scene || signature[0] == '\0') {
        return "new";
    }
    if (strcmp(signature, s_last_signature) == 0) {
        return "still_present";
    }
    return "new";
}

static void build_signature(const speech_policy_scene_t *scene, char *out, size_t out_size)
{
    if (!out || out_size == 0) {
        return;
    }
    if (!scene) {
        out[0] = '\0';
        return;
    }

    int distance_bucket = -1;
    if (scene->front_distance_mm > 0) {
        distance_bucket = scene->front_distance_mm / 250;
    }
    snprintf(out, out_size, "%s|%s|%s|%u|%d|%s|%s",
             scene->source ? scene->source : "unknown",
             scene->object ? scene->object : "unknown",
             scene->direction ? scene->direction : "unknown",
             scene->count,
             distance_bucket,
             scene->risk ? scene->risk : "unknown",
             scene->advice ? scene->advice : "notice");
}

static bool mode_allows(speech_policy_priority_t priority)
{
    if (s_mode == SPEECH_POLICY_MODE_SAFETY) {
        return priority >= SPEECH_POLICY_PRIORITY_HIGH;
    }
    if (s_mode == SPEECH_POLICY_MODE_QA) {
        return priority >= SPEECH_POLICY_PRIORITY_HIGH;
    }
    return priority >= SPEECH_POLICY_PRIORITY_NORMAL;
}

esp_err_t speech_policy_init(void)
{
#if CONFIG_SPEECH_POLICY_DEFAULT_MODE_SAFETY
    s_mode = SPEECH_POLICY_MODE_SAFETY;
#elif CONFIG_SPEECH_POLICY_DEFAULT_MODE_QA
    s_mode = SPEECH_POLICY_MODE_QA;
#else
    s_mode = SPEECH_POLICY_MODE_EXPLORE;
#endif
    s_last_signature[0] = '\0';
    s_last_emit_us = 0;
    s_last_critical_us = 0;
    return ESP_OK;
}

void speech_policy_set_mode(speech_policy_mode_t mode)
{
    s_mode = mode;
}

speech_policy_mode_t speech_policy_get_mode(void)
{
    return s_mode;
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

    char signature[sizeof(s_last_signature)];
    build_signature(scene, signature, sizeof(signature));

    decision.priority = classify_priority(scene);
    decision.route = choose_route(scene, decision.priority);
    decision.interrupt = decision.priority >= SPEECH_POLICY_PRIORITY_HIGH;
    decision.speak_style = choose_speak_style(decision.priority);
    decision.state_hint = choose_state_hint(scene, signature);

    if (!mode_allows(decision.priority)) {
        decision.suppression_reason = "mode_filter";
        return decision;
    }

    const int64_t now_us = esp_timer_get_time();
    const bool same = strcmp(signature, s_last_signature) == 0;
    if (same && decision.priority <= SPEECH_POLICY_PRIORITY_NORMAL) {
        decision.suppression_reason = "still_present_normal";
        return decision;
    }
    const int64_t min_interval_us =
        decision.priority == SPEECH_POLICY_PRIORITY_CRITICAL ? 600000 :
        decision.priority == SPEECH_POLICY_PRIORITY_HIGH ? 10000000 :
        10000000;

    if (same && now_us - s_last_emit_us < min_interval_us) {
        decision.suppression_reason = "duplicate";
        return decision;
    }

    if (decision.priority == SPEECH_POLICY_PRIORITY_CRITICAL &&
        now_us - s_last_critical_us < 500000 &&
        same) {
        decision.suppression_reason = "critical_rate_limit";
        return decision;
    }

    decision.should_emit = true;
    strncpy(s_last_signature, signature, sizeof(s_last_signature) - 1);
    s_last_signature[sizeof(s_last_signature) - 1] = '\0';
    s_last_emit_us = now_us;
    if (decision.priority == SPEECH_POLICY_PRIORITY_CRITICAL) {
        s_last_critical_us = now_us;
    }
    return decision;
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
    switch (route) {
    case SPEECH_POLICY_ROUTE_LOCAL_WAV:
        return "local_wav";
    case SPEECH_POLICY_ROUTE_CLOUD_TTS:
    default:
        return "cloud_tts";
    }
}
