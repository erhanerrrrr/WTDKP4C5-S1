set(APPS_DIR ./)

if(CONFIG_EXAMPLE_HEADLESS_MODE)
    idf_component_register(INCLUDE_DIRS ${APPS_DIR})
    return()
endif()

file(GLOB_RECURSE APPS_C_SRCS ${APPS_DIR}/*.c)
file(GLOB_RECURSE APPS_CPP_SRCS ${APPS_DIR}/*.cpp)

if(NOT CONFIG_EXAMPLE_ENABLE_SETTINGS_APP)
    list(FILTER APPS_C_SRCS EXCLUDE REGEX ".*[\\\\/]setting[\\\\/].*")
    list(FILTER APPS_CPP_SRCS EXCLUDE REGEX ".*[\\\\/]setting[\\\\/].*")
else()
    set(SETTINGS_REQUIRES esp_wifi espressif__esp_wifi_remote cloud_llm)
endif()

if(NOT CONFIG_EXAMPLE_ENABLE_CAMERA_APP)
    list(FILTER APPS_C_SRCS EXCLUDE REGEX ".*[\\\\/]camera[\\\\/].*")
    list(FILTER APPS_CPP_SRCS EXCLUDE REGEX ".*[\\\\/]camera[\\\\/].*")
endif()

if(NOT CONFIG_EXAMPLE_ENABLE_DEMO_APPS)
    list(FILTER APPS_C_SRCS EXCLUDE REGEX ".*[\\\\/](calculator|game_2048)[\\\\/].*")
    list(FILTER APPS_CPP_SRCS EXCLUDE REGEX ".*[\\\\/](calculator|game_2048)[\\\\/].*")
endif()

idf_component_register(
    SRCS ${APPS_C_SRCS} ${APPS_CPP_SRCS}
    INCLUDE_DIRS ${APPS_DIR}
    REQUIRES lvgl__lvgl esp_event nvs_flash esp_wifi espressif__esp_wifi_remote ${SETTINGS_REQUIRES} board_resources cloud_vision connectivity_service navigation_bridge esp-brookesia wtdkp4c5_s1_board speech observation_bus)

if(APPS_C_SRCS OR APPS_CPP_SRCS)
    target_compile_options(
        ${COMPONENT_LIB}
        PRIVATE
        $<$<COMPILE_LANGUAGE:C>:
            -Wno-format
            -Wno-incompatible-pointer-types
            -Wno-int-conversion
        >
        $<$<COMPILE_LANGUAGE:CXX>:
            -Wno-format
            -Wno-conversion-null
            -Wno-attributes
            -Wno-write-strings
        >
        -DLV_LVGL_H_INCLUDE_SIMPLE
    )
endif()
