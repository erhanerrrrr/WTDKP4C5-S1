/*
 * SPDX-FileCopyrightText: 2023-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <inttypes.h>
#include <atomic>
#include <new>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/errno.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#if !CONFIG_EXAMPLE_HEADLESS_MODE
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#endif
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "esp_wifi_remote.h"
#include "esp_cam_sensor_xclk.h"
#include "nvs_flash.h"
#if !CONFIG_EXAMPLE_HEADLESS_MODE
#include "bsp/esp-bsp.h"
#if !CONFIG_EXAMPLE_CAMERA_STREAM_TEST && !CONFIG_EXAMPLE_DISPLAY_TEST_ONLY
#include "esp_brookesia.hpp"
#include "apps.h"
#endif
#endif
#include "speech_player.h"
#include "speech_semantics.h"
#include "voice_input.h"
#include "voice_assistant.h"
#include "cloud_llm.h"
#include "cloud_audio.h"
#include "cloud_vision.h"
#include "connectivity_service.h"
#include "navigation_bridge.h"
#include "runtime_gate.h"
#include "board_resources.h"
#include "runtime_metrics.h"

#if CONFIG_EXAMPLE_ENABLE_TINYF_LASER
#include "tinyf_laser.h"
#endif

#if CONFIG_EXAMPLE_ENABLE_ASSISTIVE_CAMERA_SERVICE
#include "esp_video_device.h"
#include "esp_video_isp_ioctl.h"
#include "esp_video_init.h"
#if !CONFIG_EXAMPLE_HEADLESS_MODE && CONFIG_EXAMPLE_CAMERA_STREAM_TEST
#include "driver/ppa.h"
#endif
#include "linux/videodev2.h"
#include "yolo_vehicle_debug.hpp"
#endif

static const char *TAG = "app_main";

static void log_runtime_pressure(const char *stage)
{
    const size_t internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const size_t internal_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    const size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    const size_t psram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);

    ESP_LOGI("PRESSURE",
             "%s: SRAM free=%u KB largest=%u KB, PSRAM free=%u KB largest=%u KB",
             stage ? stage : "unknown",
             static_cast<unsigned>(internal_free / 1024),
             static_cast<unsigned>(internal_largest / 1024),
             static_cast<unsigned>(psram_free / 1024),
             static_cast<unsigned>(psram_largest / 1024));
}

#if CONFIG_EXAMPLE_ENABLE_SERIAL_TEST_CONSOLE
static void json_escape_for_detail(const char *input, char *output, size_t output_size)
{
    if (output == NULL || output_size == 0) {
        return;
    }
    if (input == NULL) {
        output[0] = '\0';
        return;
    }

    size_t out = 0;
    for (size_t i = 0; input[i] != '\0' && out + 1 < output_size; i++) {
        const unsigned char c = static_cast<unsigned char>(input[i]);
        if ((c == '"' || c == '\\') && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = static_cast<char>(c);
        } else if (c == '\n' && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = 'n';
        } else if (c == '\r' && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = 'r';
        } else if (c == '\t' && out + 2 < output_size) {
            output[out++] = '\\';
            output[out++] = 't';
        } else if (c >= 0x20) {
            output[out++] = static_cast<char>(c);
        }
    }
    output[out] = '\0';
}

static void emit_mimo_tts_test_text(const char *key, const char *text)
{
    char escaped[512];
    char detail[640];

    json_escape_for_detail(text, escaped, sizeof(escaped));
    snprintf(detail,
             sizeof(detail),
             "{\"text\":\"%s\",\"source\":\"serial_test\",\"route\":\"cloud_tts\",\"priority\":\"normal\",\"key\":\"%s\"}",
             escaped,
             key ? key : "test");
    speech_player_emit_event("tts_request", detail);
}

static void llm_test_response_cb(esp_err_t err, const char *answer, void *user_ctx)
{
    (void)user_ctx;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "serial test LLM failed: %s", esp_err_to_name(err));
        emit_mimo_tts_test_text("llm_failed", "大模型测试失败，请查看串口日志。");
        return;
    }

    emit_mimo_tts_test_text("llm_answer", answer && answer[0] ? answer : "我没有理解您的意思，能再说一遍吗");
}

static void vision_test_response_cb(esp_err_t err, const char *answer, void *user_ctx)
{
    (void)user_ctx;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "serial test vision failed: %s", esp_err_to_name(err));
        emit_mimo_tts_test_text("vision_failed", "图片识别测试失败，请查看串口日志。");
        return;
    }

    ESP_LOGI(TAG, "serial test vision answer received: %s", answer && answer[0] ? "yes" : "no");
    emit_mimo_tts_test_text("vision_answer", answer && answer[0] ? answer : "我没有理解您的意思，能再说一遍吗");
}

static void mic_test_response_cb(esp_err_t err, const char *text, void *user_ctx)
{
    (void)user_ctx;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "serial test microphone upload failed: %s", esp_err_to_name(err));
        emit_mimo_tts_test_text("mic_failed", "语音输入测试失败，请查看串口日志。");
        return;
    }

    ESP_LOGI(TAG, "serial test microphone transcript received: %s", text && text[0] ? "yes" : "no");
    if (text == NULL || text[0] == '\0') {
        emit_mimo_tts_test_text("mic_empty", "语音输入没有识别到有效文本。");
    }
}

static void mic_level_test_task(void *arg)
{
    (void)arg;
    constexpr size_t kChunkSamples = 512;
    constexpr int kChunks = (CONFIG_VOICE_INPUT_SAMPLE_RATE * 3) / kChunkSamples;
    int16_t samples[kChunkSamples];
    uint32_t peak = 0;
    uint64_t abs_sum = 0;
    size_t total_samples = 0;

    esp_err_t err = voice_input_start();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "microphone level test start failed: %s", esp_err_to_name(err));
        emit_mimo_tts_test_text("mic_level_failed", "麦克风电平测试启动失败，请查看串口日志。");
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "microphone level test started: rate=%dHz duration=3s",
             CONFIG_VOICE_INPUT_SAMPLE_RATE);
    for (int i = 0; i < kChunks; i++) {
        size_t samples_read = 0;
        err = voice_input_read(samples, kChunkSamples, &samples_read, 1000);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "microphone level test read failed: %s", esp_err_to_name(err));
            break;
        }
        for (size_t j = 0; j < samples_read; j++) {
            int32_t v = samples[j];
            uint32_t mag = (uint32_t)(v < 0 ? -v : v);
            if (mag > peak) {
                peak = mag;
            }
            abs_sum += mag;
        }
        total_samples += samples_read;
    }

    voice_input_stop();
    uint32_t mean_abs = total_samples > 0 ? (uint32_t)(abs_sum / total_samples) : 0;
    ESP_LOGI(TAG, "microphone level test done: samples=%u mean_abs=%u peak=%u",
             static_cast<unsigned>(total_samples),
             static_cast<unsigned>(mean_abs),
             static_cast<unsigned>(peak));
    emit_mimo_tts_test_text("mic_level_done",
                            peak > 500 ? "麦克风检测到声音输入。" : "麦克风电平偏低，请检查接线和供电。");
    vTaskDelete(NULL);
}

static void print_serial_test_help(void)
{
    ESP_LOGI(TAG,
             "Serial test commands: test status | test tts | test mic_level | test mic | test llm | test vision | test pedestrian_left | "
             "test pedestrian_center | test vehicle_right | test light_red | test light_green | "
             "test turn_left | test turn_right | test obstacle");
}

static void handle_serial_test_command(char *line)
{
    if (line == NULL) {
        return;
    }

    line[strcspn(line, "\r\n")] = '\0';
    while (*line == ' ' || *line == '\t') {
        line++;
    }

    if (strcmp(line, "test") == 0 || strcmp(line, "test help") == 0 || strcmp(line, "help") == 0) {
        print_serial_test_help();
        return;
    }
    if (strcmp(line, "test status") == 0) {
        log_runtime_pressure("serial_status");
        emit_mimo_tts_test_text("status", "状态测试完成，请查看串口压力日志。");
        return;
    }
    if (strcmp(line, "test tts") == 0 || strcmp(line, "test hello") == 0) {
        emit_mimo_tts_test_text("tts", "正在测试云端语音合成，当前使用小米 MiMo 茉莉音色。");
        return;
    }
    if (strcmp(line, "test mic") == 0 || strcmp(line, "test voice") == 0) {
        const cloud_audio_record_request_t request = {
            .duration_ms = CONFIG_CLOUD_AUDIO_MIC_RECORD_MS,
            .callback = mic_test_response_cb,
            .user_ctx = NULL,
        };
        ESP_LOGI(TAG, "serial test microphone recording for %d ms", CONFIG_CLOUD_AUDIO_MIC_RECORD_MS);
        esp_err_t ret = cloud_audio_record_and_upload_async(&request);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "queue serial test microphone failed: %s", esp_err_to_name(ret));
            if (ret != ESP_ERR_INVALID_RESPONSE) {
                emit_mimo_tts_test_text("mic_queue_failed", "语音输入测试没有成功排队，请确认录音上传接口已经配置。");
            }
        }
        return;
    }
    if (strcmp(line, "test mic_level") == 0 || strcmp(line, "test mic level") == 0) {
        BaseType_t ret = xTaskCreate(mic_level_test_task, "mic_level", 4096, NULL, 4, NULL);
        if (ret != pdPASS) {
            ESP_LOGW(TAG, "failed to create microphone level test task");
            emit_mimo_tts_test_text("mic_level_queue_failed", "麦克风电平测试没有成功启动。");
        }
        return;
    }
    if (strcmp(line, "test pedestrian_left") == 0) {
        emit_mimo_tts_test_text("pedestrian_left", "左前方检测到行人，请注意避让。");
        return;
    }
    if (strcmp(line, "test pedestrian_center") == 0) {
        emit_mimo_tts_test_text("pedestrian_center", "正前方检测到行人，请减速通过。");
        return;
    }
    if (strcmp(line, "test vehicle_right") == 0) {
        emit_mimo_tts_test_text("vehicle_right", "右前方检测到车辆，请保持距离。");
        return;
    }
    if (strcmp(line, "test light_red") == 0) {
        emit_mimo_tts_test_text("light_red", "前方疑似红灯，请停下等待。");
        return;
    }
    if (strcmp(line, "test light_green") == 0) {
        emit_mimo_tts_test_text("light_green", "前方疑似绿灯，可以谨慎通行。");
        return;
    }
    if (strcmp(line, "test turn_left") == 0) {
        emit_mimo_tts_test_text("turn_left", "前方路线建议向左转。");
        return;
    }
    if (strcmp(line, "test turn_right") == 0) {
        emit_mimo_tts_test_text("turn_right", "前方路线建议向右转。");
        return;
    }
    if (strcmp(line, "test obstacle") == 0) {
        emit_mimo_tts_test_text("obstacle", "前方一米内有障碍，请减速并向安全方向避让。");
        return;
    }
    if (strcmp(line, "test llm") == 0) {
        const cloud_llm_request_t request = {
            .prompt = "用一句自然中文回答：当前设备正在测试语音出行助手的大模型链路。",
            .callback = llm_test_response_cb,
            .user_ctx = NULL,
            .priority = CLOUD_LLM_PRIORITY_USER,
        };
        esp_err_t ret = cloud_llm_submit_text_async(&request);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "queue serial test LLM failed: %s", esp_err_to_name(ret));
            emit_mimo_tts_test_text("llm_queue_failed", "大模型测试没有成功排队，请确认网络已经连接。");
        }
        return;
    }
    if (strcmp(line, "test vision") == 0 || strcmp(line, "test image") == 0) {
        esp_err_t ret = cloud_vision_ask_current_frame_callback_async(
            "请根据当前摄像头画面，用一句中文说明前方最重要的出行信息。",
            vision_test_response_cb,
            NULL);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "queue serial test vision failed: %s", esp_err_to_name(ret));
            emit_mimo_tts_test_text("vision_queue_failed", "图片识别测试没有成功排队，请确认摄像头、网络和视觉接口配置。");
        }
        return;
    }

    ESP_LOGW(TAG, "Unknown serial command: %s", line);
    print_serial_test_help();
}

static void serial_test_task(void *arg)
{
    (void)arg;
    char line[128];

    print_serial_test_help();
    while (true) {
        if (fgets(line, sizeof(line), stdin) != NULL) {
            handle_serial_test_command(line);
        } else {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
}
#endif

#if CONFIG_EXAMPLE_WIFI_AUTO_CONNECT
static std::atomic<esp_netif_t *> s_headless_sta_netif{nullptr};
static std::atomic_bool s_headless_wifi_got_ip{false};
static std::atomic_bool s_headless_wifi_connected{false};
static std::atomic_bool s_headless_wifi_started{false};
static std::atomic_bool s_headless_wifi_connecting{false};
static std::atomic_bool s_headless_dhcp_started{false};
static std::atomic_bool s_headless_wifi_credentials_configured{false};
static std::atomic_bool s_headless_wifi_watchdog_started{false};
static std::atomic_bool s_headless_wifi_retry_task_started{false};
static std::atomic_bool s_headless_wifi_start_active{false};
static bool s_headless_wifi_handler_registered;
static bool s_headless_ip_handler_registered;
static esp_err_t start_headless_wifi(void);
static void wifi_initialization_retry_task(void *arg);

static const char *wifi_reason_name(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_ASSOC_LEAVE:
        return "ASSOC_LEAVE";
    case WIFI_REASON_NO_AP_FOUND:
        return "NO_AP_FOUND";
    case WIFI_REASON_AUTH_FAIL:
        return "AUTH_FAIL";
    case WIFI_REASON_ASSOC_FAIL:
        return "ASSOC_FAIL";
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "HANDSHAKE_TIMEOUT";
    default:
        return "UNKNOWN";
    }
}

static void headless_wifi_watchdog_task(void *arg)
{
    (void)arg;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(15000));
        if (!s_headless_wifi_started.load()) {
            esp_err_t restart_ret = start_headless_wifi();
            if (restart_ret != ESP_OK) {
                ESP_LOGW(TAG, "Wi-Fi watchdog restart failed: %s",
                         esp_err_to_name(restart_ret));
            }
            continue;
        }
        if (s_headless_wifi_got_ip.load() ||
            !connectivity_service_reconnect_enabled()) {
            continue;
        }

        ESP_LOGW(TAG, "Headless Wi-Fi has no IP yet; connected=%d dhcp_started=%d",
                 s_headless_wifi_connected.load() ? 1 : 0,
                 s_headless_dhcp_started.load() ? 1 : 0);
#if CONFIG_EXAMPLE_WIFI_AUTO_RECONNECT
        if (connectivity_service_reconnect_enabled()) {
            const bool attempt_in_flight = s_headless_wifi_connecting.exchange(true);
            esp_err_t ret = (attempt_in_flight || s_headless_wifi_connected.load())
                                ? connectivity_service_force_reconnect()
                                : connectivity_service_reconnect();
            if (ret != ESP_OK) {
                s_headless_wifi_connecting.store(false);
                ESP_LOGW(TAG, "Headless Wi-Fi reconnect failed: %s", esp_err_to_name(ret));
            }
        }
#endif
    }
}

[[maybe_unused]] static esp_err_t configure_headless_static_ip(void)
{
#if CONFIG_EXAMPLE_WIFI_STATIC_IP
    esp_netif_t *netif = s_headless_sta_netif.load();
    ESP_RETURN_ON_FALSE(netif != NULL, ESP_ERR_INVALID_STATE, TAG,
                        "headless Wi-Fi netif is not ready");
    esp_netif_ip_info_t ip_info = {};
    esp_netif_dns_info_t dns_info = {};

    ESP_RETURN_ON_ERROR(esp_netif_str_to_ip4(CONFIG_EXAMPLE_WIFI_STATIC_IP_ADDR, &ip_info.ip),
                        TAG,
                        "invalid static IP address");
    ESP_RETURN_ON_ERROR(esp_netif_str_to_ip4(CONFIG_EXAMPLE_WIFI_STATIC_GATEWAY, &ip_info.gw),
                        TAG,
                        "invalid static gateway");
    ESP_RETURN_ON_ERROR(esp_netif_str_to_ip4(CONFIG_EXAMPLE_WIFI_STATIC_NETMASK, &ip_info.netmask),
                        TAG,
                        "invalid static netmask");
    ESP_RETURN_ON_ERROR(esp_netif_str_to_ip4(CONFIG_EXAMPLE_WIFI_STATIC_DNS, &dns_info.ip.u_addr.ip4),
                        TAG,
                        "invalid static DNS");
    dns_info.ip.type = ESP_IPADDR_TYPE_V4;

    esp_err_t dhcp_ret = esp_netif_dhcpc_stop(netif);
    if (dhcp_ret != ESP_OK && dhcp_ret != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_RETURN_ON_ERROR(dhcp_ret, TAG, "stop DHCP client failed");
    }
    ESP_RETURN_ON_ERROR(esp_netif_set_ip_info(netif, &ip_info),
                        TAG,
                        "set static IP failed");
    ESP_RETURN_ON_ERROR(esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns_info),
                        TAG,
                        "set static DNS failed");

    ESP_LOGI(TAG,
             "Headless Wi-Fi static IPv4 configured: ip=%s gateway=%s netmask=%s dns=%s",
             CONFIG_EXAMPLE_WIFI_STATIC_IP_ADDR,
             CONFIG_EXAMPLE_WIFI_STATIC_GATEWAY,
             CONFIG_EXAMPLE_WIFI_STATIC_NETMASK,
             CONFIG_EXAMPLE_WIFI_STATIC_DNS);
#endif
    return ESP_OK;
}

static esp_err_t post_headless_got_ip_event(const char *reason)
{
    esp_netif_t *netif = s_headless_sta_netif.load();
    if (netif == NULL || !s_headless_wifi_got_ip.load()) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_netif_ip_info_t ip_info = {};
    ESP_RETURN_ON_ERROR(esp_netif_get_ip_info(netif, &ip_info),
                        TAG,
                        "get Wi-Fi IP info failed");
    if (ip_info.ip.addr == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    ip_event_got_ip_t got_ip = {};
    got_ip.esp_netif = netif;
    got_ip.ip_info = ip_info;
    got_ip.ip_changed = false;
    ESP_LOGI(TAG,
             "Posting Wi-Fi got IP event for network clients%s%s",
             reason ? ": " : "",
             reason ? reason : "");
    return esp_event_post(IP_EVENT, IP_EVENT_STA_GOT_IP, &got_ip, sizeof(got_ip),
                          pdMS_TO_TICKS(100));
}

static void headless_wifi_event_handler(void *arg, esp_event_base_t event_base,
                                        int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_REMOTE_EVENT && event_id == WIFI_EVENT_STA_START) {
        if (s_headless_wifi_started.exchange(true)) {
            ESP_LOGI(TAG, "Duplicate Wi-Fi STA start event ignored");
            return;
        }
        ESP_LOGI(TAG, "Wi-Fi STA started; boot SSID=%s",
                 s_headless_wifi_credentials_configured.load() ? "SET" : "EMPTY");
#if CONFIG_EXAMPLE_WIFI_AUTO_RECONNECT
        if (connectivity_service_reconnect_enabled() &&
            !s_headless_wifi_connecting.exchange(true)) {
            esp_err_t connect_ret = connectivity_service_reconnect();
            if (connect_ret != ESP_OK) {
                s_headless_wifi_connecting.store(false);
                ESP_LOGW(TAG, "Wi-Fi STA-start reconnect failed: %s",
                         esp_err_to_name(connect_ret));
            }
        }
#endif
    } else if (event_base == WIFI_REMOTE_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        connectivity_service_handle_connected();
        s_headless_wifi_connected.store(true);
        s_headless_wifi_connecting.store(false);
        ESP_LOGI(TAG, "Headless Wi-Fi STA connected, waiting for IP");
        wifi_ap_record_t ap_info = {};
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            ESP_LOGI(TAG,
                     "Headless Wi-Fi AP link: channel=%u rssi=%d authmode=%d",
                     ap_info.primary,
                     ap_info.rssi,
                     ap_info.authmode);
        }
#if !CONFIG_EXAMPLE_WIFI_STATIC_IP
            s_headless_dhcp_started.store(true);
            ESP_LOGI(TAG, "Headless Wi-Fi DHCP client is managed by default Wi-Fi handlers");
#endif
    } else if (event_base == WIFI_REMOTE_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *disconnected =
            (const wifi_event_sta_disconnected_t *)event_data;
        s_headless_wifi_connected.store(false);
        s_headless_wifi_connecting.store(false);
        s_headless_wifi_got_ip.store(false);
        s_headless_dhcp_started.store(false);
        const uint8_t reason = disconnected ? disconnected->reason : 0;
        [[maybe_unused]] const bool should_reconnect =
            connectivity_service_handle_disconnected();
        ESP_LOGW(TAG, "Headless Wi-Fi disconnected, reason=%u (%s)",
                 reason, disconnected ? wifi_reason_name(reason) : "NO_EVENT_DATA");
#if CONFIG_EXAMPLE_WIFI_AUTO_RECONNECT
        if (s_headless_wifi_started.load() &&
            should_reconnect &&
            !s_headless_wifi_connecting.exchange(true)) {
            ESP_LOGI(TAG, "Headless Wi-Fi reconnecting");
            esp_err_t connect_ret = connectivity_service_reconnect();
            if (connect_ret != ESP_OK) {
                s_headless_wifi_connecting.store(false);
                ESP_LOGW(TAG, "Headless Wi-Fi reconnect failed to start: %s", esp_err_to_name(connect_ret));
            }
        } else {
            ESP_LOGI(TAG, "Headless Wi-Fi reconnect is disabled or STA is not ready");
        }
#endif
    } else if (event_base == WIFI_REMOTE_EVENT && event_id == WIFI_EVENT_STA_STOP) {
        connectivity_service_handle_stopped();
        s_headless_wifi_started.store(false);
        s_headless_wifi_connected.store(false);
        s_headless_wifi_connecting.store(false);
        s_headless_wifi_got_ip.store(false);
        s_headless_dhcp_started.store(false);
        if (!s_headless_wifi_retry_task_started.exchange(true) &&
            xTaskCreate(wifi_initialization_retry_task, "wifi_init_retry", 4096,
                        NULL, 2, NULL) != pdPASS) {
            s_headless_wifi_retry_task_started.store(false);
            ESP_LOGE(TAG, "Failed to create Wi-Fi restart task after STA stop");
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        if (event == NULL) {
            ESP_LOGW(TAG, "Headless Wi-Fi got an empty IP event");
            return;
        }
        s_headless_sta_netif.store(event->esp_netif);
        s_headless_wifi_got_ip.store(true);
        s_headless_dhcp_started.store(true);
        ESP_LOGI(TAG, "Headless Wi-Fi got IP: " IPSTR, IP2STR(&event->ip_info.ip));
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_LOST_IP) {
        s_headless_wifi_got_ip.store(false);
        s_headless_dhcp_started.store(false);
        ESP_LOGW(TAG, "Headless Wi-Fi lost its IP address; recovery watchdog armed");
    }
}

static esp_err_t start_headless_wifi_once(void)
{
    const bool credentials_configured = CONFIG_EXAMPLE_WIFI_AUTO_CONNECT_SSID[0] != '\0';
    s_headless_wifi_credentials_configured.store(credentials_configured);

    esp_err_t ret = esp_netif_init();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        return ret;
    }
    esp_err_t event_loop_ret = esp_event_loop_create_default();
    if (event_loop_ret != ESP_OK && event_loop_ret != ESP_ERR_INVALID_STATE) {
        ESP_RETURN_ON_ERROR(event_loop_ret, TAG, "create default event loop failed");
    }

    cloud_llm_notify_network_stack_ready();
    cloud_vision_notify_network_stack_ready();
    navigation_bridge_notify_network_stack_ready();

    esp_netif_t *netif = s_headless_sta_netif.load();
    if (netif == NULL) {
        netif = esp_netif_create_default_wifi_sta();
        ESP_RETURN_ON_FALSE(netif != NULL, ESP_FAIL, TAG, "create default Wi-Fi STA netif failed");
        s_headless_sta_netif.store(netif);
        ESP_RETURN_ON_ERROR(esp_netif_set_default_netif(netif),
                            TAG, "set default Wi-Fi STA netif failed");
    }
    ESP_RETURN_ON_ERROR(configure_headless_static_ip(), TAG,
                        "configure Wi-Fi IPv4 mode failed");

    wifi_mode_t current_mode = WIFI_MODE_NULL;
    ret = esp_wifi_get_mode(&current_mode);
    if (ret == ESP_ERR_WIFI_NOT_INIT) {
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "esp_wifi_init failed");
    } else {
        ESP_RETURN_ON_ERROR(ret, TAG, "query remote Wi-Fi mode failed");
    }
    ESP_RETURN_ON_ERROR(connectivity_service_init(), TAG,
                        "connectivity service init failed");
    const bool service_has_configuration =
        connectivity_service_has_configuration();
    if (!s_headless_wifi_handler_registered) {
        ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(WIFI_REMOTE_EVENT, ESP_EVENT_ANY_ID,
                                                                headless_wifi_event_handler,
                                                                NULL, NULL),
                            TAG, "register remote Wi-Fi handler failed");
        s_headless_wifi_handler_registered = true;
    }
    if (!s_headless_ip_handler_registered) {
        ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(IP_EVENT, ESP_EVENT_ANY_ID,
                                                                headless_wifi_event_handler,
                                                                NULL, NULL),
                            TAG, "register IP handler failed");
        s_headless_ip_handler_registered = true;
    }

    wifi_config_t wifi_config = {};
    strlcpy((char *)wifi_config.sta.ssid,
            CONFIG_EXAMPLE_WIFI_AUTO_CONNECT_SSID,
            sizeof(wifi_config.sta.ssid));
    strlcpy((char *)wifi_config.sta.password,
            CONFIG_EXAMPLE_WIFI_AUTO_CONNECT_PASSWORD,
            sizeof(wifi_config.sta.password));

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set remote Wi-Fi mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "disable remote Wi-Fi power save failed");
    if (!s_headless_wifi_started.load()) {
        ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start remote Wi-Fi failed");
    }
    if (!s_headless_wifi_watchdog_started.exchange(true)) {
        if (xTaskCreate(headless_wifi_watchdog_task, "wifi_watchdog", 3072,
                        NULL, 3, NULL) != pdPASS) {
            s_headless_wifi_watchdog_started.store(false);
            ESP_LOGW(TAG, "Failed to create Wi-Fi watchdog task");
        }
    }
    if (credentials_configured && !service_has_configuration) {
        s_headless_wifi_connecting.store(true);
        ret = connectivity_service_connect(&wifi_config);
        if (ret != ESP_OK) {
            s_headless_wifi_connecting.store(false);
            ESP_RETURN_ON_ERROR(ret, TAG, "connectivity service initial connect failed");
        }
    }

    ESP_LOGI(TAG, "Wi-Fi station initialized: SSID=%s",
             credentials_configured ? "SET" : "EMPTY");
    return ESP_OK;
}

static esp_err_t start_headless_wifi(void)
{
    if (s_headless_wifi_start_active.exchange(true)) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t ret = start_headless_wifi_once();
    s_headless_wifi_start_active.store(false);
    return ret;
}

static void wifi_initialization_retry_task(void *arg)
{
    (void)arg;
    uint32_t retry_ms = 500;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(retry_ms));
        esp_err_t ret = start_headless_wifi();
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "Wi-Fi initialization recovered");
            break;
        }
        ESP_LOGW(TAG, "Wi-Fi initialization retry failed: %s; next=%" PRIu32 " ms",
                 esp_err_to_name(ret), retry_ms);
        retry_ms = retry_ms < 5000 ? retry_ms * 2 : 10000;
    }
    s_headless_wifi_retry_task_started.store(false);
    vTaskDelete(NULL);
}
#endif

#if CONFIG_EXAMPLE_CAMERA_I2C_DETECT
static constexpr i2c_port_num_t CAMERA_I2C_PORT =
    static_cast<i2c_port_num_t>(CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_PORT);
static constexpr gpio_num_t CAMERA_I2C_SCL =
    static_cast<gpio_num_t>(CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_SCL_PIN);
static constexpr gpio_num_t CAMERA_I2C_SDA =
    static_cast<gpio_num_t>(CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_SDA_PIN);
static constexpr uint8_t IMX219_I2C_ADDR = 0x10;
static constexpr uint16_t IMX219_MODEL_ID_HIGH_REG = 0x0000;
static constexpr uint16_t IMX219_MODEL_ID_LOW_REG = 0x0001;

static esp_err_t camera_i2c_read_reg16(i2c_master_bus_handle_t bus, uint8_t dev_addr,
                                       uint16_t reg_addr, uint8_t *value)
{
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = dev_addr,
        .scl_speed_hz = 100000,
    };

    i2c_master_dev_handle_t dev = NULL;
    esp_err_t ret = i2c_master_bus_add_device(bus, &dev_cfg, &dev);
    if (ret != ESP_OK) {
        return ret;
    }

    uint8_t tx_buf[] = {
        static_cast<uint8_t>(reg_addr >> 8),
        static_cast<uint8_t>(reg_addr & 0xff),
    };
    ret = i2c_master_transmit_receive(dev, tx_buf, sizeof(tx_buf), value, 1, 100);
    i2c_master_bus_rm_device(dev);

    return ret;
}

static void detect_camera_i2c(void)
{
    ESP_LOGI(TAG, "Camera I2C detect: port=%d SCL=GPIO%d SDA=GPIO%d",
             CAMERA_I2C_PORT, CAMERA_I2C_SCL, CAMERA_I2C_SDA);

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = CAMERA_I2C_PORT,
        .sda_io_num = CAMERA_I2C_SDA,
        .scl_io_num = CAMERA_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = {
            .enable_internal_pullup = true,
        },
    };

    i2c_master_bus_handle_t bus = NULL;
    bool owns_bus = false;
#if !CONFIG_EXAMPLE_HEADLESS_MODE && CONFIG_EXAMPLE_ENABLE_TOUCH && !CONFIG_EXAMPLE_CAMERA_STREAM_TEST
    bus = bsp_i2c_get_handle();
    if (bus != NULL) {
        ESP_LOGI(TAG, "Camera probe reusing the BSP touch I2C bus");
    }
#endif
    if (bus == NULL) {
        esp_err_t ret = i2c_new_master_bus(&bus_cfg, &bus);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Camera I2C bus init failed: %s", esp_err_to_name(ret));
            return;
        }
        owns_bus = true;
    }

    bool found_any = false;
    for (uint8_t addr = 0x03; addr < 0x78; addr++) {
        if (i2c_master_probe(bus, addr, 100) == ESP_OK) {
            found_any = true;
            ESP_LOGI(TAG, "Camera I2C ACK at 0x%02x", addr);
        }
    }

    if (!found_any) {
        ESP_LOGW(TAG, "No device ACK on camera I2C bus");
    }

    uint8_t id_high = 0;
    uint8_t id_low = 0;
    esp_err_t high_ret = camera_i2c_read_reg16(bus, IMX219_I2C_ADDR, IMX219_MODEL_ID_HIGH_REG, &id_high);
    esp_err_t low_ret = camera_i2c_read_reg16(bus, IMX219_I2C_ADDR, IMX219_MODEL_ID_LOW_REG, &id_low);
    if (high_ret == ESP_OK && low_ret == ESP_OK) {
        uint16_t model_id = (static_cast<uint16_t>(id_high) << 8) | id_low;
        ESP_LOGI(TAG, "IMX219 model ID: 0x%04x (raw 0x0000=0x%02x, 0x0001=0x%02x)",
                 model_id, id_high, id_low);
        if (model_id == 0x0219) {
            ESP_LOGI(TAG, "IMX219 detected");
        } else {
            ESP_LOGW(TAG, "Unexpected camera model ID, expected 0x0219 for IMX219");
        }
    } else {
        ESP_LOGW(TAG, "IMX219 ID read failed: high=%s low=%s",
                 esp_err_to_name(high_ret), esp_err_to_name(low_ret));
    }

    if (owns_bus) {
        i2c_del_master_bus(bus);
    }
}
#endif

#if CONFIG_EXAMPLE_ENABLE_ASSISTIVE_CAMERA_SERVICE
static constexpr int CAMERA_STREAM_BUFFER_COUNT = 2;
static constexpr uint32_t CAMERA_STREAM_WIDTH = 640;
static constexpr uint32_t CAMERA_STREAM_HEIGHT = 480;
static constexpr uint32_t CAMERA_STREAM_PIXFMT = V4L2_PIX_FMT_RGB565;
static constexpr bool CAMERA_ENABLE_YOLO_INFERENCE = true;
static constexpr UBaseType_t CAMERA_CAPTURE_TASK_PRIORITY = 4;
static constexpr int64_t CAMERA_FIRST_FRAME_TIMEOUT_US = 8 * 1000 * 1000;
static constexpr int64_t CAMERA_FRAME_STALL_TIMEOUT_US = 5 * 1000 * 1000;
static constexpr uint32_t YOLO_WARMUP_FAIL_OPEN_TIMEOUT_MS = 30000;
static bool s_camera_xclk_enabled = false;
static esp_cam_sensor_xclk_handle_t s_camera_xclk_handle = NULL;
static std::atomic_bool s_camera_stream_started{false};
static std::atomic_bool s_camera_first_frame_received{false};
static std::atomic_bool s_cloud_frame_router_ready{false};
static std::atomic_bool s_cloud_frame_router_enabled{false};
static std::atomic_bool s_cloud_frame_router_disabled_for_stream{false};
static std::atomic<int64_t> s_cloud_frame_router_retry_after_us{0};
static std::atomic<uint32_t> s_cloud_frame_router_retry_ms{5000};
static constexpr uint32_t CLOUD_FRAME_ROUTER_RETRY_INITIAL_MS = 5000;
static constexpr uint32_t CLOUD_FRAME_ROUTER_RETRY_MAX_MS = 60000;
#if !CONFIG_EXAMPLE_HEADLESS_MODE && CONFIG_EXAMPLE_CAMERA_STREAM_TEST
static constexpr uint32_t CAMERA_PREVIEW_LCD_WIDTH = BSP_LCD_H_RES;
static constexpr uint32_t CAMERA_PREVIEW_LCD_HEIGHT = BSP_LCD_V_RES;
static constexpr uint32_t CAMERA_PREVIEW_DRAW_WIDTH = BSP_LCD_H_RES;
static constexpr uint32_t CAMERA_PREVIEW_DRAW_HEIGHT_UNALIGNED =
    (CAMERA_PREVIEW_DRAW_WIDTH * CAMERA_STREAM_WIDTH + CAMERA_STREAM_HEIGHT / 2) /
    CAMERA_STREAM_HEIGHT;
static constexpr uint32_t CAMERA_PREVIEW_DRAW_HEIGHT =
    (CAMERA_PREVIEW_DRAW_HEIGHT_UNALIGNED + 1) & ~1U;
static constexpr uint32_t CAMERA_PREVIEW_X_OFFSET =
    (CAMERA_PREVIEW_LCD_WIDTH - CAMERA_PREVIEW_DRAW_WIDTH) / 2;
static constexpr uint32_t CAMERA_PREVIEW_Y_OFFSET =
    (CAMERA_PREVIEW_LCD_HEIGHT - CAMERA_PREVIEW_DRAW_HEIGHT) / 2;
static constexpr int64_t CAMERA_PREVIEW_STATUS_INTERVAL_US = 5 * 1000 * 1000;
static constexpr int64_t CAMERA_PREVIEW_MIN_INTERVAL_US = 100 * 1000;
static constexpr int CAMERA_PREVIEW_FRAMEBUFFER_COUNT = CONFIG_BSP_LCD_DPI_BUFFER_NUMS;
static constexpr uint32_t CAMERA_PREVIEW_COPY_TILE_W = 32;
static constexpr uint32_t CAMERA_PREVIEW_COPY_TILE_H = 16;
static constexpr size_t CAMERA_PREVIEW_FRAMEBUFFER_BYTES =
    static_cast<size_t>(CAMERA_PREVIEW_LCD_WIDTH) * CAMERA_PREVIEW_LCD_HEIGHT * sizeof(uint16_t);
static bsp_lcd_handles_t s_camera_preview_lcd = {};
static esp_lcd_panel_handle_t s_camera_preview_panel = NULL;
static uint16_t *s_camera_preview_framebuffers[CAMERA_PREVIEW_FRAMEBUFFER_COUNT] = {};
static int s_camera_preview_framebuffer_count = 0;
static int s_camera_preview_next_framebuffer = 0;
static bool s_camera_preview_ready = false;
static int64_t s_camera_preview_next_status_us = 0;
static bool s_camera_preview_map_ready = false;
static bool s_camera_preview_framebuffer_dma_capable = false;
static bool s_camera_preview_ppa_warned = false;
static ppa_client_handle_t s_camera_preview_ppa = NULL;
static uint16_t s_camera_preview_src_x[CAMERA_PREVIEW_DRAW_HEIGHT] = {};
static size_t s_camera_preview_src_row_offset[CAMERA_PREVIEW_DRAW_WIDTH] = {};
#endif

static void publish_vision_unavailable_and_release_warmup(const char *reason)
{
    ESP_LOGE(TAG, "Local vision unavailable%s%s",
             reason ? ": " : "",
             reason ? reason : "");
    speech_vision_observation_t vision = {};
    vision.timestamp_us = esp_timer_get_time();
    vision.health = SPEECH_OBSERVATION_HEALTH_UNAVAILABLE;
    speech_semantics_submit_vision(&vision);
    runtime_gate_set_yolo_warmup_done();
}

static void prepare_cloud_frame_router_after_local_warmup(uint32_t width,
                                                          uint32_t height)
{
    if (!s_cloud_frame_router_enabled.load() ||
        s_cloud_frame_router_ready.load() ||
        s_cloud_frame_router_disabled_for_stream.load() ||
        runtime_gate_wait_yolo_warmup_done_timeout(0) != ESP_OK) {
        return;
    }
    const int64_t now_us = esp_timer_get_time();
    if (now_us < s_cloud_frame_router_retry_after_us.load()) {
        return;
    }

    log_runtime_pressure("cloud_router_before");
    esp_err_t frame_store_ret = cloud_vision_prepare_frame_store();
    esp_err_t frame_router_ret = frame_store_ret;
    if (frame_store_ret == ESP_OK) {
        frame_router_ret = cloud_vision_prepare_frame_router_rgb565(width, height);
        s_cloud_frame_router_ready.store(frame_router_ret == ESP_OK);
        if (frame_router_ret == ESP_OK) {
            ESP_LOGI(TAG, "Cloud vision frame router enabled after local Pico warmup");
        }
    }

    if (frame_router_ret != ESP_OK) {
        const bool permanent_for_stream =
            frame_router_ret == ESP_ERR_NOT_SUPPORTED ||
            frame_router_ret == ESP_ERR_INVALID_SIZE ||
            frame_router_ret == ESP_ERR_INVALID_STATE;
        s_cloud_frame_router_disabled_for_stream.store(permanent_for_stream);
        const uint32_t retry_ms = s_cloud_frame_router_retry_ms.load();
        if (!permanent_for_stream) {
            s_cloud_frame_router_retry_after_us.store(
                now_us + static_cast<int64_t>(retry_ms) * 1000);
            s_cloud_frame_router_retry_ms.store(
                retry_ms < CLOUD_FRAME_ROUTER_RETRY_MAX_MS / 2
                    ? retry_ms * 2
                    : CLOUD_FRAME_ROUTER_RETRY_MAX_MS);
        }
        ESP_LOGW(TAG,
                 "Cloud vision frame router unavailable after local warmup: %s; local Pico remains active%s",
                 esp_err_to_name(frame_router_ret),
                 permanent_for_stream ? "" : "; retry scheduled");
    }
    log_runtime_pressure("cloud_router_after");
}

static void fourcc_to_string(uint32_t fourcc, char out[5])
{
    out[0] = static_cast<char>(fourcc & 0xff);
    out[1] = static_cast<char>((fourcc >> 8) & 0xff);
    out[2] = static_cast<char>((fourcc >> 16) & 0xff);
    out[3] = static_cast<char>((fourcc >> 24) & 0xff);
    out[4] = '\0';
}

#if !CONFIG_EXAMPLE_HEADLESS_MODE && CONFIG_EXAMPLE_CAMERA_STREAM_TEST
static inline uint16_t gray8_to_rgb565(uint8_t gray)
{
    return static_cast<uint16_t>(((gray & 0xf8) << 8) |
                                 ((gray & 0xfc) << 3) |
                                 (gray >> 3));
}

static inline uint8_t raw10_to_gray8(const uint8_t *frame, size_t pixel_index)
{
    const size_t group = (pixel_index / 4) * 5;
    return frame[group + (pixel_index & 0x3)];
}

static size_t camera_stream_expected_bytes(void)
{
    const size_t pixels = static_cast<size_t>(CAMERA_STREAM_WIDTH) * CAMERA_STREAM_HEIGHT;

    if (CAMERA_STREAM_PIXFMT == V4L2_PIX_FMT_SBGGR8) {
        return pixels;
    }
    if (CAMERA_STREAM_PIXFMT == V4L2_PIX_FMT_SBGGR10) {
        return (pixels * 5 + 3) / 4;
    }
    return pixels * sizeof(uint16_t);
}

static void prepare_camera_preview_mapping(void)
{
    if (s_camera_preview_map_ready) {
        return;
    }

    for (uint32_t dst_y = 0; dst_y < CAMERA_PREVIEW_DRAW_HEIGHT; dst_y++) {
        s_camera_preview_src_x[dst_y] =
            static_cast<uint16_t>((dst_y * CAMERA_STREAM_WIDTH) / CAMERA_PREVIEW_DRAW_HEIGHT);
    }

    for (uint32_t dst_x = 0; dst_x < CAMERA_PREVIEW_DRAW_WIDTH; dst_x++) {
        const uint32_t rotated_x = (dst_x * CAMERA_STREAM_HEIGHT) / CAMERA_PREVIEW_DRAW_WIDTH;
        const uint32_t src_y = CAMERA_STREAM_HEIGHT - 1 - rotated_x;
        s_camera_preview_src_row_offset[dst_x] =
            static_cast<size_t>(src_y) * CAMERA_STREAM_WIDTH;
    }

    s_camera_preview_map_ready = true;
}
#endif

static void camera_stream_watchdog_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(5000));
    if (s_camera_stream_started.load() && !s_camera_first_frame_received.load()) {
        ESP_LOGW(TAG, "Camera stream is still waiting for the first frame after 5 seconds");
        ESP_LOGW(TAG, "I2C and XCLK are OK; if this stays here, tune IMX219 MIPI timing/registers next");
    }
    vTaskDelay(pdMS_TO_TICKS(YOLO_WARMUP_FAIL_OPEN_TIMEOUT_MS - 5000));
    if (runtime_gate_wait_yolo_warmup_done_timeout(0) != ESP_OK) {
        publish_vision_unavailable_and_release_warmup(
            "Pico first inference exceeded warmup watchdog; enabling cloud fallback");
    }
    vTaskDelete(NULL);
}

static esp_err_t enable_camera_xclk(void)
{
    if (CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_XCLK_PIN < 0 ||
        CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_XCLK_FREQ == 0) {
        ESP_LOGI(TAG, "Camera XCLK disabled by config");
        return ESP_OK;
    }

    if (s_camera_xclk_enabled) {
        return ESP_OK;
    }

#if CONFIG_CAMERA_XCLK_USE_ESP_CLOCK_ROUTER
    esp_cam_sensor_xclk_config_t xclk_config = {};
    xclk_config.esp_clock_router_cfg.xclk_pin =
        static_cast<gpio_num_t>(CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_XCLK_PIN);
    xclk_config.esp_clock_router_cfg.xclk_freq_hz =
        CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_XCLK_FREQ;

    esp_err_t ret = esp_cam_sensor_xclk_allocate(ESP_CAM_SENSOR_XCLK_ESP_CLOCK_ROUTER,
                                                 &s_camera_xclk_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Camera XCLK clock-router allocate failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ret = esp_cam_sensor_xclk_start(s_camera_xclk_handle, &xclk_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Camera XCLK clock-router start failed: %s", esp_err_to_name(ret));
        esp_cam_sensor_xclk_free(s_camera_xclk_handle);
        s_camera_xclk_handle = NULL;
        return ret;
    }

    s_camera_xclk_enabled = true;
    ESP_LOGI(TAG, "Camera XCLK enabled by clock router: GPIO%d @ %d Hz",
             CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_XCLK_PIN,
             CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_XCLK_FREQ);
    vTaskDelay(pdMS_TO_TICKS(50));

    return ESP_OK;
#else
    ESP_LOGE(TAG, "Camera XCLK clock-router generator is disabled in sdkconfig");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

#if !CONFIG_EXAMPLE_HEADLESS_MODE && CONFIG_EXAMPLE_CAMERA_STREAM_TEST
static esp_err_t init_camera_preview_ppa(void)
{
    if (s_camera_preview_ppa != NULL) {
        return ESP_OK;
    }

    if (CAMERA_STREAM_PIXFMT != V4L2_PIX_FMT_RGB565) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    if (!s_camera_preview_framebuffer_dma_capable) {
        ESP_LOGW(TAG, "Camera preview PPA disabled: framebuffer is not DMA-capable");
        return ESP_ERR_NOT_SUPPORTED;
    }

    ppa_client_config_t ppa_config = {};
    ppa_config.oper_type = PPA_OPERATION_SRM;
    ppa_config.max_pending_trans_num = 1;

    esp_err_t ret = ppa_register_client(&ppa_config, &s_camera_preview_ppa);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Camera preview PPA SRM register failed: %s", esp_err_to_name(ret));
        s_camera_preview_ppa = NULL;
        return ret;
    }

    ESP_LOGI(TAG, "Camera preview PPA SRM enabled: scale=(%.4f, %.4f), rotate=270ccw",
             static_cast<double>(static_cast<float>(CAMERA_PREVIEW_DRAW_HEIGHT) /
                                 static_cast<float>(CAMERA_STREAM_WIDTH)),
             static_cast<double>(static_cast<float>(CAMERA_PREVIEW_DRAW_WIDTH) /
                                 static_cast<float>(CAMERA_STREAM_HEIGHT)));
    return ESP_OK;
}

[[maybe_unused]] static esp_err_t init_camera_preview_display(void)
{
    if (s_camera_preview_ready) {
        return ESP_OK;
    }

    bsp_display_config_t display_config = {
        .hdmi_resolution = BSP_HDMI_RES_NONE,
        .dsi_bus =
            {
                .phy_clk_src = MIPI_DSI_PHY_CLK_SRC_DEFAULT,
                .lane_bit_rate_mbps = BSP_LCD_MIPI_DSI_LANE_BITRATE_MBPS,
            },
    };

    esp_err_t ret = bsp_display_new_with_handles(&display_config, &s_camera_preview_lcd);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Camera preview display init failed: %s", esp_err_to_name(ret));
        return ret;
    }
    s_camera_preview_panel = s_camera_preview_lcd.panel;
    if (s_camera_preview_panel == NULL) {
        ESP_LOGE(TAG, "Camera preview display returned an empty panel handle");
        return ESP_ERR_INVALID_STATE;
    }

    ret = bsp_display_brightness_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LCD backlight init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    ret = bsp_display_backlight_on();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LCD backlight on failed: %s", esp_err_to_name(ret));
        return ret;
    }

    void *driver_framebuffers[3] = {};
#if CONFIG_BSP_LCD_DPI_BUFFER_NUMS == 1
    ret = esp_lcd_dpi_panel_get_frame_buffer(s_camera_preview_panel, 1,
                                              &driver_framebuffers[0]);
#elif CONFIG_BSP_LCD_DPI_BUFFER_NUMS == 2
    ret = esp_lcd_dpi_panel_get_frame_buffer(s_camera_preview_panel, 2,
                                              &driver_framebuffers[0], &driver_framebuffers[1]);
#elif CONFIG_BSP_LCD_DPI_BUFFER_NUMS == 3
    ret = esp_lcd_dpi_panel_get_frame_buffer(s_camera_preview_panel, 3,
                                              &driver_framebuffers[0], &driver_framebuffers[1],
                                              &driver_framebuffers[2]);
#else
#error "CONFIG_BSP_LCD_DPI_BUFFER_NUMS must be between 1 and 3"
#endif
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Get LCD driver framebuffers failed: %s", esp_err_to_name(ret));
        return ret;
    }

    s_camera_preview_framebuffer_dma_capable = true;
    for (int i = 0; i < CAMERA_PREVIEW_FRAMEBUFFER_COUNT; i++) {
        s_camera_preview_framebuffers[i] = static_cast<uint16_t *>(driver_framebuffers[i]);
        if (s_camera_preview_framebuffers[i] == NULL) {
            ESP_LOGE(TAG, "LCD driver returned an empty framebuffer at index %d", i);
            return ESP_ERR_INVALID_STATE;
        }
        memset(s_camera_preview_framebuffers[i], 0, CAMERA_PREVIEW_FRAMEBUFFER_BYTES);
        s_camera_preview_framebuffer_count++;
    }

    s_camera_preview_next_framebuffer = (s_camera_preview_framebuffer_count > 1) ? 1 : 0;
    ret = esp_lcd_panel_draw_bitmap(s_camera_preview_panel,
                                    0, 0,
                                    CAMERA_PREVIEW_LCD_WIDTH,
                                    CAMERA_PREVIEW_LCD_HEIGHT,
                                    s_camera_preview_framebuffers[0]);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LCD clear for camera preview failed: %s", esp_err_to_name(ret));
        return ret;
    }

    init_camera_preview_ppa();

    s_camera_preview_ready = true;
    ESP_LOGI(TAG, "Camera preview display ready: LCD=%" PRIu32 "x%" PRIu32
                  ", source=%" PRIu32 "x%" PRIu32 ", draw=%" PRIu32 "x%" PRIu32
                  " offset=(%" PRIu32 ",%" PRIu32 ") rotate=90cw buffers=%d dma=%s",
             CAMERA_PREVIEW_LCD_WIDTH, CAMERA_PREVIEW_LCD_HEIGHT,
             CAMERA_STREAM_WIDTH, CAMERA_STREAM_HEIGHT,
             CAMERA_PREVIEW_DRAW_WIDTH, CAMERA_PREVIEW_DRAW_HEIGHT,
             CAMERA_PREVIEW_X_OFFSET, CAMERA_PREVIEW_Y_OFFSET,
             s_camera_preview_framebuffer_count,
             s_camera_preview_framebuffer_dma_capable ? "yes" : "no");
    return ESP_OK;
}

static uint16_t *next_camera_preview_framebuffer(void)
{
    if (s_camera_preview_framebuffer_count <= 0) {
        return NULL;
    }

    uint16_t *framebuffer = s_camera_preview_framebuffers[s_camera_preview_next_framebuffer];
    s_camera_preview_next_framebuffer =
        (s_camera_preview_next_framebuffer + 1) % s_camera_preview_framebuffer_count;
    return framebuffer;
}

static bool copy_camera_frame_to_preview_buffer_ppa(const uint8_t *frame,
                                                    uint16_t *preview_framebuffer,
                                                    uint32_t *copy_ms)
{
    if (s_camera_preview_ppa == NULL || preview_framebuffer == NULL) {
        return false;
    }

    ppa_srm_oper_config_t srm_config = {};
    srm_config.in.buffer = frame;
    srm_config.in.pic_w = CAMERA_STREAM_WIDTH;
    srm_config.in.pic_h = CAMERA_STREAM_HEIGHT;
    srm_config.in.block_w = CAMERA_STREAM_WIDTH;
    srm_config.in.block_h = CAMERA_STREAM_HEIGHT;
    srm_config.in.block_offset_x = 0;
    srm_config.in.block_offset_y = 0;
    srm_config.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    srm_config.out.buffer = preview_framebuffer;
    srm_config.out.buffer_size = CAMERA_PREVIEW_FRAMEBUFFER_BYTES;
    srm_config.out.pic_w = CAMERA_PREVIEW_LCD_WIDTH;
    srm_config.out.pic_h = CAMERA_PREVIEW_LCD_HEIGHT;
    srm_config.out.block_offset_x = CAMERA_PREVIEW_X_OFFSET;
    srm_config.out.block_offset_y = CAMERA_PREVIEW_Y_OFFSET;
    srm_config.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    srm_config.rotation_angle = PPA_SRM_ROTATION_ANGLE_270;
    srm_config.scale_x = static_cast<float>(CAMERA_PREVIEW_DRAW_HEIGHT) /
                         static_cast<float>(CAMERA_STREAM_WIDTH);
    srm_config.scale_y = static_cast<float>(CAMERA_PREVIEW_DRAW_WIDTH) /
                         static_cast<float>(CAMERA_STREAM_HEIGHT);
    srm_config.rgb_swap = false;
    srm_config.byte_swap = false;
    srm_config.mode = PPA_TRANS_MODE_BLOCKING;

    const int64_t copy_start_us = esp_timer_get_time();
    esp_err_t ret = ppa_do_scale_rotate_mirror(s_camera_preview_ppa, &srm_config);
    if (ret != ESP_OK) {
        if (!s_camera_preview_ppa_warned) {
            ESP_LOGW(TAG, "Camera preview PPA transform failed; skipping preview frames to protect detection: %s",
                     esp_err_to_name(ret));
            s_camera_preview_ppa_warned = true;
        }
        return false;
    }

    if (copy_ms != NULL) {
        *copy_ms = static_cast<uint32_t>((esp_timer_get_time() - copy_start_us) / 1000);
    }
    return true;
}

static bool copy_camera_frame_to_preview_buffer(const uint8_t *frame,
                                                size_t bytesused,
                                                uint32_t *copy_ms,
                                                uint16_t **preview_framebuffer)
{
    if (!s_camera_preview_ready || s_camera_preview_panel == NULL ||
        s_camera_preview_framebuffer_count <= 0) {
        return false;
    }

    const size_t expected_bytes = camera_stream_expected_bytes();
    if (bytesused < expected_bytes) {
        ESP_LOGW(TAG, "Camera frame too small for preview: %u/%u bytes",
                 static_cast<unsigned>(bytesused), static_cast<unsigned>(expected_bytes));
        return false;
    }

    prepare_camera_preview_mapping();

    uint16_t *dst = next_camera_preview_framebuffer();
    if (dst == NULL) {
        return false;
    }

    if (CAMERA_STREAM_PIXFMT == V4L2_PIX_FMT_RGB565) {
        if (copy_camera_frame_to_preview_buffer_ppa(frame, dst, copy_ms)) {
            if (preview_framebuffer != NULL) {
                *preview_framebuffer = dst;
            }
            return true;
        }
        return false;
    }

    const int64_t copy_start_us = esp_timer_get_time();

    if (CAMERA_STREAM_PIXFMT == V4L2_PIX_FMT_RGB565) {
        const uint16_t *src = reinterpret_cast<const uint16_t *>(frame);

        for (uint32_t tile_y = 0; tile_y < CAMERA_PREVIEW_DRAW_HEIGHT; tile_y += CAMERA_PREVIEW_COPY_TILE_H) {
            const uint32_t y_end = (tile_y + CAMERA_PREVIEW_COPY_TILE_H < CAMERA_PREVIEW_DRAW_HEIGHT) ?
                tile_y + CAMERA_PREVIEW_COPY_TILE_H : CAMERA_PREVIEW_DRAW_HEIGHT;

            for (uint32_t tile_x = 0; tile_x < CAMERA_PREVIEW_DRAW_WIDTH; tile_x += CAMERA_PREVIEW_COPY_TILE_W) {
                const uint32_t x_end = (tile_x + CAMERA_PREVIEW_COPY_TILE_W < CAMERA_PREVIEW_DRAW_WIDTH) ?
                    tile_x + CAMERA_PREVIEW_COPY_TILE_W : CAMERA_PREVIEW_DRAW_WIDTH;

                for (uint32_t dst_y = tile_y; dst_y < y_end; dst_y++) {
                    uint16_t *dst_pixel = dst +
                                          (CAMERA_PREVIEW_Y_OFFSET + dst_y) * CAMERA_PREVIEW_LCD_WIDTH +
                                          CAMERA_PREVIEW_X_OFFSET + tile_x;
                    const uint32_t src_x = s_camera_preview_src_x[dst_y];

                    for (uint32_t dst_x = tile_x; dst_x < x_end; dst_x++) {
                        *dst_pixel++ = src[s_camera_preview_src_row_offset[dst_x] + src_x];
                    }
                }
            }
        }
    } else {
        for (uint32_t dst_y = 0; dst_y < CAMERA_PREVIEW_DRAW_HEIGHT; dst_y++) {
            uint16_t *dst_row = dst +
                                (CAMERA_PREVIEW_Y_OFFSET + dst_y) * CAMERA_PREVIEW_LCD_WIDTH +
                                CAMERA_PREVIEW_X_OFFSET;
            const uint32_t src_x = s_camera_preview_src_x[dst_y];

            for (uint32_t dst_x = 0; dst_x < CAMERA_PREVIEW_DRAW_WIDTH; dst_x++) {
                const size_t src_index = s_camera_preview_src_row_offset[dst_x] + src_x;
                if (CAMERA_STREAM_PIXFMT == V4L2_PIX_FMT_SBGGR8) {
                    dst_row[dst_x] = gray8_to_rgb565(frame[src_index]);
                } else if (CAMERA_STREAM_PIXFMT == V4L2_PIX_FMT_SBGGR10) {
                    dst_row[dst_x] = gray8_to_rgb565(raw10_to_gray8(frame, src_index));
                }
            }
        }
    }

    if (copy_ms != NULL) {
        *copy_ms = static_cast<uint32_t>((esp_timer_get_time() - copy_start_us) / 1000);
    }
    if (preview_framebuffer != NULL) {
        *preview_framebuffer = dst;
    }
    return true;
}

static void flush_camera_preview_to_lcd(uint32_t frame_count,
                                        uint32_t copy_ms,
                                        const uint16_t *preview_framebuffer)
{
    if (!s_camera_preview_ready || s_camera_preview_panel == NULL ||
        preview_framebuffer == NULL) {
        return;
    }

    int64_t flush_start_us = esp_timer_get_time();
    esp_err_t ret = esp_lcd_panel_draw_bitmap(s_camera_preview_panel,
                                              CAMERA_PREVIEW_X_OFFSET, CAMERA_PREVIEW_Y_OFFSET,
                                              CAMERA_PREVIEW_X_OFFSET + CAMERA_PREVIEW_DRAW_WIDTH,
                                              CAMERA_PREVIEW_Y_OFFSET + CAMERA_PREVIEW_DRAW_HEIGHT,
                                              preview_framebuffer);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Draw camera preview frame failed: %s", esp_err_to_name(ret));
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    if (frame_count == 1 || now_us >= s_camera_preview_next_status_us) {
        s_camera_preview_next_status_us = now_us + CAMERA_PREVIEW_STATUS_INTERVAL_US;
        uint32_t flush_ms = static_cast<uint32_t>((now_us - flush_start_us) / 1000);
        ESP_LOGI(TAG, "Camera preview frame drawn: #%" PRIu32
                      " copy_ms=%" PRIu32 " flush_ms=%" PRIu32,
                 frame_count, copy_ms, flush_ms);
    }
}
#endif

static esp_err_t set_camera_preview_isp_ext_control(int isp_fd, uint32_t id, void *payload,
                                                    const char *name, const char *phase)
{
    struct v4l2_ext_control control;
    memset(&control, 0, sizeof(control));
    control.id = id;
    control.p_u8 = reinterpret_cast<uint8_t *>(payload);

    struct v4l2_ext_controls controls;
    memset(&controls, 0, sizeof(controls));
    controls.ctrl_class = V4L2_CID_USER_CLASS;
    controls.count = 1;
    controls.controls = &control;

    if (ioctl(isp_fd, VIDIOC_S_EXT_CTRLS, &controls) != 0) {
        ESP_LOGW(TAG, "Set ISP %s failed at %s, errno=%d", name, phase, errno);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "ISP %s configured at %s", name, phase);
    return ESP_OK;
}

static esp_err_t set_camera_preview_isp_int_control(int isp_fd, uint32_t id, int32_t value,
                                                    const char *name, const char *phase)
{
    struct v4l2_ext_control control;
    memset(&control, 0, sizeof(control));
    control.id = id;
    control.value = value;

    struct v4l2_ext_controls controls;
    memset(&controls, 0, sizeof(controls));
    controls.ctrl_class = V4L2_CID_USER_CLASS;
    controls.count = 1;
    controls.controls = &control;

    if (ioctl(isp_fd, VIDIOC_S_EXT_CTRLS, &controls) != 0) {
        ESP_LOGW(TAG, "Set ISP %s=%" PRId32 " failed at %s, errno=%d",
                 name, value, phase, errno);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "ISP %s=%" PRId32 " configured at %s", name, value, phase);
    return ESP_OK;
}

static esp_err_t configure_camera_preview_isp(const char *phase)
{
    int isp_fd = open(ESP_VIDEO_ISP1_DEVICE_NAME, O_RDWR);
    if (isp_fd < 0) {
        ESP_LOGW(TAG, "Open %s for ISP config failed at %s, errno=%d",
                 ESP_VIDEO_ISP1_DEVICE_NAME, phase, errno);
        return ESP_FAIL;
    }

    esp_video_isp_demosaic_t demosaic;
    memset(&demosaic, 0, sizeof(demosaic));
    demosaic.enable = true;
    demosaic.gradient_ratio = 0.5f;

    esp_video_isp_wb_t wb;
    memset(&wb, 0, sizeof(wb));
    wb.enable = true;
    wb.red_gain = 1.55f;
    wb.blue_gain = 1.75f;

    esp_err_t ret = ESP_OK;
    if (set_camera_preview_isp_ext_control(isp_fd, V4L2_CID_USER_ESP_ISP_DEMOSAIC,
                                           &demosaic, "demosaic", phase) != ESP_OK) {
        ret = ESP_FAIL;
    }
    if (set_camera_preview_isp_ext_control(isp_fd, V4L2_CID_USER_ESP_ISP_WB,
                                           &wb, "white balance", phase) != ESP_OK) {
        ret = ESP_FAIL;
    } else {
        ESP_LOGI(TAG, "ISP white balance gains: red=%.2f blue=%.2f", wb.red_gain, wb.blue_gain);
    }
    if (set_camera_preview_isp_int_control(isp_fd, V4L2_CID_SATURATION,
                                           220, "saturation", phase) != ESP_OK) {
        ret = ESP_FAIL;
    }
    if (set_camera_preview_isp_int_control(isp_fd, V4L2_CID_CONTRAST,
                                           145, "contrast", phase) != ESP_OK) {
        ret = ESP_FAIL;
    }
    if (set_camera_preview_isp_int_control(isp_fd, V4L2_CID_BRIGHTNESS,
                                           10, "brightness", phase) != ESP_OK) {
        ret = ESP_FAIL;
    }

    close(isp_fd);
    return ret;
}

static esp_err_t capture_camera_stream_preview(void)
{
    s_cloud_frame_router_ready.store(false);
    s_cloud_frame_router_disabled_for_stream.store(false);
    s_cloud_frame_router_retry_after_us.store(0);
    s_cloud_frame_router_retry_ms.store(CLOUD_FRAME_ROUTER_RETRY_INITIAL_MS);

    const int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    uint8_t *buffers[CAMERA_STREAM_BUFFER_COUNT] = {};
    size_t buffer_lengths[CAMERA_STREAM_BUFFER_COUNT] = {};
    int mapped_count = 0;
    bool stream_on = false;
    int fd = -1;
    esp_err_t ret = ESP_OK;
    uint32_t frame_count = 0;
    uint32_t camera_buffer_count = 0;
    uint64_t total_bytes = 0;
    int64_t start_us = 0;
    int64_t last_wait_log_us = 0;
    uint32_t wait_loop_count = 0;
    int64_t next_metrics_us = 0;
    uint32_t metrics_frame_count = 0;
    uint64_t metrics_copy_ms = 0;
#if !CONFIG_EXAMPLE_HEADLESS_MODE && CONFIG_EXAMPLE_CAMERA_STREAM_TEST
    int64_t last_preview_us = 0;
#endif
    uint32_t active_width = 0;
    uint32_t active_height = 0;
    uint32_t active_pixfmt = 0;
    uint32_t active_stride = 0;
    bool packed_rgb565 = false;
    bool preview_compatible = false;
    bool detector_dimensions_valid = false;
    bool detector_ready = false;
    uint32_t detector_retry_ms = 500;
    int64_t next_detector_retry_us = 0;
    int64_t dq_wait_start_us = 0;

    fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDWR | O_NONBLOCK);
    if (fd < 0) {
        ESP_LOGE(TAG, "Open %s failed, errno=%d", ESP_VIDEO_MIPI_CSI_DEVICE_NAME, errno);
        return ESP_FAIL;
    }

    struct v4l2_capability capability;
    memset(&capability, 0, sizeof(capability));
    if (ioctl(fd, VIDIOC_QUERYCAP, &capability) != 0) {
        ESP_LOGE(TAG, "VIDIOC_QUERYCAP failed, errno=%d", errno);
        ret = ESP_FAIL;
        goto cleanup;
    }
    ESP_LOGI(TAG, "Camera video device: driver=%s card=%s bus=%s",
             capability.driver, capability.card, capability.bus_info);

    struct v4l2_format format;
    memset(&format, 0, sizeof(format));
    format.type = type;
    if (ioctl(fd, VIDIOC_G_FMT, &format) != 0) {
        ESP_LOGE(TAG, "VIDIOC_G_FMT failed, errno=%d", errno);
        ret = ESP_FAIL;
        goto cleanup;
    }

    char fourcc[5];
    fourcc_to_string(format.fmt.pix.pixelformat, fourcc);
    ESP_LOGI(TAG, "Camera default format: %" PRIu32 "x%" PRIu32 " fourcc=%s sizeimage=%" PRIu32,
             format.fmt.pix.width, format.fmt.pix.height, fourcc, format.fmt.pix.sizeimage);

    memset(&format, 0, sizeof(format));
    format.type = type;
    format.fmt.pix.width = CAMERA_STREAM_WIDTH;
    format.fmt.pix.height = CAMERA_STREAM_HEIGHT;
    format.fmt.pix.pixelformat = CAMERA_STREAM_PIXFMT;
    if (ioctl(fd, VIDIOC_S_FMT, &format) != 0) {
        ESP_LOGE(TAG, "VIDIOC_S_FMT failed, errno=%d", errno);
        ret = ESP_FAIL;
        goto cleanup;
    }

    fourcc_to_string(format.fmt.pix.pixelformat, fourcc);
    active_width = format.fmt.pix.width;
    active_height = format.fmt.pix.height;
    active_pixfmt = format.fmt.pix.pixelformat;
    active_stride = format.fmt.pix.bytesperline;
    packed_rgb565 = active_pixfmt == V4L2_PIX_FMT_RGB565 &&
                    (active_stride == 0 || active_stride == active_width * sizeof(uint16_t));
    detector_dimensions_valid = active_width > 0 && active_height > 0 &&
                                active_width <= UINT16_MAX && active_height <= UINT16_MAX;
#if !CONFIG_EXAMPLE_HEADLESS_MODE && CONFIG_EXAMPLE_CAMERA_STREAM_TEST
    preview_compatible = active_width == CAMERA_STREAM_WIDTH &&
                         active_height == CAMERA_STREAM_HEIGHT &&
                         active_pixfmt == CAMERA_STREAM_PIXFMT &&
                         (active_pixfmt != V4L2_PIX_FMT_RGB565 || packed_rgb565);
#endif
    ESP_LOGI(TAG,
             "Camera active format: %" PRIu32 "x%" PRIu32
             " fourcc=%s stride=%" PRIu32 " sizeimage=%" PRIu32
             " packed_rgb565=%s preview_compatible=%s",
             active_width,
             active_height,
             fourcc,
             active_stride,
             format.fmt.pix.sizeimage,
             packed_rgb565 ? "yes" : "no",
             preview_compatible ? "yes" : "no");

    if (CAMERA_ENABLE_YOLO_INFERENCE && (!packed_rgb565 || !detector_dimensions_valid)) {
        ESP_LOGW(TAG, "Pico disabled for negotiated non-packed RGB565 camera format");
        runtime_gate_set_yolo_warmup_done();
    }

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = CAMERA_STREAM_BUFFER_COUNT;
    req.type = type;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd, VIDIOC_REQBUFS, &req) != 0) {
        ESP_LOGE(TAG, "VIDIOC_REQBUFS failed, errno=%d", errno);
        ret = ESP_FAIL;
        goto cleanup;
    }
    if (req.count < 2) {
        ESP_LOGE(TAG, "Only %" PRIu32 " camera buffers allocated", req.count);
        ret = ESP_FAIL;
        goto cleanup;
    }
    camera_buffer_count = req.count < CAMERA_STREAM_BUFFER_COUNT ? req.count : CAMERA_STREAM_BUFFER_COUNT;
    if (camera_buffer_count < CAMERA_STREAM_BUFFER_COUNT) {
        ESP_LOGW(TAG, "Camera driver allocated only %" PRIu32 "/%d requested buffers",
                 camera_buffer_count, CAMERA_STREAM_BUFFER_COUNT);
    }

    for (uint32_t i = 0; i < camera_buffer_count; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = type;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (ioctl(fd, VIDIOC_QUERYBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QUERYBUF[%d] failed, errno=%d", i, errno);
            ret = ESP_FAIL;
            goto cleanup;
        }

        void *mapped = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
        /* esp_video's mmap shim returns NULL on VIDIOC_MMAP failure. */
        if (mapped == NULL) {
            ESP_LOGE(TAG, "mmap[%d] failed, errno=%d", i, errno);
            ret = ESP_FAIL;
            goto cleanup;
        }
        buffers[i] = static_cast<uint8_t *>(mapped);
        buffer_lengths[i] = buf.length;
        mapped_count++;
        ESP_LOGI(TAG, "Camera buffer[%" PRIu32 "]: length=%" PRIu32 " offset=%" PRIu32,
                 i, buf.length, buf.m.offset);

        if (ioctl(fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QBUF[%" PRIu32 "] before stream failed, errno=%d", i, errno);
            ret = ESP_FAIL;
            goto cleanup;
        }
    }

    if (active_pixfmt == V4L2_PIX_FMT_RGB565) {
        configure_camera_preview_isp("before stream start");
    }

    if (ioctl(fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "VIDIOC_STREAMON failed, errno=%d", errno);
        ret = ESP_FAIL;
        goto cleanup;
    }
    stream_on = true;
    s_camera_stream_started.store(true);
    if (active_pixfmt == V4L2_PIX_FMT_RGB565) {
        configure_camera_preview_isp("after stream start");
    }

    if (CAMERA_ENABLE_YOLO_INFERENCE && packed_rgb565 && detector_dimensions_valid) {
        esp_err_t detector_ret = yolo_vehicle_debug_start_rgb565(
            static_cast<uint16_t>(active_width), static_cast<uint16_t>(active_height));
        detector_ready = detector_ret == ESP_OK;
        if (!detector_ready) {
            ESP_LOGW(TAG,
                     "Pico async worker did not start: %s; camera capture will continue",
                     esp_err_to_name(detector_ret));
            next_detector_retry_us = esp_timer_get_time() +
                                     (int64_t)detector_retry_ms * 1000;
        }
    }

    if (s_cloud_frame_router_enabled.load() && !packed_rgb565) {
        ESP_LOGW(TAG,
                 "Cloud vision frame router disabled because camera RGB565 rows are not packed");
    }

    ESP_LOGI(TAG, "Camera stream started; waiting for frames");

    frame_count = 0;
    total_bytes = 0;
    start_us = esp_timer_get_time();
    last_wait_log_us = start_us;
    next_metrics_us = start_us + 5000000;
    dq_wait_start_us = start_us;
    while (true) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = type;
        buf.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_DQBUF, &buf) != 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                wait_loop_count++;
                int64_t now_us = esp_timer_get_time();
                const int64_t frame_timeout_us = frame_count == 0
                                                     ? CAMERA_FIRST_FRAME_TIMEOUT_US
                                                     : CAMERA_FRAME_STALL_TIMEOUT_US;
                if (dq_wait_start_us > 0 && now_us - dq_wait_start_us >= frame_timeout_us) {
                    ESP_LOGE(TAG, "Camera %s timeout; restarting stream",
                             frame_count == 0 ? "first-frame" : "frame-stall");
                    ret = ESP_ERR_TIMEOUT;
                    goto cleanup;
                }
                if (now_us - last_wait_log_us > 2000000) {
                    ESP_LOGI(TAG, "Waiting for camera frame: drawn=%" PRIu32
                                  " wait_loops=%" PRIu32,
                             frame_count, wait_loop_count);
                    wait_loop_count = 0;
                    last_wait_log_us = now_us;
                }
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
            ESP_LOGE(TAG, "VIDIOC_DQBUF failed, errno=%d", errno);
            ret = ESP_FAIL;
            goto cleanup;
        }

        if (buf.index >= camera_buffer_count || buffers[buf.index] == NULL) {
            ESP_LOGE(TAG, "VIDIOC_DQBUF returned invalid index=%" PRIu32, buf.index);
            ret = ESP_FAIL;
            goto cleanup;
        }
        const int64_t frame_dequeued_us = esp_timer_get_time();
        runtime_metrics_record(
            RUNTIME_METRIC_CAMERA_DQBUF_WAIT_US,
            dq_wait_start_us > 0 ? static_cast<uint32_t>(frame_dequeued_us - dq_wait_start_us) : 0);
        if (buf.bytesused > buffer_lengths[buf.index]) {
            ESP_LOGE(TAG,
                     "Camera frame exceeds mapped buffer: index=%" PRIu32 " bytes=%" PRIu32 " mapped=%u",
                     buf.index,
                     buf.bytesused,
                     static_cast<unsigned>(buffer_lengths[buf.index]));
            ret = ESP_ERR_INVALID_SIZE;
            goto cleanup;
        }

        if (!s_camera_first_frame_received.exchange(true)) {
            ESP_LOGI(TAG, "First camera frame: index=%" PRIu32 " bytes=%" PRIu32 " sequence=%" PRIu32,
                     buf.index, buf.bytesused, buf.sequence);
        }

        frame_count++;
        metrics_frame_count++;
        runtime_metrics_record(RUNTIME_METRIC_CAMERA_FRAME_COUNT, 1);
        total_bytes += buf.bytesused;

        if (!detector_ready && CAMERA_ENABLE_YOLO_INFERENCE && packed_rgb565 &&
            detector_dimensions_valid && frame_dequeued_us >= next_detector_retry_us) {
            esp_err_t detector_ret = yolo_vehicle_debug_start_rgb565(
                static_cast<uint16_t>(active_width),
                static_cast<uint16_t>(active_height));
            detector_ready = detector_ret == ESP_OK;
            if (detector_ready) {
                ESP_LOGI(TAG, "Pico async worker recovered while camera remained online");
            } else {
                detector_retry_ms = detector_retry_ms < 5000
                                        ? detector_retry_ms * 2 : 10000;
                next_detector_retry_us = frame_dequeued_us +
                                         (int64_t)detector_retry_ms * 1000;
                ESP_LOGW(TAG, "Pico worker retry failed: %s; next=%" PRIu32 " ms",
                         esp_err_to_name(detector_ret), detector_retry_ms);
            }
        }
        if (detector_ready) {
            yolo_vehicle_debug_submit_rgb565_frame(buffers[buf.index],
                                                   buf.bytesused,
                                                   static_cast<uint16_t>(active_width),
                                                   static_cast<uint16_t>(active_height),
                                                   frame_count,
                                                   frame_dequeued_us);
        }
        if (packed_rgb565) {
            prepare_cloud_frame_router_after_local_warmup(active_width, active_height);
        }
        if (packed_rgb565 && s_cloud_frame_router_ready.load()) {
            (void)cloud_vision_submit_frame_rgb565(
                reinterpret_cast<const uint16_t *>(buffers[buf.index]),
                active_width,
                active_height,
                buf.bytesused);
        }
