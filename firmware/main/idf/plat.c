/*
 * plat.c - 平台胶合：全局实例、环缓冲内存、app_env_t 回调、时钟
 *
 * 这里只做"接线"，具体驱动在 plat_uart/plat_can/plat_usb/plat_radio/
 * plat_led/plat_adc/plat_key/plat_nvs 里。
 */
#include "plat.h"
#include "plat_evt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_random.h"
#include <string.h>

app_t g_app;

/* ------------------------------------------------------------------ */
/* 环缓冲内存：全静态，避免运行时碎片                                   */
/*                                                                     */
/* 按"槽位"分配而不是按端口号分配：PORT_CAN/UART/USB 恰好占 3 个槽，    */
/* 每个槽里前 16 KB 是入缓冲、后 8 KB 是出缓冲。                        */
/*   TX 只用 CAN+UART 两路： (16384+8192)*2 = 48 KB                     */
/*   RX 三路全用：           (16384+8192)*3 = 72 KB                     */
/* 静态数组只能按最坏情况（72 KB）占，但比按 PORT_COUNT=4 分配省 24 KB。*/
/* ------------------------------------------------------------------ */
#define RB_SLOT_BYTES (APP_RB_IN_BYTES + APP_RB_OUT_BYTES)
static uint8_t s_rb_mem[3][RB_SLOT_BYTES];

/* 主循环任务句柄，plat_kick() 用它把主循环从阻塞里叫醒 */
static TaskHandle_t s_main_task;

/* ------------------------------------------------------------------ */
/* 时钟 / 唤醒 / 重启                                                  */
/* ------------------------------------------------------------------ */
uint32_t plat_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

void plat_kick(void)
{
    if (s_main_task) {
        xTaskNotifyGive(s_main_task);
    }
}

void plat_set_main_task(void *h)
{
    s_main_task = (TaskHandle_t)h;
}

void plat_request_reboot(void)
{
    esp_restart();
}

/* ------------------------------------------------------------------ */
/* app_env_t 回调                                                      */
/* ------------------------------------------------------------------ */
static int env_uart_write(const uint8_t *data, size_t len, void *ud)
{
    (void)ud;
    return plat_uart_write(data, len, NULL);
}

static int env_usb_write(const uint8_t *data, size_t len, void *ud)
{
    (void)ud;
    return plat_usb_write(data, len, NULL);
}

static int env_can_write(const can_frame_t *f, void *ud)
{
    (void)ud;
    return plat_can_write(f, NULL);
}

static int env_radio_send(const uint8_t *frame, size_t len, bool bcast,
                          void *ud)
{
    (void)ud;
    return plat_radio_send_raw(frame, len, bcast);
}

static void env_radio_peer_set(const uint8_t mac[6], const uint8_t lmk[16],
                               bool enc, void *ud)
{
    (void)ud;
    plat_radio_peer_set(mac, lmk, enc);
}

static void env_radio_peer_clear(void *ud)
{
    (void)ud;
    plat_radio_peer_clear();
}

static void env_led_write(const uint8_t rgb[3], void *ud)
{
    (void)ud;
    plat_led_write(rgb);
}

static void env_save_cfg(const cfg_t *cfg, void *ud)
{
    (void)ud;
    (void)plat_nvs_save(cfg);
}

static void env_reboot(void *ud)
{
    (void)ud;
    plat_request_reboot();
}

static void env_reconf_uart(uint32_t baud, void *ud)
{
    (void)ud;
    plat_uart_reconf(baud);
}

static void env_reconf_can(uint32_t bps, void *ud)
{
    (void)ud;
    plat_can_reconf(bps);
}

static void env_apply_radio(uint8_t channel, bool lr, void *ud)
{
    (void)ud;
    plat_radio_apply_lr(lr);
    plat_radio_apply_channel(channel);
}

static void env_rng(uint8_t *out, size_t n, void *ud)
{
    (void)ud;
    esp_fill_random(out, n);
}

/* ------------------------------------------------------------------ */
/* 一次性接线                                                          */
/* ------------------------------------------------------------------ */
void plat_build(app_t *a, const cfg_t *cfg, uint32_t now_ms)
{
    app_env_t env;
    memset(&env, 0, sizeof(env));
    env.uart_write      = env_uart_write;
    env.usb_write       = env_usb_write;
    env.can_write       = env_can_write;
    env.radio_send      = env_radio_send;
    env.radio_peer_set  = env_radio_peer_set;
    env.radio_peer_clear = env_radio_peer_clear;
    env.led_write       = env_led_write;
    env.save_cfg        = env_save_cfg;
    env.reboot          = env_reboot;
    env.reconf_uart     = env_reconf_uart;
    env.reconf_can      = env_reconf_can;
    env.apply_radio     = env_apply_radio;
    env.rng             = env_rng;
    env.ud              = NULL;

    /* 角色未定时按 RX 分配（三路都留着），用户设好角色后会重启 */
    uint8_t existing = cfg_port_mask(cfg);

    uint8_t *in[PORT_COUNT]  = { NULL, NULL, NULL, NULL };
    uint8_t *out[PORT_COUNT] = { NULL, NULL, NULL, NULL };
    int slot = 0;
    for (int p = 1; p < PORT_COUNT; p++) {
        if (existing & PORT_BIT(p)) {
            in[p]  = s_rb_mem[slot];
            out[p] = s_rb_mem[slot] + APP_RB_IN_BYTES;
            slot++;
        }
    }

    /* MAC 要在 Wi-Fi 起来之后才知道，这里先传 NULL，稍后 app_set_local_mac */
    app_init(a, &env, cfg, NULL, in, out, now_ms);
}
