idf_component_register(
    SRCS        "src/board.c"
                "src/board_led.c"
                "src/board_i2c.c"
    INCLUDE_DIRS "include"
    REQUIRES    esp_event nvs_flash esp_driver_i2c esp_driver_gpio
    PRIV_REQUIRES led_strip
)
