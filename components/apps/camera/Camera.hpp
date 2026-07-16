/*
 * SPDX-FileCopyrightText: 2023-2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "esp_brookesia.hpp"
#include "freertos/FreeRTOS.h"
#include "lvgl.h"
#include "observation_bus.h"

class Camera: public ESP_Brookesia_PhoneApp {
public:
    Camera(uint16_t hor_res, uint16_t ver_res);
    ~Camera();

    bool run(void) override;
    bool pause(void) override;
    bool resume(void) override;
    bool back(void) override;
    bool close(void) override;
    bool init(void) override;

private:
    struct VisionViewState {
        observation_t observation;
        bool received;
    };

    static void observationHandler(const observation_t *observation, void *user_ctx);
    static void uiTimerCallback(lv_timer_t *timer);

    void renderState(void);
    void clearUiHandles(void);

    portMUX_TYPE _state_lock;
    VisionViewState _vision_state;
    bool _subscribed;
    bool _active;

    lv_timer_t *_ui_timer;
    lv_obj_t *_health_dot;
    lv_obj_t *_health_label;
    lv_obj_t *_summary_label;
    lv_obj_t *_direction_label;
    lv_obj_t *_frame_label;
};
