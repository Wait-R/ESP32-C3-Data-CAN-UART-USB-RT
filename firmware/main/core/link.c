/*
 * link.c - ESP-NOW 应用层链路：分片、重组、窗口、ACK 重传、心跳、配对
 * 《需求规格说明书》§4
 *
 * 线程模型：本文件中的函数全部假定在**同一个任务上下文**里调用
 * （平台层把 ESP-NOW 回调的内容投递到队列，再由链路任务取出来喂进来）。
 */
#include "app_core.h"
#include <string.h>

/* ---------------- 内部工具 ---------------- */

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

/* 按字节比较 MAC（字典序）。
 * 配对方式 1 用它比出"谁大谁应答"，避免两端同时生成密钥。 */
static int mac_cmp(const uint8_t *a, const uint8_t *b)
{
    for (int i = 0; i < 6; i++) {
        if (a[i] != b[i]) {
            return (a[i] < b[i]) ? -1 : 1;
        }
    }
    return 0;
}

/* ---------------- 初始化 ---------------- */

void link_init(link_t *l, const link_env_t *env, cfg_t *cfg, stats_t *stats)
{
    memset(l, 0, sizeof(*l));
    l->env = env;
    l->cfg = cfg;
    l->stats = stats;
    l->tx_busy = -1;
    l->next_msg_id = 1;
    l->linked = false;
    l->pairing = false;
    l->last_rx_ms = 0;
    l->peer_rssi = 0;
}

void link_set_local_mac(link_t *l, const uint8_t mac[6])
{
    memcpy(l->local_mac, mac, 6);
}

bool link_has_peer(const link_t *l)
{
    return cfg_has_peer(l->cfg);
}

bool link_is_linked(const link_t *l)
{
    return l->linked;
}

bool link_is_pairing(const link_t *l)
{
    return l->pairing;
}

uint32_t link_free_slots(const link_t *l)
{
    uint32_t n = 0;
    for (int i = 0; i < LINK_SLOTS; i++) {
        if (l->slots[i].state == LINK_SLOT_FREE) {
            n++;
        }
    }
    return n;
}

/* ---------------- 控制帧队列 ---------------- */

static bool ctrl_push(link_t *l, const uint8_t *frame, uint16_t len, bool bcast)
{
    if (l->ctrl_cnt >= LINK_CTRLQ) {
        return false;
    }
    uint8_t idx = (uint8_t)((l->ctrl_head + l->ctrl_cnt) % LINK_CTRLQ);
    memcpy(l->ctrl[idx], frame, len);
    l->ctrl_len[idx] = len;
    l->ctrl_bcast[idx] = bcast ? 1 : 0;
    l->ctrl_cnt++;
    return true;
}

static bool ctrl_pop(link_t *l, uint8_t *frame, uint16_t *len, bool *bcast)
{
    if (!l->ctrl_cnt) {
        return false;
    }
    uint8_t idx = l->ctrl_head;
    *len = l->ctrl_len[idx];
    *bcast = l->ctrl_bcast[idx] != 0;
    memcpy(frame, l->ctrl[idx], *len);
    l->ctrl_cnt--;
    l->ctrl_head = (uint8_t)((l->ctrl_head + 1) % LINK_CTRLQ);
    return true;
}

/* ---------------- 应答帧入队 ---------------- */

static void enqueue_ack(link_t *l, uint16_t msg_id, uint8_t index)
{
    uint8_t f[LINK_HDR_LEN];
    f[0] = LINK_VER;
    f[1] = LINK_T_ACK;
    f[2] = 0;
    f[3] = 0;
    put_u16(&f[4], msg_id);
    f[6] = 0;
    f[7] = index;
    f[8] = 0;
    /* ACK 队列满了就丢掉这条 ACK，让对端靠超时重传 */
    (void)ctrl_push(l, f, LINK_HDR_LEN, false);
}

/* ---------------- 状态帧 ---------------- */

static void enqueue_status(link_t *l)
{
    uint8_t f[LINK_MAX_FRAME];
    uint8_t payload[LINK_STATUS_LEN];
    int n = 0;
    if (l->env->status_fill) {
        n = l->env->status_fill(payload, sizeof(payload), l->env->ud);
    }
    if (n < 0) {
        n = 0;
    }
    if (n > LINK_MAX_PAYLOAD) {
        n = LINK_MAX_PAYLOAD;
    }
    f[0] = LINK_VER;
    f[1] = LINK_T_STATUS;
    f[2] = 0;
    f[3] = (l->cfg->enc ? LINK_F_ENC : 0);
    put_u16(&f[4], l->next_msg_id++);
    f[6] = 1;
    f[7] = 0;
    f[8] = (uint8_t)n;
    if (n) {
        memcpy(&f[LINK_HDR_LEN], payload, (size_t)n);
    }
    (void)ctrl_push(l, f, (uint16_t)(LINK_HDR_LEN + n), false);
}

