set(APPS_DIR ./)
file(GLOB_RECURSE APPS_C_SRCS ${APPS_DIR}/*.c)
file(GLOB_RECURSE APPS_CPP_SRCS ${APPS_DIR}/*.cpp)

if(NOT CONFIG_EXAMPLE_ENABLE_SETTINGS_APP)
    list(FILTER APPS_C_SRCS EXCLUDE REGEX ".*[\\\\/]setting[\\\\/].*")
    list(FILTER APPS_CPP_SRCS EXCLUDE REGEX ".*[\\\\/]setting[\\\\/].*")
else()
    set(SETTINGS_REQUIRES esp_wifi espressif__esp_wifi_remote cloud_llm)
    set(SETTINGS_EMBED_TXTFILES ${APPS_DIR}/setting/ui/MiSans.ttf)
endif()

idf_component_register(
    SRCS ${APPS_C_SRCS} ${APPS_CPP_SRCS}
    INCLUDE_DIRS ${APPS_DIR}
    REQUIRES lvgl__lvgl esp_event nvs_flash esp_wifi espressif__esp_wifi_remote ${SETTINGS_REQUIRES} cloud_vision navigation_bridge esp_driver_jpeg esp_mm esp-brookesia wtdkp4c5_s1_board speech esp_video pedestrian_detect human_face_detect espressif__esp_lcd_touch_gt911
    EMBED_TXTFILES ${SETTINGS_EMBED_TXTFILES})

idf_component_get_property(LVGL_DIR lvgl__lvgl COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${LVGL_DIR}/src/extra/libs/freetype")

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
