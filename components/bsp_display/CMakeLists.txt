idf_component_register(
    SRCS
        "bsp_display.c"
        "bsp_display_test.c"
    INCLUDE_DIRS "include"
    # Public headers expose esp_lcd types and esp_err, so esp_lcd is a public requirement.
    REQUIRES esp_lcd
    PRIV_REQUIRES
        bsp_board
        driver
        esp_driver_gpio
        espressif__esp_lcd_ili9341
        esp_timer
        freertos
        heap
)
