/**
 * @file board.c
 * @brief 板载按键、RGB 状态灯和 NTC 温度采样的驱动适配。
 *
 * 硬件映射：按键 GPIO0（低有效、内部上拉），单颗可寻址 RGB 灯 GPIO10
 * （RMT 10 MHz，GRB 高字节优先），NTC 分压接 ADC1 通道 1（GPIO1）。
 * 本文件只做硬件读写和去抖/滤波，业务判断全部交给核心层的 c3_key() 和
 * c3_temperature()。
 */
#ifndef C3_BOARD_TEST
#include "platform.h"

#include "driver/gpio.h"
#include "driver/rmt_tx.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"

#define BUTTON GPIO_NUM_0
#define LED GPIO_NUM_10
#define NTC ADC_CHANNEL_1  // ADC1 on GPIO1

static adc_oneshot_unit_handle_t adc;
static adc_cali_handle_t calibration;
static rmt_channel_handle_t strip;
static rmt_encoder_handle_t encoder;

/**
 * @brief 驱动单颗可寻址 RGB 状态灯。
 *
 * 颜色按 GRB 顺序、每通道 MSB 优先发送 24 位；每位由 9/3 个 10 MHz RMT
 * tick 的高电平宽度表示 1/0，位周期 12 tick，最后附加低电平复位段。
 * 使用单缓冲区异步发送，若上一帧尚未完成则直接跳过本次更新，避免覆盖
 * 驱动仍在读取的静态符号数组。颜色未变化时不重复发送。
 * @param r 红色通道 0～255。
 * @param g 绿色通道 0～255。
 * @param b 蓝色通道 0～255。
 */
void board_led(uint8_t r, uint8_t g, uint8_t b)
{
    // One addressable LED, GRB MSB first. RMT reads the payload asynchronously.
    static rmt_symbol_word_t symbols[25];
    static uint32_t previous = UINT32_MAX;
    uint32_t color = (uint32_t)g << 16 | (uint32_t)r << 8 | b;
    if (color == previous || rmt_tx_wait_all_done(strip, 0) != ESP_OK) {
        return;
    }
    for (unsigned i = 0; i < 24; ++i) {
        unsigned high = color & (1u << (23 - i)) ? 9 : 3;
        symbols[i] = (rmt_symbol_word_t){.level0 = 1, .duration0 = high, .duration1 = 12 - high};
    }
    symbols[24] = (rmt_symbol_word_t){.duration0 = 1500, .duration1 = 1500};
    const rmt_transmit_config_t tx = {.flags.queue_nonblocking = true};
    if (rmt_transmit(strip, encoder, symbols, sizeof symbols, &tx) == ESP_OK) {
        previous = color;
    }
}

/**
 * @brief 初始化板载 LED、按键和 NTC ADC。
 *
 * RMT 使用 10 MHz 分辨率和深度 1 的发送队列；ADC1 使用 12 dB 衰减、
 * 12 位宽度和曲线拟合校准。初始化完成后先显示一帧低亮度白色。
 */
void board_init(void)
{
    const rmt_tx_channel_config_t rmt = {
        .gpio_num = LED, .clk_src = RMT_CLK_SRC_DEFAULT, .resolution_hz = 10000000,
        .mem_block_symbols = 96, .trans_queue_depth = 1,
    };
    const rmt_copy_encoder_config_t copy = {};
    ESP_ERROR_CHECK(rmt_new_tx_channel(&rmt, &strip));
    ESP_ERROR_CHECK(rmt_new_copy_encoder(&copy, &encoder));
    ESP_ERROR_CHECK(rmt_enable(strip));
    board_led(32, 32, 32);

    const gpio_config_t key = {
        .pin_bit_mask = 1ULL << BUTTON, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&key));
    const adc_oneshot_unit_init_cfg_t unit = {.unit_id = ADC_UNIT_1};
    const adc_oneshot_chan_cfg_t chan = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
    const adc_cali_curve_fitting_config_t curve = {
        .unit_id = unit.unit_id, .chan = NTC, .atten = chan.atten, .bitwidth = chan.bitwidth,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit, &adc));
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc, NTC, &chan));
    ESP_ERROR_CHECK(adc_cali_create_scheme_curve_fitting(&curve, &calibration));
}
#endif

/**
 * @brief 采样 NTC 电压并上报核心。
 *
 * 连续读取 9 次 ADC 并做插入排序取中值，抑制偶发尖峰。C3 的 12 位满量程
 * 对应关系存在歧义，因此原始值 raw≤4 或 raw≥4090 时分别直接视为 0 mV 和
 * 3300 mV（对应短路/开路），其余使用校准值。读取或校准失败上报接口错误。
 * @param now 当前毫秒时间戳。
 */
static void sample_ntc(uint32_t now)
{
    int samples[9], raw, mv;
    for (int i = 0; i < 9; ++i) {
        if (adc_oneshot_read(adc, NTC, &raw) != ESP_OK) {
            c3_temperature_fault(now);
            return;
        }
        int j = i;
        while (j && samples[j - 1] > raw) {
            samples[j] = samples[j - 1];
            --j;
        }
        samples[j] = raw;
    }
    raw = samples[4];
    // Full-scale is ambiguous on C3. Flag saturation even if calibration clips below 3.3 V.
    if (raw >= 4090) {
        mv = 3300;
    } else if (raw <= 4) {
        mv = 0;
    } else if (adc_cali_raw_to_voltage(calibration, raw, &mv) != ESP_OK) {
        c3_temperature_fault(now);
        return;
    }
    c3_temperature(mv, now);
}

/**
 * @brief 轮询按键和 NTC 采样。
 *
 * NTC 首次及之后每 250 ms 采样一次。按键每 5 ms 读取一次，原始电平变化
 * 后需稳定 25 ms 才生效（按下和松开均去抖）；按住期间每 25 ms 上报一次
 * 持续时长，使核心能够更新灯光并识别 5 秒/10 秒长按。
 * @param now 当前毫秒时间戳。
 */
void board_poll(uint32_t now)
{
    static uint32_t last_sample, last_key, changed, pressed, reported;
    static bool sampled, raw, down;
    if (!sampled || now - last_sample >= C3_NTC_SAMPLE_MS) {
        sampled = true;
        last_sample = now;
        sample_ntc(now);
    }
    if (now - last_key < 5) {
        return;
    }
    last_key = now;
    bool level = gpio_get_level(BUTTON) == 0;
    if (level != raw) {
        raw = level;
        changed = now;
    }
    if (raw != down && now - changed >= 25) {
        down = raw;
        if (down) {
            pressed = now;
        }
        reported = now;
        c3_key(down, now - pressed, now);
    } else if (down && now - reported >= 25) {
        reported = now;
        c3_key(true, now - pressed, now);
    }
}
