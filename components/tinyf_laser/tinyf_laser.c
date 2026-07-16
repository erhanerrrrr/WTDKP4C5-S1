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
#include "runtime_metrics.h"

#if CONFIG_EXAMPLE_ENABLE_TINYF_LASER

#define TINYF_LASER_UART_PORT ((uart_port_t)CONFIG_EXAMPLE_TINYF_LASER_UART_PORT)
#define TINYF_LASER_TX_GPIO ((gpio_num_t)CONFIG_EXAMPLE_TINYF_LASER_TX_GPIO)
#define TINYF_LASER_RX_GPIO ((gpio_num_t)CONFIG_EXAMPLE_TINYF_LASER_RX_GPIO)
#define TINYF_LASER_READ_TIMEOUT_MS 20
#define TINYF_LASER_LINE_MAX_LEN 32
#define TINYF_LASER_DISTANCE_MIN_MM 20
#define TINYF_LASER_DISTANCE_MAX_MM 10000
#define TINYF_LASER_MEASUREMENT_TTL_MS 300
#define TINYF_LASER_UART_RECOVERY_ERROR_COUNT 3
#define TINYF_LASER_MIN_TASK_PRIORITY 5

static const char *TAG = "tinyf_laser";

static TaskHandle_t s_task_handle;
static SemaphoreHandle_t s_latest_lock;
static tinyf_laser_measurement_t s_latest_measurement;
static bool s_has_measurement;
static bool s_started;
static int64_t s_next_log_us;
static int64_t s_last_valid_frame_us;
static bool s_stale_clear_published;

static esp_err_t tinyf_laser_configure_uart(bool reinstall)
{
    if (reinstall) {
        uart_driver_delete(TINYF_LASER_UART_PORT);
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
        return ret;
    }
    ret = uart_param_config(TINYF_LASER_UART_PORT, &uart_config);
    if (ret == ESP_OK) {
        ret = uart_set_pin(TINYF_LASER_UART_PORT, TINYF_LASER_TX_GPIO,
                           TINYF_LASER_RX_GPIO, UART_PIN_NO_CHANGE,
                           UART_PIN_NO_CHANGE);
    }
    if (ret != ESP_OK) {
        uart_driver_delete(TINYF_LASER_UART_PORT);
        return ret;
    }
    uart_flush_input(TINYF_LASER_UART_PORT);
    return ESP_OK;
}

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
                          distance <= TINYF_LASER_DISTANCE_MAX_MM &&
                          confidence >= CONFIG_EXAMPLE_TINYF_LASER_MIN_CONFIDENCE);
    measurement->health = measurement->valid ? TINYF_LASER_HEALTH_OK :
                                               TINYF_LASER_HEALTH_DEGRADED;
    return true;
}

static speech_observation_health_t tinyf_to_speech_health(tinyf_laser_health_t health)
{
    switch (health) {
    case TINYF_LASER_HEALTH_OK:
        return SPEECH_OBSERVATION_HEALTH_OK;
    case TINYF_LASER_HEALTH_DEGRADED:
        return SPEECH_OBSERVATION_HEALTH_DEGRADED;
    case TINYF_LASER_HEALTH_UNAVAILABLE:
        return SPEECH_OBSERVATION_HEALTH_UNAVAILABLE;
    case TINYF_LASER_HEALTH_STALE:
        return SPEECH_OBSERVATION_HEALTH_STALE;
    default:
        return SPEECH_OBSERVATION_HEALTH_UNKNOWN;
    }
}

static void tinyf_laser_publish_measurement(const tinyf_laser_measurement_t *measurement)
{
    if (measurement == NULL || !measurement->valid) {
        return;
    }
    speech_distance_observation_t distance = {
        .front_valid = true,
        .front_mm = (uint16_t)measurement->distance_mm,
        .confidence = measurement->confidence,
        .timestamp_us = measurement->timestamp_us,
        .ttl_ms = TINYF_LASER_MEASUREMENT_TTL_MS,
        .health = tinyf_to_speech_health(measurement->health),
    };
    speech_semantics_submit_distance(&distance);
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

    if (measurement->valid) {
        s_last_valid_frame_us = measurement->timestamp_us;
        s_stale_clear_published = false;
        tinyf_laser_publish_measurement(measurement);
    }
}

static void tinyf_laser_publish_stale_clear(tinyf_laser_health_t health)
{
    if (s_stale_clear_published) {
        return;
    }
    const int64_t now_us = esp_timer_get_time();
    tinyf_laser_measurement_t stale = {
        .timestamp_us = now_us,
        .valid = false,
        .health = health,
    };
    if (s_latest_lock != NULL) {
        xSemaphoreTake(s_latest_lock, portMAX_DELAY);
        s_latest_measurement = stale;
        s_has_measurement = true;
        xSemaphoreGive(s_latest_lock);
    }
    speech_semantics_clear_distance(tinyf_to_speech_health(health), now_us);
    s_stale_clear_published = true;
    ESP_LOGW(TAG, "distance observation cleared: health=%d", (int)health);
}

