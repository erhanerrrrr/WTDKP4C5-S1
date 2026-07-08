idf_component_register(
    SRCS "voice_assistant.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer voice_input speech
)
