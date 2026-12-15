/**
 * @file radio.c
 * @brief ESP-NOW 无线硬件适配层。
 *
 * 固定信道 6，使用 ESP-NOW v2 承载最多 C3_MTU 字节的帧。Wi-Fi 接收和发送
 * 回调运行在驱动任务/中断上下文，只把原始帧复制进 8 槽单生产者单消费者
 * 环形队列并通知主任务；所有核心状态修改都发生在主任务调用 radio_poll()
 * 时。广播地址只用于发现和配对握手，普通业务只发往绑定的单播对端。
 */
#include "platform.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_event.h"
#include "esp_netif.h"
#include "esp_now.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/** @brief 无线固定信道与接收队列槽数。 */
enum { CHANNEL = 6, RX_SLOTS = 8 };
/** @brief ESP-NOW 广播地址。 */
static const uint8_t all[ESP_NOW_ETH_ALEN] = {255, 255, 255, 255, 255, 255};
/** @brief 当前单播对端配置；bound 为 true 时有效。 */
static esp_now_peer_info_t remote;
/** @brief 是否已经注册单播对端。 */
static bool bound;
/** @brief 消费这些队列和回调结果的主任务句柄。 */
static TaskHandle_t consumer;
/** @brief 最近一次异步发送结果：0 未完成，1 成功，-1 失败。 */
static atomic_int completion;
/** @brief 环形队列单调计数：written 由 Wi-Fi 回调推进，taken 由主任务推进。 */
static atomic_uint written, taken, overflows;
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
 * 只校验基本长度/广播类型并复制帧，不进入核心状态机。广播标志以接收
 * 地址是否为全 FF 判断，并要求它与无线类型字节 data[3] 的高位一致：
 * 类型 >= 0x80（发现和配对）必须广播，普通消息必须单播。队列满时丢弃
 * 新帧并累加 overflows，由主任务转成错误上报。
 */
