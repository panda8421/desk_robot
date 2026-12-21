idf_component_register(
    SRCS        "main.c"
    INCLUDE_DIRS ""
    REQUIRES    board console_cmd svc_gait
    PRIV_REQUIRES spi_flash
)
