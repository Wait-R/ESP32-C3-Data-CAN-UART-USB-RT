/**
 * @file link.c
 * @brief ESP-NOW 点对点链路层：代次同步、可靠业务、心跳、测试与远端配置 RPC。
 *
 * 无线帧由 20 字节头加负载组成。普通单播消息类型为 1～11，广播类型为
 * 128 以上的配对和变更消息。双方通过本端代次（epoch）和对端已见代次（seen）
 * 确认缓存代次：本端清空队列并更新代次后，只有看到对端在帧头回显新代次
 * 才认为同步完成。普通丢包只在原序号上重传，不推进代次；只有配置切换、
 * 过温保护/恢复和重新绑定等主动清理才更新代次。
 */
#include "internal.h"

enum { AIR_VERSION = 3 };

/**
 * @brief 组装并提交一帧 ESP-NOW 报文。
 *
 * 20 字节无线头布局：
 * - [0..2] 固定 C3 4C 03；[3] 消息类型；
 * - [4..7] 本端 epoch；[8..11] 本端已见对端 epoch；[12..15] 消息序号；
 * - [16] bit0 本端管理、bit1 过温、bit2 已被对端管理、bit3 切换延迟、bit7 支持变更确认。
 * - [17] 低 7 位为业务模式，最高位为 usb_end；
 * - [18..19] 本端配置会话剩余毫秒数（仅本端处于管理且最近 60 秒有有效命令时非 0）。
 *
 * body 为 NULL 时仍按 n 发送零填充负载，用于测试探测；广播与否由类型决定
 * （k>=DISCOVER 广播，配对试连 TRIAL/TRIAL_OK 以单播发送）。同一时刻只允许
 * 一帧在途（busy），提交成功后记录类型、序号和提交时间，实际结果由
 * c3_sent() 异步返回。在对端回显当前代次前双方都不会释放自己的队列；
 * 普通丢包不会推进代次。
 * @param k 无线消息类型。
 * @param seq 序号（DATA 块序号、RPC 编号或探测序号）。
 * @param body 负载，可为 NULL。
 * @param n 负载字节数；加 20 字节头后不得超过 C3_MTU。
 * @return 已成功提交给 send 回调返回 true；忙、超长或驱动拒绝返回 false。
 */
bool air(unsigned k, uint32_t seq, const uint8_t *body, unsigned n)
{
    if (!g.radio_on || g.busy || n > C3_MTU - HEAD)
        return false;
    uint8_t p[C3_MTU] = {0xc3, 0x4c, AIR_VERSION, (uint8_t)k};
    wr32(p + 4, g.epoch);
    wr32(p + 8, g.seen);
    wr32(p + 12, seq);
    bool manage = g.host && !g.standalone;
    p[16] = 0x80 | manage | (g.hot << 1) | (g.guest << 2) | (g.delayed << 3);
    p[17] = cfg_now.mode | (cfg_now.usb_end << 7);
    if (manage && age(g.last_host) < 60000)
        wr16(p + 18, 60000 - age(g.last_host));
    if (body)
        memcpy(p + HEAD, body, n);
    if (!g.h->send(p, HEAD + n, k >= DISCOVER))
        return false;
    g.sent_kind = k;
    g.sent_seq = seq;
    g.radio_at = g.now;
    g.busy = true;
    return true;
}

/**
 * @brief 接收无线发送完成结果。
 *
 * 清除 busy 标志。若本次发送的是队首 DATA 块且失败，把该块的 sent 时间
 * 回拨 150 ms，使 radio_tick() 立即重新尝试同一序号，而不必等待重发超时；
 * 块本身及其 started/序号保持不变。
 */
void c3_sent(bool ok, uint32_t now)
{
    g.now = now;
    g.busy = false;
    if (!ok && g.sent_kind == DATA && g.count) {
        Block *d = &g.up[g.first];
        if (d->seq == g.sent_seq)
            d->sent = g.now - 150;
    }
}

