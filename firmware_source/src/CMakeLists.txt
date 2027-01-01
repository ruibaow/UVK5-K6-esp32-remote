idf_component_register(
    SRCS
        "aprs_vendor/aprs/passcode.cpp"
        "aprs_vendor/net/aprs_is.cpp"
        "app_core.cpp"
        "audio_io_s3.cpp"
        "https_server.cpp"
        "main.cpp"
        "radio_driver.cpp"
        "recorder.cpp"
        "uvk5_proto.cpp"
        "web_server.cpp"
        "wifi_portal.cpp"
        "webrtc_app.cpp"
        "webrtc_bridge.c"
    INCLUDE_DIRS "." "generated" "aprs_vendor"
    REQUIRES esp_peer esp_libsrtp esp_audio_codec esp_driver_gpio esp_driver_uart esp_driver_i2c
             esp_driver_i2s esp_wifi esp_netif esp_event nvs_flash esp_timer
             mbedtls esp-tls esp_http_server json esp_psram
             espressif__mdns joltwallet__littlefs
)
