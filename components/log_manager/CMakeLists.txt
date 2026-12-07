idf_component_register(
    SRCS "log_manager.c"
    INCLUDE_DIRS "include"
    REQUIRES
        esp_http_client
        esp_netif
        esp_timer
        espressif__cjson
        log
        freertos
)