/**
 * @brief 根据对端无线头更新链路同步、对端状态和兼容性。
 *
 * 读取对端的 epoch/seen、管理、过温、被管理、延迟标志及配置会话剩余时间。
 * 对端 epoch 变化时更新 seen，并在非本地直通模式、对端处于管理会话或
 * 本端处于 guest 时清空本地业务；同时把心跳时间回拨 1 秒以尽快发送新代次。只有帧头
 * p[8..11] 等于本端 epoch 时才置 synced。
 *
 * 本端刚更新代次的 fence 在首次看到对端回显后清除；仅当非本地直通且本端
 * 不是主机或 guest 时，再清一次本地业务，防止旧数据仍留在设备 FIFO 或
 * 解析器中。管理会话中不做此次清理，以免打断进行中的请求。
 *
 * 对端进入管理且本端不是主机时，本端成为 guest 并记录会话截止时间（上限
 * 60 秒）；对端退出管理时恢复并进入 110 ms 配置切换延迟。最后计算
 * compatible：非本地直通、模式相同、M03 及以上 usb_end 相反，且对端
 * 不处于管理/过温/被管理/延迟任一状态。
 */
static void remote_state(const uint8_t *p)
{
    uint32_t epoch = rd32(p + 4);
    bool changed = g.seen != epoch;
    bool host = !g.standalone && (p[16] & 1) && rd16(p + 18) > 0;
    if (changed) {
        g.seen = epoch;
        if (!local() || host || g.guest)
            purge(false);
        g.last_heart = g.now - 1000;
    }
    g.synced = rd32(p + 8) == g.epoch;
    if (g.fence && g.synced) {
        // Raw input can still be in the device FIFO or lookahead parser even
        // with empty queues. Do not flush an in-progress management request.
        if (!local() && !g.host && !g.guest)
            purge(false);
        g.fence = false;
    }
    g.remote_hot = (p[16] & 2) != 0;
    g.remote_v6 = (p[16] & 0x80) != 0;
    g.peer_host = host;
    if (host && !g.host) {
        if (!g.guest && !changed)
            purge(false);
        g.guest = true;
        unsigned ms = rd16(p + 18);
        g.guest_end = g.now + (ms > 60000 ? 60000 : ms);
    } else if (!host && g.guest) {
        end_guest();
        if (!changed)
            purge(false);
    }
    g.route_mismatch = !local() && ((p[17] & 127) != cfg_now.mode ||
                                   (cfg_now.mode >= 3 && (p[17] >> 7) == cfg_now.usb_end));
    g.compatible = !local() && !g.route_mismatch && !(p[16] & 15);
}

/**
 * @brief 处理一帧收到的 ESP-NOW 报文。
 *
 * 先校验长度、固定头、版本并过滤本端 MAC；广播配对和单播试连类型直接
 * 交给 pair_rx()，试连期间丢弃其他所有业务。CHANGE 交给 change.c；其余
 * 帧要求已绑定且发送方等于绑定对端。EPOCH_PROBE/EPOCH_ECHO 在普通类型
 * 范围检查前单独处理并限定为空负载，回显还须匹配本端待验证的挑战；其他
 * 普通类型必须在 HEART～PONG 范围（HEART 要求空负载且序号为 0）。
 *
 * 从断线恢复时记录 RECOVERED 和测试重连时间，并把心跳时间回拨 1 秒；
 * 随后刷新 linked/contact/rssi 并调用 remote_state()。若对端尚未回显
 * 本端代次（synced=false），只更新链路状态，不处理请求、确认或业务。
 *
 * 同步后按类型处理：REQUEST/RESPONSE 交给远端配置 RPC；PROBE 在 guest
 * 且双方未过温、长度 32/900 时记录待回 PONG；PONG 若匹配当前测试序号则
 * 统计本次等待时长；本地直通、业务暂停或对端不兼容时忽略后续业务。ACK
 * 只在命中已开始发送的队首块时释放队列；DATA（长度大于 1）只在序号比
 * 上次新（或首次）时交付，重复/旧帧不重复输出，但合法 DATA 都会安排一次
 * ACK。若交付因输出队列满而失败则不设置 ACK，交由对端重传。
 */