#if !CONFIG_EXAMPLE_HEADLESS_MODE && CONFIG_EXAMPLE_CAMERA_STREAM_TEST
        if (preview_compatible &&
            (last_preview_us == 0 || frame_dequeued_us - last_preview_us >= CAMERA_PREVIEW_MIN_INTERVAL_US)) {
            last_preview_us = frame_dequeued_us;
            uint32_t copy_ms = 0;
            uint16_t *preview_framebuffer = NULL;
            bool preview_copied = copy_camera_frame_to_preview_buffer(buffers[buf.index],
                                                                      buf.bytesused,
                                                                      &copy_ms,
                                                                      &preview_framebuffer);
            if (preview_copied) {
                metrics_copy_ms += copy_ms;
                runtime_metrics_record(RUNTIME_METRIC_CAMERA_COPY_US, copy_ms * 1000);
                flush_camera_preview_to_lcd(frame_count, copy_ms, preview_framebuffer);
            }
        }
#endif

        if (ioctl(fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QBUF returned frame failed, errno=%d", errno);
            ret = ESP_FAIL;
            goto cleanup;
        }
        dq_wait_start_us = esp_timer_get_time();

        const int64_t metrics_now_us = esp_timer_get_time();
        if (metrics_now_us >= next_metrics_us) {
            const uint32_t interval_ms =
                static_cast<uint32_t>((metrics_now_us - (next_metrics_us - 5000000)) / 1000);
            const uint32_t fps_x10 = interval_ms > 0
                                         ? static_cast<uint32_t>((metrics_frame_count * 10000ULL) / interval_ms)
                                         : 0;
            ESP_LOGI("METRICS",
                     "camera fps_x10=%" PRIu32 " dq_wait_loops=%" PRIu32
                     " preview_copy_avg_ms=%" PRIu32,
                     fps_x10,
                     wait_loop_count,
                     metrics_frame_count > 0
                         ? static_cast<uint32_t>(metrics_copy_ms / metrics_frame_count)
                         : 0);
            metrics_frame_count = 0;
            metrics_copy_ms = 0;
            wait_loop_count = 0;
            next_metrics_us = metrics_now_us + 5000000;
        }
        vTaskDelay(1);

        ret = ESP_OK;
    }

    if (frame_count > 0) {
        int64_t elapsed_us = esp_timer_get_time() - start_us;
        uint32_t fps = elapsed_us > 0 ? static_cast<uint32_t>((frame_count * 1000000ULL) / elapsed_us) : 0;
        ESP_LOGI(TAG, "Camera stream OK: %" PRIu32 " frames, avg=%" PRIu32 " bytes, fps=%" PRIu32,
                 frame_count,
                 static_cast<uint32_t>(total_bytes / frame_count),
                 fps);
    } else {
        ESP_LOGW(TAG, "Camera stream timed out without frames");
        ret = ESP_FAIL;
    }

