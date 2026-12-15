/*
 * plat_led.c - WS2812B 驱动（裸 RMT bytes encoder）
 *
 * 不依赖 espressif/led_strip 组件（本机没有组件缓存，会要求联网下载）。
 * WS2812B 时序：T0H=0.3us/T0L=0.9us，T1H=0.9us/T1L=0.3us，复位 >=280us。
 * RMT 分辨率取 10 MHz => 1 tick = 0.1us，于是 0.3us=3 tick，0.9us=9 tick。
 * 每颗灯 24 bit，GRB 顺序，MSB 先出。
 */
#include "plat.h"
#include "driver/rmt_tx.h"
#include "esp_attr.h"
#include <string.h>

/* 10 MHz => 0.1 us / tick */
#define LED_RESOLUTION_HZ  10000000u
#define LED_T0H_TICKS      3
#define LED_T0L_TICKS      9
#define LED_T1H_TICKS      9
#define LED_T1L_TICKS      3

static rmt_channel_handle_t s_chan;
static rmt_encoder_handle_t s_enc;
static bool s_ready;

static esp_err_t led_hw_init(void)
{
    rmt_tx_channel_config_t tc = {
        .gpio_num = (gpio_num_t)PIN_LED,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = LED_RESOLUTION_HZ,
        /* 24 bit 一个灯，一块内存足够；注意 RMT 必须 with_dma=false（硬件文档 12.3） */
        .mem_block_symbols = 48,
        .trans_queue_depth = 4,
        .intr_priority = 0,
        .flags = { .with_dma = 0, .invert_out = 0, .allow_pd = 0, .init_level = 0 },
    };
    esp_err_t e = rmt_new_tx_channel(&tc, &s_chan);
    if (e != ESP_OK) {
        return e;
    }

    rmt_bytes_encoder_config_t bc = {
        .bit0 = { .level0 = 1, .duration0 = LED_T0H_TICKS,
                  .level1 = 0, .duration1 = LED_T0L_TICKS },
        .bit1 = { .level0 = 1, .duration0 = LED_T1H_TICKS,
                  .level1 = 0, .duration1 = LED_T1L_TICKS },
        .flags = { .msb_first = 1 },
    };
    e = rmt_new_bytes_encoder(&bc, &s_enc);
    if (e != ESP_OK) {
        return e;
    }
    e = rmt_enable(s_chan);
    if (e != ESP_OK) {
        return e;
    }
    s_ready = true;
    return ESP_OK;
}

esp_err_t plat_led_init(void)
{
    esp_err_t e = led_hw_init();
    if (e == ESP_OK) {
        const uint8_t off[3] = { 0, 0, 0 };
        plat_led_write(off);
    }
    return e;
}

void plat_led_write(const uint8_t rgb[3])
{
    if (!s_ready || !rgb) {
        return;
    }
    /* WS2812B 顺序是 GRB。
     *
     * 用 static 而不是栈上缓冲：rmt_transmit() 对 payload 是**异步引用**的，
     * 它把数据排进 RMT 硬件队列之后才去取字节。下面 wait_all_done 只等 2ms，
     * 真超时了栈帧就销毁了——若硬件此刻还在读这块内存，灯会闪出乱码
     * （而且这种乱码是偶发的，极难归因）。改 static 之后，超时也最多是
     * "这一帧的颜色被下一帧覆盖"，不会读到已释放的栈。 */
    static uint8_t grb[3];
    grb[0] = rgb[1];
    grb[1] = rgb[0];
    grb[2] = rgb[2];

    /* config 参数**不能传 NULL**。
     *
     * ESP-IDF 的 rmt_transmit() 第一行就是
     *   ESP_RETURN_ON_FALSE(channel && encoder && payload && payload_bytes && config,
     *                       ESP_ERR_INVALID_ARG, ...)
     * 传 NULL 会直接返回 ESP_ERR_INVALID_ARG，一个字节都发不出去。
     * 这个错误曾被 `return;` 静默吞掉，表现就是"板子跑得好好的，灯就是不亮"。
     * 下面这个结构体的零值正是我们要的：loop_count=0（不循环）、
     * eot_level=0（发完把线拉低）、queue_nonblocking=0（队列满时阻塞等待）。 */
    const rmt_transmit_config_t tc = {
        .loop_count = 0,
        .flags = { .eot_level = 0, .queue_nonblocking = 0 },
    };
    esp_err_t e = rmt_transmit(s_chan, s_enc, grb, sizeof(grb), &tc);
    if (e != ESP_OK) {
        return;
    }
    /* 等这一帧发完再返回，否则连续两次刷新会互相覆盖。
     * 24 bit × 1.25us ≈ 30us，加复位 280us，一共不到 0.4ms，
     * 所以正常情况这里几乎立刻返回。
     *
     * 超时只给 2ms 而不是 20ms：本函数是在主循环里调的（每 25ms 一次），
     * 一旦 RMT 通道因为 trans_queue_depth 积压而真的卡住，20ms 的等待
     * 会把主循环节拍从 20ms 顶到 40ms——那会同时击穿链路吞吐
     * （link_pump 每拍只发一帧）和 UART 的 3.5 字符切帧精度。
     * 宁可这一帧灯不刷新（下一拍还会再来），也不能拖住主循环。 */
    (void)rmt_tx_wait_all_done(s_chan, 2);
}
