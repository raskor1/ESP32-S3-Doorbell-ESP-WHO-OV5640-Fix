idf_component_register(SRCS "main.c" "font_ru_24.c" "font_clock.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES esp_wifi nvs_flash esp_http_server esp_event esp_netif esp_http_client esp_jpeg
                       REQUIRES
                       bsp_extra
                       esp_lcd
                       espressif__esp32_p4_function_ev_board
                       nvs_flash
                       esp_lcd_touch_gt911
                       esp_lcd_touch
                       esp_wifi_remote
                       esp_hosted
                       esp_video
                       esp_driver_cam
                       esp_cam_sensor
                       esp_sccb_intf
                       esp_hw_support
                       mbedtls  # <--- ДОБАВИЛИ
)