/* ---------------- 远程配置帧 ---------------- */

/* 组装一帧 LINK_T_CFG 并塞进控制队列。
 *
 * 载荷格式：op(1) seq(1) len(1) text[len]
 *   op   = LINK_CFG_OP_*
 *   seq  = 0..255 回绕，接收侧靠它做幂等去重（重传帧不能被执行两次）
 *   text = 一行配置命令（不含换行），ACK/NAK 时为空
 *
 * 走 ctrl 队列而不是数据槽：配置命令必须优先于业务数据发出，
 * 而且它不需要窗口/重传那套机制（配置期本来就没有业务数据在跑）。 */
static void enqueue_cfg(link_t *l, uint8_t op, uint8_t seq,
                        const uint8_t *text, size_t len)
{
    uint8_t f[LINK_MAX_FRAME];
    if (len > LINK_CFG_TEXT_MAX) {
        len = LINK_CFG_TEXT_MAX;
    }
    f[0] = LINK_VER;
    f[1] = LINK_T_CFG;
    f[2] = 0;
    f[3] = (l->cfg->enc ? LINK_F_ENC : 0);
    put_u16(&f[4], l->next_msg_id++);
    f[6] = 1;
    f[7] = 0;
    f[8] = (uint8_t)(LINK_CFG_HDR_LEN + len);
    uint8_t *p = &f[LINK_HDR_LEN];
    p[0] = op;
    p[1] = seq;
    p[2] = (uint8_t)len;
    if (len) {
        memcpy(p + LINK_CFG_HDR_LEN, text, len);
    }
    (void)ctrl_push(l, f, (uint16_t)(LINK_HDR_LEN + LINK_CFG_HDR_LEN + len),
                    false);
}

int link_send_cfg(link_t *l, uint8_t op, uint8_t seq,
                  const uint8_t *text, size_t len)
{
    if (!l) {
        return -1;
    }
    if (!cfg_has_peer(l->cfg)) {
        return -1;
    }
    if (l->ctrl_cnt >= LINK_CTRLQ) {
        return -1;
    }
    enqueue_cfg(l, op, seq, text, len);
    return 0;
}

/* seq 去重。
 *
 * 为什么用"差值"而不是相等比较：seq 是 8 位的，255 之后回绕到 0。
 * 用 (int8_t)(a - b) > 0 判断"a 比 b 新"，回绕时仍然成立
 * （0 比 255 新一格，0-255 = 1 > 0）。
 *
 * 为什么只记一个 last：配置命令是严格串行的（主机发一条、等 ACK、
 * 再发下一条），不需要滑动窗口。记住"最后执行过的那个"就够了：
 * 重传帧的 seq 会等于 last（或更旧），直接判为重复。 */
bool link_cfg_seq_is_new(link_t *l, uint8_t seq)
{
    if (!l->last_cfg_seq_valid) {
        return true;
    }
    return (int8_t)(seq - l->last_cfg_seq) > 0;
}

void link_cfg_seq_mark(link_t *l, uint8_t seq)
{
    if (link_cfg_seq_is_new(l, seq)) {
        l->last_cfg_seq = seq;
        l->last_cfg_seq_valid = true;
    }
}

bool link_peer_cfg_active(const link_t *l)
{
    return l->peer_cfg_active;
}

/* ---------------- 配对帧 ---------------- */

static void enqueue_pair(link_t *l)
{
    uint8_t f[LINK_MAX_FRAME];
    f[0] = LINK_VER;
    f[1] = LINK_T_PAIR;
    f[2] = 0;
    f[3] = 0;
    put_u16(&f[4], l->next_msg_id++);
    f[6] = 1;
    f[7] = 0;
    uint8_t n = 2 + 6 + 1 + 4;    /* magic | own_mac | role | nonce */
    f[8] = n;
    uint8_t *p = &f[LINK_HDR_LEN];
    put_u16(p, (uint16_t)LINK_MAGIC_PAIR);
    memcpy(p + 2, l->local_mac, 6);
    p[8] = l->cfg->role;
    l->env->rng(p + 9, 4, l->env->ud);
    (void)ctrl_push(l, f, (uint16_t)(LINK_HDR_LEN + n), true);
}

/* 生成 PAIR_RSP。载荷不写对端 MAC —— 接收方靠 ESP-NOW 的
 * 源地址（回调里的 mac）来判断是谁应答的，比在载荷里再抄一遍可靠，
 * 也省 6 字节。lmk 是**由应答方生成的**新密钥，随应答单向下发。 */
