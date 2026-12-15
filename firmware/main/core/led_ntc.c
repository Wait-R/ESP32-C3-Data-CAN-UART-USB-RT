/*
 * led_ntc.c - 人机交互：彩灯状态机、颜色计算、NTC 温度换算
 * 《需求规格说明书》§6.2 / §6.3
 */
#include "app_core.h"
#include <math.h>
#include <string.h>

/* ---------------- NTC ---------------- */

/* NTC 分压电压（mV）→ 摄氏温度。
 *
 * 硬件：+3V3 -- R_fixed --+-- NTC(NCP18XH103F03RB, 10k@25°C, B=3380) -- GND
 *       节点接 GPIO1 / ADC1_CH1
 * 所以节点电压 **越低 = NTC 阻值越小 = 温度越高**（这条关系很容易记反，
 * v0.1 的仿真断言就写反过一次）。
 *
 * R_fixed 由调用方传入，取值来自 cfg->ntc_r_fixed（用户可用 C3+NTCR= 改）。
 * 板子的默认设计值是 10 kΩ，但手焊常常只有别的阻值——用错阻值算出来的
 * 温度会整体偏移（22 kΩ 当 10 kΩ 用会偏高 22 °C），而且看起来"合理"，
 * 是最难发现的一类错误。
 *
 * 开路/短路（电压不在 (0, VREF) 区间内）返回 NaN 而不是 0：
 * 0°C 是合法温度，用 0 表示错误会污染低通滤波器的历史值。
 * 调用方必须用 `c == c` 判 NaN 后再喂滤波器。
 */
float ntc_mv_to_c(float mv, float r_fixed)
{
    /* 分压：3V3 -- R_fixed --+-- NTC -- GND，节点接 ADC
     * mv = VREF * R_ntc / (R_fixed + R_ntc)  =>  R_ntc = R_fixed * mv / (VREF - mv) */
    if (!(mv > 0.0f) || mv >= NTC_VREF_MV - 1.0f || !(r_fixed > 0.0f)) {
        return 0.0f / 0.0f;   /* NaN：开路、短路，或阻值未配置 */
    }
    float r_ntc = r_fixed * mv / (NTC_VREF_MV - mv);
    if (r_ntc <= 0.0f) {
        return 0.0f / 0.0f;
    }
    /* Steinhart-Hart 简化式（B 参数） */
    float inv_t = 1.0f / 298.15f + logf(r_ntc / NTC_R0) / NTC_BETA;
    float t_c = 1.0f / inv_t - 273.15f;
    return t_c;
}

uint16_t median_u16(uint16_t *v, size_t n)
{
    if (!n) {
        return 0;
    }
    /* 插入排序，n 最大 16，开销可忽略 */
    for (size_t i = 1; i < n; i++) {
        uint16_t key = v[i];
        size_t j = i;
        while (j > 0 && v[j - 1] > key) {
            v[j] = v[j - 1];
            j--;
        }
        v[j] = key;
    }
    return v[n / 2];
}

/* 取中位数而不是平均值：单次 ADC 采样偶尔会被 Wi-Fi 的射频脉冲打偏，
 * 平均值会被单个离群点拖走，中位数不会。16 个点里坏掉两三个也仍然准。 */
float ntc_median(const uint16_t *samples, size_t n)
{
    uint16_t tmp[32];
    if (!n || n > 32) {
        return 0.0f / 0.0f;
    }
    memcpy(tmp, samples, n * sizeof(uint16_t));
    return (float)median_u16(tmp, n);
}

/* 一阶低通：alpha 越大越跟手，越小越平滑。
 * 默认 0.2 意味着新值只占 20%，温度每 1 s 更新一次，
 * 折合 5 s 左右的时间常数——板子的热惯性远大于这个值，
 * 所以既能滤掉噪声，又不会显得迟滞。 */
float ntc_lowpass(float prev, float now, float alpha)
{
    /* 若 prev 还不是有效值，直接采纳 */
    if (!(prev == prev)) {
        return now;
    }
    return alpha * now + (1.0f - alpha) * prev;
}

