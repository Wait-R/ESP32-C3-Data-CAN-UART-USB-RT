/*
 * plat_radio.c - Wi-Fi / ESP-NOW 链路
 *
 * 要点（都来自实测过的文档约束）：
 *  - 必须先 esp_wifi_start()，再 esp_now_init()；
 *  - 广播地址必须显式 add_peer 才能发广播；
 *  - esp_now_send 的回调只代表"交给 Wi-Fi 层"，不代表对端收到，
 *    所以 core 里有应用层 ACK + 重传；
 *  - 回调跑在高优先级 Wi-Fi 任务里，只能拷数据进队列立刻返回；
 *  - 上一帧的 send callback 回来之前不要再发下一帧（官方明确会导致回调乱序）；
 *  - LR 模式与 11B/G/N 叠加，不是互斥；
 *  - peer 必须先 add 才能 set_peer_rate_config。
 */
#include "plat.h"
#include "plat_evt.h"
#include "esp_wifi.h"
#include "esp_now.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

/* 广播 MAC：发配对广播时必须用 */
static const uint8_t BCAST_MAC[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

/* "等 send callback"的超时。
 *
 * 必须**严格小于** core 里 link_tick() 的 tx_busy 兜底（200ms），
 * 让两层形成"底层先自愈、上层后兜底"的顺序：
 *   - 底层 150ms 就自我复位 s_send_pending，下一拍 link_pump 还能继续发；
 *   - 若底层真恢复了，新一帧的 callback 会在 200ms 之前回来，
 *     core 那边 tx_busy 被正常清掉，200ms 兜底根本不会触发；
 *   - 若底层压根没法恢复，core 的 200ms 兜底仍然兜得住。
 * 反过来（底层超时更长）会让 core 先强制放行、底层却还拒发，
 * 每一拍都白记一次 tx_fail，统计被灌水。 */
#define RADIO_SEND_TIMEOUT_MS 150u

static volatile bool s_send_pending;    /* 已发出、还没收到 send callback */
static volatile uint32_t s_send_at;     /* 上面那一帧交出去的毫秒时刻 */
static bool s_inited;
static uint8_t s_channel;
static bool s_lr;

/* 事件队列满导致丢包的次数。ESP-NOW 回调跑在 Wi-Fi 任务里，
 * 不能直接写 g_app.stats（core 归主循环独占），所以先记在这里，
 * 由主循环通过 plat_radio_take_drops() 取走。 */
static volatile uint32_t s_rx_drop;

/* send callback 永远没回来的次数（超时自我复位时累加）。
 * 归到 tx 侧统计，所以单独一个计数器，混进 rx_drop 会误导排查方向。 */
static volatile uint32_t s_tx_lost;

uint32_t plat_radio_take_drops(void)
{
    return __atomic_exchange_n(&s_rx_drop, 0u, __ATOMIC_RELAXED);
}

uint32_t plat_radio_take_tx_lost(void)
{
    return __atomic_exchange_n(&s_tx_lost, 0u, __ATOMIC_RELAXED);
}

/* ------------------------------------------------------------------ */
/* 回调：只做拷贝 + 投递，不做任何重活                                 */
/* ------------------------------------------------------------------ */
static void on_esp_now_recv(const esp_now_recv_info_t *info,
                            const uint8_t *data, int len)
{
    if (!info || !data || len <= 0 || len > LINK_MAX_FRAME) {
        return;
    }
    plat_evt_t e;
    memset(&e, 0, sizeof(e));
    e.type = EVT_RADIO_RX;
    e.len = (uint8_t)len;
    if (info->src_addr) {
        memcpy(e.mac, info->src_addr, 6);
    }
    if (info->rx_ctrl) {
        e.rssi = info->rx_ctrl->rssi;
    }
    memcpy(e.u.frame, data, (size_t)len);
    if (!plat_evt_post(&e)) {
        __atomic_add_fetch(&s_rx_drop, 1u, __ATOMIC_RELAXED);
    }
}

static void on_esp_now_send(const esp_now_send_info_t *tx_info,
                            esp_now_send_status_t status)
{
    (void)tx_info;
    /* 路上本来就没有在途帧，这个回调是超时之后姗姗来迟的那一个：
     * 它对应的帧已经被 200ms 兜底当作失败处理过，现在再清一次标志
     * 只会把"当前这一帧"的在途状态抹掉。直接丢弃。
     *
     * 注意这里**不**去比对 tx_info->data 和当初的缓冲地址：
     * ESP-IDF 文档里 wifi_tx_info_t.data 写的是"80211 tx 的数据，
     * 从 MAC 头开始"，对 ESP-NOW 而言那是内部组装的 vendor element 帧，
     * 不是我们传进去的 payload 指针，拿它认帧会误杀正常回调。 */
    if (!s_send_pending) {
        return;
    }

    plat_evt_t e;
    memset(&e, 0, sizeof(e));
    e.type = EVT_RADIO_ACK;
    e.aux = (status == ESP_NOW_SEND_SUCCESS) ? 1 : 0;

    /* 先投事件，成功之后才清 s_send_pending。
     *
     * 顺序反过来（先清标志再投）会有一个很难查的失效模式：队列恰好满时
     * 事件投不进去，link_on_send_cb 永远收不到，tx_busy 停在原处；
     * 而 s_send_pending 已经是 false 了，底层以为可以发下一帧，
     * 于是 link_pump 发得出去、却永远等不到结果——链路半死不活。
     * 现在投递失败就说明"这一帧的结果没送达"，重投一次裸 kick 唤醒主循环，
     * 由 link_tick 的 200 ms 兜底把它收回来。 */
    if (plat_evt_post(&e)) {
        s_send_pending = false;
    } else {
        /* 队列满：仍然清标志（底层确实空了），但立刻唤醒主循环，
         * 让 link_tick 的超时兜底尽快把 tx_busy 收回来 */
        s_send_pending = false;
        plat_kick();
    }
}

/* ------------------------------------------------------------------ */
/* 内部：把 peer 写进/移出 ESP-NOW 表                                  */
/* ------------------------------------------------------------------ */
static void radio_add_peer_raw(const uint8_t mac[6], const uint8_t lmk[16],
                               bool enc)
{
    esp_now_peer_info_t p;
    memset(&p, 0, sizeof(p));
    memcpy(p.peer_addr, mac, 6);
    p.channel = 0;                 /* 用当前信道 */
    p.ifidx = WIFI_IF_STA;
    p.encrypt = enc ? true : false;
    if (p.encrypt && lmk) {
        memcpy(p.lmk, lmk, 16);
    }
    esp_err_t e = esp_now_add_peer(&p);
    if (e == ESP_ERR_ESPNOW_EXIST) {
        (void)esp_now_mod_peer(&p);
    }
    /* 设置 per-peer 速率：LR 开就强制 LR 模式 */
    if (s_lr) {
        esp_now_rate_config_t rc;
        memset(&rc, 0, sizeof(rc));
        rc.phymode = WIFI_PHY_MODE_LR;
        rc.rate = WIFI_PHY_RATE_LORA_250K;
        rc.ersu = false;
        rc.dcm = false;
        (void)esp_now_set_peer_rate_config(mac, &rc);
    }
}

static void radio_ensure_bcast_peer(void)
{
    esp_now_peer_info_t p;
    memset(&p, 0, sizeof(p));
    memcpy(p.peer_addr, BCAST_MAC, 6);
    p.channel = 0;
    p.ifidx = WIFI_IF_STA;
    p.encrypt = false;             /* 组播不能加密 */
    esp_err_t e = esp_now_add_peer(&p);
    if (e == ESP_ERR_ESPNOW_EXIST) {
        (void)esp_now_mod_peer(&p);
    }
}

/* ------------------------------------------------------------------ */
/* 初始化                                                             */
/* ------------------------------------------------------------------ */
esp_err_t plat_radio_init(void)
{
    esp_err_t e = esp_netif_init();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
        return e;
    }
    e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
        return e;
    }
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t ic = WIFI_INIT_CONFIG_DEFAULT();
    /* 配置存 RAM：避免每改一次信道就写一次 NVS，耗尽擦写寿命 */
    ic.nvs_enable = 0;
    e = esp_wifi_init(&ic);
    if (e != ESP_OK) {
        return e;
    }
    e = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (e != ESP_OK) {
        return e;
    }
    e = esp_wifi_set_mode(WIFI_MODE_STA);
    if (e != ESP_OK) {
        return e;
    }
    e = esp_wifi_start();
    if (e != ESP_OK) {
        return e;
    }

    /* 射频参数：不连 AP，只做 ESP-NOW */
    (void)esp_wifi_set_max_tx_power(80);          /* 20 dBm */
    (void)esp_wifi_set_ps(WIFI_PS_NONE);          /* 转发必须关省电，不可配置 */
    (void)esp_wifi_set_country_code("01", true);  /* 全球通用域，允许 1~13 信道 */
    (void)esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW20);

    e = esp_now_init();
    if (e != ESP_OK) {
        return e;
    }
    /* PMK 必须在 esp_now_init() 之后、任何 add_peer 之前设置。
     * esp_now.rst 的约束：PMK 一旦有 peer 在用就不能再改（返回 ESP_ERR_ESPNOW_INTERNAL），
     * 所以这里只有一次机会，也在本函数里只有这一处调用。
     * cfg.pmk 全 0 时保持 IDF 默认 PMK —— 单对设备够用；
     * 未来要做"每台设备自己的 PMK"，只需在上电首次配对时灌一个随机值进 NVS。 */
    {
        bool pmk_used = false;
        for (size_t i = 0; i < sizeof(g_app.cfg.pmk); i++) {
            if (g_app.cfg.pmk[i]) {
                pmk_used = true;
                break;
            }
        }
        if (pmk_used) {
            (void)esp_now_set_pmk(g_app.cfg.pmk);
        }
    }
    e = esp_now_register_recv_cb(on_esp_now_recv);
    if (e != ESP_OK) {
        return e;
    }
    e = esp_now_register_send_cb(on_esp_now_send);
    if (e != ESP_OK) {
        return e;
    }

    s_inited = true;
    s_send_pending = false;

    /* 取本机 MAC，写进 core */
    uint8_t mac[6] = { 0 };
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
        app_set_local_mac(&g_app, mac);
    }

    /* 顺序有讲究：先把 peer 全部 add 进表，再设速率。
     * 官方文档明确 esp_now_set_peer_rate_config() 必须在该 peer 已 add 之后调用，
     * 所以不能像直觉那样先 apply_lr 再 add_peer。 */
    plat_radio_apply_channel(g_app.cfg.channel);
    radio_ensure_bcast_peer();          /* 广播地址必须显式加入才能发广播 */
    if (cfg_has_peer(&g_app.cfg)) {     /* 若已配对，把对端也加回去 */
        radio_add_peer_raw(g_app.cfg.peer_mac, g_app.cfg.lmk,
                           g_app.cfg.enc != 0);
    }
    plat_radio_apply_lr(g_app.cfg.lr != 0);   /* 这一步内部会对已存在的 peer 设速率 */
    return ESP_OK;
}

