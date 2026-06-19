/*
 * SPDX-License-Identifier: MIT
 *
 * Minimal Sony IMX219 sensor component for ESP32-P4 MIPI CSI bring-up.
 */

#pragma once

#include "esp_err.h"
#include "esp_cam_sensor.h"

#ifdef __cplusplus
extern "C" {
#endif

#define IMX219_SCCB_ADDR 0x10
#define IMX219_PID       0x0219

esp_cam_sensor_device_t *imx219_detect(esp_cam_sensor_config_t *config);

esp_err_t imx219_set_gain(esp_cam_sensor_device_t *dev, uint8_t gain);
esp_err_t imx219_set_exposure(esp_cam_sensor_device_t *dev, uint16_t exposure);

#ifdef __cplusplus
}
#endif
