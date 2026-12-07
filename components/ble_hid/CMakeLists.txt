idf_component_register(
    SRCS
        "ble_hid.c"
        "ble_ams.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common
    PRIV_REQUIRES
        bt
        esp_timer
        freertos
        nvs_flash
)
