idf_component_register(
    SRCS "tinyf_laser.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_uart esp_driver_gpio esp_timer freertos speech runtime_metrics)