cleanup:
    if (stream_on && ioctl(fd, VIDIOC_STREAMOFF, &type) != 0) {
        ESP_LOGW(TAG, "VIDIOC_STREAMOFF failed, errno=%d", errno);
    }
    s_camera_stream_started.store(false);
    for (int i = 0; i < mapped_count; i++) {
        if (buffers[i] != NULL) {
            munmap(buffers[i], buffer_lengths[i]);
        }
    }
    if (fd >= 0) {
        close(fd);
    }
    return ret;
}

static void camera_capture_task(void *arg)
{
    (void)arg;
    esp_err_t metrics_ret = runtime_metrics_register_task("camera_capture", xTaskGetCurrentTaskHandle());
    if (metrics_ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to register camera task metrics: %s", esp_err_to_name(metrics_ret));
    }

    uint32_t retry_ms = 500;
    bool startup_gate_released = false;
    while (true) {
        s_camera_first_frame_received.store(false);
        const int64_t attempt_start_us = esp_timer_get_time();
        esp_err_t ret = capture_camera_stream_preview();
        const int64_t run_ms = (esp_timer_get_time() - attempt_start_us) / 1000;
        const bool received_frame = s_camera_first_frame_received.load();
        if (!received_frame && !startup_gate_released && CAMERA_ENABLE_YOLO_INFERENCE) {
            runtime_gate_set_yolo_warmup_done();
            startup_gate_released = true;
        }
        speech_vision_observation_t vision = {};
        vision.timestamp_us = esp_timer_get_time();
        vision.health = SPEECH_OBSERVATION_HEALTH_UNAVAILABLE;
        speech_semantics_submit_vision(&vision);
        if (received_frame && run_ms >= 30000) {
            retry_ms = 500;
        }
        ESP_LOGE(TAG,
                 "Camera stream stopped: %s after %" PRId64 " ms; retrying in %" PRIu32 " ms",
                 esp_err_to_name(ret),
                 run_ms,
                 retry_ms);
        vTaskDelay(pdMS_TO_TICKS(retry_ms));
        if ((!received_frame || run_ms < 30000) && retry_ms < 10000) {
            retry_ms = retry_ms <= 5000 ? retry_ms * 2 : 10000;
        }
    }
}

