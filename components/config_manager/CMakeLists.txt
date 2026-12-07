idf_component_register(
    SRCS "config_manager.c"
    INCLUDE_DIRS "include"
    REQUIRES
        esp_http_client
        nvs_flash
        espressif__cjson
        log
)
