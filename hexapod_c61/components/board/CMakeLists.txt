idf_component_register(
    SRCS        "src/board.c"
                "src/board_led.c"
    INCLUDE_DIRS "include"
    REQUIRES    esp_event nvs_flash
    PRIV_REQUIRES led_strip
)
