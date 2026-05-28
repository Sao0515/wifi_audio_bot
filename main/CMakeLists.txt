idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       REQUIRES esp_websocket_client esp-tls esp_driver_gpio esp_driver_i2s esp_wifi nvs_flash esp_event esp_netif mbedtls micro-opus)