static esp_err_t start_assistive_camera_service(void)
{
    esp_video_init_csi_config_t csi_config;
    memset(&csi_config, 0, sizeof(csi_config));
    csi_config.sccb_config.init_sccb = true;
    csi_config.sccb_config.i2c_config.port = CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_PORT;
    csi_config.sccb_config.i2c_config.scl_pin = CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_SCL_PIN;
    csi_config.sccb_config.i2c_config.sda_pin = CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_SDA_PIN;
    csi_config.sccb_config.freq = CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_FREQ;
    csi_config.reset_pin = CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_RESET_PIN;
    csi_config.pwdn_pin = CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_PWDN_PIN;
#if !CONFIG_EXAMPLE_HEADLESS_MODE && CONFIG_EXAMPLE_ENABLE_TOUCH && !CONFIG_EXAMPLE_CAMERA_STREAM_TEST
    i2c_master_bus_handle_t shared_i2c = bsp_i2c_get_handle();
    if (shared_i2c != NULL) {
        csi_config.sccb_config.init_sccb = false;
        csi_config.sccb_config.i2c_handle = shared_i2c;
        ESP_LOGI(TAG, "Assistive camera reusing the BSP touch I2C bus");
    } else {
        ESP_LOGW(TAG, "BSP touch I2C bus unavailable; camera will initialize its configured SCCB bus");
    }
#endif

    esp_video_init_config_t cam_config;
    memset(&cam_config, 0, sizeof(cam_config));
    cam_config.csi = &csi_config;

    ESP_LOGI(TAG, "Assistive camera service init: I2C%d SCL=GPIO%d SDA=GPIO%d reset=%d pwdn=%d",
             CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_PORT,
             CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_SCL_PIN,
             CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_SDA_PIN,
             CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_RESET_PIN,
             CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_PWDN_PIN);

    esp_err_t ret = ESP_FAIL;
    uint32_t xclk_retry_ms = 250;
    for (int attempt = 1; attempt <= 5; attempt++) {
        ret = enable_camera_xclk();
        if (ret == ESP_OK) {
            break;
        }
        ESP_LOGW(TAG, "Camera XCLK start attempt %d failed: %s",
                 attempt, esp_err_to_name(ret));
        if (attempt < 5) {
            vTaskDelay(pdMS_TO_TICKS(xclk_retry_ms));
            xclk_retry_ms *= 2;
        }
    }
    if (ret != ESP_OK) {
        return ret;
    }

    ret = esp_video_init(&cam_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_video_init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    BaseType_t task_ret = xTaskCreate(camera_capture_task,
                                      "cam_capture",
                                      16 * 1024,
                                      NULL,
                                      CAMERA_CAPTURE_TASK_PRIORITY,
                                      NULL);
    if (task_ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create camera capture task");
        return ESP_ERR_NO_MEM;
    }

    BaseType_t watchdog_ret = xTaskCreate(camera_stream_watchdog_task,
                                          "cam_watchdog",
                                          3072,
                                          NULL,
                                          3,
                                          NULL);
    if (watchdog_ret != pdPASS) {
        publish_vision_unavailable_and_release_warmup(
            "failed to create camera startup watchdog task");
    }
    return ESP_OK;
}
#endif

static void start_local_vision_pipeline(bool cloud_transport_available)
{
#if !CONFIG_EXAMPLE_HEADLESS_MODE && CONFIG_EXAMPLE_ENABLE_TOUCH && !CONFIG_EXAMPLE_CAMERA_STREAM_TEST
    esp_err_t i2c_ret = bsp_i2c_init();
    if (i2c_ret != ESP_OK) {
        ESP_LOGE(TAG,
                 "Shared BSP I2C did not start: %s; camera will try its configured SCCB bus",
                 esp_err_to_name(i2c_ret));
    } else if (bsp_i2c_get_handle() == NULL) {
        ESP_LOGE(TAG,
                 "Shared BSP I2C reported success without a bus handle; camera will try its configured SCCB bus");
    } else {
        ESP_LOGI(TAG, "Shared BSP I2C ready before camera probe and capture startup");
    }
#endif

#if CONFIG_EXAMPLE_CAMERA_I2C_DETECT
    detect_camera_i2c();
#endif

#if CONFIG_EXAMPLE_ENABLE_ASSISTIVE_CAMERA_SERVICE
    s_cloud_frame_router_ready.store(false);
    s_cloud_frame_router_disabled_for_stream.store(false);
    s_cloud_frame_router_retry_after_us.store(0);
    s_cloud_frame_router_retry_ms.store(CLOUD_FRAME_ROUTER_RETRY_INITIAL_MS);
    const bool cloud_frame_router_enabled =
        cloud_transport_available && cloud_vision_is_configured();
    s_cloud_frame_router_enabled.store(cloud_frame_router_enabled);
    if (!cloud_transport_available) {
        ESP_LOGI(TAG,
                 "Cloud frame buffers skipped because network transport is unavailable");
    } else if (!cloud_frame_router_enabled) {
        ESP_LOGI(TAG,
                 "Cloud frame buffers skipped because cloud vision configuration status=EMPTY");
    }

    log_runtime_pressure("camera_start_before");
    esp_err_t camera_ret = start_assistive_camera_service();
    if (camera_ret != ESP_OK) {
        publish_vision_unavailable_and_release_warmup(
            "assistive camera service did not start");
        ESP_LOGE(TAG, "Assistive camera service start error: %s", esp_err_to_name(camera_ret));
    } else if (CAMERA_ENABLE_YOLO_INFERENCE && CAMERA_STREAM_PIXFMT == V4L2_PIX_FMT_RGB565) {
        ESP_LOGI(TAG, "Waiting up to %" PRIu32 " ms for Pico first-frame warmup",
                 YOLO_WARMUP_FAIL_OPEN_TIMEOUT_MS);
        esp_err_t warmup_ret =
            runtime_gate_wait_yolo_warmup_done_timeout(YOLO_WARMUP_FAIL_OPEN_TIMEOUT_MS);
        if (warmup_ret != ESP_OK) {
            publish_vision_unavailable_and_release_warmup(
                "Pico startup wait timed out; enabling cloud fallback");
        } else {
            ESP_LOGI(TAG, "Pico startup warmup gate released");
        }
    }
    log_runtime_pressure("camera_start_after");
#endif
}

#if !CONFIG_EXAMPLE_HEADLESS_MODE && !CONFIG_EXAMPLE_CAMERA_STREAM_TEST && CONFIG_EXAMPLE_DISPLAY_TEST_ONLY
static void create_display_test_screen(void)
{
    lv_obj_t *screen = lv_scr_act();
    lv_obj_clear_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x111827), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    const uint32_t colors[] = {
        0xff3b30, 0xff9500, 0xffcc00, 0x34c759,
        0x00c7be, 0x007aff, 0x5856d6, 0xaf52de,
    };
    const int bar_count = sizeof(colors) / sizeof(colors[0]);
    const int bar_height = BSP_LCD_V_RES / bar_count;
    for (int i = 0; i < bar_count; i++) {
        lv_obj_t *bar = lv_obj_create(screen);
        lv_obj_remove_style_all(bar);
        lv_obj_set_size(bar, BSP_LCD_H_RES, bar_height + 1);
        lv_obj_set_pos(bar, 0, i * bar_height);
        lv_obj_set_style_bg_color(bar, lv_color_hex(colors[i]), 0);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    }

    lv_obj_t *panel = lv_obj_create(screen);
    lv_obj_set_size(panel, BSP_LCD_H_RES - 120, 300);
    lv_obj_align(panel, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(panel, 8, 0);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x0f172a), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_90, 0);
    lv_obj_set_style_border_width(panel, 2, 0);
    lv_obj_set_style_border_color(panel, lv_color_hex(0xffffff), 0);

    lv_obj_t *label = lv_label_create(panel);
    lv_label_set_text(label, "DISPLAY OK\nJD9365 800x1280\nTouch not present");
    lv_obj_set_style_text_color(label, lv_color_hex(0xffffff), 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_32, 0);
    lv_obj_center(label);
}
#endif

