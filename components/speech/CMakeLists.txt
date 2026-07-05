idf_component_register(
    SRCS "speech_player.c" "speech_semantics.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_i2s esp_driver_gpio esp_timer
    EMBED_FILES "assets/hello_world.wav"
)
