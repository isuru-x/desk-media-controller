idf_component_register(
    SRCS "media_sync.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common esp_http_server
    PRIV_REQUIRES
        freertos
        heap
        json
        lwip
        wifi_ota
)
