# IDF's dependency scan runs in script mode, where CONFIGURE_DEPENDS is invalid.
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    file(GLOB CORE_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/core/*.c")
endif()
idf_component_register(
    SRCS main.c board.c wired.c radio.c radio_peer.c ${CORE_SOURCES}
    INCLUDE_DIRS "." "core"
    PRIV_REQUIRES esp_driver_gpio esp_driver_uart esp_driver_twai esp_driver_usb_serial_jtag
        esp_driver_rmt esp_timer esp_adc esp_wifi esp_event esp_netif nvs_flash
        esp_partition esp_hw_support esp_system mbedtls
)
