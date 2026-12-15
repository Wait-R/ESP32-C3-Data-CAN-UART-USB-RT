/*
 * plat_evt.c - 事件队列
 *
 * core 不是线程安全的，所有 app_* 调用都从主循环这一个任务发出。
 * 驱动任务和 ESP-NOW 回调只管往这里投事件。
 */
#include "plat_evt.h"
#include "plat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include <string.h>

/* 队列长度。
 *
 * 每个 plat_evt_t 约 264 字节（union 里 frame[250]），32 条就是 8.4 KB DRAM。
 * 16 条（4.2 KB）足够，理由是接收速率本身被上游限死了：
 * 发送端遵守"上一帧 send callback 回来才发下一帧"，LR 模式下 250 字节
 * 一帧约 8 ms，即最多约 125 帧/秒；而主循环每 20 ms 就把队列**排空**一次，
 * 所以稳态积压上限只有 2~3 条。真出现攒满 16 条，说明主循环已经卡住了
 * 几十毫秒以上，那时候多留 16 条也只是多丢一点，救不回来。 */
#define EVT_QUEUE_LEN 16

static QueueHandle_t s_q;

/* 必须在创建任何生产者任务之前调用一次（main.c 里） */
bool plat_evt_init(void)
{
    if (s_q) {
        return true;
    }
    s_q = xQueueCreate(EVT_QUEUE_LEN, sizeof(plat_evt_t));
    return s_q != NULL;
}

/* 主循环用：阻塞取出一个事件 */
bool plat_evt_recv(plat_evt_t *e, uint32_t timeout_ms)
{
    if (!s_q || !e) {
        return false;
    }
    return xQueueReceive(s_q, e, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

/* 投递一个事件。
 *
 * 这里顺手唤醒主循环（plat_kick）：投事件的都是驱动任务和射频回调，
 * 而事件到达本身就意味着主循环有事可做。不在这里 kick 的后果很具体：
 *   - 链路层的 send callback 投完 EVT_RADIO_ACK 后，主循环要等到
 *     MAIN_LOOP_TICK_MS（20 ms）超时才醒来把它喂给 link_on_send_cb；
 *   - 而 link_pump 又是"上一帧 callback 处理完才发下一帧"，
 *     于是吞吐被锁死在 241 字节 / 20 ms ≈ 12 KB/s，
 *     远低于 LR 模式 250 kbps ≈ 31 KB/s 的链路能力，
 *     彩灯的"高速档"（≥15 KB/s）在真机上永远触发不了。
 * 之前只是"碰巧"被 task_usb_rx 的 3 ms 轮询 kick 掩盖了。 */
bool plat_evt_post(const plat_evt_t *e)
{
    if (!s_q || !e) {
        return false;
    }
    /* ESP-NOW 回调跑在 Wi-Fi 任务里，不是 ISR，用普通版本即可 */
    bool ok = (xQueueSend(s_q, e, 0) == pdTRUE);
    if (ok) {
        plat_kick();
    }
    return ok;
}

bool plat_evt_post_uart(const uint8_t *d, size_t n)
{
    if (!d || !n) {
        return false;
    }
    plat_evt_t e;
    while (n) {
        size_t chunk = (n > EVT_BYTES_MAX) ? EVT_BYTES_MAX : n;
        memset(&e, 0, sizeof(e));
        e.type = EVT_UART_DATA;
        e.len = (uint8_t)chunk;
        memcpy(e.u.bytes, d, chunk);
        if (!plat_evt_post(&e)) {
            return false;
        }
        d += chunk;
        n -= chunk;
    }
    return true;
}

bool plat_evt_post_usb(const uint8_t *d, size_t n)
{
    if (!d || !n) {
        return false;
    }
    plat_evt_t e;
    while (n) {
        size_t chunk = (n > EVT_BYTES_MAX) ? EVT_BYTES_MAX : n;
        memset(&e, 0, sizeof(e));
        e.type = EVT_USB_DATA;
        e.len = (uint8_t)chunk;
        memcpy(e.u.bytes, d, chunk);
        if (!plat_evt_post(&e)) {
            return false;
        }
        d += chunk;
        n -= chunk;
    }
    return true;
}