static void enqueue_pair_rsp(link_t *l, const uint8_t *lmk)
{
    uint8_t f[LINK_MAX_FRAME];
    f[0] = LINK_VER;
    f[1] = LINK_T_PAIR_RSP;
    f[2] = 0;
    f[3] = 0;
    put_u16(&f[4], l->next_msg_id++);
    f[6] = 1;
    f[7] = 0;
    uint8_t n = (uint8_t)(2 + 6 + 1 + 16);   /* magic | own_mac | role | lmk */
    f[8] = n;
    uint8_t *p = &f[LINK_HDR_LEN];
    put_u16(p, (uint16_t)LINK_MAGIC_PAIR_RSP);
    memcpy(p + 2, l->local_mac, 6);
    p[8] = l->cfg->role;
    memcpy(p + 9, lmk, 16);
    (void)ctrl_push(l, f, (uint16_t)(LINK_HDR_LEN + n), false);
}

/* ---------------- 配对完成 ---------------- */

static void pairing_complete(link_t *l, const uint8_t *peer_mac,
                             const uint8_t *lmk)
{
    memcpy(l->cfg->peer_mac, peer_mac, 6);
    memcpy(l->cfg->lmk, lmk, 16);
    l->pairing = false;
    l->last_rx_ms = l->now;
    if (l->env->pair_saved) {
        l->env->pair_saved(peer_mac, lmk, l->env->ud);
    }
    if (l->env->peer_set) {
        /* 配对期间一律明文；加密在下面延后生效，避免两端不同步 */
        l->env->peer_set(peer_mac, lmk, false, l->env->ud);
    }
    l->enc_apply_at = l->now + 2000;
    l->enc_applied = l->cfg->enc ? 0 : 1;
}

/* ---------------- 对外：配对控制 ---------------- */

void link_start_pairing(link_t *l, uint32_t now_ms)
{
    l->pairing = true;
    l->now = now_ms;
    l->pair_until = now_ms + LINK_PAIR_WIN_MS;
    l->last_pair_bcast = now_ms - LINK_PAIR_BCAST_MS;   /* 立刻广播一次 */
    l->linked = false;
}

void link_unpair(link_t *l)
{
    memset(l->cfg->peer_mac, 0, 6);
    memset(l->cfg->lmk, 0, 16);
    l->pairing = false;
    l->linked = false;
    l->enc_applied = 0;
    for (int i = 0; i < LINK_SLOTS; i++) {
        l->slots[i].state = LINK_SLOT_FREE;
    }
    l->ctrl_cnt = 0;
    if (l->env->peer_clear) {
        l->env->peer_clear(l->env->ud);
    }
}

/* ---------------- 对外：数据入队 ---------------- */

/* 把一条完整报文切成分片、占好发送槽位。**不立即发送**，只排队；
 * 真正的发送由 link_pump() 按窗口节奏推进。
 *
 * 返回值（调用方靠它决定是"重试下拍"还是"丢弃"）：
 *   LINK_Q_OK     已入队，可以把源数据从环缓冲里消费掉
 *   LINK_Q_RETRY  槽位不够（当前有消息在飞），源数据留着下拍再来
 *   LINK_Q_NOPEER 还没配对，没有任何可发送的对象
 *   LINK_Q_INVAL  参数非法或报文超长（超过 LINK_MAX_FRAG 片）
 *
 * 为什么要"要么整条入队、要么完全不入队"：分片发送中途失败会让对端
 * 永远收不齐一条报文（重组表 2 s 后丢弃），所以先算好片数、
 * 确认空槽数量足够，再动手填——避免半条消息污染链路。 */
int link_queue_data(link_t *l, uint8_t src, const uint8_t *data, size_t len)
{
    if (src < PORT_CAN || src > PORT_USB) {
        return LINK_Q_INVAL;
    }
    if (len == 0 || len > LINK_MAX_MSG) {
        return LINK_Q_INVAL;
    }
    if (!cfg_has_peer(l->cfg)) {
        return LINK_Q_NOPEER;
    }

    uint8_t frags = (uint8_t)((len + LINK_MAX_PAYLOAD - 1) / LINK_MAX_PAYLOAD);
    if (frags > LINK_MAX_FRAG) {
        return LINK_Q_INVAL;
    }
    if (link_free_slots(l) < frags) {
        return LINK_Q_RETRY;
    }

    uint16_t msg_id = l->next_msg_id++;

    size_t off = 0;
    for (uint8_t i = 0; i < frags; i++) {
        int slot = -1;
        for (int s = 0; s < LINK_SLOTS; s++) {
            if (l->slots[s].state == LINK_SLOT_FREE) {
                slot = s;
                break;
            }
        }
        if (slot < 0) {
            return LINK_Q_RETRY;   /* 理论上前面已判过，防御性处理 */
        }
        size_t chunk = len - off;
        if (chunk > LINK_MAX_PAYLOAD) {
            chunk = LINK_MAX_PAYLOAD;
        }
        link_slot_t *S = &l->slots[slot];
        uint8_t flags = 0;
        if (i == 0) {
            flags |= LINK_F_FIRST;
        }
        if (i == frags - 1) {
            flags |= LINK_F_LAST;
        }
        if (l->cfg->enc && l->enc_applied) {
            flags |= LINK_F_ENC;
        }
        if (l->cfg->ack) {
            flags |= LINK_F_ACKREQ;
        }
        S->state = LINK_SLOT_QUEUED;
        S->retries = 0;
        S->index = i;
        S->total = frags;
        S->msg_id = msg_id;
        S->len = (uint16_t)(LINK_HDR_LEN + chunk);
        S->deadline = 0;

        S->frame[0] = LINK_VER;
        S->frame[1] = LINK_T_DATA;
        S->frame[2] = src;
        S->frame[3] = flags;
        put_u16(&S->frame[4], msg_id);
        S->frame[6] = frags;
        S->frame[7] = i;
        S->frame[8] = (uint8_t)chunk;
        memcpy(&S->frame[LINK_HDR_LEN], data + off, chunk);
        off += chunk;
    }
    return LINK_Q_OK;
}

