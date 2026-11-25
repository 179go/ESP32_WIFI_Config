idf_component_register(SRCS "mqtt_service.c" "power_monitor.c" "time_service.c" "device_config.c" "main.c"
                       "uart_bus.c"
                       "wifi_mgr.c"
                       "web_portal.c"
                       "net_check.c"
                    PRIV_REQUIRES nvs_flash esp_wifi esp_event esp_netif esp_http_server spiffs esp_driver_uart esp_timer json lwip wpa_supplicant mqtt
                    INCLUDE_DIRS ".")

spiffs_create_partition_image(storage "${CMAKE_CURRENT_LIST_DIR}/../storage" FLASH_IN_PROJECT)
