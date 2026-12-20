idf_component_register(SRCS "main.c" "status_led.c" INCLUDE_DIRS "."
                       REQUIRES esp_driver_i2s esp_driver_gpio esp_driver_rmt esp_psram spi_flash esp_timer)
