/*
 * SPDX-License-Identifier: MIT
 *
 * Minimal Sony IMX219 sensor driver for ESP32-P4 MIPI CSI bring-up.
 * The 1536x1232 RAW10 register sequence is adapted from the MIT-licensed
 * bytequest-gemini/ESP32-P4-IMX219-PoC project.
 */

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_sccb_intf.h"
#include "esp_cam_sensor_detect.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "imx219_sensor.h"

#define IMX219_SENSOR_NAME "IMX219"
#define IMX219_MODEL_ID_H_REG 0x0000
#define IMX219_MODEL_ID_L_REG 0x0001
#define IMX219_MODE_SELECT_REG 0x0100
#define IMX219_TEST_PATTERN_H_REG 0x0600
#define IMX219_TEST_PATTERN_L_REG 0x0601

#define IMX219_DEFAULT_MIPI_CLK_HZ 912000000U
#define IMX219_DEFAULT_WIDTH       1280
#define IMX219_DEFAULT_HEIGHT      960
#define IMX219_DEFAULT_FPS         30
#define IMX219_TEST_PATTERN_OFF    0x00
#define IMX219_TEST_PATTERN_MODE   0x02
#define IMX219_TEST_PATTERN_ENABLE 0
#define IMX219_USE_ESP_ISP         1
#define IMX219_DEFAULT_ANALOG_GAIN 0x80
#define IMX219_DEFAULT_EXPOSURE    0x0640

typedef struct {
    uint16_t reg;
    uint8_t val;
} imx219_reg_t;

static const char *TAG = "imx219";

static const imx219_reg_t imx219_raw10_640x480_regs[] = {
    {0x0103, 0x01},
    {0x0100, 0x00},

    {0x30EB, 0x05}, {0x30EB, 0x0C}, {0x300A, 0xFF}, {0x300B, 0xFF},
    {0x30EB, 0x05}, {0x30EB, 0x09},

    {0x455E, 0x00}, {0x471E, 0x4B}, {0x4767, 0x0F}, {0x4750, 0x14},
    {0x4540, 0x00}, {0x47B4, 0x14}, {0x4713, 0x30}, {0x478B, 0x10},
    {0x478F, 0x10}, {0x4793, 0x10}, {0x4797, 0x0E}, {0x479B, 0x0E},

    {0x0301, 0x05}, {0x0303, 0x01}, {0x0304, 0x03}, {0x0305, 0x03},
    {0x0306, 0x00}, {0x0307, 0x39}, {0x0309, 0x0A}, {0x030B, 0x01},
    {0x030C, 0x00}, {0x030D, 0x72},

    {0x0114, 0x01},
    {0x0128, 0x00},
    {0x012A, 0x18}, {0x012B, 0x00},

    {0x0160, 0x06}, {0x0161, 0xAB},
    {0x0162, 0x0D}, {0x0163, 0xE8},

    {0x0164, 0x03}, {0x0165, 0xE8},
    {0x0166, 0x08}, {0x0167, 0xE7},
    {0x0168, 0x02}, {0x0169, 0xF0},
    {0x016A, 0x06}, {0x016B, 0xAF},

    {0x016C, 0x02}, {0x016D, 0x80},
    {0x016E, 0x01}, {0x016F, 0xE0},

    {0x0170, 0x01}, {0x0171, 0x01},
    {0x0174, 0x03}, {0x0175, 0x03},

    {0x018C, 0x0A}, {0x018D, 0x0A},
    {0x0624, 0x02}, {0x0625, 0x80},
    {0x0626, 0x01}, {0x0627, 0xE0},

    {0x0157, IMX219_DEFAULT_ANALOG_GAIN},
    {0x015A, (IMX219_DEFAULT_EXPOSURE >> 8) & 0xFF}, {0x015B, IMX219_DEFAULT_EXPOSURE & 0xFF},
};

