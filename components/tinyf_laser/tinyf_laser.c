#include "tinyf_laser.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "speech_semantics.h"

#if CONFIG_EXAMPLE_ENABLE_TINYF_LASER

#define TINYF_LASER_UART_PORT ((uart_port_t)CONFIG_EXAMPLE_TINYF_LASER_UART_PORT)
#define TINYF_LASER_TX_GPIO ((gpio_num_t)CONFIG_EXAMPLE_TINYF_LASER_TX_GPIO)
#define TINYF_LASER_RX_GPIO ((gpio_num_t)CONFIG_EXAMPLE_TINYF_LASER_RX_GPIO)
#define TINYF_LASER_READ_TIMEOUT_MS 20
#define TINYF_LASER_LINE_MAX_LEN 32
#define TINYF_LASER_DISTANCE_MIN_MM 20
#define TINYF_LASER_DISTANCE_MAX_MM 10000
#define TINYF_LASER_ALERT_ENTER_MM 5000
#define TINYF_LASER_ALERT_RESET_MM 5000
#define TINYF_LASER_ALERT_REARM_DELTA_MM 500
#define TINYF_LASER_ALERT_STARTUP_WARMUP_MS 15000
#define TINYF_LASER_ALERT_MIN_INTERVAL_MS 4000

static const char *TAG = "tinyf_laser";

static TaskHandle_t s_task_handle;
static SemaphoreHandle_t s_latest_lock;
static tinyf_laser_measurement_t s_latest_measurement;
static bool s_has_measurement;
static bool s_started;
static int64_t s_next_log_us;
static bool s_alert_active;
static bool s_have_last_distance;
static uint32_t s_last_distance_mm;
static int s_next_alert_m;
static int64_t s_last_alert_us;
static bool s_alert_warmup_logged;

static bool parse_u32_field(const char *text, uint32_t *value)
{
    char *end = NULL;
    errno = 0;
    unsigned long parsed = strtoul(text, &end, 10);
    if (end == text || errno != 0 || parsed > UINT32_MAX) {
        return false;
    }

    while (*end != '\0') {
        if (!isspace((unsigned char)*end)) {
            return false;
        }
        end++;
    }

    *value = (uint32_t)parsed;
    return true;
}

static bool tinyf_laser_parse_line(char *line, tinyf_laser_measurement_t *measurement)
{
    char *distance_start = line;
    while (isspace((unsigned char)*distance_start)) {
        distance_start++;
    }

    char *comma = strchr(distance_start, ',');
    if (comma == NULL) {
        return false;
    }

    *comma = '\0';
    char *distance_end = comma;
    while (distance_end > distance_start && isspace((unsigned char)distance_end[-1])) {
        *--distance_end = '\0';
    }

    char *confidence_start = comma + 1;
    while (isspace((unsigned char)*confidence_start)) {
        confidence_start++;
    }

    uint32_t distance = 0;
    uint32_t confidence = 0;
    if (!parse_u32_field(distance_start, &distance) ||
        !parse_u32_field(confidence_start, &confidence)) {
        return false;
    }

    measurement->distance_mm = distance;
    measurement->confidence = confidence;
    measurement->timestamp_us = esp_timer_get_time();
    measurement->valid = (distance >= TINYF_LASER_DISTANCE_MIN_MM &&
                          distance <= TINYF_LASER_DISTANCE_MAX_MM);
    return true;
}

static int tinyf_laser_distance_threshold_m(uint32_t distance_mm)
{
    int threshold_m = (int)((distance_mm + 999) / 1000);
    if (threshold_m > 4) {
        threshold_m = 4;
    } else if (threshold_m < 1) {
        threshold_m = 1;
    }
    return threshold_m;
}

static void tinyf_laser_reset_alert_state(void)
{
    if (s_alert_active) {
        ESP_LOGI(TAG, "Distance alert mode exited");
    }
    s_alert_active = false;
    s_have_last_distance = false;
    s_last_distance_mm = 0;
    s_next_alert_m = 4;
    s_last_alert_us = 0;
}

