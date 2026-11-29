idf_component_register(
    SRCS        "src/svc_command.c"
    INCLUDE_DIRS "include"
    REQUIRES    common svc_gait
    PRIV_REQUIRES console_cmd esp_timer
)
