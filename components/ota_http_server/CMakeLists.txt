idf_component_register(
    SRCS "ota_http_server.c"
    INCLUDE_DIRS "include"
    REQUIRES
        app_update
        esp_app_format
        esp_http_server
        espressif__cjson
        ota_manager
        log
        log_manager
        node_provisioning
        freertos
)
