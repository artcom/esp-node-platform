idf_component_register(SRCS "main.c"
                    REQUIRES eth_manager mqtt_manager config_manager log_manager ota_manager ota_http_server node_provisioning)