/* ---------------- HSV → RGB ---------------- */

void hsv_to_rgb(float h, float s, float v, uint8_t rgb[3])
{
    if (h < 0.0f) {
        h = 0.0f;
    }
    h = fmodf(h, 360.0f);
    if (h < 0.0f) {
        h += 360.0f;
    }
    if (s < 0.0f) s = 0.0f;
    if (s > 1.0f) s = 1.0f;
    if (v < 0.0f) v = 0.0f;
    if (v > 1.0f) v = 1.0f;

    float c = v * s;
    float hp = h / 60.0f;
    float x = c * (1.0f - fabsf(fmodf(hp, 2.0f) - 1.0f));
    float r = 0, g = 0, b = 0;
    if (hp < 1.0f)      { r = c; g = x; b = 0; }
    else if (hp < 2.0f) { r = x; g = c; b = 0; }
    else if (hp < 3.0f) { r = 0; g = c; b = x; }
    else if (hp < 4.0f) { r = 0; g = x; b = c; }
    else if (hp < 5.0f) { r = x; g = 0; b = c; }
    else                { r = c; g = 0; b = x; }

    float m = v - c;
    float fr = (r + m) * 255.0f;
    float fg = (g + m) * 255.0f;
    float fb = (b + m) * 255.0f;
    rgb[0] = (uint8_t)(fr < 0 ? 0 : (fr > 255 ? 255 : (int)(fr + 0.5f)));
    rgb[1] = (uint8_t)(fg < 0 ? 0 : (fg > 255 ? 255 : (int)(fg + 0.5f)));
    rgb[2] = (uint8_t)(fb < 0 ? 0 : (fb > 255 ? 255 : (int)(fb + 0.5f)));
}

/* ---------------- 状态判定 ---------------- */

/* 六态判定。**顺序就是优先级**，不能重排：
 *   配置模式 > 配对中 > 未连接 > 已连接无流量 > 低速 > 高速
 *
 * 为什么配置模式排最前：用户在配置模式里改参数时，必须能从灯上一眼
 * 确认"我现在确实在配置模式"，否则改完发现没生效会怀疑是没进去。
 * 为什么配对排第二：配对是必须有人盯着灯看的操作（按键后等确认），
 * 这时候显示"未连接红闪"会误导用户以为按错了。
 */
/* 按速率算档位，带迟滞。
 *
 * 单阈值的问题：链路速率恰好压在阈值上时（比如 30 B/s 的心跳流量遇上
 * 50 B/s 的死区），滑动平均的抖动会让档位每帧翻一次，灯就成了跳色器。
 * 而且更常见的是"零星单帧"——一帧满长业务包 209 字节落进 1 秒窗口，
 * 平均值立刻超过 50 B/s，绿灯断电一秒变成彩盘再变回来。
 *
 * 这里改成双阈值：进档要高门槛，退档要低门槛。中间这段"迟滞带"里
 * 维持原状，于是只有真正的持续流量才会改变灯色。
 *
 * prev_tier 由调用方保存并回传（见 app.c 的 led_update）。
 * 它从 LED_RATE_IDLE 起步，所以冷启动时行为与纯阈值判断一致。
 */
led_rate_t led_rate_classify(float rate_Bps, uint8_t prev_tier)
{
    /* NaN 或负值一律当"没有数据"。ADC/统计偶尔会给出非法浮点，
     * 让它一路传进比较式会让两个分支都不成立，落到 FAST 上。 */
    if (!(rate_Bps > 0.0f)) {
        return LED_RATE_IDLE;
    }

    if (prev_tier == (uint8_t)LED_RATE_FAST) {
        /* 已经在高速档：跌破退出阈值才降级，避免在 15 KB/s 附近反复 */
        return (rate_Bps < RATE_FAST_EXIT_BPS) ? LED_RATE_SLOW : LED_RATE_FAST;
    }

    if (prev_tier == (uint8_t)LED_RATE_SLOW) {
        if (rate_Bps >= RATE_FAST_ENTER_BPS) {
            return LED_RATE_FAST;
        }
        /* 低速档的退出用的是低阈值：速率回落到 128 B/s 以下才认"安静" */
        return (rate_Bps < RATE_SLOW_EXIT_BPS) ? LED_RATE_IDLE : LED_RATE_SLOW;
    }

    /* 上一拍是 IDLE：必须越过更高的进入阈值才承认有流量 */
    if (rate_Bps >= RATE_FAST_ENTER_BPS) {
        return LED_RATE_FAST;
    }
    if (rate_Bps >= RATE_SLOW_ENTER_BPS) {
        return LED_RATE_SLOW;
    }
    return LED_RATE_IDLE;
}

