/*
 * plat_uart.c - UART1 数据通路（GPIO4=RXD, GPIO5=TXD）
 *
 * 接收按"空闲间隔 或 累积 200 字节"切帧，空闲间隔 = 3.5 字符时间。
 * 不用 uart_set_rx_timeout：它的语义随芯片变化，这里改用读超时判空闲。
 */
#include "plat.h"
#include "plat_evt.h"
#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include <string.h>

#define UART_RX_BUF  2048
#define UART_TX_BUF  1024

static bool s_ready;
/* 事件队列满导致的丢字节计数；由主循环用 plat_uart_take_drops() 取走 */
static volatile uint32_t s_rx_drop;
static uint32_t s_baud;

esp_err_t plat_uart_init(uint32_t baud)
{
    s_baud = baud ? baud : CFG_DEF_BAUD;
    uart_config_t uc = {
        .baud_rate = (int)s_baud,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 0,
        .rx_glitch_filt_thresh = 0,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t e = uart_driver_install(UART_PORT_TRAFFIC, UART_RX_BUF, UART_TX_BUF,
                                      0, NULL, 0);
    if (e != ESP_OK) {
        return e;
    }
    e = uart_param_config(UART_PORT_TRAFFIC, &uc);
    if (e != ESP_OK) {
        return e;
    }
    e = uart_set_pin(UART_PORT_TRAFFIC, PIN_UART1_TXD, PIN_UART1_RXD,
                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (e != ESP_OK) {
        return e;
    }
    s_ready = true;
    return ESP_OK;
}

void plat_uart_reconf(uint32_t baud)
{
    if (!s_ready || !baud) {
        return;
    }
    s_baud = baud;
    uart_config_t uc = {
        .baud_rate = (int)baud,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 0,
        .rx_glitch_filt_thresh = 0,
        .source_clk = UART_SCLK_DEFAULT,
    };
    (void)uart_wait_tx_done(UART_PORT_TRAFFIC, pdMS_TO_TICKS(50));
    (void)uart_param_config(UART_PORT_TRAFFIC, &uc);
    (void)uart_flush_input(UART_PORT_TRAFFIC);
}

/* app_env_t 回调 */
int plat_uart_write(const uint8_t *data, size_t len, void *ud)
{
    (void)ud;
    if (!s_ready || !len) {
        return 0;
    }
    int n = uart_write_bytes(UART_PORT_TRAFFIC, data, len);
    return (n < 0) ? -1 : n;
}

/* 数据接收任务：只把字节搬进事件队列，绝不直接调 app_*
 * （core 不是线程安全的，只能由主循环调用） */
static void task_uart_rx(void *arg)
{
    (void)arg;
    uint8_t buf[256];
    /* 读超时取 3.5 字符时间的上限（毫秒），让 seg_poll 有节拍 */
    const TickType_t wait = pdMS_TO_TICKS(10);
    for (;;) {
        int n = uart_read_bytes(UART_PORT_TRAFFIC, buf, sizeof(buf), wait);
        if (n > 0) {
            /* 事件队列满 = 主循环来不及消费。这里没有更好的办法：
             * UART 的硬件 FIFO 只有 128 字节、驱动环形缓冲 2048 字节，
             * 阻塞等待反而会把驱动缓冲也堵死，丢得更多。
             * 所以记一笔账（原子累加，主循环用 plat_uart_take_drops() 取走），
             * 至少让 C3+JSON? 的 cnt.rxfrm/cnt.drop 能反映出来。 */
            if (!plat_evt_post_uart(buf, (size_t)n)) {
                __atomic_add_fetch(&s_rx_drop, (uint32_t)n, __ATOMIC_RELAXED);
            }
        }
        /* 无论有没有数据都唤醒主循环：seg_poll 要靠节拍判断"空闲已到" */
        plat_kick();
    }
}

uint32_t plat_uart_take_drops(void)
{
    return __atomic_exchange_n(&s_rx_drop, 0u, __ATOMIC_RELAXED);
}

void plat_uart_start_task(void)
{
    xTaskCreate(task_uart_rx, "uart1_rx", 3072, NULL, 8, NULL);
}
