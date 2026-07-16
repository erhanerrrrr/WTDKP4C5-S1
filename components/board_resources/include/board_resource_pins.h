/*
 * SPDX-FileCopyrightText: 2026
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "driver/gpio.h"

/* WTDKP4C5-S1 carrier pins already defined by the BSP and schematic. */
#define BOARD_RESOURCE_GPIO_BSP_I2C_SCL     GPIO_NUM_8
#define BOARD_RESOURCE_GPIO_BSP_I2C_SDA     GPIO_NUM_7
#define BOARD_RESOURCE_GPIO_LCD_BACKLIGHT   GPIO_NUM_26
#define BOARD_RESOURCE_GPIO_LCD_RESET       GPIO_NUM_27
#define BOARD_RESOURCE_GPIO_TOUCH_RESET     GPIO_NUM_NC
#define BOARD_RESOURCE_GPIO_TOUCH_INTERRUPT GPIO_NUM_NC
#define BOARD_RESOURCE_GPIO_USB_D_PLUS       GPIO_NUM_20
#define BOARD_RESOURCE_GPIO_USB_D_MINUS      GPIO_NUM_19

/* The BSP fixes the backlight PWM timer while its channel is Kconfig-selected. */
#define BOARD_RESOURCE_LCD_BACKLIGHT_LEDC_TIMER 1
