/**
 * @file pair.c
 * @brief 无线配对发现、P-256 认证握手、试连和绑定提交/回滚状态机。
 *
 * 发现与握手使用公开广播帧（DISCOVER/OFFER/INVITE/PROOF/COMMIT/ACCEPT），
 * 不携带配置口令；双方通过 P-256 ECDH 共享秘密和有序的 MAC/随机挑战
 * 摘要派生 ESP-NOW 单播密钥与确认值。握手完成后只在 RAM 中暂存新绑定并
 * 用临时密钥试连，双方在正常业务代次上完成双向同步后才把绑定写入 NVS；
 * 确认前超时恢复旧设置，已有决定由 change.c 继续同步。TRIAL/TRIAL_OK 用于
 * 试连确认和重复确认。
 */
#include "internal.h"

/**
 * @brief 由对端公钥派生 ESP-NOW 密钥和握手确认值。
 *
 * 把 32 字节 ECDH 共享秘密、按“发起方 MAC、响应方 MAC、发起方挑战、
 * 响应方挑战”固定排序的 52 字节输入追加分隔字节 1 做 SHA-256，取前
 * 16 字节作为 LMK；追加分隔字节 2 做 SHA-256 得到 32 字节 proof。
 * 角色不同但双方排序一致，因此派生出相同结果。含共享秘密的输入缓冲在
 * 返回前清零；局部 hash 不清零。
 * @param pub 对端 65 字节非压缩公钥。
 * @return ECDH 协商成功返回 true。
 */
static bool derive(const uint8_t *pub)
{
    Pairing *a = &g.pair;
    uint8_t input[53], hash[32];
    if (!g.h->shared(pub, input))
        return false;
    memcpy(input + 32, a->initiator ? g.mac : a->peer, 6);
    memcpy(input + 38, a->initiator ? a->peer : g.mac, 6);
    wr32(input + 44, a->initiator ? a->nonce : a->other);
    wr32(input + 48, a->initiator ? a->other : a->nonce);
    input[52] = 1;
    g.h->digest(input, sizeof input, hash);
    memcpy(a->lmk, hash, 16);
    input[52] = 2;
    g.h->digest(input, sizeof input, a->proof);
    memset(input, 0, sizeof input);
    return true;
}

/**
 * @brief 安装临时绑定并启动加密试连。
 *
 * 不写 NVS，在内存中更新 g.nv：置 bound、复制对端 MAC 和 LMK，并强制
 * 新链路启用加密（即使配置原先关闭）。保存 previous 供超时回滚，置
 * provisional=true 和 30 秒提交期限；清空链路状态、seen、试连标志，更新
 * 本端代次并清队列。保留 COMMIT/ACCEPT 已装好的试连密钥和远距离档位，
 * 由 pair_finish() 在提交或回滚时重配无线。
 */
static void bind_peer(void)
{
    Settings next = g.nv;
    next.bound = true;
    // Establish every new link with encryption, even when the previous peers differed.
    next.cfg.enc = 1;
    memcpy(next.peer, g.pair.peer, 6);
    memcpy(next.lmk, g.pair.lmk, 16);
    g.pair.previous = g.nv;
    g.pair.provisional = true;
    ++g.binding;
    g.nv = next;
    g.linked = g.link_timed_out = false;
    g.guest = false;
    g.remote_hot = false;
    g.seen = 0;
    g.pair.trial = false;
    g.pair.until = g.now + 30000;
    g.running_enc = true;
    purge(true);
}

/**
 * @brief 解除当前绑定。
 *
 * 先在设置副本中清除 bound/peer/lmk 并持久化；失败时直接返回，内存中的
 * 绑定保持不变。成功后清空全部配对状态，复位链路状态与 seen，清队列并
 * 更新代次，按无绑定状态重配无线，最后记录 UNBOUND 事件。
 */
void disconnect_peer(void)
{
    Settings next = g.nv;
    next.bound = false;
    memset(next.peer, 0, 6);
    memset(next.lmk, 0, 16);
    if (!change_reset() || !persist(&next))
        return;
    ++g.binding;
    memset(&g.pair, 0, sizeof g.pair);
    if (g.guest)
        end_guest();
    g.linked = g.synced = g.peer_host = g.remote_hot = g.link_timed_out = false;
    g.seen = 0;
    purge(true);
    configure_radio();
    event(UNBOUND);
}

/**
 * @brief 发起一次配对发现。
 *
 * 已主动寻找或正在握手时，重复操作不会更换本端挑战。空闲时重置配对上下文：
 * 记录开始时间、随机奇数挑战、seeking=true，并把最近发送时间设为 500 ms
 * 前以便下个 tick 立即广播。
 */
bool pair_start(void)
{
    if (change_pending())
        return false;
    if (g.pair.seeking || g.pair.stage)
        return true;
    if (!wake_radio())
        return false;
    g.radio_sleep_at = g.now;
    g.pair = (Pairing){.since = g.now, .last = g.now - 500, .nonce = g.h->random() | 1, .seeking = true};
    return true;
}

