/*
 * main.c - 入口、初始化顺序、事件分发主循环
 *
 * 初始化顺序照《软硬件接口说明》12.1 的建议，并做了两处必要调整：
 *   1. 事件队列要最先建（射频回调可能随时进来）；
 *   2. 逻辑实例要在射频之前建，因为射频初始化完会把本机 MAC 回填给 core。
 *
 * 主循环是全机唯一调用 core 的地方 —— core 不是线程安全的。
 * 其余任务是生产者：它们只往事件队列里投事件。
 */
#include "plat.h"
#include "plat_evt.h"
#include "driver/twai.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include <string.h>

/* 主循环节拍。它同时决定：
 *   - UART 切帧"空闲 3.5 字符"的判定精度
 *   - 心跳 1000 ms / 判离线 3000 ms 的精度
 *   - 彩灯 25 ms 刷新
 * 20 ms 对这三者都够，且空转开销可以忽略。 */
#define MAIN_LOOP_TICK_MS 20u

/* 主循环优先级（见 app_main 里的说明）。
 * IDF 默认给 app_main 的是 1，低于所有驱动任务（8）。
 * 提到 10 仍然远低于 Wi-Fi 任务的约 23，不会影响 ESP-NOW 收发。 */
#define MAIN_TASK_PRIO 10

/* 是否用任务订阅看门狗。
 *
 * 目前**不订阅**，理由：主循环是唯一的消费者，它的阻塞点是
 * ulTaskNotifyTake（可能长时间不返回，没有事件是完全正常的状态），
 * 订阅 TWDT 反而会在"设备安静地待着"时报假警。
 * 真正的活性保证来自链路层自己的心跳/离线判定 + tx_busy 200 ms 兜底。 */

/* 事件 -> core 调用 */
static void dispatch(const plat_evt_t *e, uint32_t now)
{
    switch (e->type) {
    case EVT_UART_DATA:
        app_uart_input(&g_app, e->u.bytes, e->len, now);
        break;

    case EVT_USB_DATA:
        app_usb_input(&g_app, e->u.bytes, e->len, now);
        break;

    case EVT_CAN_FRAME:
        app_can_input(&g_app, &e->u.can, now);
        break;

    case EVT_RADIO_RX: {
        app_radio_rx_t rx;
        memset(&rx, 0, sizeof(rx));
        memcpy(rx.mac, e->mac, 6);
        rx.len = e->len;
        rx.rssi = e->rssi;
        memcpy(rx.data, e->u.frame, (size_t)e->len);
        app_radio_rx(&g_app, &rx, now);
        break;
    }

    case EVT_RADIO_ACK:
        app_radio_send_cb(&g_app, e->aux != 0, now);
        break;

    case EVT_KEY:
        app_key(&g_app, e->aux, now);
        break;

    case EVT_TEMP:
        app_temperature(&g_app, e->u.temp);
        break;

    case EVT_CAN_STATE:
        /* CAN 告警不能由 can_rx 任务直接写 stats（core 不是线程安全的） */
        g_app.stats.can_state = e->state;
        if (e->cnt) {
            g_app.stats.can_err = e->cnt;
        }
        if (e->arg & TWAI_ALERT_TX_FAILED) {
            g_app.stats.can_out_err++;
        }
        if (e->arg & TWAI_ALERT_RX_QUEUE_FULL) {
            g_app.stats.can_err++;
        }
        break;

    default:
        break;
    }
}

/* 把队列里已到的事件全部处理掉（非阻塞） */
static void drain_events(uint32_t now)
{
    plat_evt_t e;
    while (plat_evt_recv(&e, 0)) {
        dispatch(&e, now);
    }
}

