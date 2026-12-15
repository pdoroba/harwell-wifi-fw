idf_component_register(SRCS "main.c" "proto.c" "portal.c"
                       INCLUDE_DIRS "."
                       REQUIRES esp_wifi esp_netif esp_event nvs_flash esp_driver_uart
                                esp_http_client esp_http_server lwip mbedtls esp_timer spi_flash esp_hw_support)