static void tinyf_laser_check_timeout(void)
{
    const int64_t now_us = esp_timer_get_time();
    if (s_last_valid_frame_us == 0 ||
        now_us - s_last_valid_frame_us >= (int64_t)TINYF_LASER_MEASUREMENT_TTL_MS * 1000) {
        tinyf_laser_publish_stale_clear(TINYF_LASER_HEALTH_STALE);
    }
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
    runtime_metrics_register_task("tinyf_laser", xTaskGetCurrentTaskHandle());

    uint8_t bytes[64];
    char line[TINYF_LASER_LINE_MAX_LEN] = {0};
    size_t line_len = 0;
    bool dropping_line = false;
    unsigned consecutive_uart_errors = 0;
    uint32_t setup_retry_ms = 500;

    while (true) {
        esp_err_t setup_ret = tinyf_laser_configure_uart(false);
        if (setup_ret == ESP_OK) {
            break;
        }
        tinyf_laser_publish_stale_clear(TINYF_LASER_HEALTH_UNAVAILABLE);
        ESP_LOGE(TAG, "UART setup failed: %s; retrying in %" PRIu32 " ms",
                 esp_err_to_name(setup_ret), setup_retry_ms);
        vTaskDelay(pdMS_TO_TICKS(setup_retry_ms));
        setup_retry_ms = setup_retry_ms < 5000 ? setup_retry_ms * 2 : 10000;
    }

    s_last_valid_frame_us = esp_timer_get_time();
    s_stale_clear_published = false;

    ESP_LOGI(TAG, "TinyF reader started: UART%d TX=GPIO%d RX=GPIO%d baud=%d",
             CONFIG_EXAMPLE_TINYF_LASER_UART_PORT,
             CONFIG_EXAMPLE_TINYF_LASER_TX_GPIO,
             CONFIG_EXAMPLE_TINYF_LASER_RX_GPIO,
             CONFIG_EXAMPLE_TINYF_LASER_BAUD_RATE);

    while (true) {
        int len = uart_read_bytes(TINYF_LASER_UART_PORT, bytes, sizeof(bytes),
                                  pdMS_TO_TICKS(TINYF_LASER_READ_TIMEOUT_MS));
        if (len == 0) {
            tinyf_laser_check_timeout();
            continue;
        }
        if (len < 0) {
            consecutive_uart_errors++;
            tinyf_laser_check_timeout();
            if (consecutive_uart_errors >= TINYF_LASER_UART_RECOVERY_ERROR_COUNT) {
                ESP_LOGW(TAG, "UART read failed repeatedly; reinstalling driver");
                esp_err_t ret = tinyf_laser_configure_uart(true);
                if (ret != ESP_OK) {
                    ESP_LOGE(TAG, "UART recovery failed: %s", esp_err_to_name(ret));
                    vTaskDelay(pdMS_TO_TICKS(1000));
                }
                line_len = 0;
                dropping_line = false;
                consecutive_uart_errors = 0;
            }
            continue;
        }
        consecutive_uart_errors = 0;

        for (int byte_index = 0; byte_index < len; byte_index++) {
            const uint8_t byte = bytes[byte_index];
            if (byte == '\r') {
                continue;
            }

            if (byte == '\n') {
                if (!dropping_line && line_len > 0) {
                    tinyf_laser_measurement_t measurement = {0};
                    line[line_len] = '\0';
                    if (tinyf_laser_parse_line(line, &measurement)) {
                        tinyf_laser_store_measurement(&measurement);
                        tinyf_laser_log_measurement(&measurement);
                    } else {
                        ESP_LOGD(TAG, "Ignored malformed TinyF frame");
                    }
                }
                line_len = 0;
                dropping_line = false;
                continue;
            }

            if (dropping_line) {
                continue;
            }
            if (line_len < sizeof(line) - 1) {
                line[line_len++] = (char)byte;
            } else {
                ESP_LOGW(TAG, "TinyF line buffer overflow, dropping frame");
                line_len = 0;
                dropping_line = true;
            }
        }
    }
}

esp_err_t tinyf_laser_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    if (s_latest_lock == NULL) {
        s_latest_lock = xSemaphoreCreateMutex();
        if (s_latest_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    const UBaseType_t task_priority =
        CONFIG_EXAMPLE_TINYF_LASER_TASK_PRIORITY < TINYF_LASER_MIN_TASK_PRIORITY
            ? TINYF_LASER_MIN_TASK_PRIORITY
            : CONFIG_EXAMPLE_TINYF_LASER_TASK_PRIORITY;
    BaseType_t task_ret = xTaskCreate(tinyf_laser_task, "tinyf_laser",
                                       CONFIG_EXAMPLE_TINYF_LASER_TASK_STACK_SIZE,
                                       NULL,
                                       task_priority,
                                       &s_task_handle);
    if (task_ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create TinyF reader task");
        return ESP_ERR_NO_MEM;
    }

    s_started = true;
    ESP_LOGI(TAG, "TinyF task started: priority=%u", (unsigned)task_priority);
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
        if (measurement->valid &&
            esp_timer_get_time() - measurement->timestamp_us >=
                (int64_t)TINYF_LASER_MEASUREMENT_TTL_MS * 1000) {
            measurement->valid = false;
            measurement->health = TINYF_LASER_HEALTH_STALE;
        }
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