void c3_receive(const uint8_t mac[6], const uint8_t *p, size_t n, int rssi, uint32_t now)
{
    g.now = now;
    if (!g.radio_on)
        return;
    if (n < HEAD || n > C3_MTU || p[0] != 0xc3 || p[1] != 0x4c || p[2] != AIR_VERSION || !rd32(p + 4) ||
        !memcmp(mac, g.mac, 6))
        return;
    unsigned k = p[3];
    const uint8_t *b = p + HEAD;
    n -= HEAD;
    if (k == CHANGE) {
        change_receive(mac, b, n);
        return;
    }
    // A newly local host still answers epoch probes during the brief RF
    // shutdown grace period so a guest can validate the release heartbeat.
    if (g.standalone && !g.pair.seeking && !g.pair.stage && k != EPOCH_PROBE)
        return;
    if (k >= DISCOVER || k == TRIAL || k == TRIAL_OK) {
        if ((p[16] & 0x80) && !change_pending())
            pair_rx(mac, k, b, n);
        return;
    }
    if (g.pair.trial || !g.nv.bound || memcmp(mac, g.nv.peer, 6))
        return;

    // Epochs start at a random value on reboot. A numerically lower value may
    // be legitimate, but a delayed DATA or even a full old HEART must never
    // clear deduplication. Ask the current peer to echo a fresh challenge.
    // An echo is single-use. No stale packet refreshes contact or guest state.
    uint32_t seq = rd32(p + 12);
    if (k == EPOCH_PROBE) {
        if (!n && seq)
            g.epoch_echo = seq;
        return;
    }
    if (g.standalone && (!g.pair.provisional || (k != HEART && k != EPOCH_ECHO)))
        return;
    if (k == EPOCH_ECHO) {
        if (n || !g.epoch_probe || seq != g.epoch_probe)
            return;
        g.epoch_probe = 0;
    } else {
        if (k < HEART || k > PONG || (k == HEART && (n || seq)))
            return;
        if (!g.linked || rd32(p + 4) != g.seen) {
            if (k == HEART && !g.epoch_probe) {
                g.epoch_probe = g.h->random() | 1;
                g.probe_at = g.now - 120;
            }
            return;
        }
        if (g.epoch_probe || rd32(p + 8) != g.epoch) {
            if (k == HEART)
                g.last_heart = g.now - 1000;
            return;
        }
    }
    if (!g.linked) {
        if (g.test.kind && g.test.disconnects)
            g.test.reconnect = age(g.down_at);
        g.last_heart = g.now - 1000;
    }
    g.linked = true;
    g.contact = g.now;
    g.rssi = rssi;
    remote_state(p);
    if (g.link_timed_out) {
        g.link_timed_out = false;
        event(RECOVERED);
    }
    if (!g.synced)
        return;
    if (k == REQUEST) {
        remote_req(seq, b, n);
        return;
    }
    if (k == RESPONSE) {
        remote_reply(seq, b, n);
        return;
    }
    if (k == PROBE && g.guest && !g.hot && !g.remote_hot && (n == 32 || n == 900)) {
        g.pong = seq;
        g.active_test = true;
    }
    TestState *t = &g.test;
    if (k == PONG && t->kind && t->waiting && seq == t->seq) {
        uint32_t dt = age(t->last);
        t->rx++;
        t->waiting = false;
        t->total += dt;
        if (dt > t->max)
            t->max = dt;
    }
    if (local() || c3_paused() || !g.compatible)
        return;
    if (k == ACK && g.count && g.up[g.first].started && seq == g.up[g.first].seq)
        dequeue(false);
    if (k == DATA && n > 1) {
        if (!g.got_seq || (int32_t)(seq - g.last_seq) > 0) {
            bool ok = b[0] >= CAN_RESULT ? can_remote(b[0], b + 1, n - 1)
                                         : deliver(b[0], b + 1, n - 1, 0);
            if (!ok)
                return;
            g.got_seq = true;
            g.last_seq = seq;
        }
        g.ack = true;
        g.ack_seq = seq;
    }
}