static void tinyf_laser_update_alert_state(const tinyf_laser_measurement_t *measurement)
{
    const int64_t warmup_us = (int64_t)TINYF_LASER_ALERT_STARTUP_WARMUP_MS * 1000;
    if (esp_timer_get_time() < warmup_us) {
        if (!s_alert_warmup_logged) {
            ESP_LOGI(TAG, "Distance alerts muted for startup warmup: %d ms",
                     TINYF_LASER_ALERT_STARTUP_WARMUP_MS);
            s_alert_warmup_logged = true;
        }
        tinyf_laser_reset_alert_state();
        return;
    }

    if (!measurement || !measurement->valid ||
        measurement->distance_mm >= TINYF_LASER_ALERT_RESET_MM) {
        tinyf_laser_reset_alert_state();
        return;
    }

    if (!s_alert_active) {
        s_alert_active = true;
        s_have_last_distance = false;
        s_next_alert_m = 4;
        ESP_LOGI(TAG, "Distance alert mode entered: distance=%" PRIu32 " mm",
                 measurement->distance_mm);
    }

    if (s_have_last_distance &&
        measurement->distance_mm > s_last_distance_mm + TINYF_LASER_ALERT_REARM_DELTA_MM) {
        int rearmed_m = tinyf_laser_distance_threshold_m(measurement->distance_mm);
        if (rearmed_m > s_next_alert_m) {
            s_next_alert_m = rearmed_m;
            ESP_LOGI(TAG, "Distance alert threshold re-armed to %d m", s_next_alert_m);
        }
        s_last_distance_mm = measurement->distance_mm;
        return;
    }

    const int current_m = tinyf_laser_distance_threshold_m(measurement->distance_mm);
    const int64_t now_us = esp_timer_get_time();
    if (current_m <= s_next_alert_m &&
        measurement->distance_mm <= (uint32_t)current_m * 1000) {
        if (s_last_alert_us > 0 &&
            now_us - s_last_alert_us < (int64_t)TINYF_LASER_ALERT_MIN_INTERVAL_MS * 1000) {
            s_have_last_distance = true;
            s_last_distance_mm = measurement->distance_mm;
            return;
        }
        ESP_LOGI(TAG, "Distance alert threshold crossed: %d m, raw=%" PRIu32 " mm",
                 current_m, measurement->distance_mm);
        speech_semantics_submit_front_distance_mm((uint16_t)current_m * 1000);
        s_last_alert_us = now_us;
        s_next_alert_m = current_m - 1;
    }

    s_have_last_distance = true;
    s_last_distance_mm = measurement->distance_mm;
}

static void tinyf_laser_store_measurement(const tinyf_laser_measurement_t *measurement)
{
    if (s_latest_lock == NULL) {
        return;
    }

    xSemaphoreTake(s_latest_lock, portMAX_DELAY);
    s_latest_measurement = *measurement;
    s_has_measurement = true;
    xSemaphoreGive(s_latest_lock);

    tinyf_laser_update_alert_state(measurement);
}

static void tinyf_laser_log_measurement(const tinyf_laser_measurement_t *measurement)
{
    const int64_t now_us = esp_timer_get_time();
    if (now_us < s_next_log_us) {
        return;
    }

    s_next_log_us = now_us + (int64_t)CONFIG_EXAMPLE_TINYF_LASER_LOG_INTERVAL_MS * 1000;
    if (measurement->valid) {
        ESP_LOGI(TAG, "Distance: %" PRIu32 " mm, Confidence: %" PRIu32,
                 measurement->distance_mm, measurement->confidence);
    } else {
        ESP_LOGW(TAG, "Invalid distance frame: distance=%" PRIu32
                      " mm confidence=%" PRIu32,
                 measurement->distance_mm, measurement->confidence);
    }
}

