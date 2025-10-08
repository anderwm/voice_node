idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_websocket_client
        mqtt
        esp_wifi
        esp_netif
        nvs_flash
        driver
    PRIV_REQUIRES
        esp_driver_i2s
)

