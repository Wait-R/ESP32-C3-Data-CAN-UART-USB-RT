/*
 * plat_usb.c - USB-Serial-JTAG 数据通路（仅接收机使用，发射机不开）
 *
 * ESP32-C3 没有 USB OTG，USB 口是固定功能的 CDC-ACM。
 * tx/rx 缓冲默认各 256 字节，太小，这里调到 4096。
 * 切帧按"空闲 3 ms 或累积 200 字节"，由 core 的 seg_t 完成。
 */
#include "plat.h"
#include "plat_evt.h"
#include "driver/usb_serial_jtag.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

#define USB_BUF_SIZE 4096

static bool s_ready;
/* 事件队列满导致丢掉的字节数（接收任务原子累加，主循环取走） */
static volatile uint32_t s_rx_drop;

esp_err_t plat_usb_init(void)
{
    usb_serial_jtag_driver_config_t uc;
    uc.tx_buffer_size = USB_BUF_SIZE;
    uc.rx_buffer_size = USB_BUF_SIZE;
    esp_err_t e = usb_serial_jtag_driver_install(&uc);
    if (e != ESP_OK) {
        return e;
    }
    s_ready = true;
    return ESP_OK;
}

void plat_usb_stop(void)
{
    if (s_ready) {
        (void)usb_serial_jtag_driver_uninstall();
        s_ready = false;
    }
}

/* app_env_t 回调 */
int plat_usb_write(const uint8_t *data, size_t len, void *ud)
{
    (void)ud;
    if (!s_ready || !len) {
        return 0;
    }
    /* 主机侧没打开串口时（USB-CDC 的 DTR 未置位），write_bytes 会一直
     * 返回 0——驱动把数据塞不进端点。这时如果照旧逐条调用，
     * core 的 flush_out 会把每一条记录都当成"写失败"丢掉并累加
     * usb_out_err，而用户在 PC 上看到的是"设备活着但一个字节都没有"。
     *
     * 所以先探一次连接状态：未连接就直接回 0，让 core 走它自己的
     * "这个口现在不可写"分支——数据留在环缓冲里，等主机打开串口
     * 之后还能补发出去，而不是被逐条丢光。 */
    if (!usb_serial_jtag_is_connected()) {
        return 0;
    }
    int n = usb_serial_jtag_write_bytes(data, len, pdMS_TO_TICKS(20));
    return (n < 0) ? -1 : n;
}

static void task_usb_rx(void *arg)
{
    (void)arg;
    uint8_t buf[256];
    for (;;) {
        int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), pdMS_TO_TICKS(3));
        if (n > 0) {
            if (!plat_evt_post_usb(buf, (size_t)n)) {
                /* 队列满：不阻塞重试。USB 是全速 CDC，主机侧还会重发；
                 * 阻塞在这里只会让驱动 rx 缓冲（4096）更快溢出。 */
                __atomic_add_fetch(&s_rx_drop, (uint32_t)n, __ATOMIC_RELAXED);
            }
        }
        /* 3 ms 超时既是"空闲"判据，也是主循环的节拍 */
        plat_kick();
    }
}

uint32_t plat_usb_take_drops(void)
{
    return __atomic_exchange_n(&s_rx_drop, 0u, __ATOMIC_RELAXED);
}

void plat_usb_start_task(void)
{
    xTaskCreate(task_usb_rx, "usb_rx", 3072, NULL, 8, NULL);
}