#if !CONFIG_EXAMPLE_HEADLESS_MODE && !CONFIG_EXAMPLE_CAMERA_STREAM_TEST && !CONFIG_EXAMPLE_DISPLAY_TEST_ONLY
template <typename AppType>
static void install_optional_phone_app(ESP_Brookesia_Phone *phone,
                                       AppType *app,
                                       const char *name)
{
    if (app == nullptr) {
        ESP_LOGE(TAG, "Skipping %s UI: allocation failed", name);
        return;
    }

    const int app_id = phone->installApp(app);
    if (app_id < 0) {
        // Some apps start persistent tasks during processInstall(). Their current
        // uninstall path is not a synchronous lifetime barrier, so quarantine the
        // failed object instead of risking callbacks into freed memory.
        ESP_LOGE(TAG,
                 "Skipping %s UI: Brookesia installation failed; object quarantined",
                 name);
        return;
    }

    ESP_LOGI(TAG, "%s UI installed with id=%d", name, app_id);
}

static void start_brookesia_ui(lv_display_t *display)
{
    if (display == nullptr) {
        ESP_LOGE(TAG, "Skipping Brookesia UI: display handle is unavailable");
        return;
    }
    if (!bsp_display_lock(1000)) {
        ESP_LOGE(TAG, "Skipping Brookesia UI: LVGL lock timed out");
        return;
    }

    ESP_Brookesia_Phone *phone = new (std::nothrow) ESP_Brookesia_Phone(display);
    if (phone == nullptr) {
        ESP_LOGE(TAG, "Skipping Brookesia UI: phone allocation failed");
        bsp_display_unlock();
        return;
    }

    ESP_Brookesia_PhoneStylesheet_t *phone_stylesheet =
        new (std::nothrow) ESP_Brookesia_PhoneStylesheet_t
            ESP_BROOKESIA_PHONE_800_1280_DARK_STYLESHEET();
    if (phone_stylesheet == nullptr) {
        ESP_LOGE(TAG, "Skipping Brookesia UI: phone stylesheet allocation failed");
        delete phone;
        bsp_display_unlock();
        return;
    }
    if (!phone->addStylesheet(*phone_stylesheet)) {
        ESP_LOGE(TAG, "Skipping Brookesia UI: adding the phone stylesheet failed");
        delete phone_stylesheet;
        delete phone;
        bsp_display_unlock();
        return;
    }
    if (!phone->activateStylesheet(*phone_stylesheet)) {
        ESP_LOGE(TAG, "Skipping Brookesia UI: activating the phone stylesheet failed");
        delete phone_stylesheet;
        delete phone;
        bsp_display_unlock();
        return;
    }
    delete phone_stylesheet;

#if CONFIG_EXAMPLE_ENABLE_TOUCH
    lv_indev_t *touch = bsp_display_get_input_dev();
    if (touch == nullptr) {
        ESP_LOGW(TAG, "Brookesia UI is continuing without touch input");
    } else if (!phone->setTouchDevice(touch)) {
        ESP_LOGW(TAG, "Brookesia UI could not attach touch input; display output remains active");
    }
#endif
    phone->registerLvLockCallback(
        reinterpret_cast<ESP_Brookesia_LvLockCallback_t>(bsp_display_lock), 0);
    phone->registerLvUnlockCallback(
        reinterpret_cast<ESP_Brookesia_LvUnlockCallback_t>(bsp_display_unlock));

    if (!phone->begin()) {
        ESP_LOGE(TAG, "Skipping Brookesia UI: phone begin failed");
        delete phone;
        bsp_display_unlock();
        return;
    }

#if CONFIG_EXAMPLE_ENABLE_DEMO_APPS
    install_optional_phone_app(phone,
                               new (std::nothrow) Game2048(),
                               "2048");
#endif
#if CONFIG_EXAMPLE_ENABLE_CAMERA_APP
    install_optional_phone_app(phone,
                               new (std::nothrow) Camera(1280, 960),
                               "Camera observer");
#endif
#if CONFIG_EXAMPLE_ENABLE_DEMO_APPS
    install_optional_phone_app(phone,
                               new (std::nothrow) Calculator(),
                               "Calculator");
#endif
#if CONFIG_EXAMPLE_ENABLE_SETTINGS_APP
    install_optional_phone_app(phone,
                               new (std::nothrow) AppSettings(),
                               "Settings");
#endif

    bsp_display_unlock();
    ESP_LOGI(TAG, "Brookesia UI startup completed");
}
#endif

