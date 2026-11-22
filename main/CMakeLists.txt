idf_component_register(SRCS "hello_world_main.c"
                    PRIV_REQUIRES spi_flash nvs_flash esp_wifi esp_event esp_netif esp_http_server spiffs
                    INCLUDE_DIRS ".")

spiffs_create_partition_image(storage "${CMAKE_CURRENT_LIST_DIR}/../storage" FLASH_IN_PROJECT)
