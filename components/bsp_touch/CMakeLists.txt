idf_component_register(
    SRCS "bsp_touch.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common
    PRIV_REQUIRES
        bsp_board
        esp_adc
        esp_driver_gpio
        esp_rom
        freertos
        nvs_flash
)
