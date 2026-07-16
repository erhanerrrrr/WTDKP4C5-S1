#include "connectivity_service.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static SemaphoreHandle_t s_wifi_command_mutex;
static portMUX_TYPE s_init_lock = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_state_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_reconnect_enabled;
static bool s_configuration_valid;
static uint32_t s_expected_disconnects;

static void clear_sensitive_memory(void *data, size_t size)
{
    volatile uint8_t *cursor = (volatile uint8_t *)data;
    while (cursor != NULL && size-- > 0) {
        *cursor++ = 0;
    }
}

static SemaphoreHandle_t ensure_command_mutex(void)
{
    SemaphoreHandle_t mutex;
    portENTER_CRITICAL(&s_init_lock);
    mutex = s_wifi_command_mutex;
    portEXIT_CRITICAL(&s_init_lock);
    if (mutex != NULL) {
        return mutex;
    }

    SemaphoreHandle_t created = xSemaphoreCreateMutex();
    if (created == NULL) {
        return NULL;
    }
    portENTER_CRITICAL(&s_init_lock);
    if (s_wifi_command_mutex == NULL) {
        s_wifi_command_mutex = created;
        created = NULL;
    }
    mutex = s_wifi_command_mutex;
    portEXIT_CRITICAL(&s_init_lock);
    if (created != NULL) {
        vSemaphoreDelete(created);
    }
    return mutex;
}

static BaseType_t take_command_mutex_stopping_scan(SemaphoreHandle_t mutex,
                                                   TickType_t timeout_ticks)
{
    const TickType_t started = xTaskGetTickCount();
    const TickType_t poll_ticks = pdMS_TO_TICKS(50);
    do {
        (void)esp_wifi_scan_stop();
        if (xSemaphoreTake(mutex, poll_ticks) == pdTRUE) {
            return pdTRUE;
        }
    } while (xTaskGetTickCount() - started < timeout_ticks);
    return pdFALSE;
}

esp_err_t connectivity_service_init(void)
{
    return ensure_command_mutex() != NULL ? ESP_OK : ESP_ERR_NO_MEM;
}

static bool station_config_valid(const wifi_config_t *config)
{
    if (config == NULL) {
        return false;
    }
    const size_t ssid_len = strnlen((const char *)config->sta.ssid,
                                    sizeof(config->sta.ssid));
    const size_t password_len = strnlen((const char *)config->sta.password,
                                        sizeof(config->sta.password));
    return ssid_len > 0 && ssid_len <= sizeof(config->sta.ssid) &&
           password_len <= sizeof(config->sta.password);
}