/* ---------------- 发送 ---------------- */

static uint32_t count_inflight(const link_t *l)
{
    uint32_t n = 0;
    for (int i = 0; i < LINK_SLOTS; i++) {
        if (l->slots[i].state == LINK_SLOT_SENT) {
            n++;
        }
    }
    return n;
}

/* tag 取值见 link_t::tx_busy 的注释：0 = 控制帧，i+1 = 第 i 号数据槽 */
static void try_send_frame(link_t *l, const uint8_t *frame, uint16_t len,
                           bool bcast, int8_t tag)
{
    if (!l->env->send) {
        return;
    }
    int rc = l->env->send((struct link *)l, frame, len, bcast, l->env->ud);
    if (rc < 0) {
        /* 立即失败：不置 busy，由调用方原地重试 */
        return;
    }
    l->tx_busy = tag;
    l->tx_busy_at = l->now;
    l->tx_frames++;
    /* 只有数据帧计入 tx_bytes，控制帧（心跳 / ACK / 配对）不计。
     * 理由：这个计数器唯一的消费者是彩灯的速率判据，而"有没有数据在跑"
     * 指的是业务数据，不是链路自己维持连接的开销。心跳 1 s 一帧 31 字节
     * 合 31 B/s，如果也算进来，安静链路会稳定显示 30 B/s 以上，
     * 死区阈值就没法取了（现在死区是 50 B/s，余量本来就不宽）。
     * 对端侧 rx_bytes 同样只统计 DATA 帧，两边口径一致。 */
    if (tag > 0) {
        l->stats->tx_bytes += len;
    }
}

/* 推进一步发送：每调用一次最多发出一帧，返回 1 表示"这一拍已经用掉了"。
 *
 * 之所以一次只发一帧而不循环发满窗口，是被 ESP-NOW 的顺序约束逼的：
 * 官方文档明确说两次 esp_now_send 间隔过短会导致发送回调乱序，
 * 而回调乱序会直接打乱我们的重传状态机。所以策略是
 * "上一帧的 callback 回来之前，一帧都不发"（tx_busy >= 0 就返回）。
 *
 * 优先级：控制帧（ACK / 心跳 / 配对）先于数据帧——ACK 晚了会触发
 * 对端重传，等于把带宽浪费一倍；心跳晚了会让对端误判离线。
 */
int link_pump(link_t *l, uint32_t now_ms)
{
    l->now = now_ms;
    if (l->tx_busy >= 0) {
        return 0;   /* 上一帧还没回调，必须等（ESP-NOW 顺序约束） */
    }

    /* 1) 控制帧优先 */
    uint8_t frame[LINK_MAX_FRAME];
    uint16_t len = 0;
    bool bcast = false;
    while (ctrl_pop(l, frame, &len, &bcast)) {
        /* 没有对端的单播控制帧（心跳）直接丢掉 */
        if (!bcast && !cfg_has_peer(l->cfg)) {
            continue;
        }
        try_send_frame(l, frame, len, bcast, 0);
        return 1;
    }

    /* 2) 数据帧，受发送窗口限制 */
    if (count_inflight(l) >= LINK_WIN) {
        return 0;
    }
    for (int i = 0; i < LINK_SLOTS; i++) {
        link_slot_t *S = &l->slots[i];
        if (S->state != LINK_SLOT_QUEUED) {
            continue;
        }
        if (!cfg_has_peer(l->cfg)) {
            return 0;
        }
        try_send_frame(l, S->frame, S->len, false, (int8_t)(i + 1));
        if (l->tx_busy >= 0) {
            S->state = LINK_SLOT_SENT;
            S->deadline = now_ms + LINK_ACK_TO_MS;
            return 1;
        }
        return 0;
    }
    return 0;
}

static void free_slot(link_t *l, link_slot_t *S, bool success)
{
    if (success && S->index == S->total - 1) {
        l->stats->tx_ok++;
    }
    S->state = LINK_SLOT_FREE;
}