/**
 * @brief 推进一次链路测试探测或超时判定。
 *
 * 测试发送零填充的 PROBE（kind=1 为 32 字节，kind=2 为 900 字节），并在
 * 收到同序号 PONG 时由 c3_receive() 统计。等待应答超时为普通档 60 ms、
 * 远距离档 180 ms：首次超时在同一序号重发一次并计入 retries；重发后仍
 * 超时则计入 lost 并结束该探测。测距模式两次新探测至少间隔 100 ms；
 * 吞吐模式不做额外间隔。过温（本端或对端）时不推进测试。
 *
 * @return 进入重发尝试或新探测尝试时返回 true，即使 air() 提交失败也会
 *         阻止同 tick 的后续业务。无测试、等待未到期、过温或未到新探测
 *         间隔时返回 false；重发后再次超时先记 lost，若测距模式距上次
 *         发送仍不足 100 ms，本次调用也返回 false。
 */
static bool measure(void)
{
    TestState *t = &g.test;
    if (!t->kind || g.hot || g.remote_hot)
        return false;
    if (t->waiting) {
        if (age(t->last) < (g.active_rate == 3 ? 180u : 60u))
            return false;
        if (!t->bytes) {
            if (air(PROBE, t->seq, NULL, t->kind == 1 ? 32 : 900)) {
                t->retries++;
                t->bytes = 1;
                t->last = g.now;
            }
            return true;
        }
        ++t->lost;
        t->waiting = false;
    }
    if (t->kind == 1 && age(t->last) < 100)
        return false;
    if (air(PROBE, t->seq + 1, NULL, t->kind == 1 ? 32 : 900)) {
        t->seq++;
        t->tx++;
        t->last = g.now;
        t->waiting = true;
        t->bytes = 0;
    }
    return true;
}

/**
 * @brief 自动选择无线速率档位。
 *
 * 固定档位（radio!=0）或距上次评估不足 1.5 秒时直接返回。RSSI 强于
 * -62 dBm 用高速档（1），弱于 -78 dBm 或断线用远距离档（3），中间区域
 * 保持当前档位；当前为高速但弱于 -68、或当前为远距离但强于 -72 时回到
 * 均衡档（2），用回差避免临界点频繁切换。档位变化时立即重配无线。
 */
static void auto_rate(void)
{
    if (cfg_now.radio || age(g.last_rate) < 1500)
        return;
    unsigned rate = g.rate;
    if (!g.linked || g.rssi < -78)
        rate = 3;
    else if (g.rssi > -62)
        rate = 1;
    else if ((rate == 1 && g.rssi < -68) || (rate == 3 && g.rssi > -72))
        rate = 2;
    g.last_rate = g.now;
    if (rate != g.rate) {
        g.rate = rate;
        configure_radio();
    }
}

/** 本地模式只在临时配对及退出原无线会话时发送同步心跳。 */
static void standalone_tick(void)
{
    if (g.pair.seeking || g.pair.stage) {
        if (!g.pair.provisional)
            return;
    } else if (change_pending() || g.change_send) {
        return;
    } else if (!g.nv.bound || due(g.radio_sleep_at)) {
        if (!g.h->radio_power(false)) {
            c3_fault(0, 1, g.now);
            g.radio_sleep_at = g.now + 1000;
            return;
        }
        g.radio_on = g.linked = g.synced = g.peer_host = g.remote_hot = false;
        g.compatible = g.active_test = g.ack = false;
        g.seen = g.reply_n = 0;
        g.epoch_probe = g.epoch_echo = 0;
        g.rssi = 0;
        g.active_rate = 0;
        return;
    }
    if (age(g.last_heart) >= 120 && air(HEART, 0, NULL, 0))
        g.last_heart = g.now;
}