static void received(const esp_now_recv_info_t *info, const uint8_t *data, int size)
{
    if (!info || !info->src_addr || !info->des_addr || !data || size < 4 || size > C3_MTU) {
        return;
    }
    bool broadcast = !memcmp(info->des_addr, all, 6);
    if (broadcast != (data[3] >= 0x80)) {
        return; // Broadcast is reserved for discovery and association.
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
 * 先处理发送完成状态和队列溢出计数，再按顺序把接收槽中的帧交给
 * c3_receive()。消费端用 acquire 读取 written、处理完后再用 release 更新
 * taken；生产端用 acquire 读取 taken、复制完成后用 release 更新 written。
 * 两组 acquire/release 配对保证槽位内容对对方可见，且槽位在核心处理完
 * 之前不会被回调复用。
 */
void radio_poll(void)
{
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
 * @brief 设置指定对端的 ESP-NOW 速率档位。
 * @param mac 对端 MAC。
 * @param rate 1=12 Mbps（11g），2=6 Mbps（11g），3=Long Range 250 kbps。
 * @return 驱动接受该速率配置时返回 true。
 */
static bool set_rate(const uint8_t *mac, unsigned rate)
{
    esp_now_rate_config_t config = {.phymode = WIFI_PHY_MODE_11G, .rate = WIFI_PHY_RATE_6M};
    if (rate == 1) {
        config.rate = WIFI_PHY_RATE_12M;
    } else if (rate == 3) {
        config.phymode = WIFI_PHY_MODE_LR;
        config.rate = WIFI_PHY_RATE_LORA_250K;
    }
    return esp_now_set_peer_rate_config(mac, &config) == ESP_OK;
}

/**
 * @brief 初始化 Wi-Fi STA 和 ESP-NOW。
 *
 * 配置不持久化 Wi-Fi 参数、固定信道 6、关闭省电、开启 11b/g/n/LR 协议，
 * 生成随机 PMK 并添加广播对端。广播对端尽量设置远距离速率，驱动不支持
 * 时忽略失败，仍可在默认速率下完成发现。最后注册收发回调并输出站点 MAC。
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
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_channel(CHANNEL, WIFI_SECOND_CHAN_NONE));
    ESP_ERROR_CHECK(esp_wifi_set_protocol(WIFI_IF_STA,
                    WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N | WIFI_PROTOCOL_LR));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_STA, mac));
    ESP_ERROR_CHECK(esp_now_init());
    uint8_t pmk[ESP_NOW_KEY_LEN];
    esp_fill_random(pmk, sizeof pmk);
    ESP_ERROR_CHECK(esp_now_set_pmk(pmk));

    esp_now_peer_info_t group = {.ifidx = WIFI_IF_STA, .channel = CHANNEL};
    memcpy(group.peer_addr, all, 6);
    ESP_ERROR_CHECK(esp_now_add_peer(&group));
    // A driver that does not accept the LR override can still discover peers at its default rate.
    set_rate(all, 3);
    ESP_ERROR_CHECK(esp_now_register_recv_cb(received));
    ESP_ERROR_CHECK(esp_now_register_send_cb(sent));
}

/**
 * @brief 配置或清除唯一单播对端。
 *
 * peer 为 NULL 时删除已注册的单播对端。peer 非空时拒绝组播 MAC 以及
 * enc=true 却没有密钥的调用。相同地址仅在加密状态或密钥变化时才调用
 * mod_peer 更新条目，否则仅调整速率；任何一步失败都回滚到原配置。速率
 * 设置失败会退回均衡档（2），两者都失败才报错。
 * @param peer 对端 6 字节 MAC，或 NULL。
 * @param lmk 16 字节 ESP-NOW 密钥。
 * @param enc 是否加密。
 * @param rate 1=高速，2=均衡，3=远距离。
 * @return 配置成功返回 true。
 */
bool radio_configure(const uint8_t *peer, const uint8_t *lmk, bool enc, unsigned rate)
{
    if (!peer) {
        if (bound && esp_now_del_peer(remote.peer_addr) != ESP_OK) {
            return false;
        }
        bound = false;
        memset(&remote, 0, sizeof remote);
        return true;
    }
    if ((peer[0] & 1) || (enc && !lmk)) {
        return false;
    }
    esp_now_peer_info_t next = {.ifidx = WIFI_IF_STA, .channel = CHANNEL, .encrypt = enc};
    memcpy(next.peer_addr, peer, 6);
    if (enc) {
        memcpy(next.lmk, lmk, sizeof next.lmk);
    }

    // A pure rate change must not recreate the encrypted peer.
    bool same = bound && !memcmp(peer, remote.peer_addr, 6);
    bool change = same && (enc != remote.encrypt || memcmp(next.lmk, remote.lmk, sizeof next.lmk));
    if ((!same && esp_now_add_peer(&next) != ESP_OK)
        || (change && esp_now_mod_peer(&next) != ESP_OK)) {
        return false;
    }
    if (!set_rate(peer, rate) && !set_rate(peer, 2)) {
        if (!same) {
            esp_now_del_peer(peer);
        } else if (change) {
            esp_now_mod_peer(&remote);
        }
        return false;
    }
    if (bound && !same && esp_now_del_peer(remote.peer_addr) != ESP_OK) {
        esp_now_del_peer(peer);
        return false;
    }
    remote = next;
    bound = true;
    return true;
}

/**
 * @brief 提交一帧 ESP-NOW 数据。
 *
 * 单播要求已配置对端；长度必须在 4～C3_MTU 之间；广播标志必须与类型字节
 * 的高位一致。返回 true 只表示驱动接受了发送请求，发送结果通过回调异步
 * 通知核心。
 */
bool radio_send(const uint8_t *data, size_t size, bool broadcast)
{
    if ((!broadcast && !bound) || size < 4 || size > C3_MTU || broadcast != (data[3] >= 0x80)) {
        return false;
    }
    return esp_now_send(broadcast ? all : remote.peer_addr, data, size) == ESP_OK;
}