void link_on_send_cb(link_t *l, bool ok, uint32_t now_ms)
{
    l->now = now_ms;
    int8_t tag = l->tx_busy;
    l->tx_busy = -1;
    if (ok || tag <= 0) {
        /* 成功，或者刚在飞的是控制帧（控制帧丢了不在这里补：
         * 心跳下一拍会重发，ACK 丢了靠对端重传触发，配对帧由窗口周期广播兜住） */
        return;
    }
    /* 交给 Wi-Fi 层就失败了：只把这**一**槽退回 QUEUED 立刻重发。
     * 注意不能动 retries——那一项是"等不到 ACK"的计数，
     * 这里压根没进入过 air，不该消耗重传额度。 */
    int i = tag - 1;
    if (i < LINK_SLOTS && l->slots[i].state == LINK_SLOT_SENT) {
        l->slots[i].state = LINK_SLOT_QUEUED;
    }
}

/* ---------------- 重组 ---------------- */

static bool done_contains(const link_t *l, uint16_t msg_id)
{
    for (uint8_t i = 0; i < l->done_cnt; i++) {
        uint8_t idx = (uint8_t)((l->done_head + i) % LINK_DONE_CACHE);
        if (l->done_ids[idx] == msg_id) {
            return true;
        }
    }
    return false;
}

static void done_add(link_t *l, uint16_t msg_id)
{
    if (l->done_cnt < LINK_DONE_CACHE) {
        uint8_t idx = (uint8_t)((l->done_head + l->done_cnt) % LINK_DONE_CACHE);
        l->done_ids[idx] = msg_id;
        l->done_cnt++;
    } else {
        l->done_ids[l->done_head] = msg_id;
        l->done_head = (uint8_t)((l->done_head + 1) % LINK_DONE_CACHE);
    }
}

static link_rxmsg_t *reasm_find(link_t *l, uint8_t src, uint16_t msg_id)
{
    for (int i = 0; i < LINK_MAX_RXMSG; i++) {
        if (l->rxmsg[i].used && l->rxmsg[i].msg_id == msg_id &&
            l->rxmsg[i].src == src) {
            return &l->rxmsg[i];
        }
    }
    return NULL;
}

static link_rxmsg_t *reasm_alloc(link_t *l, uint8_t src, uint16_t msg_id,
                                 uint8_t total)
{
    for (int i = 0; i < LINK_MAX_RXMSG; i++) {
        if (!l->rxmsg[i].used) {
            link_rxmsg_t *m = &l->rxmsg[i];
            m->used = true;
            m->src = src;
            m->total = total;
            m->mask = 0;
            m->got = 0;
            m->msg_id = msg_id;
            m->len = 0;
            m->last_ms = l->now;
            return m;
        }
    }
    return NULL;
}

static void reasm_free(link_rxmsg_t *m)
{
    m->used = false;
    m->len = 0;
}

/* ---------------- 收帧入口 ---------------- */

/* 收帧入口：ESP-NOW 收到一帧就调这里。
 *
 * 前置校验三件套（任何一项失败都只记 frame_err 然后丢弃，绝不往下走）：
 *   ① 长度在 [LINK_HDR_LEN, LINK_MAX_FRAME] 内
 *   ② 版本号匹配（固件升级导致版本不同时宁可全丢，也不解析错位）
 *   ③ 头里写的净荷长度与实际收到的字节数一致
 *
 * 安全模型：只有**已配对的对端 MAC** 发来的 DATA / STATUS 才被受理，
 * 否则任何人都能往设备里灌数据。PAIR / PAIR_RSP 是例外——它们必须在
 * 配对完成前就能收，mac 参数对它们只用于"是不是我自己发的广播"判断。
 */
