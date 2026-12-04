idf_component_register(SRCS "main.c" "board.c" "voice_io.c" "music.c" "connections.c" "network_ui.c" "storage.c"
    "voice_key.c" "deepseek.c" "talk.c" "net_history.c" "flac_decoder.c" "idle_movie.c" "mp4_player.c" "ui_style.c"
    "reply_echo.c" "yueta.c" "yueta_ui.c" "battery.c" "power_settings.c" "device_settings.c" "device_tools.c" "weather.c" "weather_places.c" "weather_cards.c" "file_manager.c" "wake_word.c" "tdq5/tdq5.c" "tdq5/miot_spec.c" "tdq5/miot_crypto.c"
    INCLUDE_DIRS "." EMBED_FILES "startup.rgb565" "voice_font.bin"
    PRIV_REQUIRES esp_adc esp_driver_gpio esp_driver_ledc esp_driver_spi esp_driver_i2c esp_driver_i2s esp_lcd esp_psram
                  esp_wifi esp_netif esp_event esp_timer nvs_flash bt fatfs sdmmc esp_driver_sdmmc mbedtls esp_http_client)

# Tight color conversion and stripe copies run for every displayed MP4 pixel.
set_source_files_properties(mp4_player.c PROPERTIES COMPILE_OPTIONS "-O2")