static const imx219_reg_t imx219_raw10_1280x960_regs[] = {
    {0x0103, 0x01},
    {0x0100, 0x00},

    {0x30EB, 0x05}, {0x30EB, 0x0C}, {0x300A, 0xFF}, {0x300B, 0xFF},
    {0x30EB, 0x05}, {0x30EB, 0x09},

    {0x455E, 0x00}, {0x471E, 0x4B}, {0x4767, 0x0F}, {0x4750, 0x14},
    {0x4540, 0x00}, {0x47B4, 0x14}, {0x4713, 0x30}, {0x478B, 0x10},
    {0x478F, 0x10}, {0x4793, 0x10}, {0x4797, 0x0E}, {0x479B, 0x0E},

    {0x0301, 0x05}, {0x0303, 0x01}, {0x0304, 0x03}, {0x0305, 0x03},
    {0x0306, 0x00}, {0x0307, 0x39}, {0x0309, 0x0A}, {0x030B, 0x01},
    {0x030C, 0x00}, {0x030D, 0x72},

    {0x0114, 0x01},
    {0x0128, 0x00},
    {0x012A, 0x18}, {0x012B, 0x00},

    {0x0160, 0x06}, {0x0161, 0xAB},
    {0x0162, 0x0D}, {0x0163, 0xE8},

    {0x0164, 0x03}, {0x0165, 0xE8},
    {0x0166, 0x08}, {0x0167, 0xE7},
    {0x0168, 0x02}, {0x0169, 0xF0},
    {0x016A, 0x06}, {0x016B, 0xAF},

    {0x016C, 0x05}, {0x016D, 0x00},
    {0x016E, 0x03}, {0x016F, 0xC0},

    {0x0170, 0x01}, {0x0171, 0x01},
    {0x0174, 0x00}, {0x0175, 0x00},

    {0x018C, 0x0A}, {0x018D, 0x0A},
    {0x0624, 0x05}, {0x0625, 0x00},
    {0x0626, 0x03}, {0x0627, 0xC0},

    {0x0157, IMX219_DEFAULT_ANALOG_GAIN},
    {0x015A, (IMX219_DEFAULT_EXPOSURE >> 8) & 0xFF}, {0x015B, IMX219_DEFAULT_EXPOSURE & 0xFF},
};

static const esp_cam_sensor_isp_info_t imx219_isp_info = {
    .isp_v1_info = {
        .version = SENSOR_ISP_INFO_VERSION_DEFAULT,
        .pclk = 182400000,
        .hts = 0x0DE8,
        .vts = 0x06AB,
        .exp_def = IMX219_DEFAULT_EXPOSURE,
        .gain_def = IMX219_DEFAULT_ANALOG_GAIN,
        .bayer_type = ESP_CAM_SENSOR_BAYER_RGGB,
    },
};

static const esp_cam_sensor_format_t imx219_format_info[] = {
    {
        .name = "MIPI_2lane_24Minput_RAW10_640x480_60fps_baseline",
        .format = ESP_CAM_SENSOR_PIXFORMAT_RAW10,
        .port = ESP_CAM_SENSOR_MIPI_CSI,
        .xclk = 24000000,
        .width = 640,
        .height = 480,
        .regs = imx219_raw10_640x480_regs,
        .regs_size = ARRAY_SIZE(imx219_raw10_640x480_regs),
        .fps = 60,
        .isp_info = IMX219_USE_ESP_ISP ? &imx219_isp_info : NULL,
        .mipi_info = {
            .mipi_clk = IMX219_DEFAULT_MIPI_CLK_HZ,
            .hs_settle = 0,
            .lane_num = 2,
            .line_sync_en = false,
        },
        .reserved = NULL,
    },
    {
        .name = "MIPI_2lane_24Minput_RAW10_1280x960_30fps_trial",
        .format = ESP_CAM_SENSOR_PIXFORMAT_RAW10,
        .port = ESP_CAM_SENSOR_MIPI_CSI,
        .xclk = 24000000,
        .width = IMX219_DEFAULT_WIDTH,
        .height = IMX219_DEFAULT_HEIGHT,
        .regs = imx219_raw10_1280x960_regs,
        .regs_size = ARRAY_SIZE(imx219_raw10_1280x960_regs),
        .fps = IMX219_DEFAULT_FPS,
        .isp_info = IMX219_USE_ESP_ISP ? &imx219_isp_info : NULL,
        .mipi_info = {
            .mipi_clk = IMX219_DEFAULT_MIPI_CLK_HZ,
            .hs_settle = 0,
            .lane_num = 2,
            .line_sync_en = false,
        },
        .reserved = NULL,
    },
};