void plat_radio_apply_channel(uint8_t channel)
{
    if (!s_inited) {
        return;
    }
    if (channel < 1 || channel > 13) {
        channel = CFG_DEF_CHANNEL;
    }
    s_channel = channel;
    (void)esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
}

void plat_radio_apply_lr(bool lr)
{
    if (!s_inited) {
        return;
    }
    s_lr = lr;
    /* LR 不是互斥模式：和 11B/G/N 叠加（照官方 espnow 示例的写法） */
    uint8_t proto = WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G |
                    WIFI_PROTOCOL_11N;
    if (lr) {
        proto |= WIFI_PROTOCOL_LR;
    }
    (void)esp_wifi_set_protocol(WIFI_IF_STA, proto);

    /* 已存在的 peer 也要按新速率重设（必须先 add 过才行） */
    if (cfg_has_peer(&g_app.cfg)) {
        esp_now_rate_config_t rc;
        memset(&rc, 0, sizeof(rc));
        if (lr) {
            rc.phymode = WIFI_PHY_MODE_LR;
            rc.rate = WIFI_PHY_RATE_LORA_250K;
        } else {
            rc.phymode = WIFI_PHY_MODE_11B;
            rc.rate = WIFI_PHY_RATE_1M_L;
        }
        (void)esp_now_set_peer_rate_config(g_app.cfg.peer_mac, &rc);
    }
}

