idf_component_register(
    SRCS "runtime_metrics.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer heap
    PRIV_REQUIRES log
)
