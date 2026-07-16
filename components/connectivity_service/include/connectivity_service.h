#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_wifi.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t connectivity_service_init(void);
esp_err_t connectivity_service_connect(const wifi_config_t *config);
esp_err_t connectivity_service_disconnect(void);
esp_err_t connectivity_service_reconnect(void);
esp_err_t connectivity_service_force_reconnect(void);
bool connectivity_service_reconnect_enabled(void);
bool connectivity_service_has_configuration(void);
void connectivity_service_handle_connected(void);
bool connectivity_service_handle_disconnected(void);
void connectivity_service_handle_stopped(void);

esp_err_t connectivity_service_scan(wifi_ap_record_t *records,
                                    uint16_t *record_count,
                                    uint16_t *total_count);
esp_err_t connectivity_service_stop_scan(void);

#ifdef __cplusplus
}
#endif