/* app_env_t 回调：发一帧到空中。
 * 返回 0 = 已交给底层（之后会有 send callback）；负 = 立即失败。 */
int plat_radio_send_raw(const uint8_t *frame, size_t len, bool bcast)
{
    if (!s_inited || !frame || !len || len > LINK_MAX_FRAME) {
        return -1;
    }
    /* 上一帧的 callback 还没回来就别发，否则回调可能乱序，
     * core 的重传状态机会跟着错乱。
     *
     * 但"等 callback"必须有上限：core 那边 link_tick() 会在 200ms 后
     * 强制清掉 tx_busy 并记一次 tx_fail（H2 的兜底）。如果这里不跟着
     * 超时，core 会以为路上干净、拼命调 send_raw，而这里永远回 -1，
     * 表现为"链路彻底停摆但谁都不报错"。所以这里用更短的 150ms
     * 自我复位（见 RADIO_SEND_TIMEOUT_MS 的说明）：真丢了 callback
     * 就当作这一帧没发出去，并记进 s_tx_lost 由主循环累加进 tx_fail。 */
    if (s_send_pending) {
        if ((uint32_t)(plat_now_ms() - s_send_at) < RADIO_SEND_TIMEOUT_MS) {
            return -1;
        }
        s_send_pending = false;
        __atomic_add_fetch(&s_tx_lost, 1u, __ATOMIC_RELAXED);
    }
    const uint8_t *dst = bcast ? BCAST_MAC : g_app.cfg.peer_mac;
    if (!bcast && !cfg_has_peer(&g_app.cfg)) {
        return -1;
    }
    s_send_pending = true;
    s_send_at = plat_now_ms();
    esp_err_t e = esp_now_send(dst, frame, len);
    if (e != ESP_OK) {
        s_send_pending = false;
        return -1;
    }
    return 0;
}

/* 平台层对外：peer 变更 */
void plat_radio_peer_set(const uint8_t mac[6], const uint8_t lmk[16], bool enc)
{
    if (!s_inited) {
        return;
    }
    radio_add_peer_raw(mac, lmk, enc);
}

void plat_radio_peer_clear(void)
{
    if (!s_inited) {
        return;
    }
    if (cfg_has_peer(&g_app.cfg)) {
        (void)esp_now_del_peer(g_app.cfg.peer_mac);
    }
}