void link_on_recv(link_t *l, const uint8_t mac[6], const uint8_t *data, int len,
                  int8_t rssi, uint32_t now_ms)
{
    l->now = now_ms;
    if (len < LINK_HDR_LEN || len > LINK_MAX_FRAME) {
        l->stats->frame_err++;
        return;
    }
    if (data[0] != LINK_VER) {
        l->stats->frame_err++;
        return;
    }
    uint8_t type = data[1];
    uint8_t src = data[2];
    uint8_t flags = data[3];
    uint16_t msg_id = get_u16(&data[4]);
    uint8_t total = data[6];
    uint8_t index = data[7];
    uint8_t plen = data[8];

    if ((int)plen + LINK_HDR_LEN != len) {
        l->stats->frame_err++;
        return;
    }

    bool from_peer = cfg_has_peer(l->cfg) && mac &&
                     memcmp(mac, l->cfg->peer_mac, 6) == 0;

    switch (type) {
    case LINK_T_ACK: {
        if (!from_peer) {
            break;
        }
        l->last_rx_ms = now_ms;
        l->linked = true;
        l->peer_rssi = rssi;
        for (int i = 0; i < LINK_SLOTS; i++) {
            link_slot_t *S = &l->slots[i];
            if (S->state == LINK_SLOT_SENT && S->msg_id == msg_id &&
                S->index == index) {
                free_slot(l, S, true);
                break;
            }
        }
        break;
    }
    case LINK_T_DATA: {
        if (!from_peer) {
            break;
        }
        l->last_rx_ms = now_ms;
        l->linked = true;
        l->peer_rssi = rssi;
        l->rx_frames++;
        l->stats->rx_bytes += (uint32_t)len;

        if (l->cfg->ack && (flags & LINK_F_ACKREQ)) {
            enqueue_ack(l, msg_id, index);
        }

        if (total == 0 || total > LINK_MAX_FRAG || index >= total) {
            l->stats->frame_err++;
            break;
        }
        if (done_contains(l, msg_id)) {
            break;   /* 重复帧，丢弃 */
        }

        if (total == 1) {
            /* 单帧消息：直接交付，不进重组表 */
            if (plen && l->env->deliver) {
                l->env->deliver((struct link *)l, src, &data[LINK_HDR_LEN], plen,
                                l->env->ud);
            }
            l->stats->rx_ok++;
            done_add(l, msg_id);
            break;
        }

        link_rxmsg_t *m = reasm_find(l, src, msg_id);
        if (!m) {
            m = reasm_alloc(l, src, msg_id, total);
            if (!m) {
                /* 重组槽用满：丢弃最旧的一个 */
                uint32_t oldest = 0xFFFFFFFFu;
                int victim = -1;
                for (int i = 0; i < LINK_MAX_RXMSG; i++) {
                    if (l->rxmsg[i].used &&
                        (uint32_t)(now_ms - l->rxmsg[i].last_ms) < oldest) {
                        oldest = (uint32_t)(now_ms - l->rxmsg[i].last_ms);
                        victim = i;
                    }
                }
                if (victim >= 0) {
                    reasm_free(&l->rxmsg[victim]);
                    m = reasm_alloc(l, src, msg_id, total);
                }
                if (!m) {
                    l->stats->frame_err++;
                    break;
                }
            }
        }
        if (m->total != total) {
            /* 分片信息不一致，整条作废 */
            reasm_free(m);
            l->stats->frame_err++;
            break;
        }
        if (!(m->mask & (1u << index))) {
            uint32_t off = (uint32_t)index * LINK_MAX_PAYLOAD;
            if (off + plen <= LINK_MAX_MSG) {
                memcpy(&m->buf[off], &data[LINK_HDR_LEN], plen);
                m->mask |= (uint8_t)(1u << index);
                m->got++;
                if (off + plen > m->len) {
                    m->len = off + plen;
                }
            }
        }
        m->last_ms = now_ms;
        if (m->got == m->total) {
            if (l->env->deliver && m->len) {
                l->env->deliver((struct link *)l, m->src, m->buf, m->len,
                                l->env->ud);
            }
            l->stats->rx_ok++;
            done_add(l, msg_id);
            reasm_free(m);
        }
        break;
    }
    case LINK_T_STATUS: {
        if (!from_peer) {
            break;
        }
        l->last_rx_ms = now_ms;
        l->linked = true;
        l->peer_rssi = rssi;
        l->peer_status_len = (uint16_t)plen;
        if (plen > LINK_STATUS_LEN) {
            l->peer_status_len = LINK_STATUS_LEN;
        }
        if (l->peer_status_len) {
            memcpy(l->peer_status, &data[LINK_HDR_LEN], l->peer_status_len);
        }
        break;
    }
    case LINK_T_PAIR: {
        if (plen < 13) {
            l->stats->frame_err++;
            break;
        }
        const uint8_t *p = &data[LINK_HDR_LEN];
        if (get_u16(p) != (uint16_t)LINK_MAGIC_PAIR) {
            break;
        }
        const uint8_t *peer = p + 2;
        if (mac_cmp(peer, l->local_mac) == 0) {
            break;   /* 自己发的广播 */
        }
        /* 响应规则：方式 1 双方按键，由 MAC 较大的一方应答，避免同时生成两把密钥；
         * 方式 2 只按一台，未按键的一方常驻监听并应答。 */
        bool should_reply;
        if (l->cfg->pair_mode == 2) {
            should_reply = !l->pairing;
        } else {
            should_reply = l->pairing && (mac_cmp(l->local_mac, peer) > 0);
        }
        if (!should_reply) {
            break;
        }
        uint8_t lmk[16];
        l->env->rng(lmk, sizeof(lmk), l->env->ud);
        if (l->env->peer_set) {
            l->env->peer_set(peer, lmk, false, l->env->ud);
        }
        enqueue_pair_rsp(l, lmk);
        pairing_complete(l, peer, lmk);
        break;
    }
    case LINK_T_PAIR_RSP: {
        if (plen < 25) {
            l->stats->frame_err++;
            break;
        }
        const uint8_t *p = &data[LINK_HDR_LEN];
        if (get_u16(p) != (uint16_t)LINK_MAGIC_PAIR_RSP) {
            break;
        }
        const uint8_t *peer = p + 2;
        if (mac_cmp(peer, l->local_mac) == 0) {
            break;
        }
        if (!l->pairing) {
            break;   /* 不在配对窗口，忽略 */
        }
        memcpy(l->cfg->peer_mac, peer, 6);
        memcpy(l->cfg->lmk, p + 9, 16);
        l->pairing = false;
        l->last_rx_ms = l->now;
        if (l->env->pair_saved) {
            l->env->pair_saved(peer, p + 9, l->env->ud);
        }
        if (l->env->peer_set) {
            l->env->peer_set(peer, p + 9, false, l->env->ud);
        }
        l->enc_apply_at = l->now + 2000;
        l->enc_applied = l->cfg->enc ? 0 : 1;
        break;
    }
    case LINK_T_CFG: {
        /* 远程配置帧。
         *
         * 安全边界：只认**已配对的对端 MAC**（from_peer）。配置帧能改参数，
         * 如果谁都能发，配对就白做了。
         *
         * 幂等：靠 seq 去重。ESP-NOW 没有可靠传输，主机在等不到 ACK 时会
         * 重发同一条命令；如果不去重，"C3+LOOP=1" 这类命令被执行两次通常
         * 无害，但"C3+SAVE"、"C3+PAIR" 就会出问题。 */
        if (!from_peer) {
            break;
        }
        if (plen < LINK_CFG_HDR_LEN) {
            l->stats->frame_err++;
            break;
        }
        l->last_rx_ms = now_ms;
        l->linked = true;
        l->peer_rssi = rssi;
        l->last_cfg_rx_ms = now_ms;

        const uint8_t *p = &data[LINK_HDR_LEN];
        uint8_t op = p[0];
        uint8_t seq = p[1];
        size_t tlen = p[2];
        if (tlen > (size_t)(plen - LINK_CFG_HDR_LEN)) {
            tlen = (size_t)(plen - LINK_CFG_HDR_LEN);
        }

        /* ENTER / EXIT / PING 也要去重：ENTER 重复执行会重新清空缓冲，
         * 把刚配好的现场又抹一遍。 */
        if (!link_cfg_seq_is_new(l, seq) &&
            (op == LINK_CFG_OP_ENTER || op == LINK_CFG_OP_EXIT ||
             op == LINK_CFG_OP_CMD || op == LINK_CFG_OP_PING)) {
            /* 重复帧：补一个 ACK 就好，不重复执行 */
            enqueue_cfg(l, LINK_CFG_OP_ACK, seq, NULL, 0);
            break;
        }

        switch (op) {
        case LINK_CFG_OP_ENTER:
            link_cfg_seq_mark(l, seq);
            l->peer_cfg_active = true;
            if (l->env->cfg_msg) {
                l->env->cfg_msg((struct link *)l, op, seq, NULL, 0, l->env->ud);
            }
            enqueue_cfg(l, LINK_CFG_OP_ACK, seq, NULL, 0);
            break;

        case LINK_CFG_OP_EXIT:
            link_cfg_seq_mark(l, seq);
            l->peer_cfg_active = false;
            if (l->env->cfg_msg) {
                l->env->cfg_msg((struct link *)l, op, seq, NULL, 0, l->env->ud);
            }
            enqueue_cfg(l, LINK_CFG_OP_ACK, seq, NULL, 0);
            break;

        case LINK_CFG_OP_PING:
            link_cfg_seq_mark(l, seq);
            if (l->env->cfg_msg) {
                l->env->cfg_msg((struct link *)l, op, seq, NULL, 0, l->env->ud);
            }
            /* PING 不单独回 ACK：心跳本来就是双向的，多一个 ACK 只是浪费带宽 */
            break;

        case LINK_CFG_OP_CMD: {
            link_cfg_seq_mark(l, seq);
            /* 文本可能没有结尾 '\0'，cfg_msg 的实现必须按 text_len 处理 */
            if (l->env->cfg_msg) {
                l->env->cfg_msg((struct link *)l, op, seq, p + LINK_CFG_HDR_LEN,
                                tlen, l->env->ud);
            }
            /* 回执由 app 层发（它才知道命令执行成功还是被拒） */
            break;
        }

        case LINK_CFG_OP_ACK:
        case LINK_CFG_OP_NAK:
            /* 主机侧：转给 app 层收口，它要取消 600 ms 超时计时 */
            if (l->env->cfg_msg) {
                l->env->cfg_msg((struct link *)l, op, seq, NULL, 0, l->env->ud);
            }
            break;

        default:
            l->stats->frame_err++;
            break;
        }
        break;
    }
    default:
        l->stats->frame_err++;
        break;
    }
}

