#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OBSERVATION_SOURCE_DISTANCE = 0,
    OBSERVATION_SOURCE_VISION,
    OBSERVATION_SOURCE_NAVIGATION,
    OBSERVATION_SOURCE_COUNT,
} observation_source_t;

typedef enum {
    OBSERVATION_KIND_UPDATE = 0,
    OBSERVATION_KIND_CLEAR,
    OBSERVATION_KIND_HEALTH,
} observation_kind_t;

typedef enum {
    OBSERVATION_HEALTH_UNKNOWN = 0,
    OBSERVATION_HEALTH_OK,
    OBSERVATION_HEALTH_DEGRADED,
    OBSERVATION_HEALTH_UNAVAILABLE,
    OBSERVATION_HEALTH_STALE,
} observation_health_t;

typedef struct {
    uint32_t front_mm;
    uint32_t left_mm;
    uint32_t right_mm;
    uint32_t confidence;
    bool front_valid;
    bool left_valid;
    bool right_valid;
} observation_distance_t;

typedef struct {
    uint8_t object;
    uint16_t count;
    uint16_t left_count;
    uint16_t center_count;
    uint16_t right_count;
    uint32_t nearest_area;
    uint16_t frame_width;
    uint16_t frame_height;
} observation_vision_t;

typedef enum {
    OBSERVATION_NAVIGATION_ROUTE_UNKNOWN = 0,
    OBSERVATION_NAVIGATION_ROUTE_ON_ROUTE,
    OBSERVATION_NAVIGATION_ROUTE_OFF_ROUTE,
    OBSERVATION_NAVIGATION_ROUTE_ARRIVED,
    OBSERVATION_NAVIGATION_ROUTE_PAUSED,
} observation_navigation_route_t;

// Keep shared navigation observations free of coordinates and user-entered text.
typedef struct {
    uint32_t state_generation;
    int32_t distance_to_next_m;
    int32_t distance_to_destination_m;
    int32_t heading_deg;
    int32_t accuracy_m;
    observation_navigation_route_t route;
    bool has_next_action;
} observation_navigation_t;

typedef struct {
    observation_source_t source;
    observation_kind_t kind;
    observation_health_t health;
    uint32_t sequence;
    int64_t timestamp_us;
    uint32_t ttl_ms;
    union {
        observation_distance_t distance;
        observation_vision_t vision;
        observation_navigation_t navigation;
    } data;
} observation_t;

typedef void (*observation_bus_handler_t)(const observation_t *observation, void *user_ctx);

esp_err_t observation_bus_init(void);
esp_err_t observation_bus_subscribe(observation_bus_handler_t handler, void *user_ctx);
/* Must not be called from an observation handler. Returns after in-flight callbacks finish. */
esp_err_t observation_bus_unsubscribe(observation_bus_handler_t handler, void *user_ctx);
esp_err_t observation_bus_publish(const observation_t *observation);
bool observation_bus_is_fresh(const observation_t *observation, int64_t now_us);
uint32_t observation_bus_default_ttl_ms(observation_source_t source);

#ifdef __cplusplus
}
#endif
