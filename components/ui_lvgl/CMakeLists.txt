idf_component_register(
    SRCS
        "ui_lvgl.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common
    PRIV_REQUIRES
        bsp_board
        bsp_display
        bsp_touch
        esp_timer
        freertos
        heap
        lvgl__lvgl
)
