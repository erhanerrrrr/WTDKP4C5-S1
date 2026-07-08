/*
 * SPDX-FileCopyrightText: 2023-2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <inttypes.h>
#include <stdio.h>
#include <algorithm>
#include <list>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_cam_sensor_xclk.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "bsp/esp-bsp.h"
#include "esp_brookesia.hpp"
#include "apps.h"
#include "speech_player.h"
#include "speech_semantics.h"
#include "voice_assistant.h"
#include "cloud_llm.h"
#include "cloud_audio.h"
#include "cloud_vision.h"
#include "navigation_bridge.h"

#if CONFIG_EXAMPLE_CAMERA_STREAM_TEST
#include "camera/app_pedestrian_detect.h"
#include "dl_detect_base.hpp"
#include "esp_video_device.h"
#include "esp_video_isp_ioctl.h"
#include "esp_video_init.h"
#include "driver/ppa.h"
#include "linux/videodev2.h"
#endif

static const char *TAG = "app_main";

#if CONFIG_EXAMPLE_HEADLESS_MODE && CONFIG_EXAMPLE_WIFI_AUTO_CONNECT
static esp_netif_t *s_headless_sta_netif = NULL;
static bool s_headless_sta_netif_started = false;

static void headless_wifi_event_handler(void *arg, esp_event_base_t event_base,
                                        int32_t event_id, void *event_data)
{
    (void)arg;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        if (s_headless_sta_netif != NULL && !s_headless_sta_netif_started) {
            esp_netif_action_start(s_headless_sta_netif, event_base, event_id, event_data);
            s_headless_sta_netif_started = true;
        }
        ESP_LOGI(TAG, "Headless Wi-Fi STA started; connecting to configured network");
        esp_err_t ret = esp_wifi_connect();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Headless Wi-Fi connect failed to start: %s", esp_err_to_name(ret));
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        if (s_headless_sta_netif != NULL) {
            esp_netif_action_connected(s_headless_sta_netif, event_base, event_id, event_data);
        }
        ESP_LOGI(TAG, "Headless Wi-Fi STA connected, waiting for IP");
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_headless_sta_netif != NULL) {
            esp_netif_action_disconnected(s_headless_sta_netif, event_base, event_id, event_data);
        }
        const wifi_event_sta_disconnected_t *event =
            static_cast<const wifi_event_sta_disconnected_t *>(event_data);
        ESP_LOGW(TAG, "Headless Wi-Fi disconnected, reason=%d", event ? event->reason : -1);
#if CONFIG_EXAMPLE_WIFI_AUTO_RECONNECT
        esp_err_t ret = esp_wifi_connect();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Headless Wi-Fi reconnect failed to start: %s", esp_err_to_name(ret));
        }
#endif
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = static_cast<const ip_event_got_ip_t *>(event_data);
        ESP_LOGI(TAG, "Headless Wi-Fi got IP: " IPSTR, IP2STR(&event->ip_info.ip));
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_STOP) {
        if (s_headless_sta_netif != NULL && s_headless_sta_netif_started) {
            esp_netif_action_stop(s_headless_sta_netif, event_base, event_id, event_data);
            s_headless_sta_netif_started = false;
        }
    }
}

static esp_err_t start_headless_wifi(void)
{
    if (CONFIG_EXAMPLE_WIFI_AUTO_CONNECT_SSID[0] == '\0') {
        ESP_LOGW(TAG, "Headless Wi-Fi autoconnect is enabled but SSID is empty");
        return ESP_ERR_INVALID_STATE;
    }

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");
    esp_err_t event_loop_ret = esp_event_loop_create_default();
    if (event_loop_ret != ESP_OK && event_loop_ret != ESP_ERR_INVALID_STATE) {
        return event_loop_ret;
    }

    cloud_llm_notify_network_stack_ready();
    cloud_vision_notify_network_stack_ready();
    navigation_bridge_notify_network_stack_ready();

    esp_netif_inherent_config_t esp_netif_config = ESP_NETIF_INHERENT_DEFAULT_WIFI_STA();
    esp_netif_config.if_desc = "headless_sta";
    esp_netif_config.route_prio = 128;
    esp_netif_config_t netif_config = {
        .base = &esp_netif_config,
        .driver = NULL,
        .stack = ESP_NETIF_NETSTACK_DEFAULT_WIFI_STA,
    };
    s_headless_sta_netif = esp_netif_new(&netif_config);
    ESP_RETURN_ON_FALSE(s_headless_sta_netif != NULL, ESP_FAIL, TAG, "create Wi-Fi STA netif failed");
    ESP_RETURN_ON_ERROR(esp_netif_attach_wifi_station(s_headless_sta_netif),
                        TAG, "attach Wi-Fi STA netif failed");

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "esp_wifi_init failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                            headless_wifi_event_handler, NULL, NULL),
                        TAG, "register Wi-Fi event handler failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                            headless_wifi_event_handler, NULL, NULL),
                        TAG, "register IP event handler failed");

    wifi_config_t wifi_config = {};
    strlcpy(reinterpret_cast<char *>(wifi_config.sta.ssid),
            CONFIG_EXAMPLE_WIFI_AUTO_CONNECT_SSID,
            sizeof(wifi_config.sta.ssid));
    strlcpy(reinterpret_cast<char *>(wifi_config.sta.password),
            CONFIG_EXAMPLE_WIFI_AUTO_CONNECT_PASSWORD,
            sizeof(wifi_config.sta.password));

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set Wi-Fi mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi_config), TAG, "set Wi-Fi config failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start Wi-Fi failed");
    ESP_LOGI(TAG, "Headless Wi-Fi autoconnect started");
    return ESP_OK;
}
#endif

#if CONFIG_EXAMPLE_CAMERA_I2C_DETECT
static constexpr i2c_port_num_t CAMERA_I2C_PORT = I2C_NUM_0;
static constexpr gpio_num_t CAMERA_I2C_SCL = GPIO_NUM_8;
static constexpr gpio_num_t CAMERA_I2C_SDA = GPIO_NUM_7;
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
    esp_err_t ret = i2c_new_master_bus(&bus_cfg, &bus);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Camera I2C bus init failed: %s", esp_err_to_name(ret));
        return;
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

    i2c_del_master_bus(bus);
}
#endif

#if CONFIG_EXAMPLE_CAMERA_STREAM_TEST
static constexpr int CAMERA_STREAM_BUFFER_COUNT = 4;
static constexpr uint32_t CAMERA_STREAM_WIDTH = 640;
static constexpr uint32_t CAMERA_STREAM_HEIGHT = 480;
static constexpr uint32_t CAMERA_STREAM_PIXFMT = V4L2_PIX_FMT_RGB565;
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
static constexpr uint32_t CAMERA_PREVIEW_LOG_INTERVAL = 10;
static constexpr uint32_t CAMERA_PREVIEW_COPY_TILE_W = 32;
static constexpr uint32_t CAMERA_PREVIEW_COPY_TILE_H = 16;
static constexpr size_t CAMERA_PREVIEW_FRAMEBUFFER_BYTES =
    static_cast<size_t>(CAMERA_PREVIEW_LCD_WIDTH) * CAMERA_PREVIEW_LCD_HEIGHT * sizeof(uint16_t);
static constexpr size_t CAMERA_PREVIEW_DRAW_BYTES =
    static_cast<size_t>(CAMERA_PREVIEW_DRAW_WIDTH) * CAMERA_PREVIEW_DRAW_HEIGHT * sizeof(uint16_t);
static bool s_camera_xclk_enabled = false;
static esp_cam_sensor_xclk_handle_t s_camera_xclk_handle = NULL;
static volatile bool s_camera_stream_started = false;
static volatile bool s_camera_first_frame_received = false;
static bsp_lcd_handles_t s_camera_preview_lcd = {};
static esp_lcd_panel_handle_t s_camera_preview_panel = NULL;
static uint16_t *s_camera_preview_framebuffer = NULL;
static bool s_camera_preview_ready = false;
static bool s_camera_preview_map_ready = false;
static bool s_camera_preview_framebuffer_dma_capable = false;
static bool s_camera_preview_ppa_warned = false;
static ppa_client_handle_t s_camera_preview_ppa = NULL;
static uint16_t s_camera_preview_src_x[CAMERA_PREVIEW_DRAW_HEIGHT] = {};
static size_t s_camera_preview_src_row_offset[CAMERA_PREVIEW_DRAW_WIDTH] = {};

static void submit_headless_pedestrian_detection(uint16_t *frame,
                                                 uint32_t width,
                                                 uint32_t height,
                                                 uint32_t frame_count)
{
    if (frame == NULL) {
        return;
    }

    // Run inference on a reduced cadence so the camera stream and speech task keep breathing.
    if ((frame_count % 5) != 0) {
        return;
    }

    std::list<dl::detect::result_t> results =
        app_pedestrian_detect(frame, static_cast<int>(width), static_cast<int>(height));
    if (results.empty()) {
        return;
    }

    int left = 0;
    int center = 0;
    int right = 0;
    int nearest_area = 0;
    uint16_t valid_count = 0;

    for (const auto &res : results) {
        const auto &box = res.box;
        if (box.size() < 4 || std::all_of(box.begin(), box.end(), [](int v) { return v == 0; })) {
            continue;
        }

        const int x1 = box[0];
        const int y1 = box[1];
        const int x2 = box[2];
        const int y2 = box[3];
        const int cx = (x1 + x2) / 2;
        const int area = (x2 - x1) * (y2 - y1);
        if (area > nearest_area) {
            nearest_area = area;
        }

        if (cx < static_cast<int>(width / 3)) {
            left++;
        } else if (cx > static_cast<int>((width * 2) / 3)) {
            right++;
        } else {
            center++;
        }
        valid_count++;
    }

    if (valid_count == 0) {
        return;
    }

    speech_vision_observation_t vision = {
        .object = SPEECH_OBJECT_PEDESTRIAN,
        .count = valid_count,
        .left_count = static_cast<uint16_t>(left),
        .center_count = static_cast<uint16_t>(center),
        .right_count = static_cast<uint16_t>(right),
        .nearest_area = static_cast<uint32_t>(nearest_area),
        .frame_width = static_cast<uint16_t>(width),
        .frame_height = static_cast<uint16_t>(height),
    };
    speech_semantics_submit_vision(&vision);
    ESP_LOGI(TAG, "Headless vision: pedestrians=%u left=%d center=%d right=%d",
             valid_count, left, center, right);
}

static void fourcc_to_string(uint32_t fourcc, char out[5])
{
    out[0] = static_cast<char>(fourcc & 0xff);
    out[1] = static_cast<char>((fourcc >> 8) & 0xff);
    out[2] = static_cast<char>((fourcc >> 16) & 0xff);
    out[3] = static_cast<char>((fourcc >> 24) & 0xff);
    out[4] = '\0';
}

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

static void camera_stream_watchdog_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(5000));
    if (s_camera_stream_started && !s_camera_first_frame_received) {
        ESP_LOGW(TAG, "Camera stream is still waiting for the first frame after 5 seconds");
        ESP_LOGW(TAG, "I2C and XCLK are OK; if this stays here, tune IMX219 MIPI timing/registers next");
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

static esp_err_t init_camera_preview_display(void)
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

    size_t framebuffer_alignment = CONFIG_CACHE_L2_CACHE_LINE_SIZE;
    if (framebuffer_alignment < CONFIG_CACHE_L1_CACHE_LINE_SIZE) {
        framebuffer_alignment = CONFIG_CACHE_L1_CACHE_LINE_SIZE;
    }

    s_camera_preview_framebuffer = static_cast<uint16_t *>(
        heap_caps_aligned_alloc(framebuffer_alignment, CAMERA_PREVIEW_FRAMEBUFFER_BYTES,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
    if (s_camera_preview_framebuffer != NULL) {
        s_camera_preview_framebuffer_dma_capable = true;
    }
    if (s_camera_preview_framebuffer == NULL) {
        s_camera_preview_framebuffer = static_cast<uint16_t *>(
            heap_caps_aligned_alloc(framebuffer_alignment, CAMERA_PREVIEW_FRAMEBUFFER_BYTES,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (s_camera_preview_framebuffer == NULL) {
        s_camera_preview_framebuffer = static_cast<uint16_t *>(
            heap_caps_malloc(CAMERA_PREVIEW_FRAMEBUFFER_BYTES, MALLOC_CAP_8BIT));
    }
    if (s_camera_preview_framebuffer == NULL) {
        ESP_LOGE(TAG, "Camera preview framebuffer allocation failed: %u bytes",
                 static_cast<unsigned>(CAMERA_PREVIEW_FRAMEBUFFER_BYTES));
        return ESP_ERR_NO_MEM;
    }

    memset(s_camera_preview_framebuffer, 0, CAMERA_PREVIEW_FRAMEBUFFER_BYTES);
    ret = esp_lcd_panel_draw_bitmap(s_camera_preview_panel,
                                    0, 0,
                                    CAMERA_PREVIEW_LCD_WIDTH,
                                    CAMERA_PREVIEW_LCD_HEIGHT,
                                    s_camera_preview_framebuffer);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "LCD clear for camera preview failed: %s", esp_err_to_name(ret));
        return ret;
    }

    init_camera_preview_ppa();

    s_camera_preview_ready = true;
    ESP_LOGI(TAG, "Camera preview display ready: LCD=%" PRIu32 "x%" PRIu32
                  ", source=%" PRIu32 "x%" PRIu32 ", draw=%" PRIu32 "x%" PRIu32
                  " offset=(%" PRIu32 ",%" PRIu32 ") rotate=90cw",
             CAMERA_PREVIEW_LCD_WIDTH, CAMERA_PREVIEW_LCD_HEIGHT,
             CAMERA_STREAM_WIDTH, CAMERA_STREAM_HEIGHT,
             CAMERA_PREVIEW_DRAW_WIDTH, CAMERA_PREVIEW_DRAW_HEIGHT,
             CAMERA_PREVIEW_X_OFFSET, CAMERA_PREVIEW_Y_OFFSET);
    return ESP_OK;
}

static bool copy_camera_frame_to_preview_buffer_ppa(const uint8_t *frame, uint32_t *copy_ms)
{
    if (s_camera_preview_ppa == NULL) {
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
    srm_config.out.buffer = s_camera_preview_framebuffer;
    srm_config.out.buffer_size = CAMERA_PREVIEW_DRAW_BYTES;
    srm_config.out.pic_w = CAMERA_PREVIEW_DRAW_WIDTH;
    srm_config.out.pic_h = CAMERA_PREVIEW_DRAW_HEIGHT;
    srm_config.out.block_offset_x = 0;
    srm_config.out.block_offset_y = 0;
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
            ESP_LOGW(TAG, "Camera preview PPA transform failed, falling back to CPU copy: %s",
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

static bool copy_camera_frame_to_preview_buffer(const uint8_t *frame, size_t bytesused,
                                                uint32_t frame_count, uint32_t *copy_ms)
{
    if (!s_camera_preview_ready || s_camera_preview_panel == NULL ||
        s_camera_preview_framebuffer == NULL) {
        return false;
    }

    const size_t expected_bytes = camera_stream_expected_bytes();
    if (bytesused < expected_bytes) {
        ESP_LOGW(TAG, "Camera frame too small for preview: %u/%u bytes",
                 static_cast<unsigned>(bytesused), static_cast<unsigned>(expected_bytes));
        return false;
    }

    prepare_camera_preview_mapping();

    if (CAMERA_STREAM_PIXFMT == V4L2_PIX_FMT_RGB565 &&
        copy_camera_frame_to_preview_buffer_ppa(frame, copy_ms)) {
        return true;
    }

    const int64_t copy_start_us = esp_timer_get_time();
    uint16_t *dst = s_camera_preview_framebuffer;

    if (CAMERA_STREAM_PIXFMT == V4L2_PIX_FMT_RGB565) {
        const uint16_t *src = reinterpret_cast<const uint16_t *>(frame);

        for (uint32_t tile_y = 0; tile_y < CAMERA_PREVIEW_DRAW_HEIGHT; tile_y += CAMERA_PREVIEW_COPY_TILE_H) {
            const uint32_t y_end = (tile_y + CAMERA_PREVIEW_COPY_TILE_H < CAMERA_PREVIEW_DRAW_HEIGHT) ?
                tile_y + CAMERA_PREVIEW_COPY_TILE_H : CAMERA_PREVIEW_DRAW_HEIGHT;

            for (uint32_t tile_x = 0; tile_x < CAMERA_PREVIEW_DRAW_WIDTH; tile_x += CAMERA_PREVIEW_COPY_TILE_W) {
                const uint32_t x_end = (tile_x + CAMERA_PREVIEW_COPY_TILE_W < CAMERA_PREVIEW_DRAW_WIDTH) ?
                    tile_x + CAMERA_PREVIEW_COPY_TILE_W : CAMERA_PREVIEW_DRAW_WIDTH;

                for (uint32_t dst_y = tile_y; dst_y < y_end; dst_y++) {
                    uint16_t *dst_pixel = dst + dst_y * CAMERA_PREVIEW_DRAW_WIDTH + tile_x;
                    const uint32_t src_x = s_camera_preview_src_x[dst_y];

                    for (uint32_t dst_x = tile_x; dst_x < x_end; dst_x++) {
                        *dst_pixel++ = src[s_camera_preview_src_row_offset[dst_x] + src_x];
                    }
                }
            }
        }
    } else {
        for (uint32_t dst_y = 0; dst_y < CAMERA_PREVIEW_DRAW_HEIGHT; dst_y++) {
            uint16_t *dst_row = dst + dst_y * CAMERA_PREVIEW_DRAW_WIDTH;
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
    return true;
}

static void flush_camera_preview_to_lcd(uint32_t frame_count, uint32_t copy_ms)
{
    if (!s_camera_preview_ready || s_camera_preview_panel == NULL ||
        s_camera_preview_framebuffer == NULL) {
        return;
    }

    int64_t flush_start_us = esp_timer_get_time();
    esp_err_t ret = esp_lcd_panel_draw_bitmap(s_camera_preview_panel,
                                              CAMERA_PREVIEW_X_OFFSET, CAMERA_PREVIEW_Y_OFFSET,
                                              CAMERA_PREVIEW_X_OFFSET + CAMERA_PREVIEW_DRAW_WIDTH,
                                              CAMERA_PREVIEW_Y_OFFSET + CAMERA_PREVIEW_DRAW_HEIGHT,
                                              s_camera_preview_framebuffer);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Draw camera preview frame failed: %s", esp_err_to_name(ret));
        return;
    }

    if (frame_count <= 3 || frame_count % CAMERA_PREVIEW_LOG_INTERVAL == 0) {
        uint32_t flush_ms = static_cast<uint32_t>((esp_timer_get_time() - flush_start_us) / 1000);
        ESP_LOGI(TAG, "Camera preview frame drawn: #%" PRIu32
                      " copy_ms=%" PRIu32 " flush_ms=%" PRIu32,
                 frame_count, copy_ms, flush_ms);
    }
}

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
    ESP_LOGI(TAG, "Camera active format: %" PRIu32 "x%" PRIu32 " fourcc=%s sizeimage=%" PRIu32,
             format.fmt.pix.width, format.fmt.pix.height, fourcc, format.fmt.pix.sizeimage);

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

    if (CAMERA_STREAM_PIXFMT == V4L2_PIX_FMT_RGB565) {
        configure_camera_preview_isp("before stream start");
    }

    if (ioctl(fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "VIDIOC_STREAMON failed, errno=%d", errno);
        ret = ESP_FAIL;
        goto cleanup;
    }
    stream_on = true;
    s_camera_stream_started = true;
    if (CAMERA_STREAM_PIXFMT == V4L2_PIX_FMT_RGB565) {
        configure_camera_preview_isp("after stream start");
    }

    ESP_LOGI(TAG, "Camera stream started; waiting for frames");

    frame_count = 0;
    total_bytes = 0;
    start_us = esp_timer_get_time();
    last_wait_log_us = start_us;
    while (true) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = type;
        buf.memory = V4L2_MEMORY_MMAP;
        if (ioctl(fd, VIDIOC_DQBUF, &buf) != 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                wait_loop_count++;
                int64_t now_us = esp_timer_get_time();
                if (now_us - last_wait_log_us > 2000000) {
                    ESP_LOGI(TAG, "Waiting for camera frame: drawn=%" PRIu32
                                  " wait_loops=%" PRIu32,
                             frame_count, wait_loop_count);
                    wait_loop_count = 0;
                    last_wait_log_us = now_us;
                }
                vTaskDelay(pdMS_TO_TICKS(20));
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

        if (!s_camera_first_frame_received) {
            s_camera_first_frame_received = true;
            ESP_LOGI(TAG, "First camera frame: index=%" PRIu32 " bytes=%" PRIu32 " sequence=%" PRIu32,
                     buf.index, buf.bytesused, buf.sequence);
        }

        frame_count++;
        total_bytes += buf.bytesused;
        if (frame_count <= 3 || frame_count % CAMERA_PREVIEW_LOG_INTERVAL == 0) {
            ESP_LOGI(TAG, "Camera frame dequeued: #%" PRIu32 " index=%" PRIu32
                          " bytes=%" PRIu32 " sequence=%" PRIu32,
                     frame_count, buf.index, buf.bytesused, buf.sequence);
        }
        uint32_t copy_ms = 0;
        if (CAMERA_STREAM_PIXFMT == V4L2_PIX_FMT_RGB565 &&
            buf.bytesused >= camera_stream_expected_bytes()) {
            uint16_t *rgb565_frame = reinterpret_cast<uint16_t *>(buffers[buf.index]);
            esp_err_t vision_frame_ret = cloud_vision_update_frame_rgb565(rgb565_frame,
                                                                          CAMERA_STREAM_WIDTH,
                                                                          CAMERA_STREAM_HEIGHT,
                                                                          buf.bytesused);
            if (vision_frame_ret != ESP_OK && vision_frame_ret != ESP_ERR_NOT_SUPPORTED &&
                vision_frame_ret != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "Headless cloud vision frame update failed: %s",
                         esp_err_to_name(vision_frame_ret));
            }
            submit_headless_pedestrian_detection(rgb565_frame,
                                                 CAMERA_STREAM_WIDTH,
                                                 CAMERA_STREAM_HEIGHT,
                                                 frame_count);
        }

        bool preview_copied = copy_camera_frame_to_preview_buffer(buffers[buf.index],
                                                                  buf.bytesused,
                                                                  frame_count,
                                                                  &copy_ms);

        if (ioctl(fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QBUF returned frame failed, errno=%d", errno);
            ret = ESP_FAIL;
            goto cleanup;
        }

        if (preview_copied) {
            flush_camera_preview_to_lcd(frame_count, copy_ms);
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
    s_camera_stream_started = false;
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
    esp_err_t ret = capture_camera_stream_preview();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Camera preview stream failed: %s", esp_err_to_name(ret));
    }
    vTaskDelete(NULL);
}

static esp_err_t start_camera_stream_test(void)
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

    esp_video_init_config_t cam_config;
    memset(&cam_config, 0, sizeof(cam_config));
    cam_config.csi = &csi_config;

    ESP_LOGI(TAG, "Camera stream test init: I2C%d SCL=GPIO%d SDA=GPIO%d reset=%d pwdn=%d",
             CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_PORT,
             CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_SCL_PIN,
             CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_SDA_PIN,
             CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_RESET_PIN,
             CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_PWDN_PIN);

    esp_err_t ret = enable_camera_xclk();
    if (ret != ESP_OK) {
        return ret;
    }

    ret = esp_video_init(&cam_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_video_init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    BaseType_t task_ret = xTaskCreate(camera_capture_task, "cam_capture", 8192, NULL, 4, NULL);
    if (task_ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create camera capture task");
        return ESP_ERR_NO_MEM;
    }

    xTaskCreate(camera_stream_watchdog_task, "cam_watchdog", 3072, NULL, 3, NULL);
    return ESP_OK;
}
#endif

#if !CONFIG_EXAMPLE_CAMERA_STREAM_TEST && CONFIG_EXAMPLE_DISPLAY_TEST_ONLY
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

extern "C" void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    esp_err_t speech_ret = speech_player_init();
    if (speech_ret == ESP_OK) {
        speech_semantics_init();
    }
    esp_err_t voice_assistant_ret = voice_assistant_init();
    if (voice_assistant_ret != ESP_OK) {
        ESP_LOGW(TAG, "Voice assistant init failed: %s", esp_err_to_name(voice_assistant_ret));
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

#if CONFIG_EXAMPLE_HEADLESS_MODE && CONFIG_EXAMPLE_WIFI_AUTO_CONNECT
    esp_err_t headless_wifi_ret = start_headless_wifi();
    if (headless_wifi_ret != ESP_OK) {
        ESP_LOGW(TAG, "Headless Wi-Fi autoconnect did not start: %s", esp_err_to_name(headless_wifi_ret));
    }
#endif

#if CONFIG_SPEECH_PLAYER_ENABLE_BOOT_TEST
    if (speech_ret == ESP_OK) {
        speech_ret = speech_player_play_hello_world();
    }
    if (speech_ret != ESP_OK) {
        ESP_LOGW(TAG, "Speech boot test failed: %s", esp_err_to_name(speech_ret));
    }
#endif

#if CONFIG_EXAMPLE_HEADLESS_MODE
    ESP_LOGI(TAG, "Headless mode: skipping LCD, touch, LVGL, and Brookesia UI init");
#elif CONFIG_EXAMPLE_CAMERA_STREAM_TEST
    ESP_LOGI(TAG, "Camera preview mode: initializing display before CSI");
    esp_err_t preview_display_ret = init_camera_preview_display();
    if (preview_display_ret != ESP_OK) {
        ESP_LOGE(TAG, "Camera preview display did not start: %s; continuing CSI bring-up",
                 esp_err_to_name(preview_display_ret));
    }
#else
    lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    // FreeType的gray_convert_glyph函数在栈上分配约16KB缓冲区,需要增加任务栈大小
    lvgl_cfg.task_stack = 32 * 1024;  // 增加到32KB以支持FreeType渲染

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
    bsp_display_start_with_config(&cfg);
    bsp_display_backlight_on();

#if CONFIG_EXAMPLE_DISPLAY_TEST_ONLY
    ESP_LOGI(TAG, "Display-only test screen");
    bsp_display_lock(0);
    create_display_test_screen();
    bsp_display_unlock();
#else
    ESP_LOGI(TAG, "Display ESP-Brookesia phone demo");
    /**
     * To avoid errors caused by multiple tasks simultaneously accessing LVGL,
     * should acquire a lock before operating on LVGL.
     */
    bsp_display_lock(0);

    ESP_Brookesia_Phone *phone = new ESP_Brookesia_Phone();
    assert(phone != nullptr && "Failed to create phone");

    ESP_Brookesia_PhoneStylesheet_t *phone_stylesheet =
        new ESP_Brookesia_PhoneStylesheet_t ESP_BROOKESIA_PHONE_800_1280_DARK_STYLESHEET();
    ESP_BROOKESIA_CHECK_NULL_EXIT(phone_stylesheet, "Create phone stylesheet failed");
    ESP_BROOKESIA_CHECK_FALSE_EXIT(phone->addStylesheet(*phone_stylesheet), "Add phone stylesheet failed");
    ESP_BROOKESIA_CHECK_FALSE_EXIT(phone->activateStylesheet(*phone_stylesheet), "Activate phone stylesheet failed");

    assert(phone->begin() && "Failed to begin phone");

    Game2048 *game_2048 = new Game2048();
    assert(game_2048 != nullptr && "Failed to create game_2048");
    assert((phone->installApp(game_2048) >= 0) && "Failed to begin game_2048");

