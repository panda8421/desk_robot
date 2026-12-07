idf_component_register(
    SRCS        "src/svc_command.c"
    INCLUDE_DIRS "include"
    REQUIRES    common svc_gait svc_audio
    PRIV_REQUIRES console_cmd esp_timer
)