/**
 * @brief 组装并发送当前配对阶段的帧。
 *
 * 负载前 14 字节固定为：目标对端 MAC(6)、本端挑战(4)、对端挑战(4)。
 * OFFER 追加 1 字节本端 seeking 标志（共 15 字节）；INVITE 追加 65 字节
 * 公钥（共 79 字节）；PROOF 追加公钥和前 10 字节 proof（共 89 字节）；
 * COMMIT/ACCEPT 分别追加 proof[10..19]/proof[20..29]（各 24 字节）；
 * TRIAL/TRIAL_OK 只发 14 字节固定部分，由 air() 按类型以单播发送，其余
 * 握手帧为广播。公钥导出失败时返回 false。
 * @param k 要发送的配对阶段类型。
 * @return air() 成功提交无线发送返回 true。
 */
static bool send_stage(unsigned k)
{
    Pairing *a = &g.pair;
    uint8_t p[95] = {0};
    memcpy(p, a->peer, 6);
    wr32(p + 6, a->nonce);
    wr32(p + 10, a->other);
    unsigned n = 14;
    if (k == OFFER)
        p[n++] = a->seeking;
    if (k == INVITE || k == PROOF) {
        if (!g.h->pubkey(p + n))
            return false;
        n += 65;
    }
    if (k == TRIAL || k == TRIAL_OK)
        return air(k, 0, p, n);
    if (k == PROOF || k == COMMIT || k == ACCEPT) {
        unsigned off = k == PROOF ? 0 : k == COMMIT ? 10 : 20;
        memcpy(p + n, a->proof + off, 10);
        n += 10;
    }
    return air(k, 0, p, n);
}

/**
 * @brief 处理收到的配对/试连无线帧。
 *
 * DISCOVER（4 字节）不要求目标 MAC：没有进行中的阶段且未绑定或正在主动
 * 寻找时，惰性生成挑战、记录对端并立即回复 OFFER；已绑定且未主动寻找
 * 的设备忽略。其余帧要求至少 14 字节、目标 MAC 为本机、本端已有挑战，
 * 且负载中的对端挑战等于本端挑战。
 *
 * - OFFER（15 字节）：仅在主动寻找且无阶段时接收，按 MAC 去重后最多保存
 *   4 个候选及其挑战和 active 标志。
 * - INVITE（79 字节）：仅在无阶段且未绑定或正在寻找时接收；正在寻找时
 *   只接受 MAC 小于本机的发起方（低 MAC 优先）。记录对端和挑战，角色设为
 *   响应方，导出并缓存本端公钥、用邀请公钥派生密钥，进入 PROOF 阶段；
 *   被动响应者收到 DISCOVER 时即已开始计时，此处再重新起算超时。
 * - 后续帧必须来自已选对端且挑战一致：PROOF 在 INVITE 阶段验证公钥和
 *   proof 前 10 字节后进入 COMMIT；COMMIT 在 PROOF/ACCEPT 阶段验证
 *   proof[10..19]，首次以临时 LMK 配置加密单播对端（远距离档）后进入
 *   ACCEPT；ACCEPT 在 COMMIT 阶段验证 proof[20..29] 并配置临时无线，
 *   进入 TRIAL；TRIAL 在 ACCEPT 阶段安装临时绑定并进入 TRIAL_OK，重复帧
 *   只刷新回复时间。发起方在 TRIAL 阶段收到 TRIAL_OK 后安装临时绑定。
 *
 * 任一长度、确认值、密钥派生或无线配置失败都直接忽略该帧或停留在原阶段。
 */
