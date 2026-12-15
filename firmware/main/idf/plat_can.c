/*
 * plat_can.c - CAN 收发（GPIO7=TXD, GPIO6=RXD，TJA1051TK/3，CAN 2.0B）
 *
 * 两条约束必须遵守：
 *  1. twai_transmit 一定要带超时（总线错误时会一直阻塞）；
 *  2. 装驱动之后先保持 STOPPED，等 Wi-Fi/ESP-NOW 就绪再 twai_start。
 */
#include "plat.h"
#include "plat_evt.h"
#include "driver/twai.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

#define CAN_RX_QUEUE_LEN 32
#define CAN_TX_QUEUE_LEN 8

static bool s_installed;
static bool s_started;
/* 重配闸门：true 时 can_rx 任务必须避开所有 twai_* 调用。
 * 用原子访问，因为写方是主循环、读方是接收任务。 */
static volatile bool s_reconf_hold;

/* 上一轮看到的 CAN 状态 / 错误计数，用来抑制重复的 EVT_CAN_STATE */
static uint8_t  s_last_state;
static uint32_t s_last_err;

/* 事件队列满导致丢掉的 CAN 帧数（接收任务原子累加，主循环取走） */
static volatile uint32_t s_rx_drop;

static const twai_timing_config_t *timing_for(uint32_t bps)
{
    /* 必须用 static：复合字面量取地址返回出去，生命周期只到函数返回那一行为止 */
    static const twai_timing_config_t t125 = TWAI_TIMING_CONFIG_125KBITS();
    static const twai_timing_config_t t250 = TWAI_TIMING_CONFIG_250KBITS();
    static const twai_timing_config_t t500 = TWAI_TIMING_CONFIG_500KBITS();
    static const twai_timing_config_t t800 = TWAI_TIMING_CONFIG_800KBITS();
    static const twai_timing_config_t t1m  = TWAI_TIMING_CONFIG_1MBITS();

    switch (bps) {
    case 125000u:  return &t125;
    case 250000u:  return &t250;
    case 800000u:  return &t800;
    case 1000000u: return &t1m;
    case 500000u:
    default:       return &t500;
    }
}

esp_err_t plat_can_init(uint32_t bitrate)
{
    twai_general_config_t g = TWAI_GENERAL_CONFIG_DEFAULT(
        (gpio_num_t)PIN_CAN_TXD, (gpio_num_t)PIN_CAN_RXD, TWAI_MODE_NORMAL);
    g.tx_queue_len = CAN_TX_QUEUE_LEN;
    g.rx_queue_len = CAN_RX_QUEUE_LEN;
    g.alerts_enabled = TWAI_ALERT_BUS_OFF | TWAI_ALERT_BUS_ERROR |
                       TWAI_ALERT_ERR_PASS | TWAI_ALERT_TX_FAILED |
                       TWAI_ALERT_RX_QUEUE_FULL;

    twai_filter_config_t f = TWAI_FILTER_CONFIG_ACCEPT_ALL();

    esp_err_t e = twai_driver_install(&g, timing_for(bitrate), &f);
    if (e != ESP_OK) {
        return e;
    }
    s_installed = true;
    s_started = false;     /* 由 plat_can_begin() 在射频就绪后启动 */
    s_last_state = 0xFF;   /* 强制第一轮投一次状态，好让 stats 归零 */
    s_last_err = 0xFFFFFFFFu;
    return ESP_OK;
}

esp_err_t plat_can_begin(void)
{
    if (!s_installed || s_started) {
        return ESP_OK;
    }
    esp_err_t e = twai_start();
    if (e == ESP_OK) {
        s_started = true;
    }
    return e;
}

void plat_can_reconf(uint32_t bitrate)
{
    if (!s_installed) {
        return;
    }
    /* 重配会 twai_driver_uninstall()，把驱动状态整个拆掉。
     * can_rx 任务此刻可能正阻塞在 twai_receive() 里，或者刚返回正要去读
     * alerts —— 和 uninstall 撞上就是访问已释放对象。
     * 用一把"重配中"闸门让接收任务先让出来：置位 → 等它确认退出 → 再拆。 */
    __atomic_store_n(&s_reconf_hold, true, __ATOMIC_RELEASE);
    /* 接收任务的 twai_receive 超时是 10 ms，等 50 ms 足够它至少跑完一轮。
     * 这段时间里它只会看到 s_reconf_hold 然后 vTaskDelay。 */
    vTaskDelay(pdMS_TO_TICKS(50));

    (void)twai_stop();
    s_started = false;
    (void)twai_driver_uninstall();
    s_installed = false;
    esp_err_t e = plat_can_init(bitrate);
    if (e == ESP_OK) {
        (void)plat_can_begin();
    }
    __atomic_store_n(&s_reconf_hold, false, __ATOMIC_RELEASE);
}

