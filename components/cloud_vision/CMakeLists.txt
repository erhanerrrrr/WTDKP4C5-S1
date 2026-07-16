idf_component_register(
    SRCS "cloud_vision.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_event esp_http_client esp_netif esp-tls esp_driver_jpeg json mbedtls speech voice_assistant navigation_bridge runtime_gate runtime_metrics)
