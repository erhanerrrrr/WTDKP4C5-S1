#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TINYF_LASER_HEALTH_UNKNOWN = 0,
    TINYF_LASER_HEALTH_OK,
    TINYF_LASER_HEALTH_DEGRADED,
    TINYF_LASER_HEALTH_UNAVAILABLE,
    TINYF_LASER_HEALTH_STALE,
} tinyf_laser_health_t;

typedef struct {
    uint32_t distance_mm;
    uint32_t confidence;
    int64_t timestamp_us;
    bool valid;
    tinyf_laser_health_t health;
} tinyf_laser_measurement_t;

esp_err_t tinyf_laser_start(void);
bool tinyf_laser_get_latest(tinyf_laser_measurement_t *measurement);

#ifdef __cplusplus
}
#endif