/* app_env_t 回调 */
int plat_can_write(const can_frame_t *f, void *ud)
{
    (void)ud;
    if (!s_installed || !s_started || !f) {
        return -1;
    }
    twai_message_t m;
    memset(&m, 0, sizeof(m));
    /* twai_message_t 的 flags 是 union 里的位域：
     *   bit0 = extd, bit1 = rtr, bit2 = ss, bit3 = self, bit4 = dlc_non_comp
     * 刚好和 CAN_FLAG_EXT(0x01) / CAN_FLAG_RTR(0x02) 位对齐，直接取低位即可。 */
    m.flags = (uint32_t)(f->flags & (CAN_FLAG_EXT | CAN_FLAG_RTR));
    m.identifier = f->id & (m.extd ? 0x1FFFFFFFu : 0x7FFu);
    m.data_length_code = (f->dlc > 8) ? 8 : f->dlc;
    if (!m.rtr) {
        memcpy(m.data, f->data, m.data_length_code);
    }
    /* 超时必填：总线错误时 TWAI 会一直等 */
    esp_err_t e = twai_transmit(&m, pdMS_TO_TICKS(20));
    return (e == ESP_OK) ? 0 : -1;
}

/* 数据接收任务：把 CAN 帧搬进事件队列 */
static void task_can_rx(void *arg)
{
    (void)arg;
    for (;;) {
        /* 重配闸门：plat_can_reconf() 会 uninstall 驱动，
         * 这段时间内绝不能再碰 twai_* API。 */
        if (__atomic_load_n(&s_reconf_hold, __ATOMIC_ACQUIRE)) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        twai_message_t m;
        if (twai_receive(&m, pdMS_TO_TICKS(10)) == ESP_OK) {
            plat_evt_t e;
            memset(&e, 0, sizeof(e));
            e.type = EVT_CAN_FRAME;
            if (m.extd) {
                e.u.can.flags |= CAN_FLAG_EXT;
            }
            if (m.rtr) {
                e.u.can.flags |= CAN_FLAG_RTR;
            }
            e.u.can.id = m.identifier;
            e.u.can.dlc = (m.data_length_code > 8) ? 8 : m.data_length_code;
            memcpy(e.u.can.data, m.data, e.u.can.dlc);
            if (!plat_evt_post(&e)) {
                /* 队列满：CAN 帧只能丢。阻塞重试会让 TWAI 的 32 深
                 * 接收队列在总线高速时迅速溢出，丢得更多。 */
                __atomic_add_fetch(&s_rx_drop, 1u, __ATOMIC_RELAXED);
            }
        }
        plat_can_poll_alerts();
        plat_kick();
    }
}

void plat_can_start_task(void)
{
    xTaskCreate(task_can_rx, "can_rx", 3072, NULL, 8, NULL);
}

/* 取走并清零 CAN 接收侧因事件队列满丢掉的帧数。只允许主循环调用。 */
uint32_t plat_can_take_drops(void)
{
    return __atomic_exchange_n(&s_rx_drop, 0u, __ATOMIC_RELAXED);
}

/* 读告警并投一个 EVT_CAN_STATE 事件交给主循环去更新 stats。
 * 这里不直接写 g_app.stats —— core 不是线程安全的，stats 也归主循环管。
 *
 * 只在"状态变化 或 有告警位 或 错误计数变了"的时候才投事件：
 * 这个函数被 can_rx 任务每 10 ms 调一次，无条件投递会瞬间灌满事件队列。 */
void plat_can_poll_alerts(void)
{
    if (!s_installed) {
        return;
    }
    uint32_t alerts = 0;
    if (twai_read_alerts(&alerts, 0) != ESP_OK) {
        return;
    }

    /* bus-off 主动恢复，避免一次总线故障就哑掉 */
    if (alerts & TWAI_ALERT_BUS_OFF) {
        (void)twai_initiate_recovery();
    }

    uint8_t state = 0;
    uint32_t errcnt = 0;
    twai_status_info_t si;
    if (twai_get_status_info(&si) == ESP_OK) {
        switch (si.state) {
        case TWAI_STATE_RUNNING:    state = 0; break;
        case TWAI_STATE_BUS_OFF:    state = 1; break;
        case TWAI_STATE_RECOVERING: state = 1; break;
        case TWAI_STATE_STOPPED:    state = 3; break;
        default: break;
        }
        errcnt = si.bus_error_count;
    }
    if (alerts & TWAI_ALERT_BUS_OFF) {
        state = 1;
    }

    if (!alerts && state == s_last_state && errcnt == s_last_err) {
        return;                     /* 什么都没变，不投事件 */
    }
    s_last_state = state;
    s_last_err = errcnt;

    plat_evt_t e;
    memset(&e, 0, sizeof(e));
    e.type = EVT_CAN_STATE;
    e.state = state;
    e.arg = alerts;
    e.cnt = errcnt;
    (void)plat_evt_post(&e);
}
