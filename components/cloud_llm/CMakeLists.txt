idf_component_register(
    SRCS cloud_llm.c
    INCLUDE_DIRS include
    REQUIRES esp_event esp_http_client esp_netif esp-tls json runtime_gate runtime_metrics)
