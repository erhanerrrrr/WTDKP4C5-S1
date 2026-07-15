#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool valid;
    double lat;
    double lng;
    int accuracy_m;
    int heading_deg;
    int speed_cmps;
    int distance_to_next_m;
    int distance_to_destination_m;
    char destination[96];
    char street[96];
    char next_action[48];
    char next_action_text[96];
    char route_state[32];
} navigation_bridge_state_t;

esp_err_t navigation_bridge_init(void);
esp_err_t navigation_bridge_notify_network_stack_ready(void);
esp_err_t navigation_bridge_update_from_json(const char *json);
bool navigation_bridge_get_state(navigation_bridge_state_t *out);
void navigation_bridge_build_prompt_context(char *out, size_t out_size);

#ifdef __cplusplus
}
#endif