static esp_err_t imx219_write(esp_sccb_io_handle_t sccb_handle, uint16_t reg, uint8_t value)
{
    return esp_sccb_transmit_reg_a16v8(sccb_handle, reg, value);
}

static esp_err_t imx219_read(esp_sccb_io_handle_t sccb_handle, uint16_t reg, uint8_t *value)
{
    return esp_sccb_transmit_receive_reg_a16v8(sccb_handle, reg, value);
}

static esp_err_t imx219_write_array(esp_cam_sensor_device_t *dev, const imx219_reg_t *regs, size_t count)
{
    ESP_RETURN_ON_FALSE(dev && regs, ESP_ERR_INVALID_ARG, TAG, "invalid register array");

    for (size_t i = 0; i < count; i++) {
        esp_err_t ret = imx219_write(dev->sccb_handle, regs[i].reg, regs[i].val);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "failed to write reg 0x%04x=0x%02x: %s",
                     regs[i].reg, regs[i].val, esp_err_to_name(ret));
            return ESP_CAM_SENSOR_ERR_FAILED_SET_REG;
        }

        if (regs[i].reg == 0x0103) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    return ESP_OK;
}

static void imx219_log_register(esp_cam_sensor_device_t *dev, uint16_t reg)
{
    uint8_t value = 0;

    if (imx219_read(dev->sccb_handle, reg, &value) == ESP_OK) {
        ESP_LOGI(TAG, "reg[0x%04x]=0x%02x", reg, value);
    } else {
        ESP_LOGW(TAG, "failed to read reg[0x%04x]", reg);
    }
}

static void imx219_log_video_registers(esp_cam_sensor_device_t *dev, const char *phase)
{
    ESP_LOGI(TAG, "IMX219 register readback after %s:", phase);
    imx219_log_register(dev, 0x0100);
    imx219_log_register(dev, 0x0114);
    imx219_log_register(dev, 0x0128);
    imx219_log_register(dev, 0x012a);
    imx219_log_register(dev, 0x012b);
    imx219_log_register(dev, 0x0301);
    imx219_log_register(dev, 0x0303);
    imx219_log_register(dev, 0x0304);
    imx219_log_register(dev, 0x0305);
    imx219_log_register(dev, 0x0306);
    imx219_log_register(dev, 0x0307);
    imx219_log_register(dev, 0x0309);
    imx219_log_register(dev, 0x030b);
    imx219_log_register(dev, 0x030c);
    imx219_log_register(dev, 0x030d);
    imx219_log_register(dev, 0x0160);
    imx219_log_register(dev, 0x0161);
    imx219_log_register(dev, 0x0162);
    imx219_log_register(dev, 0x0163);
    imx219_log_register(dev, 0x0157);
    imx219_log_register(dev, 0x015A);
    imx219_log_register(dev, 0x015B);
    imx219_log_register(dev, 0x016c);
    imx219_log_register(dev, 0x016d);
    imx219_log_register(dev, 0x016e);
    imx219_log_register(dev, 0x016f);
    imx219_log_register(dev, 0x0170);
    imx219_log_register(dev, 0x0171);
    imx219_log_register(dev, 0x0174);
    imx219_log_register(dev, 0x0175);
    imx219_log_register(dev, 0x018c);
    imx219_log_register(dev, 0x018d);
    imx219_log_register(dev, 0x455e);
    imx219_log_register(dev, 0x471e);
    imx219_log_register(dev, 0x4767);
    imx219_log_register(dev, 0x4750);
    imx219_log_register(dev, 0x4540);
    imx219_log_register(dev, 0x47b4);
    imx219_log_register(dev, 0x4713);
    imx219_log_register(dev, 0x478b);
    imx219_log_register(dev, 0x478f);
    imx219_log_register(dev, 0x4793);
    imx219_log_register(dev, 0x4797);
    imx219_log_register(dev, 0x479b);
    imx219_log_register(dev, IMX219_TEST_PATTERN_H_REG);
    imx219_log_register(dev, IMX219_TEST_PATTERN_L_REG);
    imx219_log_register(dev, 0x0624);
    imx219_log_register(dev, 0x0625);
    imx219_log_register(dev, 0x0626);
    imx219_log_register(dev, 0x0627);
}