static void tinyf_laser_task(void *arg)
{
    (void)arg;

    uint8_t byte = 0;
    char line[TINYF_LASER_LINE_MAX_LEN] = {0};
    size_t line_len = 0;

    ESP_LOGI(TAG, "TinyF reader started: UART%d TX=GPIO%d RX=GPIO%d baud=%d",
             CONFIG_EXAMPLE_TINYF_LASER_UART_PORT,
             CONFIG_EXAMPLE_TINYF_LASER_TX_GPIO,
             CONFIG_EXAMPLE_TINYF_LASER_RX_GPIO,
             CONFIG_EXAMPLE_TINYF_LASER_BAUD_RATE);

    while (true) {
        int len = uart_read_bytes(TINYF_LASER_UART_PORT, &byte, 1,
                                  pdMS_TO_TICKS(TINYF_LASER_READ_TIMEOUT_MS));
        if (len <= 0) {
            continue;
        }

        if (byte == '\r') {
            continue;
        }

        if (byte == '\n') {
            if (line_len > 0) {
                tinyf_laser_measurement_t measurement = {0};
                line[line_len] = '\0';
                if (tinyf_laser_parse_line(line, &measurement)) {
                    tinyf_laser_store_measurement(&measurement);
                    tinyf_laser_log_measurement(&measurement);
                } else {
                    ESP_LOGD(TAG, "Ignored malformed frame: \"%s\"", line);
                }
                line_len = 0;
            }
            continue;
        }

        if (line_len < sizeof(line) - 1) {
            line[line_len++] = (char)byte;
        } else {
            ESP_LOGW(TAG, "TinyF line buffer overflow, dropping partial frame");
            line_len = 0;
        }
    }
}

esp_err_t tinyf_laser_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    const uart_config_t uart_config = {
        .baud_rate = CONFIG_EXAMPLE_TINYF_LASER_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 0,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t ret = uart_driver_install(TINYF_LASER_UART_PORT,
                                        CONFIG_EXAMPLE_TINYF_LASER_RX_BUF_SIZE,
                                        0, 0, NULL, 0);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "UART driver install failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ret = uart_param_config(TINYF_LASER_UART_PORT, &uart_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "UART config failed: %s", esp_err_to_name(ret));
        uart_driver_delete(TINYF_LASER_UART_PORT);
        return ret;
    }

    ret = uart_set_pin(TINYF_LASER_UART_PORT, TINYF_LASER_TX_GPIO,
                       TINYF_LASER_RX_GPIO, UART_PIN_NO_CHANGE,
                       UART_PIN_NO_CHANGE);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "UART pin config failed: %s", esp_err_to_name(ret));
        uart_driver_delete(TINYF_LASER_UART_PORT);
        return ret;
    }

    if (s_latest_lock == NULL) {
        s_latest_lock = xSemaphoreCreateMutex();
        if (s_latest_lock == NULL) {
            uart_driver_delete(TINYF_LASER_UART_PORT);
            return ESP_ERR_NO_MEM;
        }
    }

    uart_flush_input(TINYF_LASER_UART_PORT);

    BaseType_t task_ret = xTaskCreate(tinyf_laser_task, "tinyf_laser",
                                      CONFIG_EXAMPLE_TINYF_LASER_TASK_STACK_SIZE,
                                      NULL,
                                      CONFIG_EXAMPLE_TINYF_LASER_TASK_PRIORITY,
                                      &s_task_handle);
    if (task_ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create TinyF reader task");
        uart_driver_delete(TINYF_LASER_UART_PORT);
        return ESP_ERR_NO_MEM;
    }

    s_started = true;
    return ESP_OK;
}

bool tinyf_laser_get_latest(tinyf_laser_measurement_t *measurement)
{
    if (measurement == NULL || s_latest_lock == NULL) {
        return false;
    }

    xSemaphoreTake(s_latest_lock, portMAX_DELAY);
    bool has_measurement = s_has_measurement;
    if (has_measurement) {
        *measurement = s_latest_measurement;
    }
    xSemaphoreGive(s_latest_lock);

    return has_measurement;
}

#else

esp_err_t tinyf_laser_start(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

bool tinyf_laser_get_latest(tinyf_laser_measurement_t *measurement)
{
    (void)measurement;
    return false;
}

#endif