void pair_rx(const uint8_t *mac, unsigned k, const uint8_t *p, unsigned n)
{
    Pairing *a = &g.pair;
    if (k == DISCOVER) {
        if (n != 4 || (g.nv.bound && !a->seeking))
            return;
        // A late button press on the selected peer can change its challenge
        // before it receives our first INVITE. Re-elect roles without extending
        // the original deadline or accepting a switch to a different peer.
        if (a->stage == INVITE && !memcmp(mac, a->peer, 6) && rd32(p) != a->other) {
            a->stage = 0;
            a->initiator = false;
            a->count = 1;
            memcpy(a->mac[0], mac, 6);
            a->active[0] = 1;
            a->challenge[0] = rd32(p);
            a->last = g.now - 500;
        }
        if (a->stage)
            return;
        if (!a->nonce)
            a->nonce = g.h->random() | 1;
        // The offer has to survive the new initiator's discovery window even
        // if the previous attempt stopped just short of the passive timeout.
        // An active search still expires 30 s after the local button press.
        if (!a->seeking)
            a->since = g.now;
        memcpy(a->peer, mac, 6);
        a->other = rd32(p);
        send_stage(OFFER);
        return;
    }
    if (n < 14 || memcmp(p, g.mac, 6) || !a->nonce || rd32(p + 10) != a->nonce)
        return;
    uint32_t nonce = rd32(p + 6);
    if (k == OFFER && n == 15 && a->seeking && !a->stage) {
        unsigned i = 0;
        while (i < a->count && memcmp(mac, a->mac[i], 6))
            i++;
        if (i >= 4)
            return;
        if (i == a->count) {
            memcpy(a->mac[i], mac, 6);
            a->count++;
        }
        a->active[i] = p[14];
        a->challenge[i] = nonce;
        return;
    }
    if (k == INVITE && n == 79 && !a->stage) {
        if (g.nv.bound && !a->seeking)
            return;
        if (a->seeking && memcmp(mac, g.mac, 6) > 0)
            return;
        memcpy(a->peer, mac, 6);
        a->other = nonce;
        a->initiator = false;
        if (!g.h->pubkey(a->pub) || !derive(p + 14))
            return;
        a->stage = PROOF;
        a->last = g.now - 500;
        if (!a->seeking)
            a->since = g.now;
        return;
    }
    if (memcmp(a->peer, mac, 6) || a->other != nonce)
        return;
    if (k == PROOF && a->stage == INVITE && n == 89 && derive(p + 14) && !memcmp(p + 79, a->proof, 10)) {
        a->stage = COMMIT;
        a->last = g.now - 500;
    } else if (k == COMMIT && (a->stage == PROOF || a->stage == ACCEPT) && n == 24 &&
               !memcmp(p + 14, a->proof + 10, 10)) {
        // Keep the old NVS record until the encrypted link works in both directions.
        if (!a->trial) {
            if (!g.h->radio(a->peer, a->lmk, true, 3))
                return;
            g.active_rate = g.h->actual_rate ? g.h->actual_rate() : 3;
        }
        a->trial = true;
        a->stage = ACCEPT;
        a->last = g.now - 500;
    } else if (k == ACCEPT && a->stage == COMMIT && n == 24 && !memcmp(p + 14, a->proof + 20, 10)) {
        if (!g.h->radio(a->peer, a->lmk, true, 3))
            return;
        g.active_rate = g.h->actual_rate ? g.h->actual_rate() : 3;
        a->trial = true;
        a->stage = TRIAL;
        a->last = g.now - 500;
    } else if (k == TRIAL && n == 14 && (a->stage == ACCEPT || a->stage == TRIAL_OK)) {
        if (a->stage == ACCEPT)
            bind_peer();
        a->stage = TRIAL_OK;
        a->last = g.now - 500;
    } else if (k == TRIAL_OK && a->stage == TRIAL && n == 14) {
        bind_peer();
        a->stage = TRIAL_OK;
    }
}

/** @brief 结束试连。调用前须先将 g.nv 指向提交或回滚后的配置。 */
void pair_finish(bool success)
{
    memset(&g.pair, 0, sizeof g.pair);
    g.running_enc = cfg_now.enc;
    if (!success || !g.synced) {
        g.seen = 0;
        g.linked = g.remote_hot = g.guest = false;
        purge(true);
    }
    if (g.standalone)
        g.radio_sleep_at = g.now + 900;
    configure_radio();
    event(success ? BOUND : PAIR_TIMEOUT);
}

/** 发现、试连、代次同步。持久化后的双方确认与断电恢复由 change.c 推进。 */
bool pair_tick(void)
{
    Pairing *a = &g.pair;
    if (!a->nonce)
        return false;
    if (a->stage == TRIAL_OK) {
        if (change_pending())
            return false;
        // Bidirectional generation sync starts the guarded write. Only a
        // durable peer vote can authorize the coordinator to commit it.
        if (g.linked && g.synced) {
            uint32_t id = a->initiator ? a->nonce : a->other;
            if (change_stage(&a->previous, &g.nv, CHANGE_PAIR, a->initiator, id))
                return false;
            a->until = g.now;
        }
        if (due(a->until)) {
            g.nv = a->previous;
            pair_finish(false);
            return false;
        }
        if (a->initiator || age(a->last) < 350)
            return false;
    } else if (age(a->since) >= 30000) {
        if (a->trial)
            configure_radio();
        if (a->seeking || a->stage)
            event(PAIR_TIMEOUT);
        memset(a, 0, sizeof *a);
        return false;
    }
    if (age(a->last) < 195)
        return false;
    if (!a->stage && a->seeking && age(a->since) >= 1400 && a->count) {
        unsigned total = 0, index = 0;
        for (unsigned i = 0; i < a->count; i++)
            if (a->active[i]) {
                index = i;
                total++;
            }
        if ((total == 0 && a->count == 1) || (total == 1 && memcmp(g.mac, a->mac[index], 6) < 0)) {
            memcpy(a->peer, a->mac[index], 6);
            a->other = a->challenge[index];
            a->initiator = true;
            a->stage = INVITE;
        }
    }
    a->last = g.now;
    if (a->stage)
        return send_stage(a->stage);
    if (a->seeking) {
        uint8_t p[4];
        wr32(p, a->nonce);
        return air(DISCOVER, 0, p, 4);
    }
    return false;
}
