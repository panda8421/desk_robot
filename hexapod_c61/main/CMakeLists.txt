idf_component_register(
    SRCS        "main.c"
    INCLUDE_DIRS ""
    REQUIRES    board console_cmd drv_display drv_pca9685 svc_gait
    PRIV_REQUIRES spi_flash
)