static esp_err_t imx219_get_sensor_id(esp_cam_sensor_device_t *dev, esp_cam_sensor_id_t *id)
{
    ESP_RETURN_ON_FALSE(dev && id, ESP_ERR_INVALID_ARG, TAG, "invalid sensor id arg");

    uint8_t id_h = 0;
    uint8_t id_l = 0;
    ESP_RETURN_ON_ERROR(imx219_read(dev->sccb_handle, IMX219_MODEL_ID_H_REG, &id_h), TAG, "read id high failed");
    ESP_RETURN_ON_ERROR(imx219_read(dev->sccb_handle, IMX219_MODEL_ID_L_REG, &id_l), TAG, "read id low failed");

    id->midh = id_h;
    id->midl = id_l;
    id->pid = ((uint16_t)id_h << 8) | id_l;
    id->ver = 0;

    return ESP_OK;
}

static esp_err_t imx219_power_on(esp_cam_sensor_device_t *dev)
{
    esp_err_t ret = ESP_OK;

    if (dev->pwdn_pin >= 0) {
        gpio_config_t conf = {0};
        conf.pin_bit_mask = 1ULL << dev->pwdn_pin;
        conf.mode = GPIO_MODE_OUTPUT;
        ESP_RETURN_ON_ERROR(gpio_config(&conf), TAG, "pwdn pin config failed");
        gpio_set_level(dev->pwdn_pin, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level(dev->pwdn_pin, 0);
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (dev->reset_pin >= 0) {
        gpio_config_t conf = {0};
        conf.pin_bit_mask = 1ULL << dev->reset_pin;
        conf.mode = GPIO_MODE_OUTPUT;
        ESP_RETURN_ON_ERROR(gpio_config(&conf), TAG, "reset pin config failed");
        gpio_set_level(dev->reset_pin, 0);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level(dev->reset_pin, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    return ret;
}

static int imx219_query_support_formats(esp_cam_sensor_device_t *dev, esp_cam_sensor_format_array_t *formats)
{
    ESP_RETURN_ON_FALSE(formats, ESP_ERR_INVALID_ARG, TAG, "invalid format array");

    formats->count = ARRAY_SIZE(imx219_format_info);
    formats->format_array = imx219_format_info;
    return ESP_OK;
}

static int imx219_query_support_capability(esp_cam_sensor_device_t *dev, esp_cam_sensor_capability_t *caps)
{
    ESP_RETURN_ON_FALSE(caps, ESP_ERR_INVALID_ARG, TAG, "invalid capability arg");

    memset(caps, 0, sizeof(*caps));
    caps->fmt_raw = 1;
    return ESP_OK;
}

static int imx219_set_format(esp_cam_sensor_device_t *dev, const esp_cam_sensor_format_t *format)
{
    ESP_RETURN_ON_FALSE(dev, ESP_ERR_INVALID_ARG, TAG, "invalid device");

    if (!format) {
        format = &imx219_format_info[0];
    }

    ESP_LOGI(TAG, "set format: %s, %ux%u pixfmt=%d, mipi=%" PRIu32 " Hz",
             format->name, format->width, format->height, format->format, format->mipi_info.mipi_clk);

    esp_err_t ret = imx219_write_array(dev, (const imx219_reg_t *)format->regs, format->regs_size);
    if (ret != ESP_OK) {
        return ret;
    }

    ret = imx219_write(dev->sccb_handle, IMX219_TEST_PATTERN_H_REG, 0x00);
    if (ret == ESP_OK) {
        ret = imx219_write(dev->sccb_handle, IMX219_TEST_PATTERN_L_REG,
                           IMX219_TEST_PATTERN_ENABLE ? IMX219_TEST_PATTERN_MODE : IMX219_TEST_PATTERN_OFF);
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "failed to configure sensor test pattern: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "sensor test pattern %s",
                 IMX219_TEST_PATTERN_ENABLE ? "enabled" : "disabled");
    }

    imx219_log_video_registers(dev, "set_format");

    dev->cur_format = format;
    return ESP_OK;
}

static int imx219_get_format(esp_cam_sensor_device_t *dev, esp_cam_sensor_format_t *format)
{
    ESP_RETURN_ON_FALSE(dev && format, ESP_ERR_INVALID_ARG, TAG, "invalid format arg");

    const esp_cam_sensor_format_t *cur_format = dev->cur_format ? dev->cur_format : &imx219_format_info[0];
    memcpy(format, cur_format, sizeof(*format));
    return ESP_OK;
}

static int imx219_set_stream(esp_cam_sensor_device_t *dev, int enable)
{
    ESP_RETURN_ON_FALSE(dev, ESP_ERR_INVALID_ARG, TAG, "invalid device");

    esp_err_t ret = imx219_write(dev->sccb_handle, IMX219_MODE_SELECT_REG, enable ? 0x01 : 0x00);
    if (ret == ESP_OK) {
        dev->stream_status = enable ? 1 : 0;
        vTaskDelay(pdMS_TO_TICKS(enable ? 100 : 10));
    }

    uint8_t mode = 0;
    if (imx219_read(dev->sccb_handle, IMX219_MODE_SELECT_REG, &mode) == ESP_OK) {
        ESP_LOGI(TAG, "stream %s, mode register=0x%02x", enable ? "on" : "off", mode);
    }

    if (enable) {
        imx219_log_video_registers(dev, "stream_on");
    }

    return ret;
}

static int imx219_priv_ioctl(esp_cam_sensor_device_t *dev, uint32_t cmd, void *arg)
{
    esp_err_t ret = ESP_OK;
    esp_cam_sensor_reg_val_t *sensor_reg;
    uint8_t reg_value = 0;

    switch (cmd) {
    case ESP_CAM_SENSOR_IOC_HW_RESET:
        ret = imx219_power_on(dev);
        break;
    case ESP_CAM_SENSOR_IOC_SW_RESET:
        ret = imx219_write(dev->sccb_handle, 0x0103, 0x01);
        vTaskDelay(pdMS_TO_TICKS(10));
        break;
    case ESP_CAM_SENSOR_IOC_S_STREAM:
        ret = imx219_set_stream(dev, *(int *)arg);
        break;
    case ESP_CAM_SENSOR_IOC_S_TEST_PATTERN:
        ret = imx219_write(dev->sccb_handle, IMX219_TEST_PATTERN_H_REG, 0x00);
        if (ret == ESP_OK) {
            ret = imx219_write(dev->sccb_handle, IMX219_TEST_PATTERN_L_REG,
                              (*(int *)arg) ? IMX219_TEST_PATTERN_MODE : 0x00);
        }
        break;
    case ESP_CAM_SENSOR_IOC_S_REG:
        sensor_reg = (esp_cam_sensor_reg_val_t *)arg;
        ret = imx219_write(dev->sccb_handle, sensor_reg->regaddr, sensor_reg->value);
        break;
    case ESP_CAM_SENSOR_IOC_G_REG:
        sensor_reg = (esp_cam_sensor_reg_val_t *)arg;
        ret = imx219_read(dev->sccb_handle, sensor_reg->regaddr, &reg_value);
        if (ret == ESP_OK) {
            sensor_reg->value = reg_value;
        }
        break;
    case ESP_CAM_SENSOR_IOC_G_CHIP_ID:
        ret = imx219_get_sensor_id(dev, (esp_cam_sensor_id_t *)arg);
        break;
    default:
        ret = ESP_ERR_NOT_SUPPORTED;
        break;
    }

    return ret;
}

static int imx219_delete(esp_cam_sensor_device_t *dev)
{
    if (dev) {
        if (dev->stream_status) {
            imx219_set_stream(dev, 0);
        }
        free(dev);
    }

    return ESP_OK;
}

esp_err_t imx219_set_gain(esp_cam_sensor_device_t *dev, uint8_t gain)
{
    ESP_RETURN_ON_FALSE(dev, ESP_ERR_INVALID_ARG, TAG, "invalid device");
    return imx219_write(dev->sccb_handle, 0x0157, gain);
}

esp_err_t imx219_set_exposure(esp_cam_sensor_device_t *dev, uint16_t exposure)
{
    ESP_RETURN_ON_FALSE(dev, ESP_ERR_INVALID_ARG, TAG, "invalid device");

    ESP_RETURN_ON_ERROR(imx219_write(dev->sccb_handle, 0x015A, (exposure >> 8) & 0xFF), TAG, "set exposure high failed");
    return imx219_write(dev->sccb_handle, 0x015B, exposure & 0xFF);
}

static const esp_cam_sensor_ops_t imx219_ops = {
    .query_support_formats = imx219_query_support_formats,
    .query_support_capability = imx219_query_support_capability,
    .set_format = imx219_set_format,
    .get_format = imx219_get_format,
    .priv_ioctl = imx219_priv_ioctl,
    .del = imx219_delete,
};

esp_cam_sensor_device_t *imx219_detect(esp_cam_sensor_config_t *config)
{
    ESP_RETURN_ON_FALSE(config && config->sccb_handle, NULL, TAG, "invalid detect config");

    esp_cam_sensor_device_t *dev = calloc(1, sizeof(*dev));
    if (!dev) {
        ESP_LOGE(TAG, "no memory for sensor device");
        return NULL;
    }

    dev->name = (char *)IMX219_SENSOR_NAME;
    dev->sccb_handle = config->sccb_handle;
    dev->reset_pin = config->reset_pin;
    dev->pwdn_pin = config->pwdn_pin;
    dev->xclk_pin = -1;
    dev->sensor_port = ESP_CAM_SENSOR_MIPI_CSI;
    dev->cur_format = &imx219_format_info[0];
    dev->ops = &imx219_ops;

    if (imx219_power_on(dev) != ESP_OK) {
        ESP_LOGE(TAG, "power on failed");
        goto err_free;
    }

    if (imx219_get_sensor_id(dev, &dev->id) != ESP_OK || dev->id.pid != IMX219_PID) {
        ESP_LOGE(TAG, "sensor id mismatch, pid=0x%04x", dev->id.pid);
        goto err_free;
    }

    ESP_LOGI(TAG, "detected IMX219 PID=0x%04x", dev->id.pid);
    return dev;

err_free:
    free(dev);
    return NULL;
}

ESP_CAM_SENSOR_DETECT_FN(imx219_detect, ESP_CAM_SENSOR_MIPI_CSI, IMX219_SCCB_ADDR)
{
    ((esp_cam_sensor_config_t *)config)->sensor_port = ESP_CAM_SENSOR_MIPI_CSI;
    return imx219_detect((esp_cam_sensor_config_t *)config);
}
