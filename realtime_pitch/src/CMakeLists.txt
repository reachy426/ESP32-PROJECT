idf_component_register(SRCS "main.c" "pitch.c" "path.c" "protect.c" "acoustic.c" "music.c" INCLUDE_DIRS "."
                       REQUIRES esp_driver_i2s esp_driver_gpio esp_driver_uart esp_timer)
