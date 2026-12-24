/**
 * @file radio.c
 * @brief ESP-NOW 无线硬件适配层。
 *
 * 固定信道 6，使用 ESP-NOW v2 承载最多 C3_MTU 字节的帧。ESP-NOW 接收和发送
 * 回调运行在驱动任务/中断上下文，不直接进入核心状态机：接收回调把帧、来源
 * 地址和 RSSI 复制进 8 槽单生产者单消费者环形队列，发送回调记录异步发送
 * 状态，二者都通知主任务；主任务在 radio_poll() 中消费这些结果。广播地址
 * 只用于发现、配对握手和变更确认，普通业务只发往绑定的单播对端。
 */
#include "platform.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_event.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/** @brief 接收队列槽数。 */
enum { RX_SLOTS = 8 };
/** @brief ESP-NOW 广播地址。 */
static const uint8_t all[ESP_NOW_ETH_ALEN] = {255, 255, 255, 255, 255, 255};
/** @brief 消费这些队列和回调结果的主任务句柄。 */
static TaskHandle_t consumer;
/** @brief 最近一次异步发送结果：0 未完成，1 成功，-1 失败。 */
static atomic_int completion;
/**
 * @brief 环形队列的单调计数与溢出计数。
 *
 * written 由 Wi-Fi 回调推进，taken 由主任务推进；overflows 由回调累加、主任务清空。
 */
static atomic_uint written, taken, overflows;
/** @brief Wi-Fi 是否已启动；now_started 同时标志本次上电已初始化 ESP-NOW 并注册回调。 */
static bool wifi_started, now_started;
/** @brief Wi-Fi 回调到主任务的接收帧队列（槽位由 written 发布）。 */
static struct {
    uint8_t address[6];
    int8_t rssi;
    uint16_t size;
    uint8_t bytes[C3_MTU];
} inbox[RX_SLOTS];

_Static_assert(C3_MTU <= ESP_NOW_MAX_DATA_LEN_V2, "Radio requires ESP-NOW v2");

/**
 * @brief ESP-NOW 接收回调。
 *
 * 只校验基本长度/广播类型并复制帧，不进入核心状态机。广播标志以目的地址
 * 是否为全 FF 判断，并要求它与无线类型字节 data[3] 的高位一致：
 * 类型 >= 0x80（发现、配对和变更确认）必须广播，普通消息必须单播。队列满时丢弃
 * 新帧并累加 overflows，由主任务转成错误上报。
 */
static void received(const esp_now_recv_info_t *info, const uint8_t *data, int size)
{
    if (!info || !info->src_addr || !info->des_addr || !data || size < 4 || size > C3_MTU) {
        return;
    }
    bool broadcast = !memcmp(info->des_addr, all, 6);
    if (broadcast != (data[3] >= 0x80)) {
        return; // Broadcast is reserved for discovery, pairing and change confirmation.
    }
    unsigned pos = atomic_load_explicit(&written, memory_order_relaxed);
    if (pos - atomic_load_explicit(&taken, memory_order_acquire) == RX_SLOTS) {
        atomic_fetch_add(&overflows, 1);
        return;
    }
    unsigned i = pos % RX_SLOTS;
    memcpy(inbox[i].address, info->src_addr, 6);
    inbox[i].rssi = info->rx_ctrl ? info->rx_ctrl->rssi : -127;
    inbox[i].size = (uint16_t)size;
    memcpy(inbox[i].bytes, data, size);
    atomic_store_explicit(&written, pos + 1, memory_order_release);
    xTaskNotifyGive(consumer);
}

/**
 * @brief ESP-NOW 发送完成回调。
 *
 * 记录成功/失败状态并唤醒主任务，由 radio_poll() 调用 c3_sent()。
 */
static void sent(const esp_now_send_info_t *info, esp_now_send_status_t status)
{
    (void)info;
    atomic_store(&completion, status == ESP_NOW_SEND_SUCCESS ? 1 : -1);
    xTaskNotifyGive(consumer);
}

