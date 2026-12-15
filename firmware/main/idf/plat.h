/*
 * plat.h - ESP-IDF 平台胶合层对外接口
 *
 * core/ 下的代码零 IDF 依赖；idf/ 下的每个文件只做一件事：
 * 把 IDF 的驱动 API 包成 app_env_t 需要的那几个回调，再起对应的任务。
 */
#ifndef PLAT_H
#define PLAT_H

#include "app.h"
#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 这台机器唯一的 app_t 实例 */
extern app_t g_app;

/* 板级 GPIO（见《ESP32C3-MINI-1U 软硬件接口说明》表 2） */
#define PIN_PAIR_KEY   0
#define PIN_NTC        1
#define PIN_UART1_RXD  4
#define PIN_UART1_TXD  5
#define PIN_CAN_RXD    6
#define PIN_CAN_TXD    7
#define PIN_LED        10

#define PIN_SPARE      3      /* 空置，测试点 TP6 */

#define UART_PORT_TRAFFIC UART_NUM_1

/* ---- plat.c：接线 ---- */
void plat_build(app_t *a, const cfg_t *cfg, uint32_t now_ms);
void plat_set_main_task(void *handle);

/* ---- plat_uart.c ---- */
esp_err_t plat_uart_init(uint32_t baud);
void      plat_uart_reconf(uint32_t baud);
void      plat_uart_start_task(void);
int       plat_uart_write(const uint8_t *data, size_t len, void *ud);

/* ---- plat_can.c ---- */
esp_err_t plat_can_init(uint32_t bitrate);
esp_err_t plat_can_begin(void);      /* 射频就绪后再启动总线 */
void      plat_can_reconf(uint32_t bitrate);
void      plat_can_start_task(void);
void      plat_can_poll_alerts(void);
int       plat_can_write(const can_frame_t *f, void *ud);

/* 取走并清零"事件队列满导致丢字节"的计数（接收任务原子累加，主循环取走）。
 * 与 plat_radio_take_drops() 同一个道理：core 不是线程安全的。只允许主循环调用。 */
uint32_t  plat_uart_take_drops(void);

/* 取走并清零 CAN 接收侧因事件队列满丢掉的帧数。只允许主循环调用。 */
uint32_t  plat_can_take_drops(void);

/* ---- plat_usb.c —— 发射机不走 USB 数据通道（需求 §1） ---- */
esp_err_t plat_usb_init(void);
void      plat_usb_start_task(void);
void      plat_usb_stop(void);
int       plat_usb_write(const uint8_t *data, size_t len, void *ud);

/* 取走并清零 USB 接收侧因事件队列满丢掉的字节数。只允许主循环调用。 */
uint32_t  plat_usb_take_drops(void);

/* ---- plat_radio.c ---- */
esp_err_t plat_radio_init(void);
void      plat_radio_apply_channel(uint8_t channel);
void      plat_radio_apply_lr(bool lr);
int       plat_radio_send_raw(const uint8_t *frame, size_t len, bool bcast);
void      plat_radio_peer_set(const uint8_t mac[6], const uint8_t lmk[16],
                              bool enc);
void      plat_radio_peer_clear(void);

/* 取走并清零"事件队列满导致丢包"的计数。
 * ESP-NOW 回调跑在 Wi-Fi 任务里，不能直接写 g_app.stats，只能先记在
 * plat_radio.c 里由主循环取走。只允许主循环调用。 */
uint32_t  plat_radio_take_drops(void);

/* 取走并清零"send callback 超时未归"的次数。
 * 底层用 200ms 自我复位 s_send_pending（和 core 的 tx_busy 兜底同口径），
 * 每复位一次这里就加一。这些帧实际上没发成功，所以主循环把计数
 * 累加进 stats.tx_fail。只允许主循环调用。 */
uint32_t  plat_radio_take_tx_lost(void);

/* ---- plat_led.c ---- */
esp_err_t plat_led_init(void);
void      plat_led_write(const uint8_t rgb[3]);

/* ---- plat_adc.c ---- */
esp_err_t plat_adc_init(void);
void      plat_adc_start_task(void);

/* ---- plat_nvs.c ---- */
esp_err_t plat_nvs_init(void);
void      plat_nvs_load(cfg_t *cfg);
esp_err_t plat_nvs_save(const cfg_t *cfg);
esp_err_t plat_nvs_erase(void);

/* ---- plat_key.c ---- */
esp_err_t plat_key_init(void);
void      plat_key_start_task(void);

/* 时钟 / 唤醒 / 重启（plat.c） */
uint32_t plat_now_ms(void);
void     plat_request_reboot(void);
/* 各任务把主循环叫醒（用任务通知，不是轮询） */
void     plat_kick(void);

#endif /* PLAT_H */