void app_main(void)
{
    /* ---- 1. NVS 与配置 ---- */
    if (plat_nvs_init() != ESP_OK) {
        /* NVS 起不来也能跑：用默认配置，只是不持久化 */
    }
    cfg_t cfg;
    plat_nvs_load(&cfg);

    /* ---- 2. 事件队列：必须在任何驱动与回调之前 ---- */
    (void)plat_evt_init();

    /* ---- 3. 外设 ----
     *
     * 每个 init 的返回值都要看。忽略它们的后果不是"少个功能"，
     * 而是空指针崩溃重启循环：
     *   - plat_uart_init 失败后 s_ready 为 false，写接口安全返回 0，
     *     但读任务照样跑（此时只是读到 0 字节，无害）；
     *   - plat_usb_init 失败后再起 usb rx 任务则是致命的：
     *     ESP-IDF 的 usb_serial_jtag_read_bytes() **没有** 判空，
     *     直接解引用驱动对象，必然 panic 重启。所以 usb 的返回值
     *     必须挡住后面的 plat_usb_start_task()。
     * 彩灯先起来：后面任何失败都能用颜色表达。 */
    bool ok_led  = (plat_led_init() == ESP_OK);
    bool ok_key  = (plat_key_init() == ESP_OK);
    bool ok_uart = (plat_uart_init(cfg.baud) == ESP_OK);
    bool ok_can  = (plat_can_init(cfg.can_bitrate) == ESP_OK);
    bool ok_adc  = (plat_adc_init() == ESP_OK);
    (void)ok_led;
    (void)ok_key;
    (void)ok_uart;
    (void)ok_can;
    (void)ok_adc;
    /* 注意：不要因为 init 失败就去改 cfg 的 baud / can_bitrate。
     * 那是用户配置，改了会被后面的 C3+JSON? 和落盘逻辑带出去。
     * 这里只是不启动对应任务：任务不起来，那一路的环缓冲就永远空着，
     * core 自然什么都不会读到，不需要额外处理。 */

    /* ---- 4. 逻辑实例（先建，射频初始化时要回填 MAC） ---- */
    plat_build(&g_app, &cfg, plat_now_ms());

    /* ---- 5. 射频：Wi-Fi STA + ESP-NOW ---- */
    esp_err_t radio_err = plat_radio_init();

    /* ---- 6. CAN 上线：射频就绪后再开，避免总线错误刷屏 ---- */
    if (ok_can) {
        (void)plat_can_begin();
    }

    /* ---- 7. 起各驱动任务 ----
     *
     * 射频初始化失败时仍然起任务：设备退化成"本地口之间转发不了、
     * 但配置模式还能用"，比直接死机可恢复得多。彩灯会显示未连接（红色闪烁）
     * 提示操作者。 */
    (void)radio_err;
    plat_set_main_task(xTaskGetCurrentTaskHandle());

    /* 主循环优先级。
     *
     * IDF 给 app_main 的默认优先级是 ESP_TASK_MAIN_PRIO
     * (= ESP_TASK_PRIO_MIN + 1 = 1)，比所有驱动任务都低。
     * 后果是：UART/USB 一旦有持续数据流，优先级 8 的接收任务每 3~10 ms
     * 就抢占一次，主循环的 app_tick 实际周期变得不可预测——
     * 而 UART 切帧"3.5 字符空闲"、心跳 1 s 精度、彩灯 25 ms 刷新
     * 全都建立在"主循环节拍基本稳定"这个假设上。
     *
     * 这里把它提到 10：高于全部驱动任务（8），低于 Wi-Fi 任务（约 23，
     * 不能挡，否则 ESP-NOW 收发会掉）。主循环在 ulTaskNotifyTake 上阻塞，
     * 所以提优先级不会饿死生产者——它们照样能跑，只是不再随意打断主循环。 */
    (void)vTaskPrioritySet(NULL, MAIN_TASK_PRIO);

    if (ok_uart) {
        plat_uart_start_task();
    }
    if (ok_can) {
        plat_can_start_task();
    }
    /* USB 驱动必须先 install 成功才能起 rx 任务：read_bytes 不判空 */
    if (plat_usb_init() == ESP_OK) {
        plat_usb_start_task();
    }
    if (ok_adc) {
        plat_adc_start_task();
    }
    if (ok_key) {
        plat_key_start_task();
    }

    /* ---- 8. 主循环 ---- */
    for (;;) {
        uint32_t now = plat_now_ms();

        /* 先把攒下的事件喂给 core，再跑一拍逻辑 */
        drain_events(now);
        app_tick(&g_app, now);

        /* 驱动任务里因事件队列满丢掉的数据，累计到 core 的计数里。
         * 只统计不补偿：丢的是字节，等它自然反映在 C3+JSON? 的 cnt 上即可。 */
        {
            uint32_t d = plat_radio_take_drops();
            if (d) {
                g_app.stats.frame_err += d;
            }
        }
        {
            uint32_t d = plat_uart_take_drops();
            if (d) {
                g_app.stats.frame_err += d;
            }
        }
        {
            uint32_t d = plat_usb_take_drops();
            if (d) {
                g_app.stats.frame_err += d;
            }
        }
        {
            uint32_t d = plat_can_take_drops();
            if (d) {
                g_app.stats.frame_err += d;
            }
        }
        {
            /* 射频侧"send callback 超时没回来"的次数。这些帧确实没发出去，
             * 所以记进 tx_fail 而不是 frame_err——排查时方向完全不同：
             * frame_err 指向"收到的帧有问题"，tx_fail 指向"发不出去"。 */
            uint32_t d = plat_radio_take_tx_lost();
            if (d) {
                g_app.stats.tx_fail += d;
            }
        }

        /* AT 命令引发的动作 */
        if (g_app.need_factory) {
            g_app.need_factory = false;
            (void)plat_nvs_erase();
            cfg_defaults(&g_app.cfg);
            (void)plat_nvs_save(&g_app.cfg);
            plat_request_reboot();
        }
        if (g_app.need_reboot) {
            g_app.need_reboot = false;
            (void)plat_nvs_save(&g_app.cfg);
            plat_request_reboot();
        }

        /* 睡眠到下一个节拍，或等到任一驱动 plat_kick() 叫醒。
         * 注意主循环等的是"任务通知"，不是队列阻塞 —— 驱动投完事件
         * 再 notify，两者分开，避免只能在两者之一上等待。 */
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(MAIN_LOOP_TICK_MS));
    }
}
