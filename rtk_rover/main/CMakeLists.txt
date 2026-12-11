# 2026-12-11 16:15 — created by Claude: main component; index.html embedded into the image.
idf_component_register(
    SRCS "app_main.c" "led.c" "gnss.c" "wifi_mgr.c" "dns_server.c" "web.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "www/index.html"
    PRIV_REQUIRES esp_driver_gpio esp_driver_uart esp_wifi esp_netif esp_event nvs_flash
                  esp_http_server app_update json lwip esp_timer
)