/* 把"优先级"和"速率档位"合起来定最终显示状态。
 *
 * 注意 in->rate_tier 只在"已连接"这一支里起作用：配置模式、配对、
 * 未连接三种状态不关心速率，也不该因为速率高低被覆盖。
 */
led_state_t led_classify(const led_input_t *in)
{
    if (in->cfg_mode) {
        return LED_S_CFG;
    }
    if (in->pairing) {
        return LED_S_PAIR;
    }
    if (!in->linked) {
        return LED_S_DISCONN;
    }

    switch (led_rate_classify(in->rate_Bps, in->rate_tier)) {
    case LED_RATE_FAST:
        return LED_S_FAST;
    case LED_RATE_SLOW:
        return LED_S_SLOW;
    case LED_RATE_IDLE:
    default:
        return LED_S_IDLE;
    }
}

/* 按当前状态渲染一帧 RGB（GRB 顺序由平台层负责转换）。
 *
 * 所有动画都从 now_ms 直接算，不保存相位状态——这样函数是纯的，
 * 可以在 PC 上任意时刻采样断言，也不怕主循环抖动导致动画跑偏。
 * 代价是主循环必须保证 LED_REFRESH_MS（25 ms）左右的稳定节拍。
 */
void led_render(const led_input_t *in, uint32_t now_ms, uint8_t led_max,
                uint8_t rgb[3])
{
    led_state_t st = led_classify(in);
    float vmax = (float)led_max / 255.0f;

    rgb[0] = rgb[1] = rgb[2] = 0;

    switch (st) {
    case LED_S_CFG: {
        /* 黄 → 绿 → 蓝，各 400 ms */
        uint32_t slot = (now_ms / 400u) % 3u;
        float h = (slot == 0) ? 60.0f : (slot == 1 ? 120.0f : 240.0f);
        hsv_to_rgb(h, 1.0f, vmax, rgb);
        break;
    }
    case LED_S_PAIR: {
        /* 蓝色慢呼吸，1.2 s 周期：v 在 0.15~1.0 之间正弦变化 */
        float ph = (float)(now_ms % 1200u) / 1200.0f;
        float s = sinf(ph * 6.2831853f);
        float v = vmax * (0.575f + 0.425f * s);
        hsv_to_rgb(240.0f, 1.0f, v < 0 ? 0 : v, rgb);
        break;
    }
    case LED_S_DISCONN: {
        /* 红色闪烁：500 ms 亮 / 500 ms 灭 */
        if ((now_ms / 500u) % 2u == 0u) {
            rgb[0] = led_max;
        }
        break;
    }
    case LED_S_IDLE: {
        /* 绿色常亮 */
        rgb[1] = led_max;
        break;
    }
    case LED_S_SLOW:
    case LED_S_FAST: {
        /* 色盘遍历：慢 4 s/圈，快 0.8 s/圈 */
        uint32_t period = (st == LED_S_SLOW) ? 4000u : 800u;
        uint32_t steps = period / LED_REFRESH_MS;
        if (!steps) {
            steps = 1;
        }
        float h = (float)((now_ms / LED_REFRESH_MS) % steps) * (360.0f / (float)steps);
        hsv_to_rgb(h, 1.0f, vmax, rgb);
        break;
    }
    default:
        break;
    }
}