#if !CONFIG_EXAMPLE_HEADLESS_MODE && !CONFIG_EXAMPLE_CAMERA_STREAM_TEST
static void start_optional_ui(void)
{
    lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    // FreeType gray_convert_glyph allocates about 16 KB on stack.
    lvgl_cfg.task_stack = 32 * 1024;

    bsp_display_cfg_t cfg = {
        .lvgl_port_cfg = lvgl_cfg,
        .buffer_size = BSP_LCD_DRAW_BUFF_SIZE,
        .double_buffer = BSP_LCD_DRAW_BUFF_DOUBLE,
        .flags = {
            .buff_dma = true,
            .buff_spiram = false,
            .sw_rotate = false,
        }
    };
    lv_display_t *display = bsp_display_start_with_config(&cfg);
    if (display == nullptr) {
        ESP_LOGE(TAG,
                 "Optional display initialization failed; local assistive services remain active");
        return;
    }

    esp_err_t backlight_ret = bsp_display_backlight_on();
    if (backlight_ret != ESP_OK) {
        ESP_LOGE(TAG,
                 "Optional display backlight failed: %s; skipping screen UI",
                 esp_err_to_name(backlight_ret));
        return;
    }

#if CONFIG_EXAMPLE_DISPLAY_TEST_ONLY
    ESP_LOGI(TAG, "Display-only test screen");
    if (!bsp_display_lock(1000)) {
        ESP_LOGE(TAG, "Display-only UI skipped: LVGL lock timed out");
        return;
    }
    create_display_test_screen();
    bsp_display_unlock();
#else
    ESP_LOGI(TAG, "Starting optional ESP-Brookesia phone UI");
    start_brookesia_ui(display);
#endif
}
#endif

