idf_component_register(
    SRCS        "src/drv_pca9685.c"
    INCLUDE_DIRS "include"
    REQUIRES    driver
    PRIV_REQUIRES board console_cmd
)
