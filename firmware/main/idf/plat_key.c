/*
 * plat_key.c - 配对按键（GPIO0，低有效，外部 10k 上拉 + 100nF）
 *
 * 只有两个动作（需求 §1：按键仅用于配对）：
 *   短按 < 1 s  ：发起配对
 *   长按 ≥ 5 s  ：清除对端并重新进入配对
 * 消抖 20 ms。这里的阈值只用来区分短按/长按，不参与别的功能。
 */
#include "plat.h"
#include "plat_evt.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

#define KEY_SHORT_MS   1000u
#define KEY_LONG_MS    5000u
#define KEY_POLL_MS    10u
#define KEY_DEBOUNCE_MS  20u

esp_err_t plat_key_init(void)
{
    gpio_config_t ic = {
        .pin_bit_mask = 1ull << PIN_PAIR_KEY,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,      /* 板上已有 10k，双保险 */
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    return gpio_config(&ic);
}

static void task_key(void *arg)
{
    (void)arg;
    bool     down = false;        /* 已确认按下 */
    uint32_t t_down = 0;
    bool     reported = false;    /* 长按已上报，松手不再报短按 */

    for (;;) {
        /* 低电平 = 按下 */
        bool level_down = (gpio_get_level((gpio_num_t)PIN_PAIR_KEY) == 0);
        uint32_t now = plat_now_ms();

        if (!down) {
            if (level_down) {
                /* 先做消抖：连续 20 ms 都是低才算真的按下 */
                vTaskDelay(pdMS_TO_TICKS(KEY_DEBOUNCE_MS));
                if (gpio_get_level((gpio_num_t)PIN_PAIR_KEY) == 0) {
                    down = true;
                    reported = false;
                    t_down = plat_now_ms();
                }
            }
        } else {
            uint32_t held = now - t_down;
            if (level_down && !reported && held >= KEY_LONG_MS) {
                /* 按住满 5 s 立刻上报，不必等松手 */
                plat_evt_t e;
                memset(&e, 0, sizeof(e));
                e.type = EVT_KEY;
                e.aux = APP_KEY_LONG;
                (void)plat_evt_post(&e);
                reported = true;
            } else if (!level_down) {
                down = false;
                if (!reported && held < KEY_SHORT_MS) {
                    plat_evt_t e;
                    memset(&e, 0, sizeof(e));
                    e.type = EVT_KEY;
                    e.aux = APP_KEY_SHORT;
                    (void)plat_evt_post(&e);
                }
            }
        }
        plat_kick();
        vTaskDelay(pdMS_TO_TICKS(KEY_POLL_MS));
    }
}

void plat_key_start_task(void)
{
    xTaskCreate(task_key, "key", 2560, NULL, 4, NULL);
}