static void start_serial_test_console(void)
{
#if CONFIG_EXAMPLE_ENABLE_SERIAL_TEST_CONSOLE
    BaseType_t serial_test_ret = xTaskCreate(serial_test_task,
                                             "serial_test",
                                             4096,
                                             NULL,
                                             2,
                                             NULL);
    if (serial_test_ret != pdPASS) {
        ESP_LOGW(TAG, "Failed to create serial test task");
    }
#endif
}

static void start_connectivity_and_cloud(bool nvs_ready,
                                         bool cloud_transport_available)
{
#if CONFIG_EXAMPLE_WIFI_AUTO_CONNECT
    if (cloud_transport_available) {
        esp_err_t wifi_ret = start_headless_wifi();
        if (wifi_ret != ESP_OK) {
            ESP_LOGW(TAG, "Headless Wi-Fi did not start: %s", esp_err_to_name(wifi_ret));
            if (!s_headless_wifi_retry_task_started.exchange(true) &&
                xTaskCreate(wifi_initialization_retry_task, "wifi_init_retry", 4096,
                            NULL, 2, NULL) != pdPASS) {
                s_headless_wifi_retry_task_started.store(false);
                ESP_LOGE(TAG, "Failed to create Wi-Fi initialization retry task");
            }
        }
    } else if (!nvs_ready) {
        ESP_LOGE(TAG, "Wi-Fi disabled for this boot because NVS is unavailable; local services remain active");
    } else {
        ESP_LOGE(TAG,
                 "C5 transport disabled for this boot because board resource validation failed; local services remain active");
    }
#else
    (void)nvs_ready;
#endif
    log_runtime_pressure("wifi_start_requested");

    if (!cloud_transport_available) {
        ESP_LOGW(TAG,
                 "Cloud workers not started because the network transport is unavailable; local services remain active");
        start_serial_test_console();
        return;
    }

    esp_err_t cloud_llm_ret = cloud_llm_init();
    if (cloud_llm_ret != ESP_OK) {
        ESP_LOGW(TAG, "Cloud LLM init failed: %s", esp_err_to_name(cloud_llm_ret));
    }

    esp_err_t cloud_audio_ret = cloud_audio_init();
    if (cloud_audio_ret != ESP_OK) {
        ESP_LOGW(TAG, "Cloud audio init failed: %s", esp_err_to_name(cloud_audio_ret));
    }

    esp_err_t cloud_vision_ret = cloud_vision_init();
    if (cloud_vision_ret != ESP_OK) {
        ESP_LOGW(TAG, "Cloud vision init failed: %s", esp_err_to_name(cloud_vision_ret));
    }

    esp_err_t navigation_bridge_ret = navigation_bridge_init();
    if (navigation_bridge_ret != ESP_OK) {
        ESP_LOGW(TAG, "Navigation bridge init failed: %s", esp_err_to_name(navigation_bridge_ret));
    }

#if CONFIG_EXAMPLE_WIFI_AUTO_CONNECT
    if (s_headless_wifi_got_ip.load()) {
        esp_err_t repost_ret = post_headless_got_ip_event("cloud modules initialized");
        if (repost_ret != ESP_OK) {
            ESP_LOGW(TAG, "Failed to repost Wi-Fi IP event for cloud modules: %s",
                     esp_err_to_name(repost_ret));
        }
    }
#endif
    log_runtime_pressure("cloud_modules_ready");

    start_serial_test_console();
}

