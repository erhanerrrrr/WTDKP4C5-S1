/*
 * SPDX-FileCopyrightText: 2023-2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Camera.hpp"

#include <inttypes.h>
#include <stdio.h>
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "speech_semantics.h"

LV_IMG_DECLARE(img_app_camera);

static const char *TAG = "Camera";

static const char *health_name(observation_health_t health)
{
    switch (health) {
    case OBSERVATION_HEALTH_OK:
        return "READY";
    case OBSERVATION_HEALTH_DEGRADED:
        return "DEGRADED";
    case OBSERVATION_HEALTH_UNAVAILABLE:
        return "UNAVAILABLE";
    case OBSERVATION_HEALTH_STALE:
        return "STALE";
    case OBSERVATION_HEALTH_UNKNOWN:
    default:
        return "UNKNOWN";
    }
}

static lv_color_t health_color(observation_health_t health)
{
    switch (health) {
    case OBSERVATION_HEALTH_OK:
        return lv_color_hex(0x37B26C);
    case OBSERVATION_HEALTH_DEGRADED:
        return lv_color_hex(0xE4A11B);
    case OBSERVATION_HEALTH_UNAVAILABLE:
        return lv_color_hex(0xD34D4D);
    case OBSERVATION_HEALTH_STALE:
        return lv_color_hex(0x8A9199);
    case OBSERVATION_HEALTH_UNKNOWN:
    default:
        return lv_color_hex(0x69727D);
    }
}

static const char *object_name(uint8_t object)
{
    switch (object) {
    case SPEECH_OBJECT_PEDESTRIAN:
        return "Pedestrian";
    case SPEECH_OBJECT_FACE:
        return "Face";
    case SPEECH_OBJECT_VEHICLE:
        return "Vehicle";
    case SPEECH_OBJECT_OBSTACLE:
        return "Obstacle";
    case SPEECH_OBJECT_TRAFFIC_LIGHT:
        return "Traffic light";
    default:
        return "Object";
    }
}

Camera::Camera(uint16_t hor_res, uint16_t ver_res):
    ESP_Brookesia_PhoneApp("Camera", &img_app_camera, true),
    _vision_state{},
    _subscribed(false),
    _active(false),
    _ui_timer(nullptr),
    _health_dot(nullptr),
    _health_label(nullptr),
    _summary_label(nullptr),
    _direction_label(nullptr),
    _frame_label(nullptr)
{
    (void)hor_res;
    (void)ver_res;
    portMUX_INITIALIZE(&_state_lock);
}

Camera::~Camera()
{
    _active = false;
    if (_ui_timer != nullptr) {
        lv_timer_pause(_ui_timer);
    }
    clearUiHandles();
    if (_subscribed) {
        esp_err_t ret = observation_bus_unsubscribe(observationHandler, this);
        if (ret != ESP_OK && ret != ESP_ERR_NOT_FOUND) {
            ESP_LOGW(TAG, "Observation unsubscribe failed: %s", esp_err_to_name(ret));
        }
        _subscribed = false;
    }
}

bool Camera::init(void)
{
    esp_err_t ret = observation_bus_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Observation bus init failed: %s", esp_err_to_name(ret));
        return false;
    }

    ret = observation_bus_subscribe(observationHandler, this);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Observation subscribe failed: %s", esp_err_to_name(ret));
        return false;
    }
    _subscribed = true;
    ESP_LOGI(TAG, "Observation viewer installed; camera ownership remains with the core service");
    return true;
}

bool Camera::run(void)
{
    lv_obj_t *screen = lv_scr_act();
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x101418), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_pad_left(screen, 48, LV_PART_MAIN);
    lv_obj_set_style_pad_right(screen, 48, LV_PART_MAIN);
    lv_obj_set_style_pad_top(screen, 56, LV_PART_MAIN);
    lv_obj_set_style_pad_bottom(screen, 48, LV_PART_MAIN);
    lv_obj_set_style_pad_row(screen, 28, LV_PART_MAIN);
    lv_obj_set_flex_flow(screen, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(screen, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);

    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "Environment");
    lv_obj_set_width(title, lv_pct(100));
    lv_obj_set_style_text_color(title, lv_color_hex(0xF4F7FA), LV_PART_MAIN);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, LV_PART_MAIN);

    lv_obj_t *health_row = lv_obj_create(screen);
    lv_obj_set_size(health_row, lv_pct(100), 72);
    lv_obj_clear_flag(health_row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(health_row, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(health_row, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(health_row, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_column(health_row, 18, LV_PART_MAIN);
    lv_obj_set_flex_flow(health_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(health_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    _health_dot = lv_obj_create(health_row);
    lv_obj_set_size(_health_dot, 24, 24);
    lv_obj_set_style_radius(_health_dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_border_width(_health_dot, 0, LV_PART_MAIN);
    lv_obj_clear_flag(_health_dot, LV_OBJ_FLAG_SCROLLABLE);

    _health_label = lv_label_create(health_row);
    lv_label_set_text(_health_label, "UNKNOWN");
    lv_obj_set_style_text_color(_health_label, lv_color_hex(0xE6EBF0), LV_PART_MAIN);
    lv_obj_set_style_text_font(_health_label, &lv_font_montserrat_24, LV_PART_MAIN);

    _summary_label = lv_label_create(screen);
    lv_obj_set_width(_summary_label, lv_pct(100));
    lv_label_set_long_mode(_summary_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(_summary_label, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_set_style_text_font(_summary_label, &lv_font_montserrat_24, LV_PART_MAIN);

    _direction_label = lv_label_create(screen);
    lv_obj_set_width(_direction_label, lv_pct(100));
    lv_label_set_long_mode(_direction_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(_direction_label, lv_color_hex(0xB9C3CC), LV_PART_MAIN);

    _frame_label = lv_label_create(screen);
    lv_obj_set_width(_frame_label, lv_pct(100));
    lv_label_set_long_mode(_frame_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(_frame_label, lv_color_hex(0x89949E), LV_PART_MAIN);

    _active = true;
    _ui_timer = lv_timer_create(uiTimerCallback, 250, this);
    if (_ui_timer == nullptr) {
        ESP_LOGE(TAG, "Failed to create Camera viewer timer");
        _active = false;
        clearUiHandles();
        return false;
    }
    renderState();
    return true;
}

bool Camera::pause(void)
{
    _active = false;
    if (_ui_timer != nullptr) {
        lv_timer_pause(_ui_timer);
    }
    return true;
}

bool Camera::resume(void)
{
    _active = true;
    if (_ui_timer != nullptr) {
        lv_timer_resume(_ui_timer);
    }
    renderState();
    return true;
}

bool Camera::back(void)
{
    return notifyCoreClosed();
}

bool Camera::close(void)
{
    _active = false;
    if (_ui_timer != nullptr) {
        lv_timer_pause(_ui_timer);
    }
    clearUiHandles();
    return true;
}

void Camera::observationHandler(const observation_t *observation, void *user_ctx)
{
    if (observation == nullptr || user_ctx == nullptr ||
        observation->source != OBSERVATION_SOURCE_VISION) {
        return;
    }

    Camera *app = static_cast<Camera *>(user_ctx);
    portENTER_CRITICAL(&app->_state_lock);
    app->_vision_state.observation = *observation;
    app->_vision_state.received = true;
    portEXIT_CRITICAL(&app->_state_lock);
}

void Camera::uiTimerCallback(lv_timer_t *timer)
{
    Camera *app = static_cast<Camera *>(timer->user_data);
    if (app != nullptr && app->_active) {
        app->renderState();
    }
}

void Camera::renderState(void)
{
    if (!_active || _health_dot == nullptr || _health_label == nullptr ||
        _summary_label == nullptr || _direction_label == nullptr || _frame_label == nullptr) {
        return;
    }

    VisionViewState snapshot = {};
    portENTER_CRITICAL(&_state_lock);
    snapshot = _vision_state;
    portEXIT_CRITICAL(&_state_lock);

    if (!snapshot.received) {
        lv_obj_set_style_bg_color(_health_dot, health_color(OBSERVATION_HEALTH_UNKNOWN),
                                  LV_PART_MAIN);
        lv_label_set_text(_health_label, "UNKNOWN");
        lv_label_set_text(_summary_label, "Waiting for vision status");
        lv_label_set_text(_direction_label, "Left --   Ahead --   Right --");
        lv_label_set_text(_frame_label, "No observation received");
        return;
    }

    const observation_t *observation = &snapshot.observation;
    lv_obj_set_style_bg_color(_health_dot, health_color(observation->health), LV_PART_MAIN);
    lv_label_set_text(_health_label, health_name(observation->health));

    const bool has_targets = observation->kind == OBSERVATION_KIND_UPDATE &&
                             observation->data.vision.count > 0 &&
                             observation->health != OBSERVATION_HEALTH_UNAVAILABLE &&
                             observation->health != OBSERVATION_HEALTH_STALE;
    char text[128];
    if (has_targets) {
        snprintf(text, sizeof(text), "%s targets: %u",
                 object_name(observation->data.vision.object),
                 (unsigned)observation->data.vision.count);
        lv_label_set_text(_summary_label, text);
        snprintf(text, sizeof(text), "Left %u   Ahead %u   Right %u",
                 (unsigned)observation->data.vision.left_count,
                 (unsigned)observation->data.vision.center_count,
                 (unsigned)observation->data.vision.right_count);
        lv_label_set_text(_direction_label, text);
    } else {
        lv_label_set_text(_summary_label, "No active target");
        lv_label_set_text(_direction_label, "Left 0   Ahead 0   Right 0");
    }

    uint64_t age_ms = 0;
    const int64_t now_us = esp_timer_get_time();
    if (observation->timestamp_us > 0 && now_us > observation->timestamp_us) {
        age_ms = (uint64_t)(now_us - observation->timestamp_us) / 1000;
    }
    if (observation->kind == OBSERVATION_KIND_UPDATE) {
        snprintf(text, sizeof(text), "Frame %u x %u   Age %" PRIu64 " ms",
                 (unsigned)observation->data.vision.frame_width,
                 (unsigned)observation->data.vision.frame_height,
                 age_ms);
    } else {
        snprintf(text, sizeof(text), "Observation %u   Age %" PRIu64 " ms",
                 (unsigned)observation->sequence,
                 age_ms);
    }
    lv_label_set_text(_frame_label, text);
}

void Camera::clearUiHandles(void)
{
    if (_ui_timer != nullptr) {
        lv_timer_del(_ui_timer);
    }
    _ui_timer = nullptr;
    _health_dot = nullptr;
    _health_label = nullptr;
    _summary_label = nullptr;
    _direction_label = nullptr;
    _frame_label = nullptr;
}