/* ---------------- 周期处理 ---------------- */

/* 周期处理：所有"和时间有关"的状态机都在这里推进。
 *
 * 每次主循环（20 ms）调一次，顺序不能乱：
 *   1) 重传超时 → 槽位回 QUEUED 或计一次失败
 *   2) 重组超时 → 收不齐的报文整条丢弃（宁可丢一条，也不把半条交给应用层）
 *   3) 配对窗口到期 / 窗口内每 500 ms 重发一次 PAIR 广播
 *   4) 心跳：1 s 发一次，3 s 收不到判离线
 *   5) 加密延后生效：配对完成后 2 s 再把 peer 换成加密模式
 *
 * 第 5 步为什么延后：双方几乎同时完成配对，如果立刻加密，
 * 对方最后几帧明文（尤其是 PAIR_RSP 的后续 ACK）会被我们当成非法帧丢掉。
 * 等 2 s 让在途明文帧彻底排空，代价只是配对后 2 s 内不加密。 */
void link_tick(link_t *l, uint32_t now_ms)
{
    l->now = now_ms;

    /* 0) tx_busy 超时兜底。
     *
     * link_pump 的唯一放行条件是 tx_busy < 0，而清除它的唯一路径是
     * link_on_send_cb。如果底层收了帧却永远不回调（Wi-Fi 层异常、peer 被
     * 删掉、射频任务卡死），链路就会永久静默：不重传、不心跳、不报错。
     *
     * 超时取 200 ms：正常一次 esp_now_send 的回调在几毫秒内就到，
     * 200 ms 足够宽松，同时又能让"真的卡死"在 0.2 s 内被发现并恢复。
     * 被强制释放的槽位按"发送失败"处理——它确实没被确认过。 */
    if (l->tx_busy >= 0 && ts_reached(now_ms, l->tx_busy_at + 200u)) {
        int8_t tag = l->tx_busy;
        l->tx_busy = -1;
        if (tag > 0) {
            int i = tag - 1;
            if (i < LINK_SLOTS && l->slots[i].state == LINK_SLOT_SENT) {
                l->slots[i].state = LINK_SLOT_QUEUED;
            }
        }
        l->stats->tx_fail++;
    }

    /* 重传超时 */
    for (int i = 0; i < LINK_SLOTS; i++) {
        link_slot_t *S = &l->slots[i];
        if (S->state != LINK_SLOT_SENT) {
            continue;
        }
        if (!ts_reached(now_ms, S->deadline)) {
            continue;
        }
        if (!l->cfg->ack) {
            free_slot(l, S, true);      /* 不开 ACK，等超时就当发完 */
            continue;
        }
        if (S->retries >= LINK_RETRIES) {
            l->stats->tx_fail++;
            free_slot(l, S, false);
            continue;
        }
        S->retries++;
        S->state = LINK_SLOT_QUEUED;
        S->deadline = now_ms + LINK_ACK_TO_MS;
    }

    /* 重组超时清理 */
    for (int i = 0; i < LINK_MAX_RXMSG; i++) {
        if (l->rxmsg[i].used &&
            (uint32_t)(now_ms - l->rxmsg[i].last_ms) > LINK_REASM_TO_MS) {
            reasm_free(&l->rxmsg[i]);
            l->stats->frame_err++;
        }
    }

    /* 配对窗口 */
    if (l->pairing) {
        if (ts_reached(now_ms, l->pair_until)) {
            l->pairing = false;
        } else if ((uint32_t)(now_ms - l->last_pair_bcast) >= LINK_PAIR_BCAST_MS) {
            l->last_pair_bcast = now_ms;
            enqueue_pair(l);
        }
    }

    /* 在线判定 */
    if (cfg_has_peer(l->cfg)) {
        if (l->linked &&
            (uint32_t)(now_ms - l->last_rx_ms) > LINK_OFFLINE_MS) {
            l->linked = false;
        }
        /* 心跳 */
        if (!l->hb_started) {
            l->hb_started = true;
            l->last_hb_ms = now_ms - LINK_HB_PERIOD_MS;
        }
        if ((uint32_t)(now_ms - l->last_hb_ms) >= LINK_HB_PERIOD_MS) {
            l->last_hb_ms = now_ms;
            enqueue_status(l);
        }
    } else {
        l->linked = false;
    }

    /* 加密延后生效（两端时间差在几十毫秒内） */
    if (!l->enc_applied && l->enc_apply_at && ts_reached(now_ms, l->enc_apply_at)) {
        l->enc_applied = 1;
        if (l->env->peer_set) {
            l->env->peer_set(l->cfg->peer_mac, l->cfg->lmk,
                             l->cfg->enc != 0, l->env->ud);
        }
    }
}
