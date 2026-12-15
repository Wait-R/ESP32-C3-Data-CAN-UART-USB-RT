idf_component_register(
    SRCS
        "core/cfg.c"
        "core/rb.c"
        "core/route.c"
        "core/led_ntc.c"
        "core/link.c"
        "core/at.c"
        "core/app.c"
        "idf/main.c"
        "idf/plat.c"
        "idf/plat_evt.c"
        "idf/plat_uart.c"
        "idf/plat_can.c"
        "idf/plat_usb.c"
        "idf/plat_radio.c"
        "idf/plat_led.c"
        "idf/plat_adc.c"
        "idf/plat_nvs.c"
        "idf/plat_key.c"
    INCLUDE_DIRS
        "core"
        "idf"
    REQUIRES
        driver
        esp_driver_uart
        esp_driver_twai
        esp_driver_rmt
        esp_driver_usb_serial_jtag
        esp_driver_gpio
        esp_adc
        esp_wifi
        esp_event
        esp_netif
        nvs_flash
        esp_timer
)

# esp_now 不是独立组件，它在 esp_wifi 里；不要出现在 REQUIRES 中。

# IDF 6.1 把 driver/twai.h（旧 TWAI 驱动）标成了 deprecated，
# 头文件里有 #warning，而 IDF 默认把 cpp 警告当错误。旧 API 在 6.1 里功能完整，
# 而且它的"超时时间必填"语义正好是我们需要的，所以这里只压掉这一条警告。
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error=cpp)