extern "C" void app_main(void)
{
    log_runtime_pressure("boot_start");
    esp_err_t metrics_ret = runtime_metrics_start();
    if (metrics_ret != ESP_OK) {
        ESP_LOGW(TAG, "runtime metrics did not start: %s", esp_err_to_name(metrics_ret));
    } else {
        runtime_metrics_register_task("app_main", xTaskGetCurrentTaskHandle());
    }

    board_resources_report_t resource_report = {};
    esp_err_t resource_ret = board_resources_validate_and_log(&resource_report);
    if (resource_ret != ESP_OK) {
        if (!resource_report.local_safe) {
            ESP_LOGE(TAG,
                     "local board resource validation failed: %s; unaffected local safety services will continue "
                     "and C5 remains blocked",
                     esp_err_to_name(resource_ret));
        } else {
            ESP_LOGE(TAG,
                     "board resource validation rejected only the C5 transport: %s; local safety services will "
                     "continue",
                     esp_err_to_name(resource_ret));
        }
    }

    esp_err_t err = nvs_flash_init();
    const bool nvs_ready = err == ESP_OK;
    if (!nvs_ready) {
        ESP_LOGE(TAG,
                 "NVS init failed without erase: %s; credentials are preserved and local services will continue",
                 esp_err_to_name(err));
    } else {
        log_runtime_pressure("nvs_ready");
    }

#if CONFIG_EXAMPLE_ENABLE_ASSISTIVE_CAMERA_SERVICE
    if (CAMERA_ENABLE_YOLO_INFERENCE && CAMERA_STREAM_PIXFMT == V4L2_PIX_FMT_RGB565) {
        runtime_gate_prepare_yolo_warmup();
        ESP_LOGI(TAG, "YOLO warmup gate armed before cloud/audio tasks");
    }
#endif

    esp_err_t speech_ret = speech_player_init();
    if (speech_ret == ESP_OK) {
        esp_err_t semantics_ret = speech_semantics_init();
        if (semantics_ret != ESP_OK) {
            ESP_LOGE(TAG, "Speech semantics did not start: %s", esp_err_to_name(semantics_ret));
        }
    } else {
        ESP_LOGW(TAG, "Speech player init failed: %s", esp_err_to_name(speech_ret));
    }

    esp_err_t voice_assistant_ret = voice_assistant_init();
    if (voice_assistant_ret != ESP_OK) {
        ESP_LOGW(TAG, "Voice assistant init failed: %s", esp_err_to_name(voice_assistant_ret));
    }

#if CONFIG_EXAMPLE_ENABLE_TINYF_LASER
    log_runtime_pressure("tinyf_start_before");
    esp_err_t tinyf_ret = tinyf_laser_start();
    if (tinyf_ret != ESP_OK) {
        ESP_LOGE(TAG, "TinyF laser reader did not start: %s", esp_err_to_name(tinyf_ret));
    }
    log_runtime_pressure("tinyf_start_after");
#endif

#if CONFIG_SPEECH_PLAYER_ENABLE_BOOT_TEST
    if (speech_ret == ESP_OK) {
        speech_ret = speech_player_play_sample_async(SPEECH_SAMPLE_HELLO_WORLD);
    }
    if (speech_ret != ESP_OK) {
        ESP_LOGW(TAG, "Speech boot test failed: %s", esp_err_to_name(speech_ret));
    }
#endif

#if CONFIG_EXAMPLE_CAMERA_STREAM_TEST
    esp_log_level_set("csi_video", ESP_LOG_WARN);
    esp_log_level_set("imx219", ESP_LOG_WARN);
    esp_log_level_set("esp_video_init", ESP_LOG_WARN);

#if CONFIG_EXAMPLE_HEADLESS_MODE
    ESP_LOGI(TAG, "Headless camera stream mode: skipping LCD preview display");
#else
    ESP_LOGI(TAG, "Camera preview mode: initializing display before CSI");
    esp_err_t preview_display_ret = init_camera_preview_display();
    if (preview_display_ret != ESP_OK) {
        ESP_LOGE(TAG, "Camera preview display did not start: %s; continuing CSI bring-up",
                 esp_err_to_name(preview_display_ret));
    }
#endif
#endif

    // The local safety pipeline is ready before any network worker or optional UI.
    // Direct-preview diagnostics are the sole display-before-camera exception above.
    const bool cloud_transport_available =
        nvs_ready && board_resources_transport_is_safe();
    start_local_vision_pipeline(cloud_transport_available);
    start_connectivity_and_cloud(nvs_ready, cloud_transport_available);

#if !CONFIG_EXAMPLE_CAMERA_STREAM_TEST
#if CONFIG_EXAMPLE_HEADLESS_MODE
    ESP_LOGI(TAG, "Headless mode: optional display and Brookesia UI are disabled");
#else
    start_optional_ui();
#endif
#endif

    // Keep this monitor simple while CSI bring-up is running; heap traversal crashed
    // on the current build after camera buffers were mapped.
    size_t internal_free = 0;
    size_t internal_total = 0;
    size_t external_free = 0;
    size_t external_total = 0;

    while (1) {
        // Only get basic memory info without traversing heap structures
        internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        internal_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL);
        external_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        external_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);

        ESP_LOGI("MEM", "SRAM free/total: %u/%u KB, PSRAM free/total: %u/%u KB",
                 static_cast<unsigned>(internal_free / 1024),
                 static_cast<unsigned>(internal_total / 1024),
                 static_cast<unsigned>(external_free / 1024),
                 static_cast<unsigned>(external_total / 1024));

        // Check for critically low memory
        if (internal_free < 10 * 1024) {
            ESP_LOGW("MEM", "WARNING: Internal memory critically low!");
        }

        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}
