set(main_requires
    board_resources
    runtime_metrics
    speech
    voice_assistant
    voice_input
    cloud_llm
    cloud_audio
    cloud_vision
    connectivity_service
    navigation_bridge
    yolo_vehicle_debug
    tinyf_laser
    runtime_gate
    esp_video
    esp_cam_sensor
    imx219_sensor
    esp_timer
    esp_mm
    esp_driver_i2c
    esp_driver_gpio
    nvs_flash
    esp_event
    esp_netif
    esp_wifi
    espressif__esp_wifi_remote
    espressif__esp_hosted
)

idf_component_register(
    SRCS main.cpp
    INCLUDE_DIRS .
    REQUIRES ${main_requires}
)

# spiffs_create_partition_image(storage ../spiffs FLASH_IN_PROJECT)
