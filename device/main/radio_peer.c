#include "radio_peer.h"

#include <string.h>

#include "esp_now.h"
#include "psa/crypto.h"

/** @brief 当前单播对端配置；bound 为 true 时有效。 */
static esp_now_peer_info_t remote;
/** @brief 是否已经注册单播对端。 */
static bool bound;
/** @brief 最近一次成功配置的档位；未绑定时由 radio_actual_rate() 返回 0。 */
static unsigned actual;

/**
 * @brief 返回最近一次成功配置中驱动已接受的单播档位。
 *
 * 目标档位被驱动拒绝时会回退到均衡档（2）；未注册单播对端时返回 0。
 */
unsigned radio_actual_rate(void)
{
    return bound ? actual : 0;
}

/**
 * @brief 设置指定对端的 ESP-NOW 速率档位。
 * @param mac 对端 MAC。
 * @param rate 1=12 Mbps（11g），2=6 Mbps（11g），3=Long Range 250 kbps；
 *             其他值按 6 Mbps（11g）配置。
 * @return 驱动接受该速率配置时返回 true。
 */
bool radio_set_rate(const uint8_t *mac, unsigned rate)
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

const uint8_t *radio_peer_address(void)
{
    return bound ? remote.peer_addr : NULL;
}

void radio_peer_reset(void)
{
    actual = 0;
    bound = false;
    memset(&remote, 0, sizeof remote);
}

/**
 * ESP-NOW 用 PMK 处理 LMK。两端和重启后的同一绑定必须使用同一组密钥。
 * 本机只保留一个单播对端，由已协商的 LMK 派生独立 PMK，无需新增 NVS 字段。
 */
static bool install_pmk(const esp_now_peer_info_t *peer)
{
    static const uint8_t label[] = "C3Link/ESP-NOW/PMK/v1";
    uint8_t material[sizeof label - 1 + ESP_NOW_KEY_LEN], hash[32];
    size_t written = 0;
    memcpy(material, label, sizeof label - 1);
    memcpy(material + sizeof label - 1, peer->lmk, ESP_NOW_KEY_LEN);
    bool ok = psa_hash_compute(PSA_ALG_SHA_256, material, sizeof material, hash, sizeof hash,
                               &written) == PSA_SUCCESS &&
              written == sizeof hash && esp_now_set_pmk(hash) == ESP_OK;
    for (size_t i = 0; i < sizeof material; ++i)
        ((volatile uint8_t *)material)[i] = 0;
    for (size_t i = 0; i < sizeof hash; ++i)
        ((volatile uint8_t *)hash)[i] = 0;
    return ok;
}

/**
 * @brief 配置或清除唯一单播对端。
 *
 * peer 为 NULL 时删除已注册的单播对端。peer 非空时拒绝组播 MAC 以及
 * enc=true 却没有密钥的调用。相同地址仅在加密状态或密钥变化时才调用
 * mod_peer 更新条目，否则仅调整速率；失败时会尝试回滚到原配置，恢复原 PMK
 * 失败则提前返回。目标速率设置失败会退回均衡档（2），回退也失败则返回 false；
 * 成功时记录驱动接受的档位。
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
        radio_peer_reset();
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
    bool replace_key = enc && (!same || change);
    if (replace_key && !install_pmk(&next))
        return false;
    bool installed = same ? (!change || esp_now_mod_peer(&next) == ESP_OK)
                          : esp_now_add_peer(&next) == ESP_OK;
    unsigned selected = rate;
    if (installed && !radio_set_rate(peer, rate))
        selected = radio_set_rate(peer, 2) ? 2 : 0;
    if (!installed || !selected ||
        (bound && !same && esp_now_del_peer(remote.peer_addr) != ESP_OK)) {
        if (installed && !same)
            esp_now_del_peer(peer);
        // The original PMK must be active before reinstalling the original LMK.
        if (replace_key && bound && remote.encrypt && !install_pmk(&remote))
            return false;
        if (installed && change)
            esp_now_mod_peer(&remote);
        return false;
    }
    remote = next;
    actual = selected;
    bound = true;
    return true;
}