#if CONFIG_EXAMPLE_ENABLE_CAMERA_APP
    Camera *camera = new Camera(1280, 960);
    assert(camera != nullptr && "Failed to create camera");
    const int camera_app_id = phone->installApp(camera);
    assert((camera_app_id >= 0) && "Failed to begin camera");
#endif

    Calculator *calculator = new Calculator();
    assert(calculator != nullptr && "Failed to create calculator");
    assert((phone->installApp(calculator) >= 0) && "Failed to begin calculator");

#if CONFIG_EXAMPLE_ENABLE_SETTINGS_APP
    AppSettings *app_settings = new AppSettings();
    assert(app_settings != nullptr && "Failed to create app_settings");
    assert((phone->installApp(app_settings) >= 0) && "Failed to begin app_settings");
#endif

#if CONFIG_EXAMPLE_BOOT_START_CAMERA_APP
    ESP_Brookesia_CoreAppEventData_t camera_start_event = {
        .id = camera_app_id,
        .type = ESP_BROOKESIA_CORE_APP_EVENT_TYPE_START,
    };
    if (!phone->sendAppEvent(&camera_start_event)) {
        ESP_LOGW(TAG, "failed to queue Camera app autostart event");
    }
#endif

    /* Release the lock */
    bsp_display_unlock();
#endif
#endif

#if CONFIG_EXAMPLE_CAMERA_I2C_DETECT
    detect_camera_i2c();
#endif

#if CONFIG_EXAMPLE_CAMERA_STREAM_TEST
    esp_err_t camera_ret = start_camera_stream_test();
    if (camera_ret != ESP_OK) {
        ESP_LOGE(TAG, "Camera stream test did not start: %s", esp_err_to_name(camera_ret));
    }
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

        vTaskDelay(pdMS_TO_TICKS(5000)); // Increased delay to reduce overhead
    }
}
