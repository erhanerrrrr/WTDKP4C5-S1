idf_component_register(
    SRCS "imx219_sensor.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_cam_sensor esp_sccb_intf
    PRIV_REQUIRES esp_driver_gpio)

target_link_libraries(${COMPONENT_LIB} INTERFACE "-u imx219_detect")