esp_err_t connectivity_service_connect(const wifi_config_t *config)
{
    if (!station_config_valid(config)) {
        return ESP_ERR_INVALID_ARG;
    }
    SemaphoreHandle_t mutex = ensure_command_mutex();
    if (mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (take_command_mutex_stopping_scan(mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    wifi_config_t driver_config;
    memcpy(&driver_config, config, sizeof(driver_config));
    portENTER_CRITICAL(&s_state_lock);
    const bool previous_reconnect_enabled = s_reconnect_enabled;
    s_reconnect_enabled = false;
    if (s_expected_disconnects < UINT32_MAX) {
        s_expected_disconnects++;
    }
    portEXIT_CRITICAL(&s_state_lock);
    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_CONNECT) {
        portENTER_CRITICAL(&s_state_lock);
        if (s_expected_disconnects > 0) {
            s_expected_disconnects--;
        }
        s_reconnect_enabled = previous_reconnect_enabled;
        portEXIT_CRITICAL(&s_state_lock);
        clear_sensitive_memory(&driver_config, sizeof(driver_config));
        xSemaphoreGive(mutex);
        return err;
    }
    if (err == ESP_ERR_WIFI_NOT_CONNECT) {
        portENTER_CRITICAL(&s_state_lock);
        if (s_expected_disconnects > 0) {
            s_expected_disconnects--;
        }
        portEXIT_CRITICAL(&s_state_lock);
    }
    err = esp_wifi_set_config(WIFI_IF_STA, &driver_config);
    if (err == ESP_OK) {
        portENTER_CRITICAL(&s_state_lock);
        s_configuration_valid = true;
        s_reconnect_enabled = true;
        portEXIT_CRITICAL(&s_state_lock);
        err = esp_wifi_connect();
    } else {
        portENTER_CRITICAL(&s_state_lock);
        s_reconnect_enabled = previous_reconnect_enabled;
        portEXIT_CRITICAL(&s_state_lock);
        if (previous_reconnect_enabled) {
            (void)esp_wifi_connect();
        }
    }
    clear_sensitive_memory(&driver_config, sizeof(driver_config));
    xSemaphoreGive(mutex);
    return err;
}

esp_err_t connectivity_service_disconnect(void)
{
    SemaphoreHandle_t mutex = ensure_command_mutex();
    if (mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (take_command_mutex_stopping_scan(mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    portENTER_CRITICAL(&s_state_lock);
    if (s_expected_disconnects < UINT32_MAX) {
        s_expected_disconnects++;
    }
    s_reconnect_enabled = false;
    portEXIT_CRITICAL(&s_state_lock);
    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK) {
        portENTER_CRITICAL(&s_state_lock);
        if (s_expected_disconnects > 0) {
            s_expected_disconnects--;
        }
        portEXIT_CRITICAL(&s_state_lock);
    }
    xSemaphoreGive(mutex);
    return err == ESP_ERR_WIFI_NOT_CONNECT ? ESP_OK : err;
}

esp_err_t connectivity_service_reconnect(void)
{
    SemaphoreHandle_t mutex = ensure_command_mutex();
    if (mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (take_command_mutex_stopping_scan(mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    portENTER_CRITICAL(&s_state_lock);
    const bool reconnect_enabled = s_reconnect_enabled;
    portEXIT_CRITICAL(&s_state_lock);
    esp_err_t err = reconnect_enabled ? esp_wifi_connect()
                                      : ESP_ERR_INVALID_STATE;
    xSemaphoreGive(mutex);
    return err;
}

esp_err_t connectivity_service_force_reconnect(void)
{
    SemaphoreHandle_t mutex = ensure_command_mutex();
    if (mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (take_command_mutex_stopping_scan(mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    portENTER_CRITICAL(&s_state_lock);
    const bool reconnect_enabled = s_reconnect_enabled;
    if (reconnect_enabled && s_expected_disconnects < UINT32_MAX) {
        s_expected_disconnects++;
    }
    portEXIT_CRITICAL(&s_state_lock);
    if (!reconnect_enabled) {
        xSemaphoreGive(mutex);
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = esp_wifi_disconnect();
    if (err == ESP_ERR_WIFI_NOT_CONNECT) {
        portENTER_CRITICAL(&s_state_lock);
        if (s_expected_disconnects > 0) {
            s_expected_disconnects--;
        }
        portEXIT_CRITICAL(&s_state_lock);
        err = ESP_OK;
    } else if (err != ESP_OK) {
        portENTER_CRITICAL(&s_state_lock);
        if (s_expected_disconnects > 0) {
            s_expected_disconnects--;
        }
        portEXIT_CRITICAL(&s_state_lock);
    }
    if (err == ESP_OK) {
        err = esp_wifi_connect();
    }
    xSemaphoreGive(mutex);
    return err;
}

bool connectivity_service_reconnect_enabled(void)
{
    portENTER_CRITICAL(&s_state_lock);
    const bool enabled = s_reconnect_enabled;
    portEXIT_CRITICAL(&s_state_lock);
    return enabled;
}

bool connectivity_service_has_configuration(void)
{
    portENTER_CRITICAL(&s_state_lock);
    const bool configured = s_configuration_valid;
    portEXIT_CRITICAL(&s_state_lock);
    return configured;
}

void connectivity_service_handle_connected(void)
{
    /* Expected disconnects are consumed only by their matching event. */
}

bool connectivity_service_handle_disconnected(void)
{
    portENTER_CRITICAL(&s_state_lock);
    bool expected = false;
    if (s_expected_disconnects > 0) {
        s_expected_disconnects--;
        expected = true;
    }
    const bool should_reconnect = !expected && s_reconnect_enabled;
    portEXIT_CRITICAL(&s_state_lock);
    return should_reconnect;
}

void connectivity_service_handle_stopped(void)
{
    portENTER_CRITICAL(&s_state_lock);
    s_expected_disconnects = 0;
    portEXIT_CRITICAL(&s_state_lock);
}

esp_err_t connectivity_service_scan(wifi_ap_record_t *records,
                                    uint16_t *record_count,
                                    uint16_t *total_count)
{
    if (records == NULL || record_count == NULL || *record_count == 0 ||
        total_count == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    SemaphoreHandle_t mutex = ensure_command_mutex();
    if (mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = esp_wifi_scan_start(NULL, true);
    if (err == ESP_OK) {
        err = esp_wifi_scan_get_ap_num(total_count);
    }
    if (err == ESP_OK && *total_count > 0) {
        err = esp_wifi_scan_get_ap_records(record_count, records);
    } else if (err == ESP_OK) {
        *record_count = 0;
    }
    if (err != ESP_OK || *total_count == 0) {
        (void)esp_wifi_clear_ap_list();
    }
    xSemaphoreGive(mutex);
    return err;
}

esp_err_t connectivity_service_stop_scan(void)
{
    return esp_wifi_scan_stop();
}