/**
 * @brief 推进无线链路的主状态机。
 *
 * 处理顺序：
 * 1. 重试故障射频或待变更所需的上电；change_tick() 已提交变更帧则结束本 tick。
 * 2. 1.8 秒未收到对端帧则标记断线、累计断线次数和测试断线数并写事件；
 *    非可靠模式下丢弃等待超过 100 ms 的上行队首块；在途发送超过 300 ms
 *    则报接口错误并释放 busy。
 * 3. 推进配对，已提交帧则结束本 tick；补发 EPOCH_ECHO，按 120 ms 间隔重发
 *    EPOCH_PROBE；本机直通模式单独推进并返回，试连期间或未绑定则停止普通链路。
 * 4. 非临时绑定时自动调整速率。
 * 5. 按优先级提交：远端配置应答、ACK、guest 的 PONG、心跳（同步后约
 *    350 ms、未同步约 120 ms）；再确认已连接、已同步且不等待探测。
 * 6. 远端配置请求每 100 ms 重发，但等待双端 APPLY 的变更应答时暂停重发；
 *    随后推进链路测试，最后才处理业务 DATA 队首块。
 *
 * 业务块未开始时若为不足 900 字节的 BYTES 块，会等待 3 ms 合并串口碎片；
 * 已开始发送的块在普通档等待 14 ms、远距离档等待 110 ms 后用同一序号
 * 重传，重传计入 retries 并写 RETRY 事件，直到收到 ACK。
 */
void radio_tick(void)
{
    if (g.radio_fault && !g.standalone && due(g.radio_retry) && !g.busy &&
        !g.pair.trial && !g.pair.provisional) {
        g.radio_retry = g.now + 500;
        if (wake_radio())
            configure_radio();
    }
    if ((change_pending() || g.change_send) && !g.radio_on && due(g.radio_retry)) {
        g.radio_retry = g.now + 500;
        wake_radio();
    }
    if (change_tick())
        return;
    if (!g.radio_on)
        return;
    if (!g.standalone && g.linked && age(g.contact) >= 1800) {
        g.linked = g.synced = false;
        g.down_at = g.now;
        g.link_timed_out = true;
        g.stats.disconnects++;
        event(DISCONNECTED);
        if (g.test.kind)
            g.test.disconnects++;
    }
    if (!cfg_now.reliable)
        while (g.count && age(g.up[g.first].stamp) > 100)
            dequeue(true);
    if (g.busy) {
        if (age(g.radio_at) < 300)
            return;
        g.busy = false;
        c3_fault(0, 1, g.now);
    }
    if (pair_tick())
        return;
    if (g.epoch_echo && air(EPOCH_ECHO, g.epoch_echo, NULL, 0)) {
        g.epoch_echo = 0;
        return;
    }
    if (g.epoch_probe && age(g.probe_at) >= 120 && air(EPOCH_PROBE, g.epoch_probe, NULL, 0)) {
        g.probe_at = g.now;
        return;
    }
    if (g.standalone) {
        standalone_tick();
        return;
    }
    if (g.pair.trial || !g.nv.bound)
        return;
    if (!g.pair.provisional)
        auto_rate();
    if (g.reply_n) {
        if (air(RESPONSE, g.reply_id, g.reply, g.reply_n))
            g.reply_n = 0;
        return;
    }
    if (g.ack) {
        if (air(ACK, g.ack_seq, NULL, 0))
            g.ack = false;
        return;
    }
    if (g.active_test && g.guest) {
        if (air(PONG, g.pong, NULL, 0))
            g.active_test = false;
        return;
    }
    if (age(g.last_heart) >= (g.synced ? 350u : 120u)) {
        if (air(HEART, 0, NULL, 0))
            g.last_heart = g.now;
        return;
    }
    if (!g.linked || !g.synced || g.epoch_probe)
        return;
    if (g.req_n && !(g.req[0] == APPLY && g.req_n == CFG + 5 && g.change_reply) &&
        age(g.req_at) >= 100) {
        if (air(REQUEST, g.rpc, g.req, g.req_n))
            g.req_at = g.now;
        return;
    }
    if (measure() || c3_paused() || local() || !g.compatible || !g.count)
        return;
    Block *d = &g.up[g.first];
    unsigned timeout = g.active_rate == 3 ? 110 : 14;
    if (d->started && age(d->sent) < timeout)
        return;
    if (!d->started && d->kind == BYTES && d->n < PAYLOAD && age(d->stamp) < 3)
        return;
    uint8_t body[1 + PAYLOAD];
    body[0] = d->kind;
    memcpy(body + 1, d->data, d->n);
    if (air(DATA, d->seq, body, 1 + d->n)) {
        if (d->started) {
            g.stats.retries++;
            event(RETRY);
        }
        d->started = true;
        d->sent = g.now;
    }
}
