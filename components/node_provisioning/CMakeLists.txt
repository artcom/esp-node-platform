idf_component_register(
    SRCS "node_provisioning.c"
    INCLUDE_DIRS "include"
    REQUIRES
        esp_hw_support
        esp_netif
        eth_manager
        log
        nvs_flash
)
