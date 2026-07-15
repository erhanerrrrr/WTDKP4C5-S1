idf_component_register(
    SRCS "navigation_bridge.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_event esp_http_server esp_netif json speech voice_assistant)