/**
 * @brief 在主任务中消费无线回调结果。
 *
 * 未上电时直接返回。先处理发送完成状态和队列溢出计数，再按顺序把接收槽中
 * 的帧交给 c3_receive()。消费端用 acquire 读取 written、处理完后再用 release 更新
 * taken；生产端用 acquire 读取 taken、复制完成后用 release 更新 written。
 * 两组 acquire/release 配对保证槽位内容对对方可见，且槽位在核心处理完
 * 之前不会被回调复用。
 */
void radio_poll(void)
{
    if (!now_started)
        return;
    int state = atomic_exchange(&completion, 0);
    if (state) {
        c3_sent(state > 0, clock_ms());
    }
    unsigned dropped = atomic_exchange(&overflows, 0);
    if (dropped) {
        c3_fault(dropped, 1, clock_ms());
    }
    unsigned pos = atomic_load_explicit(&taken, memory_order_relaxed);
    unsigned end = atomic_load_explicit(&written, memory_order_acquire);
    while (pos != end) {
        unsigned i = pos % RX_SLOTS;
        c3_receive(inbox[i].address, inbox[i].bytes, inbox[i].size, inbox[i].rssi, clock_ms());
        atomic_store_explicit(&taken, ++pos, memory_order_release);
    }
}

/**
 * @brief 初始化 Wi-Fi 驱动和事件循环并读取站点 MAC，不启动 STA。
 *
 * 配置不持久化 Wi-Fi 参数；待核心读取 NVS 后再由 radio_power() 决定是否上电。
 * @param mac 输出 6 字节站点 MAC。
 */
void radio_init(uint8_t mac[6])
{
    consumer = xTaskGetCurrentTaskHandle();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&config));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
}

static bool stop_radio(void)
{
    if (now_started) {
        esp_now_unregister_recv_cb();
        esp_now_unregister_send_cb();
        if (esp_now_deinit() != ESP_OK)
            return false;
        now_started = false;
        radio_peer_reset();
    }
    if (wifi_started && esp_wifi_stop() != ESP_OK)
        return false;
    wifi_started = false;
    atomic_store(&completion, 0);
    atomic_store(&written, 0);
    atomic_store(&taken, 0);
    atomic_store(&overflows, 0);
    return true;
}

bool radio_power(bool enabled)
{
    if (!enabled)
        return stop_radio();
    if (now_started)
        return true;
    if (!wifi_started && esp_wifi_start() != ESP_OK)
        return false;
    wifi_started = true;
    // Channel and ESP-NOW peer registrations do not survive a stop/start.
    if (esp_wifi_set_channel(CHANNEL, WIFI_SECOND_CHAN_NONE) != ESP_OK ||
        esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G |
                                           WIFI_PROTOCOL_11N | WIFI_PROTOCOL_LR) != ESP_OK ||
        esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK || esp_now_init() != ESP_OK)
        goto fail;
    now_started = true;

    esp_now_peer_info_t group = {.ifidx = WIFI_IF_STA, .channel = CHANNEL};
    memcpy(group.peer_addr, all, 6);
    if (esp_now_add_peer(&group) != ESP_OK)
        goto fail;
    // A driver that does not accept the LR override can still discover peers at its default rate.
    radio_set_rate(all, 3);
    if (esp_now_register_recv_cb(received) != ESP_OK || esp_now_register_send_cb(sent) != ESP_OK)
        goto fail;
    return true;
fail:
    stop_radio();
    return false;
}

/**
 * @brief 提交一帧 ESP-NOW 数据。
 *
 * 无线未上电时返回 false；单播还要求已配置对端。长度必须在 4～C3_MTU 之间，
 * 广播标志必须与类型字节的高位一致。返回 true 只表示驱动接受了发送请求，
 * 发送结果通过回调异步通知核心。
 */
bool radio_send(const uint8_t *data, size_t size, bool broadcast)
{
    const uint8_t *address = broadcast ? all : radio_peer_address();
    if (!now_started || !address || size < 4 || size > C3_MTU || broadcast != (data[3] >= 0x80)) {
        return false;
    }
    return esp_now_send(address, data, size) == ESP_OK;
}
