set(navigation_requires
    esp_event esp_http_server esp_netif json speech voice_assistant observation_bus runtime_metrics)
if(CONFIG_NAVIGATION_BRIDGE_TRANSPORT_HTTPS)
    list(APPEND navigation_requires esp_https_server)
endif()

idf_component_register(
    SRCS "navigation_bridge.c"
    INCLUDE_DIRS "include"
    REQUIRES ${navigation_requires})

if(CONFIG_NAVIGATION_BRIDGE_TRANSPORT_HTTPS)
    set(nav_cert "${CMAKE_CURRENT_LIST_DIR}/private/nav_server_cert.pem")
    set(nav_key "${CMAKE_CURRENT_LIST_DIR}/private/nav_server_key.pem")
    if(NOT EXISTS "${nav_cert}" OR NOT EXISTS "${nav_key}")
        message(FATAL_ERROR
            "Navigation HTTPS requires private/nav_server_cert.pem and private/nav_server_key.pem")
    endif()
    target_add_binary_data(${COMPONENT_LIB} "${nav_cert}" TEXT RENAME_TO "nav_server_cert.pem")
    target_add_binary_data(${COMPONENT_LIB} "${nav_key}" TEXT RENAME_TO "nav_server_key.pem")
endif()
