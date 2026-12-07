idf_component_register(
    SRCS "wifi_ota.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common esp_http_server
    PRIV_REQUIRES
        app_update
        esp_event
        esp_netif
        esp_timer
        esp_wifi
        freertos
        heap
        json
        lwip
        nvs_flash
)
