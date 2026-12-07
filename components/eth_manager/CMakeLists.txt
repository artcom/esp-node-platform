idf_component_register(
    SRCS "eth_manager.c"
    INCLUDE_DIRS "include"
    REQUIRES
        esp_eth
        esp_netif
        esp_event
        esp_driver_gpio
        espressif__lan87xx
        log
)
