idf_component_register(
    SRCS "cloud_audio.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_client esp_event esp_netif esp_timer esp-tls mbedtls json speech voice_input voice_assistant cloud_llm cloud_vision runtime_gate runtime_metrics
)
