idf_component_register(
    SRCS "mqtt_manager.c"
    INCLUDE_DIRS "include"
    REQUIRES
        espressif__mqtt
        esp_event
        freertos
        log
        espressif__cjson
)
