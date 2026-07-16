/*
 * SPDX-FileCopyrightText: 2026
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BOARD_RESOURCE_OWNER_CAMERA,
    BOARD_RESOURCE_OWNER_DISTANCE,
    BOARD_RESOURCE_OWNER_AUDIO_INPUT,
    BOARD_RESOURCE_OWNER_AUDIO_OUTPUT,
    BOARD_RESOURCE_OWNER_C5_TRANSPORT,
    BOARD_RESOURCE_OWNER_DISPLAY,
    BOARD_RESOURCE_OWNER_TOUCH,
    BOARD_RESOURCE_OWNER_USB,
} board_resource_owner_t;

typedef enum {
    BOARD_PERIPHERAL_I2C,
    BOARD_PERIPHERAL_UART,
    BOARD_PERIPHERAL_I2S,
    BOARD_PERIPHERAL_SPI,
    BOARD_PERIPHERAL_SDIO,
    BOARD_PERIPHERAL_LEDC_TIMER,
    BOARD_PERIPHERAL_LEDC_CHANNEL,
    BOARD_PERIPHERAL_CLOCK_ROUTER,
    BOARD_PERIPHERAL_CLOCK_LEDC,
} board_peripheral_type_t;

typedef enum {
    BOARD_TRANSPORT_DISABLED,
    BOARD_TRANSPORT_SDIO,
    BOARD_TRANSPORT_SPI,
    BOARD_TRANSPORT_SPI_HD,
    BOARD_TRANSPORT_UART,
    BOARD_TRANSPORT_UNKNOWN,
} board_transport_t;

enum {
    BOARD_RESOURCE_FLAG_ACTIVE = 1U << 0,
    BOARD_RESOURCE_FLAG_LOCAL_SAFETY = 1U << 1,
    BOARD_RESOURCE_FLAG_C5_TRANSPORT = 1U << 2,
    BOARD_RESOURCE_FLAG_SCHEMATIC = 1U << 3,
    BOARD_RESOURCE_FLAG_CONFIGURED = 1U << 4,
    BOARD_RESOURCE_FLAG_RESERVED_ALIAS = 1U << 5,
    BOARD_RESOURCE_FLAG_EXCLUSIVE = 1U << 6,
    BOARD_RESOURCE_FLAG_DYNAMIC_INSTANCE = 1U << 7,
    BOARD_RESOURCE_FLAG_SHARED_BUS_SCL = 1U << 8,
    BOARD_RESOURCE_FLAG_SHARED_BUS_SDA = 1U << 9,
};

typedef struct {
    const char *name;
    board_resource_owner_t owner;
    gpio_num_t gpio;
    uint32_t flags;
} board_resource_descriptor_t;

/**
 * A non-GPIO peripheral claim. `controller` is -1 when the driver allocates a
 * hardware instance dynamically. `rate_hz` is informational and may be zero.
 */
typedef struct {
    const char *name;
    board_resource_owner_t owner;
    board_peripheral_type_t type;
    int controller;
    uint32_t rate_hz;
    uint32_t flags;
} board_peripheral_descriptor_t;

typedef struct {
    board_transport_t transport;
    size_t active_resources;
    size_t active_peripheral_resources;
    size_t local_conflicts;
    size_t transport_conflicts;
    size_t local_controller_conflicts;
    size_t transport_controller_conflicts;
    size_t invalid_resources;
    size_t invalid_local_resources;
    size_t invalid_transport_resources;
    bool transport_expected_by_board;
    bool transport_pinout_confirmed;
    bool local_safe;
    bool transport_safe;
} board_resources_report_t;

/** Return the immutable resource table used by validation and diagnostics. */
const board_resource_descriptor_t *board_resources_get_table(size_t *count);

/** Return immutable controller, bus and clock ownership claims. */
const board_peripheral_descriptor_t *board_resources_get_peripheral_table(size_t *count);

/** Validate all active pins without changing GPIO or peripheral state. */
board_resources_report_t board_resources_validate(void);

/**
 * Validate and emit a non-sensitive startup summary.
 *
 * Returns ESP_ERR_INVALID_ARG for an invalid configured GPIO,
 * ESP_ERR_INVALID_STATE for a collision, and ESP_ERR_NOT_SUPPORTED for an
 * unverified C5 transport. Local services must continue when only the C5
 * transport is rejected.
 */
esp_err_t board_resources_validate_and_log(board_resources_report_t *report);

/** Return whether the active C5 transport may be initialized. */
bool board_resources_transport_is_safe(void);

/** Convert an enum to a stable diagnostic string. */
const char *board_resources_transport_name(board_transport_t transport);

/** Convert a peripheral type to a stable diagnostic string. */
const char *board_resources_peripheral_name(board_peripheral_type_t type);

#ifdef __cplusplus
}
#endif
