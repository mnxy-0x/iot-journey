idf_component_register(SRCS "main.c" "dht.c"
                    INCLUDE_DIRS "."
    REQUIRES esp_driver_rmt esp_driver_gpio esp_timer esp_rom esp_event esp_netif esp_wifi nvs_flash mqtt)