idf_component_register(
    SRCS yolo_vehicle_debug.cpp
    INCLUDE_DIRS include
    REQUIRES pedestrian_detect esp_timer freertos heap log speech runtime_gate runtime_metrics)
