idf_component_register(
    SRCS yolo_vehicle_debug.cpp
    INCLUDE_DIRS include
    REQUIRES espressif__coco_detect esp_timer freertos heap log speech)
