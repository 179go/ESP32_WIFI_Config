idf_component_register(SRCS "main.c"
                       "uart_bus.c"
                       "wifi_mgr.c"
                       "web_portal.c"
                       "net_check.c"
                    PRIV_REQUIRES nvs_flash esp_wifi esp_event esp_netif esp_http_server spiffs esp_driver_uart json lwip wpa_supplicant
                    INCLUDE_DIRS ".")

spiffs_create_partition_image(storage "${CMAKE_CURRENT_LIST_DIR}/../storage" FLASH_IN_PROJECT)
