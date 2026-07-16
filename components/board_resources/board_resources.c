/*
 * SPDX-FileCopyrightText: 2026
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "board_resources.h"
#include "board_resource_pins.h"

#include <string.h>

#include "driver/spi_master.h"
#include "esp_log.h"
#include "sdkconfig.h"

#define BR_GPIO_UNUSED (-1)
#define BR_PIN_CONFIGURED(pin) ((pin) >= 0)
#define BR_VALID_PIN(pin) GPIO_IS_VALID_GPIO(pin)
#define BR_INVALID_PIN(pin) (BR_PIN_CONFIGURED(pin) && !BR_VALID_PIN(pin))

#if defined(CONFIG_EXAMPLE_ENABLE_MIPI_CSI_CAM_SENSOR) && CONFIG_EXAMPLE_ENABLE_MIPI_CSI_CAM_SENSOR
#if (defined(CONFIG_EXAMPLE_ENABLE_ASSISTIVE_CAMERA_SERVICE) && CONFIG_EXAMPLE_ENABLE_ASSISTIVE_CAMERA_SERVICE) || \
    (defined(CONFIG_EXAMPLE_CAMERA_I2C_DETECT) && CONFIG_EXAMPLE_CAMERA_I2C_DETECT)
#define BR_CAMERA_ACTIVE 1
#else
#define BR_CAMERA_ACTIVE 0
#endif
#define BR_CAMERA_SCL CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_SCL_PIN
#define BR_CAMERA_SDA CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_SDA_PIN
#define BR_CAMERA_RESET CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_RESET_PIN
#define BR_CAMERA_PWDN CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_PWDN_PIN
#define BR_CAMERA_XCLK CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_XCLK_PIN
#define BR_CAMERA_I2C_PORT CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_PORT
#define BR_CAMERA_I2C_RATE CONFIG_EXAMPLE_MIPI_CSI_SCCB_I2C_FREQ
#define BR_CAMERA_XCLK_RATE CONFIG_EXAMPLE_MIPI_CSI_CAM_SENSOR_XCLK_FREQ
#else
#define BR_CAMERA_ACTIVE 0
#define BR_CAMERA_SCL BR_GPIO_UNUSED
#define BR_CAMERA_SDA BR_GPIO_UNUSED
#define BR_CAMERA_RESET BR_GPIO_UNUSED
#define BR_CAMERA_PWDN BR_GPIO_UNUSED
#define BR_CAMERA_XCLK BR_GPIO_UNUSED
#define BR_CAMERA_I2C_PORT BR_GPIO_UNUSED
#define BR_CAMERA_I2C_RATE 0
#define BR_CAMERA_XCLK_RATE 0
#endif

#if defined(CONFIG_EXAMPLE_ENABLE_TINYF_LASER) && CONFIG_EXAMPLE_ENABLE_TINYF_LASER
#define BR_TINYF_ACTIVE 1
#define BR_TINYF_TX CONFIG_EXAMPLE_TINYF_LASER_TX_GPIO
#define BR_TINYF_RX CONFIG_EXAMPLE_TINYF_LASER_RX_GPIO
#define BR_TINYF_UART_PORT CONFIG_EXAMPLE_TINYF_LASER_UART_PORT
#define BR_TINYF_UART_RATE CONFIG_EXAMPLE_TINYF_LASER_BAUD_RATE
#else
#define BR_TINYF_ACTIVE 0
#define BR_TINYF_TX BR_GPIO_UNUSED
#define BR_TINYF_RX BR_GPIO_UNUSED
#define BR_TINYF_UART_PORT BR_GPIO_UNUSED
#define BR_TINYF_UART_RATE 0
#endif

#if defined(CONFIG_VOICE_INPUT_BACKEND_I2S) && CONFIG_VOICE_INPUT_BACKEND_I2S
#define BR_MIC_ACTIVE 1
#define BR_MIC_BCLK CONFIG_VOICE_INPUT_I2S_BCLK_GPIO
#define BR_MIC_WS CONFIG_VOICE_INPUT_I2S_WS_GPIO
#define BR_MIC_DIN CONFIG_VOICE_INPUT_I2S_DIN_GPIO
#define BR_MIC_I2S_PORT CONFIG_VOICE_INPUT_I2S_PORT
#define BR_MIC_I2S_RATE CONFIG_VOICE_INPUT_SAMPLE_RATE
#else
#define BR_MIC_ACTIVE 0
#define BR_MIC_BCLK BR_GPIO_UNUSED
#define BR_MIC_WS BR_GPIO_UNUSED
#define BR_MIC_DIN BR_GPIO_UNUSED
#define BR_MIC_I2S_PORT BR_GPIO_UNUSED
#define BR_MIC_I2S_RATE 0
#endif

#if defined(CONFIG_SPEECH_PLAYER_I2S_BCLK_GPIO)
#define BR_SPEAKER_ACTIVE 1
#define BR_SPEAKER_BCLK CONFIG_SPEECH_PLAYER_I2S_BCLK_GPIO
#define BR_SPEAKER_WS CONFIG_SPEECH_PLAYER_I2S_WS_GPIO
#define BR_SPEAKER_DOUT CONFIG_SPEECH_PLAYER_I2S_DOUT_GPIO
#define BR_SPEAKER_I2S_PORT CONFIG_SPEECH_PLAYER_I2S_PORT
#else
#define BR_SPEAKER_ACTIVE 0
#define BR_SPEAKER_BCLK BR_GPIO_UNUSED
#define BR_SPEAKER_WS BR_GPIO_UNUSED
#define BR_SPEAKER_DOUT BR_GPIO_UNUSED
#define BR_SPEAKER_I2S_PORT BR_GPIO_UNUSED
#endif

#if defined(CONFIG_EXAMPLE_HEADLESS_MODE) && CONFIG_EXAMPLE_HEADLESS_MODE
#define BR_DISPLAY_ACTIVE 0
#else
#define BR_DISPLAY_ACTIVE 1
#endif

#if BR_DISPLAY_ACTIVE && defined(CONFIG_EXAMPLE_ENABLE_TOUCH) && CONFIG_EXAMPLE_ENABLE_TOUCH && \
    (!defined(CONFIG_EXAMPLE_CAMERA_STREAM_TEST) || !CONFIG_EXAMPLE_CAMERA_STREAM_TEST)
#define BR_TOUCH_ACTIVE 1
#else
#define BR_TOUCH_ACTIVE 0
#endif

#if BR_TOUCH_ACTIVE
#define BR_BSP_I2C_NUM CONFIG_BSP_I2C_NUM
#define BR_BSP_I2C_RATE CONFIG_BSP_I2C_CLK_SPEED_HZ
#else
#define BR_BSP_I2C_NUM BR_GPIO_UNUSED
#define BR_BSP_I2C_RATE 0
#endif

#if BR_DISPLAY_ACTIVE
#define BR_DISPLAY_LEDC_CHANNEL CONFIG_BSP_DISPLAY_BRIGHTNESS_LEDC_CH
#else
#define BR_DISPLAY_LEDC_CHANNEL BR_GPIO_UNUSED
#endif

#define BR_DISPLAY_BACKLIGHT (BR_DISPLAY_ACTIVE ? BOARD_RESOURCE_GPIO_LCD_BACKLIGHT : BR_GPIO_UNUSED)
#define BR_DISPLAY_RESET (BR_DISPLAY_ACTIVE ? BOARD_RESOURCE_GPIO_LCD_RESET : BR_GPIO_UNUSED)
#define BR_TOUCH_SCL (BR_TOUCH_ACTIVE ? BOARD_RESOURCE_GPIO_BSP_I2C_SCL : BR_GPIO_UNUSED)
#define BR_TOUCH_SDA (BR_TOUCH_ACTIVE ? BOARD_RESOURCE_GPIO_BSP_I2C_SDA : BR_GPIO_UNUSED)
#define BR_TOUCH_RESET (BR_TOUCH_ACTIVE ? BOARD_RESOURCE_GPIO_TOUCH_RESET : BR_GPIO_UNUSED)
#define BR_TOUCH_INTERRUPT (BR_TOUCH_ACTIVE ? BOARD_RESOURCE_GPIO_TOUCH_INTERRUPT : BR_GPIO_UNUSED)

#if BR_CAMERA_ACTIVE && BR_TOUCH_ACTIVE
#define BR_CAMERA_BSP_I2C_MODE 1
#else
#define BR_CAMERA_BSP_I2C_MODE 0
#endif

#if BR_CAMERA_BSP_I2C_MODE
#define BR_CAMERA_EFFECTIVE_SCL BR_TOUCH_SCL
#define BR_CAMERA_EFFECTIVE_SDA BR_TOUCH_SDA
#define BR_CAMERA_EFFECTIVE_I2C_PORT BR_BSP_I2C_NUM
#define BR_CAMERA_USES_BSP_I2C 1
#else
#define BR_CAMERA_EFFECTIVE_SCL BR_CAMERA_SCL
#define BR_CAMERA_EFFECTIVE_SDA BR_CAMERA_SDA
#define BR_CAMERA_EFFECTIVE_I2C_PORT BR_CAMERA_I2C_PORT
#define BR_CAMERA_USES_BSP_I2C 0
#endif

#if BR_CAMERA_ACTIVE && BR_VALID_PIN(BR_CAMERA_XCLK) && (BR_CAMERA_XCLK_RATE > 0)
#if defined(CONFIG_CAMERA_XCLK_USE_ESP_CLOCK_ROUTER) && CONFIG_CAMERA_XCLK_USE_ESP_CLOCK_ROUTER
#define BR_CAMERA_CLOCK_NAME "camera.xclk.clock_router"
#define BR_CAMERA_CLOCK_TYPE BOARD_PERIPHERAL_CLOCK_ROUTER
#elif defined(CONFIG_CAMERA_XCLK_USE_LEDC) && CONFIG_CAMERA_XCLK_USE_LEDC
#define BR_CAMERA_CLOCK_NAME "camera.xclk.ledc"
#define BR_CAMERA_CLOCK_TYPE BOARD_PERIPHERAL_CLOCK_LEDC
#else
#define BR_CAMERA_CLOCK_NAME "camera.xclk.unknown"
#define BR_CAMERA_CLOCK_TYPE BOARD_PERIPHERAL_CLOCK_ROUTER
#endif
#define BR_CAMERA_CLOCK_ACTIVE 1
#else
#define BR_CAMERA_CLOCK_NAME "camera.xclk.disabled"
#define BR_CAMERA_CLOCK_TYPE BOARD_PERIPHERAL_CLOCK_ROUTER
#define BR_CAMERA_CLOCK_ACTIVE 0
#endif

#if defined(CONFIG_ESP_HOSTED_SDIO_HOST_INTERFACE) && CONFIG_ESP_HOSTED_SDIO_HOST_INTERFACE
#define BR_TRANSPORT BOARD_TRANSPORT_SDIO
#define BR_TRANSPORT_EXPECTED 1
#define BR_C5_PERIPHERAL_TYPE BOARD_PERIPHERAL_SDIO
#define BR_C5_PERIPHERAL_INSTANCE CONFIG_ESP_HOSTED_SDIO_SLOT
#define BR_C5_PERIPHERAL_NAME "c5.sdio.controller"
#define BR_C5_0 CONFIG_ESP_HOSTED_SDIO_PIN_CMD
#define BR_C5_1 CONFIG_ESP_HOSTED_SDIO_PIN_CLK
#define BR_C5_2 CONFIG_ESP_HOSTED_SDIO_PIN_D0
#define BR_C5_3 CONFIG_ESP_HOSTED_SDIO_PIN_D1
#if defined(CONFIG_ESP_HOSTED_SDIO_4_BIT_BUS) && CONFIG_ESP_HOSTED_SDIO_4_BIT_BUS
#define BR_C5_4 CONFIG_ESP_HOSTED_SDIO_PIN_D2
#define BR_C5_5 CONFIG_ESP_HOSTED_SDIO_PIN_D3
#else
#define BR_C5_4 BR_GPIO_UNUSED
#define BR_C5_5 BR_GPIO_UNUSED
#endif
#define BR_C5_6 CONFIG_ESP_HOSTED_SDIO_GPIO_RESET_SLAVE
#define BR_C5_7 BR_GPIO_UNUSED
#define BR_C5_NAME_0 "c5.sdio.cmd"
#define BR_C5_NAME_1 "c5.sdio.clk"
#define BR_C5_NAME_2 "c5.sdio.d0"
#define BR_C5_NAME_3 "c5.sdio.d1"
#define BR_C5_NAME_4 "c5.sdio.d2"
#define BR_C5_NAME_5 "c5.sdio.d3"
#define BR_C5_NAME_6 "c5.reset"
#define BR_C5_NAME_7 "c5.unused"
#elif defined(CONFIG_ESP_HOSTED_SPI_HOST_INTERFACE) && CONFIG_ESP_HOSTED_SPI_HOST_INTERFACE
#define BR_TRANSPORT BOARD_TRANSPORT_SPI
#define BR_TRANSPORT_EXPECTED 0
#define BR_C5_PERIPHERAL_TYPE BOARD_PERIPHERAL_SPI
#define BR_C5_PERIPHERAL_INSTANCE CONFIG_ESP_HOSTED_SPI_CONTROLLER
#define BR_C5_PERIPHERAL_NAME "c5.spi.controller"
#define BR_C5_0 CONFIG_ESP_HOSTED_SPI_GPIO_MOSI
#define BR_C5_1 CONFIG_ESP_HOSTED_SPI_GPIO_MISO
#define BR_C5_2 CONFIG_ESP_HOSTED_SPI_GPIO_CLK
#define BR_C5_3 CONFIG_ESP_HOSTED_SPI_GPIO_CS
#define BR_C5_4 CONFIG_ESP_HOSTED_SPI_GPIO_HANDSHAKE
#define BR_C5_5 CONFIG_ESP_HOSTED_SPI_GPIO_DATA_READY
#define BR_C5_6 CONFIG_ESP_HOSTED_SPI_GPIO_RESET_SLAVE
#define BR_C5_7 BR_GPIO_UNUSED
#define BR_C5_NAME_0 "c5.spi.mosi"
#define BR_C5_NAME_1 "c5.spi.miso"
#define BR_C5_NAME_2 "c5.spi.clk"
#define BR_C5_NAME_3 "c5.spi.cs"
#define BR_C5_NAME_4 "c5.spi.handshake"
#define BR_C5_NAME_5 "c5.spi.data_ready"
#define BR_C5_NAME_6 "c5.reset"
#define BR_C5_NAME_7 "c5.unused"
#elif defined(CONFIG_ESP_HOSTED_SPI_HD_HOST_INTERFACE) && CONFIG_ESP_HOSTED_SPI_HD_HOST_INTERFACE
#define BR_TRANSPORT BOARD_TRANSPORT_SPI_HD
#define BR_TRANSPORT_EXPECTED 0
#define BR_C5_PERIPHERAL_TYPE BOARD_PERIPHERAL_SPI
#define BR_C5_PERIPHERAL_INSTANCE SPI2_HOST
#define BR_C5_PERIPHERAL_NAME "c5.spi_hd.controller"
#define BR_C5_0 CONFIG_ESP_HOSTED_SPI_HD_GPIO_D0
#define BR_C5_1 CONFIG_ESP_HOSTED_SPI_HD_GPIO_D1
#if defined(CONFIG_ESP_HOSTED_SPI_HD_PRIV_INTERFACE_4_DATA_LINES) && CONFIG_ESP_HOSTED_SPI_HD_PRIV_INTERFACE_4_DATA_LINES
#define BR_C5_2 CONFIG_ESP_HOSTED_SPI_HD_GPIO_D2
#define BR_C5_3 CONFIG_ESP_HOSTED_SPI_HD_GPIO_D3
#else
#define BR_C5_2 BR_GPIO_UNUSED
#define BR_C5_3 BR_GPIO_UNUSED
#endif
#define BR_C5_4 CONFIG_ESP_HOSTED_SPI_HD_GPIO_CLK
#define BR_C5_5 CONFIG_ESP_HOSTED_SPI_HD_GPIO_CS
#define BR_C5_6 CONFIG_ESP_HOSTED_SPI_HD_GPIO_DATA_READY
#define BR_C5_7 CONFIG_ESP_HOSTED_SPI_HD_GPIO_RESET_SLAVE
#define BR_C5_NAME_0 "c5.spi_hd.d0"
#define BR_C5_NAME_1 "c5.spi_hd.d1"
#define BR_C5_NAME_2 "c5.spi_hd.d2"
#define BR_C5_NAME_3 "c5.spi_hd.d3"
#define BR_C5_NAME_4 "c5.spi_hd.clk"
#define BR_C5_NAME_5 "c5.spi_hd.cs"
#define BR_C5_NAME_6 "c5.spi_hd.data_ready"
#define BR_C5_NAME_7 "c5.reset"
#elif defined(CONFIG_ESP_HOSTED_UART_HOST_INTERFACE) && CONFIG_ESP_HOSTED_UART_HOST_INTERFACE
#define BR_TRANSPORT BOARD_TRANSPORT_UART
#define BR_TRANSPORT_EXPECTED 0
#define BR_C5_PERIPHERAL_TYPE BOARD_PERIPHERAL_UART
#define BR_C5_PERIPHERAL_INSTANCE CONFIG_ESP_HOSTED_UART_PORT
#define BR_C5_PERIPHERAL_NAME "c5.uart.controller"
#define BR_C5_0 CONFIG_ESP_HOSTED_UART_PIN_TX
#define BR_C5_1 CONFIG_ESP_HOSTED_UART_PIN_RX
#define BR_C5_2 CONFIG_ESP_HOSTED_UART_GPIO_RESET_SLAVE
#define BR_C5_3 BR_GPIO_UNUSED
#define BR_C5_4 BR_GPIO_UNUSED
#define BR_C5_5 BR_GPIO_UNUSED
#define BR_C5_6 BR_GPIO_UNUSED
#define BR_C5_7 BR_GPIO_UNUSED
#define BR_C5_NAME_0 "c5.uart.tx"
#define BR_C5_NAME_1 "c5.uart.rx"
#define BR_C5_NAME_2 "c5.reset"
#define BR_C5_NAME_3 "c5.unused3"
#define BR_C5_NAME_4 "c5.unused4"
#define BR_C5_NAME_5 "c5.unused5"
#define BR_C5_NAME_6 "c5.unused6"
#define BR_C5_NAME_7 "c5.unused7"
#elif defined(CONFIG_ESP_WIFI_REMOTE_LIBRARY_HOSTED) && CONFIG_ESP_WIFI_REMOTE_LIBRARY_HOSTED
#define BR_TRANSPORT BOARD_TRANSPORT_UNKNOWN
#define BR_TRANSPORT_EXPECTED 0
#define BR_C5_PERIPHERAL_TYPE BOARD_PERIPHERAL_SPI
#define BR_C5_PERIPHERAL_INSTANCE BR_GPIO_UNUSED
#define BR_C5_PERIPHERAL_NAME "c5.unknown_controller"
#define BR_C5_0 BR_GPIO_UNUSED
#define BR_C5_1 BR_GPIO_UNUSED
#define BR_C5_2 BR_GPIO_UNUSED
#define BR_C5_3 BR_GPIO_UNUSED
#define BR_C5_4 BR_GPIO_UNUSED
#define BR_C5_5 BR_GPIO_UNUSED
#define BR_C5_6 BR_GPIO_UNUSED
#define BR_C5_7 BR_GPIO_UNUSED
#define BR_C5_NAME_0 "c5.unknown0"
#define BR_C5_NAME_1 "c5.unknown1"
#define BR_C5_NAME_2 "c5.unknown2"
#define BR_C5_NAME_3 "c5.unknown3"
#define BR_C5_NAME_4 "c5.unknown4"
#define BR_C5_NAME_5 "c5.unknown5"
#define BR_C5_NAME_6 "c5.unknown6"
#define BR_C5_NAME_7 "c5.unknown7"
#else
#define BR_TRANSPORT BOARD_TRANSPORT_DISABLED
#define BR_TRANSPORT_EXPECTED 1
#define BR_C5_PERIPHERAL_TYPE BOARD_PERIPHERAL_SPI
#define BR_C5_PERIPHERAL_INSTANCE BR_GPIO_UNUSED
#define BR_C5_PERIPHERAL_NAME "c5.disabled_controller"
#define BR_C5_0 BR_GPIO_UNUSED
#define BR_C5_1 BR_GPIO_UNUSED
#define BR_C5_2 BR_GPIO_UNUSED
#define BR_C5_3 BR_GPIO_UNUSED
#define BR_C5_4 BR_GPIO_UNUSED
#define BR_C5_5 BR_GPIO_UNUSED
#define BR_C5_6 BR_GPIO_UNUSED
#define BR_C5_7 BR_GPIO_UNUSED
#define BR_C5_NAME_0 "c5.disabled0"
#define BR_C5_NAME_1 "c5.disabled1"
#define BR_C5_NAME_2 "c5.disabled2"
#define BR_C5_NAME_3 "c5.disabled3"
#define BR_C5_NAME_4 "c5.disabled4"
#define BR_C5_NAME_5 "c5.disabled5"
#define BR_C5_NAME_6 "c5.disabled6"
#define BR_C5_NAME_7 "c5.disabled7"
#endif

#define BR_STRINGIFY_INNER(value) #value
#define BR_STRINGIFY(value) BR_STRINGIFY_INNER(value)
#define BR_C5_PINOUT_SIGNATURE                                                                                       \
    BR_STRINGIFY(BR_TRANSPORT) ":" BR_STRINGIFY(BR_C5_PERIPHERAL_INSTANCE) ":" BR_STRINGIFY(BR_C5_0) ","          \
        BR_STRINGIFY(BR_C5_1) "," BR_STRINGIFY(BR_C5_2) "," BR_STRINGIFY(BR_C5_3) "," BR_STRINGIFY(BR_C5_4) ","  \
            BR_STRINGIFY(BR_C5_5) "," BR_STRINGIFY(BR_C5_6) "," BR_STRINGIFY(BR_C5_7)

#define BR_PIN_CONFLICT(a, b) (BR_VALID_PIN(a) && BR_VALID_PIN(b) && ((a) == (b)))
#define BR_PIN_IN_C5(pin)                                                                                              \
    (BR_PIN_CONFLICT((pin), BR_C5_0) || BR_PIN_CONFLICT((pin), BR_C5_1) || BR_PIN_CONFLICT((pin), BR_C5_2) ||         \
     BR_PIN_CONFLICT((pin), BR_C5_3) || BR_PIN_CONFLICT((pin), BR_C5_4) || BR_PIN_CONFLICT((pin), BR_C5_5) ||         \
     BR_PIN_CONFLICT((pin), BR_C5_6) || BR_PIN_CONFLICT((pin), BR_C5_7))

enum {
    BR_KNOWN_INVALID_GPIO =
        (BR_CAMERA_ACTIVE &&
         (BR_INVALID_PIN(BR_CAMERA_EFFECTIVE_SCL) || BR_INVALID_PIN(BR_CAMERA_EFFECTIVE_SDA) ||
          BR_INVALID_PIN(BR_CAMERA_RESET) ||
          BR_INVALID_PIN(BR_CAMERA_PWDN) || BR_INVALID_PIN(BR_CAMERA_XCLK))) ||
        BR_INVALID_PIN(BR_TINYF_TX) ||
        BR_INVALID_PIN(BR_TINYF_RX) || BR_INVALID_PIN(BR_MIC_BCLK) || BR_INVALID_PIN(BR_MIC_WS) ||
        BR_INVALID_PIN(BR_MIC_DIN) || BR_INVALID_PIN(BR_SPEAKER_BCLK) || BR_INVALID_PIN(BR_SPEAKER_WS) ||
        BR_INVALID_PIN(BR_SPEAKER_DOUT) || BR_INVALID_PIN(BR_DISPLAY_BACKLIGHT) ||
        BR_INVALID_PIN(BR_DISPLAY_RESET) || BR_INVALID_PIN(BR_TOUCH_SCL) || BR_INVALID_PIN(BR_TOUCH_SDA) ||
        BR_INVALID_PIN(BR_TOUCH_RESET) || BR_INVALID_PIN(BR_TOUCH_INTERRUPT) || BR_INVALID_PIN(BR_C5_0) ||
        BR_INVALID_PIN(BR_C5_1) || BR_INVALID_PIN(BR_C5_2) || BR_INVALID_PIN(BR_C5_3) ||
        BR_INVALID_PIN(BR_C5_4) || BR_INVALID_PIN(BR_C5_5) || BR_INVALID_PIN(BR_C5_6) ||
        BR_INVALID_PIN(BR_C5_7),
    BR_KNOWN_TRANSPORT_CONFLICT =
        (BR_CAMERA_ACTIVE &&
         (BR_PIN_IN_C5(BR_CAMERA_EFFECTIVE_SCL) || BR_PIN_IN_C5(BR_CAMERA_EFFECTIVE_SDA) ||
          BR_PIN_IN_C5(BR_CAMERA_RESET) ||
          BR_PIN_IN_C5(BR_CAMERA_PWDN) || BR_PIN_IN_C5(BR_CAMERA_XCLK))) ||
        BR_PIN_IN_C5(BR_TINYF_TX) || BR_PIN_IN_C5(BR_TINYF_RX) || BR_PIN_IN_C5(BR_MIC_BCLK) ||
        BR_PIN_IN_C5(BR_MIC_WS) || BR_PIN_IN_C5(BR_MIC_DIN) || BR_PIN_IN_C5(BR_SPEAKER_BCLK) ||
        BR_PIN_IN_C5(BR_SPEAKER_WS) || BR_PIN_IN_C5(BR_SPEAKER_DOUT) ||
        BR_PIN_IN_C5(BR_DISPLAY_BACKLIGHT) || BR_PIN_IN_C5(BR_DISPLAY_RESET) ||
        BR_PIN_IN_C5(BR_TOUCH_SCL) || BR_PIN_IN_C5(BR_TOUCH_SDA) || BR_PIN_IN_C5(BR_TOUCH_RESET) ||
        BR_PIN_IN_C5(BR_TOUCH_INTERRUPT),
    BR_KNOWN_CONTROLLER_CONFLICT =
        (BR_CAMERA_ACTIVE && BR_TOUCH_ACTIVE && !BR_CAMERA_USES_BSP_I2C &&
         BR_CAMERA_EFFECTIVE_I2C_PORT == BR_BSP_I2C_NUM) ||
        (BR_MIC_ACTIVE && BR_SPEAKER_ACTIVE && BR_MIC_I2S_PORT == BR_SPEAKER_I2S_PORT) ||
        (BR_TINYF_ACTIVE && BR_TRANSPORT == BOARD_TRANSPORT_UART &&
         BR_TINYF_UART_PORT == BR_C5_PERIPHERAL_INSTANCE),
};

#if defined(CONFIG_BOARD_RESOURCES_STRICT_BUILD_CHECK) && CONFIG_BOARD_RESOURCES_STRICT_BUILD_CHECK
_Static_assert(!BR_KNOWN_INVALID_GPIO, "An active service has an invalid ESP32-P4 GPIO");
_Static_assert(!BR_KNOWN_TRANSPORT_CONFLICT, "Active C5 transport GPIO conflicts with a local peripheral GPIO");
_Static_assert(!BR_KNOWN_CONTROLLER_CONFLICT, "Two active services claim the same exclusive controller");
#endif

#define BR_ACTIVE_FLAGS(active, extra) ((active) ? (BOARD_RESOURCE_FLAG_ACTIVE | (extra)) : (extra))
#define BR_LOCAL_FLAGS(active, evidence)                                                                            \
    BR_ACTIVE_FLAGS((active), BOARD_RESOURCE_FLAG_LOCAL_SAFETY | BOARD_RESOURCE_FLAG_CONFIGURED | (evidence))
#define BR_C5_FLAGS(pin)                                                                                              \
    BR_ACTIVE_FLAGS(BR_PIN_CONFIGURED(pin), BOARD_RESOURCE_FLAG_C5_TRANSPORT | BOARD_RESOURCE_FLAG_CONFIGURED)
#define BR_PERIPHERAL_FLAGS(active, extra)                                                                            \
    BR_ACTIVE_FLAGS((active), BOARD_RESOURCE_FLAG_CONFIGURED | BOARD_RESOURCE_FLAG_EXCLUSIVE | (extra))
#define BR_SHARED_SCL_FLAG (BR_CAMERA_USES_BSP_I2C ? BOARD_RESOURCE_FLAG_SHARED_BUS_SCL : 0)
#define BR_SHARED_SDA_FLAG (BR_CAMERA_USES_BSP_I2C ? BOARD_RESOURCE_FLAG_SHARED_BUS_SDA : 0)

static const char *TAG = "board_resources";

static const board_resource_descriptor_t s_resources[] = {
    {"camera.sccb_scl", BOARD_RESOURCE_OWNER_CAMERA, BR_CAMERA_EFFECTIVE_SCL,
     BR_LOCAL_FLAGS(BR_CAMERA_ACTIVE, BOARD_RESOURCE_FLAG_SCHEMATIC | BR_SHARED_SCL_FLAG)},
    {"camera.sccb_sda", BOARD_RESOURCE_OWNER_CAMERA, BR_CAMERA_EFFECTIVE_SDA,
     BR_LOCAL_FLAGS(BR_CAMERA_ACTIVE, BOARD_RESOURCE_FLAG_SCHEMATIC | BR_SHARED_SDA_FLAG)},
    {"camera.reset", BOARD_RESOURCE_OWNER_CAMERA, BR_CAMERA_RESET,
     BR_LOCAL_FLAGS(BR_CAMERA_ACTIVE, BOARD_RESOURCE_FLAG_CONFIGURED)},
    {"camera.pwdn", BOARD_RESOURCE_OWNER_CAMERA, BR_CAMERA_PWDN,
     BR_LOCAL_FLAGS(BR_CAMERA_ACTIVE, BOARD_RESOURCE_FLAG_CONFIGURED)},
    {"camera.xclk", BOARD_RESOURCE_OWNER_CAMERA, BR_CAMERA_XCLK,
     BR_LOCAL_FLAGS(BR_CAMERA_ACTIVE, BOARD_RESOURCE_FLAG_SCHEMATIC)},
    {"tinyf.uart_tx", BOARD_RESOURCE_OWNER_DISTANCE, BR_TINYF_TX,
     BR_LOCAL_FLAGS(BR_TINYF_ACTIVE, BOARD_RESOURCE_FLAG_SCHEMATIC)},
    {"tinyf.uart_rx", BOARD_RESOURCE_OWNER_DISTANCE, BR_TINYF_RX,
     BR_LOCAL_FLAGS(BR_TINYF_ACTIVE, BOARD_RESOURCE_FLAG_SCHEMATIC)},
    {"mic.i2s_bclk", BOARD_RESOURCE_OWNER_AUDIO_INPUT, BR_MIC_BCLK, BR_LOCAL_FLAGS(BR_MIC_ACTIVE, 0)},
    {"mic.i2s_ws", BOARD_RESOURCE_OWNER_AUDIO_INPUT, BR_MIC_WS, BR_LOCAL_FLAGS(BR_MIC_ACTIVE, 0)},
    {"mic.i2s_din", BOARD_RESOURCE_OWNER_AUDIO_INPUT, BR_MIC_DIN, BR_LOCAL_FLAGS(BR_MIC_ACTIVE, 0)},
    {"speaker.i2s_bclk", BOARD_RESOURCE_OWNER_AUDIO_OUTPUT, BR_SPEAKER_BCLK,
     BR_LOCAL_FLAGS(BR_SPEAKER_ACTIVE, 0)},
    {"speaker.i2s_ws", BOARD_RESOURCE_OWNER_AUDIO_OUTPUT, BR_SPEAKER_WS, BR_LOCAL_FLAGS(BR_SPEAKER_ACTIVE, 0)},
    {"speaker.i2s_dout", BOARD_RESOURCE_OWNER_AUDIO_OUTPUT, BR_SPEAKER_DOUT,
     BR_LOCAL_FLAGS(BR_SPEAKER_ACTIVE, 0)},
    {"display.backlight", BOARD_RESOURCE_OWNER_DISPLAY, BR_DISPLAY_BACKLIGHT,
     BR_ACTIVE_FLAGS(BR_DISPLAY_ACTIVE, BOARD_RESOURCE_FLAG_SCHEMATIC)},
    {"display.reset", BOARD_RESOURCE_OWNER_DISPLAY, BR_DISPLAY_RESET,
     BR_ACTIVE_FLAGS(BR_DISPLAY_ACTIVE, BOARD_RESOURCE_FLAG_SCHEMATIC)},
    {"touch.i2c_scl", BOARD_RESOURCE_OWNER_TOUCH, BR_TOUCH_SCL,
     BR_LOCAL_FLAGS(BR_TOUCH_ACTIVE, BOARD_RESOURCE_FLAG_SCHEMATIC | BR_SHARED_SCL_FLAG)},
    {"touch.i2c_sda", BOARD_RESOURCE_OWNER_TOUCH, BR_TOUCH_SDA,
     BR_LOCAL_FLAGS(BR_TOUCH_ACTIVE, BOARD_RESOURCE_FLAG_SCHEMATIC | BR_SHARED_SDA_FLAG)},
    {"touch.reset", BOARD_RESOURCE_OWNER_TOUCH, BR_TOUCH_RESET,
     BR_LOCAL_FLAGS(BR_TOUCH_ACTIVE, BOARD_RESOURCE_FLAG_SCHEMATIC)},
    {"touch.interrupt", BOARD_RESOURCE_OWNER_TOUCH, BR_TOUCH_INTERRUPT,
     BR_LOCAL_FLAGS(BR_TOUCH_ACTIVE, BOARD_RESOURCE_FLAG_SCHEMATIC)},
    {"usb.d_plus_alias", BOARD_RESOURCE_OWNER_USB, BOARD_RESOURCE_GPIO_USB_D_PLUS,
     BOARD_RESOURCE_FLAG_SCHEMATIC | BOARD_RESOURCE_FLAG_RESERVED_ALIAS},
    {"usb.d_minus_alias", BOARD_RESOURCE_OWNER_USB, BOARD_RESOURCE_GPIO_USB_D_MINUS,
     BOARD_RESOURCE_FLAG_SCHEMATIC | BOARD_RESOURCE_FLAG_RESERVED_ALIAS},
    {BR_C5_NAME_0, BOARD_RESOURCE_OWNER_C5_TRANSPORT, BR_C5_0, BR_C5_FLAGS(BR_C5_0)},
    {BR_C5_NAME_1, BOARD_RESOURCE_OWNER_C5_TRANSPORT, BR_C5_1, BR_C5_FLAGS(BR_C5_1)},
    {BR_C5_NAME_2, BOARD_RESOURCE_OWNER_C5_TRANSPORT, BR_C5_2, BR_C5_FLAGS(BR_C5_2)},
    {BR_C5_NAME_3, BOARD_RESOURCE_OWNER_C5_TRANSPORT, BR_C5_3, BR_C5_FLAGS(BR_C5_3)},
    {BR_C5_NAME_4, BOARD_RESOURCE_OWNER_C5_TRANSPORT, BR_C5_4, BR_C5_FLAGS(BR_C5_4)},
    {BR_C5_NAME_5, BOARD_RESOURCE_OWNER_C5_TRANSPORT, BR_C5_5, BR_C5_FLAGS(BR_C5_5)},
    {BR_C5_NAME_6, BOARD_RESOURCE_OWNER_C5_TRANSPORT, BR_C5_6, BR_C5_FLAGS(BR_C5_6)},
    {BR_C5_NAME_7, BOARD_RESOURCE_OWNER_C5_TRANSPORT, BR_C5_7, BR_C5_FLAGS(BR_C5_7)},
};

static const board_peripheral_descriptor_t s_peripherals[] = {
    {"camera.sccb_i2c", BOARD_RESOURCE_OWNER_CAMERA, BOARD_PERIPHERAL_I2C, BR_CAMERA_EFFECTIVE_I2C_PORT,
     BR_CAMERA_I2C_RATE, BR_PERIPHERAL_FLAGS(BR_CAMERA_ACTIVE, BOARD_RESOURCE_FLAG_LOCAL_SAFETY)},
    {BR_CAMERA_CLOCK_NAME, BOARD_RESOURCE_OWNER_CAMERA, BR_CAMERA_CLOCK_TYPE, BR_GPIO_UNUSED,
     BR_CAMERA_XCLK_RATE,
     BR_ACTIVE_FLAGS(BR_CAMERA_CLOCK_ACTIVE,
                     BOARD_RESOURCE_FLAG_LOCAL_SAFETY | BOARD_RESOURCE_FLAG_CONFIGURED |
                         BOARD_RESOURCE_FLAG_DYNAMIC_INSTANCE)},
    {"tinyf.uart", BOARD_RESOURCE_OWNER_DISTANCE, BOARD_PERIPHERAL_UART, BR_TINYF_UART_PORT,
     BR_TINYF_UART_RATE, BR_PERIPHERAL_FLAGS(BR_TINYF_ACTIVE, BOARD_RESOURCE_FLAG_LOCAL_SAFETY)},
    {"mic.i2s_rx", BOARD_RESOURCE_OWNER_AUDIO_INPUT, BOARD_PERIPHERAL_I2S, BR_MIC_I2S_PORT,
     BR_MIC_I2S_RATE, BR_PERIPHERAL_FLAGS(BR_MIC_ACTIVE, BOARD_RESOURCE_FLAG_LOCAL_SAFETY)},
    {"speaker.i2s_tx", BOARD_RESOURCE_OWNER_AUDIO_OUTPUT, BOARD_PERIPHERAL_I2S, BR_SPEAKER_I2S_PORT, 0,
     BR_PERIPHERAL_FLAGS(BR_SPEAKER_ACTIVE, BOARD_RESOURCE_FLAG_LOCAL_SAFETY)},
    {"touch.i2c", BOARD_RESOURCE_OWNER_TOUCH, BOARD_PERIPHERAL_I2C, BR_BSP_I2C_NUM,
     BR_BSP_I2C_RATE, BR_PERIPHERAL_FLAGS(BR_TOUCH_ACTIVE, BOARD_RESOURCE_FLAG_LOCAL_SAFETY)},
    {"display.backlight_timer", BOARD_RESOURCE_OWNER_DISPLAY, BOARD_PERIPHERAL_LEDC_TIMER,
     BOARD_RESOURCE_LCD_BACKLIGHT_LEDC_TIMER, 5000, BR_PERIPHERAL_FLAGS(BR_DISPLAY_ACTIVE, 0)},
    {"display.backlight_channel", BOARD_RESOURCE_OWNER_DISPLAY, BOARD_PERIPHERAL_LEDC_CHANNEL,
     BR_DISPLAY_LEDC_CHANNEL, 5000, BR_PERIPHERAL_FLAGS(BR_DISPLAY_ACTIVE, 0)},
    {BR_C5_PERIPHERAL_NAME, BOARD_RESOURCE_OWNER_C5_TRANSPORT, BR_C5_PERIPHERAL_TYPE,
     BR_C5_PERIPHERAL_INSTANCE, 0,
     BR_PERIPHERAL_FLAGS(BR_TRANSPORT != BOARD_TRANSPORT_DISABLED, BOARD_RESOURCE_FLAG_C5_TRANSPORT)},
};

static bool resource_is_active(const board_resource_descriptor_t *resource)
{
    return (resource->flags & BOARD_RESOURCE_FLAG_ACTIVE) != 0 && GPIO_IS_VALID_GPIO(resource->gpio);
}

static bool resource_is_invalid(const board_resource_descriptor_t *resource)
{
    return (resource->flags & BOARD_RESOURCE_FLAG_ACTIVE) != 0 && resource->gpio >= 0 &&
           !GPIO_IS_VALID_GPIO(resource->gpio);
}

static bool resource_is_transport(const board_resource_descriptor_t *resource)
{
    return (resource->flags & BOARD_RESOURCE_FLAG_C5_TRANSPORT) != 0;
}

static bool peripheral_is_active(const board_peripheral_descriptor_t *peripheral)
{
    return (peripheral->flags & BOARD_RESOURCE_FLAG_ACTIVE) != 0;
}

static bool peripheral_is_transport(const board_peripheral_descriptor_t *peripheral)
{
    return (peripheral->flags & BOARD_RESOURCE_FLAG_C5_TRANSPORT) != 0;
}

static bool resources_share_bsp_i2c_signal(const board_resource_descriptor_t *first,
                                           const board_resource_descriptor_t *second)
{
    const uint32_t shared_signals = (BOARD_RESOURCE_FLAG_SHARED_BUS_SCL | BOARD_RESOURCE_FLAG_SHARED_BUS_SDA);
    const uint32_t first_signal = first->flags & shared_signals;
    const uint32_t second_signal = second->flags & shared_signals;
    const bool camera_touch_pair =
        (first->owner == BOARD_RESOURCE_OWNER_CAMERA && second->owner == BOARD_RESOURCE_OWNER_TOUCH) ||
        (first->owner == BOARD_RESOURCE_OWNER_TOUCH && second->owner == BOARD_RESOURCE_OWNER_CAMERA);
    return BR_CAMERA_USES_BSP_I2C && camera_touch_pair && first_signal != 0 && first_signal == second_signal;
}

static bool resources_conflict(const board_resource_descriptor_t *first, const board_resource_descriptor_t *second)
{
    return resource_is_active(first) && resource_is_active(second) && first->gpio == second->gpio &&
           !resources_share_bsp_i2c_signal(first, second);
}

static bool peripherals_share_bsp_i2c(const board_peripheral_descriptor_t *first,
                                      const board_peripheral_descriptor_t *second)
{
    const bool camera_touch_pair =
        (first->owner == BOARD_RESOURCE_OWNER_CAMERA && second->owner == BOARD_RESOURCE_OWNER_TOUCH) ||
        (first->owner == BOARD_RESOURCE_OWNER_TOUCH && second->owner == BOARD_RESOURCE_OWNER_CAMERA);
    return BR_CAMERA_USES_BSP_I2C && camera_touch_pair && first->type == BOARD_PERIPHERAL_I2C &&
           second->type == BOARD_PERIPHERAL_I2C;
}

static bool peripherals_conflict(const board_peripheral_descriptor_t *first,
                                 const board_peripheral_descriptor_t *second)
{
    return peripheral_is_active(first) && peripheral_is_active(second) && first->controller >= 0 &&
           second->controller >= 0 && (first->flags & BOARD_RESOURCE_FLAG_EXCLUSIVE) != 0 &&
           (second->flags & BOARD_RESOURCE_FLAG_EXCLUSIVE) != 0 && first->type == second->type &&
           first->controller == second->controller && !peripherals_share_bsp_i2c(first, second);
}

static bool pinout_confirmed(void)
{
#if defined(CONFIG_BOARD_RESOURCES_C5_PINOUT_CONFIRMED) && CONFIG_BOARD_RESOURCES_C5_PINOUT_CONFIRMED
    return strcmp(CONFIG_BOARD_RESOURCES_C5_PINOUT_SIGNATURE, BR_C5_PINOUT_SIGNATURE) == 0;
#else
    return false;
#endif
}

const board_resource_descriptor_t *board_resources_get_table(size_t *count)
{
    if (count != NULL) {
        *count = sizeof(s_resources) / sizeof(s_resources[0]);
    }
    return s_resources;
}

const board_peripheral_descriptor_t *board_resources_get_peripheral_table(size_t *count)
{
    if (count != NULL) {
        *count = sizeof(s_peripherals) / sizeof(s_peripherals[0]);
    }
    return s_peripherals;
}

const char *board_resources_transport_name(board_transport_t transport)
{
    switch (transport) {
        case BOARD_TRANSPORT_DISABLED:
            return "disabled";
        case BOARD_TRANSPORT_SDIO:
            return "sdio";
        case BOARD_TRANSPORT_SPI:
            return "spi";
        case BOARD_TRANSPORT_SPI_HD:
            return "spi-hd";
        case BOARD_TRANSPORT_UART:
            return "uart";
        default:
            return "unknown";
    }
}

const char *board_resources_peripheral_name(board_peripheral_type_t type)
{
    switch (type) {
        case BOARD_PERIPHERAL_I2C:
            return "i2c";
        case BOARD_PERIPHERAL_UART:
            return "uart";
        case BOARD_PERIPHERAL_I2S:
            return "i2s";
        case BOARD_PERIPHERAL_SPI:
            return "spi";
        case BOARD_PERIPHERAL_SDIO:
            return "sdio";
        case BOARD_PERIPHERAL_LEDC_TIMER:
            return "ledc-timer";
        case BOARD_PERIPHERAL_LEDC_CHANNEL:
            return "ledc-channel";
        case BOARD_PERIPHERAL_CLOCK_ROUTER:
            return "clock-router";
        case BOARD_PERIPHERAL_CLOCK_LEDC:
            return "clock-ledc";
        default:
            return "unknown";
    }
}

board_resources_report_t board_resources_validate(void)
{
    board_resources_report_t report = {
        .transport = BR_TRANSPORT,
        .transport_expected_by_board = BR_TRANSPORT_EXPECTED != 0,
        .transport_pinout_confirmed = pinout_confirmed(),
    };
    const size_t count = sizeof(s_resources) / sizeof(s_resources[0]);
    const size_t peripheral_count = sizeof(s_peripherals) / sizeof(s_peripherals[0]);

    for (size_t i = 0; i < count; ++i) {
        if (resource_is_invalid(&s_resources[i])) {
            ++report.invalid_resources;
            if (resource_is_transport(&s_resources[i])) {
                ++report.invalid_transport_resources;
            } else {
                ++report.invalid_local_resources;
            }
        }
        if (!resource_is_active(&s_resources[i])) {
            continue;
        }
        ++report.active_resources;
        for (size_t j = i + 1; j < count; ++j) {
            if (!resources_conflict(&s_resources[i], &s_resources[j])) {
                continue;
            }
            if (resource_is_transport(&s_resources[i]) || resource_is_transport(&s_resources[j])) {
                ++report.transport_conflicts;
            } else {
                ++report.local_conflicts;
            }
        }
    }

    for (size_t i = 0; i < peripheral_count; ++i) {
        if (!peripheral_is_active(&s_peripherals[i])) {
            continue;
        }
        ++report.active_peripheral_resources;
        for (size_t j = i + 1; j < peripheral_count; ++j) {
            if (!peripherals_conflict(&s_peripherals[i], &s_peripherals[j])) {
                continue;
            }
            if (peripheral_is_transport(&s_peripherals[i]) || peripheral_is_transport(&s_peripherals[j])) {
                ++report.transport_controller_conflicts;
            } else {
                ++report.local_controller_conflicts;
            }
        }
    }

    const bool disabled = report.transport == BOARD_TRANSPORT_DISABLED;
    bool confirmed = report.transport_pinout_confirmed;
#if !defined(CONFIG_BOARD_RESOURCES_REQUIRE_CONFIRMED_C5_PINOUT) || !CONFIG_BOARD_RESOURCES_REQUIRE_CONFIRMED_C5_PINOUT
    confirmed = true;
#endif
    report.local_safe = report.invalid_local_resources == 0 && report.local_conflicts == 0 &&
                        report.local_controller_conflicts == 0;
    report.transport_safe = !disabled && report.local_safe && report.invalid_transport_resources == 0 &&
                            report.transport_expected_by_board && confirmed && report.transport_conflicts == 0 &&
                            report.transport_controller_conflicts == 0 && report.transport != BOARD_TRANSPORT_UNKNOWN;
    return report;
}

static void log_conflicts(void)
{
    const size_t count = sizeof(s_resources) / sizeof(s_resources[0]);
    for (size_t i = 0; i < count; ++i) {
        if (resource_is_invalid(&s_resources[i])) {
            ESP_LOGE(TAG, "invalid GPIO: %s configured GPIO%d is not valid on ESP32-P4", s_resources[i].name,
                     (int)s_resources[i].gpio);
        }
        if (!resource_is_active(&s_resources[i])) {
            continue;
        }
        for (size_t j = i + 1; j < count; ++j) {
            if (resources_conflict(&s_resources[i], &s_resources[j])) {
                ESP_LOGE(TAG, "GPIO conflict: GPIO%d %s <-> %s", (int)s_resources[i].gpio, s_resources[i].name,
                         s_resources[j].name);
            }
        }
    }


    const size_t peripheral_count = sizeof(s_peripherals) / sizeof(s_peripherals[0]);
    for (size_t i = 0; i < peripheral_count; ++i) {
        for (size_t j = i + 1; j < peripheral_count; ++j) {
            if (peripherals_conflict(&s_peripherals[i], &s_peripherals[j])) {
                ESP_LOGE(TAG, "controller conflict: %s%d %s <-> %s",
                         board_resources_peripheral_name(s_peripherals[i].type), s_peripherals[i].controller,
                         s_peripherals[i].name, s_peripherals[j].name);
            }
        }
    }
}

esp_err_t board_resources_validate_and_log(board_resources_report_t *out_report)
{
    const board_resources_report_t report = board_resources_validate();
    const size_t count = sizeof(s_resources) / sizeof(s_resources[0]);
    const size_t peripheral_count = sizeof(s_peripherals) / sizeof(s_peripherals[0]);

    ESP_LOGI(TAG,
             "board=WTDKP4C5-S1 transport=%s board_expected=%s pinout_confirmed=%s gpio_active=%u "
             "peripheral_active=%u invalid_gpio=%u invalid_local_gpio=%u invalid_transport_gpio=%u "
             "gpio_local_conflicts=%u gpio_transport_conflicts=%u "
             "controller_local_conflicts=%u controller_transport_conflicts=%u local_safe=%s transport_safe=%s",
             board_resources_transport_name(report.transport), report.transport_expected_by_board ? "yes" : "no",
             report.transport_pinout_confirmed ? "yes" : "no", (unsigned)report.active_resources,
             (unsigned)report.active_peripheral_resources, (unsigned)report.invalid_resources,
             (unsigned)report.invalid_local_resources, (unsigned)report.invalid_transport_resources,
             (unsigned)report.local_conflicts,
             (unsigned)report.transport_conflicts, (unsigned)report.local_controller_conflicts,
             (unsigned)report.transport_controller_conflicts, report.local_safe ? "yes" : "no",
             report.transport_safe ? "yes" : "no");
    ESP_LOGI(TAG, "transport_signature=%s", BR_C5_PINOUT_SIGNATURE);

    for (size_t i = 0; i < count; ++i) {
        const board_resource_descriptor_t *resource = &s_resources[i];
#if defined(CONFIG_BOARD_RESOURCES_LOG_INACTIVE_ALIASES) && CONFIG_BOARD_RESOURCES_LOG_INACTIVE_ALIASES
        const bool log_inactive = true;
#else
        const bool log_inactive = false;
#endif
        const bool enabled = (resource->flags & BOARD_RESOURCE_FLAG_ACTIVE) != 0;
        if (enabled || log_inactive) {
            ESP_LOGI(TAG, "resource=%s gpio=%d enabled=%u active=%u schematic=%u", resource->name,
                     (int)resource->gpio, enabled ? 1U : 0U,
                     resource_is_active(resource) ? 1U : 0U,
                     (resource->flags & BOARD_RESOURCE_FLAG_SCHEMATIC) ? 1U : 0U);
        }
    }


    for (size_t i = 0; i < peripheral_count; ++i) {
        const board_peripheral_descriptor_t *peripheral = &s_peripherals[i];
        if (peripheral_is_active(peripheral)) {
            ESP_LOGI(TAG, "peripheral=%s type=%s controller=%d rate_hz=%u dynamic=%u", peripheral->name,
                     board_resources_peripheral_name(peripheral->type), peripheral->controller,
                     (unsigned)peripheral->rate_hz,
                     (peripheral->flags & BOARD_RESOURCE_FLAG_DYNAMIC_INSTANCE) ? 1U : 0U);
        }
    }

    log_conflicts();
    if (!report.transport_expected_by_board && report.transport != BOARD_TRANSPORT_DISABLED) {
        ESP_LOGE(TAG, "active C5 transport does not match the board documentation (expected SDIO)");
    }
#if defined(CONFIG_BOARD_RESOURCES_REQUIRE_CONFIRMED_C5_PINOUT) && CONFIG_BOARD_RESOURCES_REQUIRE_CONFIRMED_C5_PINOUT
    if (report.transport != BOARD_TRANSPORT_DISABLED && !report.transport_pinout_confirmed) {
        ESP_LOGE(TAG,
                 "C5 pinout is unverified or its signature changed; keep only the C5 transport blocked until "
                 "hardware confirmation");
    }
#else
    if (report.transport != BOARD_TRANSPORT_DISABLED && !report.transport_pinout_confirmed) {
        ESP_LOGW(TAG, "C5 pinout confirmation requirement is overridden by configuration");
    }
#endif

    if (out_report != NULL) {
        *out_report = report;
    }
    if (report.invalid_resources != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (report.local_conflicts != 0 || report.transport_conflicts != 0 ||
        report.local_controller_conflicts != 0 || report.transport_controller_conflicts != 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (report.transport == BOARD_TRANSPORT_DISABLED) {
        return ESP_OK;
    }
    if (!report.transport_safe) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_OK;
}

bool board_resources_transport_is_safe(void)
{
    return board_resources_validate().transport_safe;
}
