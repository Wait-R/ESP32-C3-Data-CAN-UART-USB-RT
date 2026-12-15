/*
 * plat_evt.h - 平台事件队列
 *
 * core（app.c）不是线程安全的：所有 app_* 调用都必须来自同一个任务。
 * 因此各驱动任务（UART / USB / CAN / 按键 / ADC）以及 ESP-NOW 回调
 * 都不直接调用 app_*，而是往这个队列里投事件，由主循环统一取出来喂进去。
 */
#ifndef PLAT_EVT_H
#define PLAT_EVT_H

#include "app.h"

#define EVT_NOP        0
#define EVT_UART_DATA  1
#define EVT_USB_DATA   2
#define EVT_CAN_FRAME  3
#define EVT_RADIO_RX   4
#define EVT_RADIO_ACK  5
#define EVT_KEY        6
#define EVT_TEMP       7
#define EVT_CAN_STATE  8

/* 一个事件里最多带多少字节的串口数据 */
#define EVT_BYTES_MAX  64

typedef struct {
    uint8_t  type;
    uint8_t  aux;      /* 按键事件号 / ACK 成功标志 */
    uint8_t  state;    /* EVT_CAN_STATE: 0=运行 1=bus-off/恢复中 3=停止 */
    int8_t   rssi;
    uint8_t  len;      /* 字节数（≤EVT_BYTES_MAX）或帧长（≤LINK_MAX_FRAME） */
    uint8_t  mac[6];   /* EVT_RADIO_RX 的来源 */
    uint32_t arg;      /* EVT_CAN_STATE: TWAI 告警位图 */
    uint32_t cnt;      /* EVT_CAN_STATE: bus_error_count */
    union {
        uint8_t     bytes[EVT_BYTES_MAX];
        can_frame_t can;
        float       temp;
        uint8_t     frame[LINK_MAX_FRAME];   /* EVT_RADIO_RX 整帧 */
    } u;
} plat_evt_t;

/* 投递事件（各驱动任务与 ESP-NOW 回调调用）。
 * 队列满时返回 false，调用方自行计数丢弃。 */
bool plat_evt_post(const plat_evt_t *e);
bool plat_evt_post_uart(const uint8_t *d, size_t n);
bool plat_evt_post_usb(const uint8_t *d, size_t n);

/* 主循环用：阻塞取出一个事件 */
bool plat_evt_recv(plat_evt_t *e, uint32_t timeout_ms);

/* 创建队列。必须在启动任何生产者任务之前调用一次。 */
bool plat_evt_init(void);

#endif /* PLAT_EVT_H */
