idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES nvs_flash esp_wifi esp_event esp_netif mqtt esp_https_ota
             app_update esp_http_client esp_driver_gpio esp_driver_ledc
             esp_timer json esp_rom
    EMBED_TXTFILES
        "certs/ca.crt"
        "certs/node-01.crt"
        "certs/node-01.key"
)
