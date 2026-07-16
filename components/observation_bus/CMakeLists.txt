idf_component_register(
    SRCS "observation_bus.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer freertos runtime_metrics
)
