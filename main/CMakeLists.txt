idf_component_register(
    SRCS        "main.c" "conversation.c"
    INCLUDE_DIRS ""
    REQUIRES    board common svc_status svc_pan_tilt svc_behavior svc_face svc_gait svc_command svc_wifi svc_audio svc_ai_chat evt_log diag console_cmd drv_xl9555 drv_es8388 drv_audio drv_display drv_camera
    PRIV_REQUIRES spi_flash
)
