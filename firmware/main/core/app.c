/*
 * app.c - 整机编排（零 ESP-IDF 依赖）
 *
 * 数据通路：
 *
 *   [UART1 RX]--+                                   +--> [UART1 TX]
 *               |                                   |
 *   [USB   RX]--+--> 切帧 --> rb_in[port] --> 链路 --> rb_out[port] --+--> [USB   TX]
 *               |                                                      |
 *   [CAN   RX]--+                                              +--> [CAN   TX]
 *
 * 配置模式下三路输入都改道到命令拼装线，三路输出只回命令响应。
 *
 *
 * ## 线程模型（最重要的约定，改动前务必先读这一段）
 *
 * 本文件**没有任何锁**，因为约定是：所有 app_* 函数只能从**同一个任务**
 * （平台层的主循环）调用。平台层的驱动任务和 ESP-NOW 回调不允许直接调
 * 这里的函数，只能把数据投进事件队列（plat_evt），由主循环取出来再喂进来。
 *
 * 为什么不用锁：一次 app_tick 要动 cfg/stats/link/rb/seg 五个子系统，
 * 加锁就得加五把，还得保证加锁顺序不产生死锁；而单线程串行化之后，
 * 这些顾虑全部消失，同时省下每次调用的开销。代价是平台层必须守规矩——
 * v0.1 就曾有三个地方偷偷跨线程调用，表现为偶发丢包，极难复现。
 *
 *
 * ## 一次 app_tick 做了什么（顺序不可随意调整）
 *
 *   1. flush_out      先把输出环缓冲排空——对端在等，优先级最高
 *   2. seg_poll       UART/USB 的空闲切帧判定（靠时间推进，必须每拍都跑）
 *   3. drain_in       把 rb_in 里的数据搬进链路发送队列
 *   4. link_pump      发一帧（受 ESP-NOW 顺序约束，一次只发一帧）
 *   5. link_tick      重传/超时/心跳/配对等所有时间驱动的状态机
 *   6. link_pump      再发一次——link_tick 可能刚塞进了 ACK 或心跳
 *   7. 统计与彩灯
 *
 * 第 4 与第 6 步重复调用 link_pump 不是冗余：link_pump 一次只发一帧，
 * 而 link_tick 在心跳到期时会往控制队列里塞帧，不补一次就得再等 20 ms。
 */
#include "app.h"
#include <string.h>

/* 前向声明（门禁与输入分发需要用到后面定义的回调） */
static void cfg_handle_line(app_t *a, uint8_t port, const char *line);
static void seg_emit_cb(const uint8_t *pkt, uint32_t len, void *ud);
static void seg_emit_usb_cb(const uint8_t *pkt, uint32_t len, void *ud);
static void feed_data_bytes(app_t *a, uint8_t src, const uint8_t *d, size_t n,
                            uint32_t now_ms);
static void cfg_lines_feed(app_t *a, uint8_t port, app_cfgline_t *cl,
                           const uint8_t *d, size_t n);
static void cfg_mode_enter(app_t *a);
static void cfg_mode_leave(app_t *a);
static void app_apply_at_effects(app_t *a);
static void app_radio_schedule(app_t *a);
static void app_radio_commit(app_t *a, uint32_t now_ms);
static uint16_t get_u16le(const uint8_t *p);
static uint32_t get_u32le(const uint8_t *p);

/* "数据通路是否被配置模式占用"的统一判据。
 *
 * 必须把两件事合在一起判，不能用其中一个代替另一个：
 *   at.in_cfg_mode  本端从自己的串口进门（hosting 或独立配置）
 *   rc.guest        对端进门，本端被远程接管
 *
 * 漏掉 rc.guest 的后果是真实存在过的：本端作从机时业务数据还在往环缓冲里
 * 灌，配置期间攒下来的数据会在退出配置后一次性喷到总线上，而需求明确
 * 要求"配置期间的数据直接丢弃"。 */
static bool app_cfg_blocked(const app_t *a)
{
    return a->at.in_cfg_mode || a->rc.guest;
}

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */
static void put_u16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static void put_u32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static uint16_t get_u16le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* CAN 记录的线格式（固定 APP_CAN_REC_LEN = 16 字节）：
 *   rec[0]      flags
 *   rec[1]      dlc
 *   rec[2..5]   id，小端
 *   rec[6..13]  data[8]
 *   rec[14..15] 保留补零
 * 千万不要直接把 can_frame_t 结构体塞进环缓冲：结构体里有 2 字节对齐填充，
 * 内存布局和上面的线格式不一致（v0.1 仿真就是踩了这个坑）。 */
static void can_rec_pack(uint8_t *rec, const can_frame_t *f)
{
    memset(rec, 0, APP_CAN_REC_LEN);
    rec[0] = f->flags;
    rec[1] = f->dlc;
    put_u32le(&rec[2], f->id);
    memcpy(&rec[6], f->data, 8);
}

static void can_rec_unpack(can_frame_t *f, const uint8_t *rec)
{
    memset(f, 0, sizeof(*f));
    f->flags = rec[0];
    f->dlc = (rec[1] > 8) ? 8 : rec[1];
    f->id = (uint32_t)rec[2] | ((uint32_t)rec[3] << 8) |
            ((uint32_t)rec[4] << 16) | ((uint32_t)rec[5] << 24);
    memcpy(f->data, &rec[6], 8);
}

/* 把数据推到某个本地输出环缓冲。
 *
 * 关键：一条链路消息重组后最长可达 LINK_MAX_MSG（1928 字节），
 * 而输出环缓冲的单条记录上限是 APP_RB_MAX_PAYLOAD（200 字节）。
 * 直接把整条塞进去会被 rb_put 拒绝——而 rb_put 的失败过去是被 (void)
 * 吞掉的，表现就是"消息重组成功了、rx_ok 涨了，但对端一个字节都收不到"。
 * 所以这里必须**切片**，按环缓冲允许的单条长度分段推。
 *
 * 为什么上限是 200 而不是环容量：环是条目式的，"一条 1928 字节的记录"
 * 会独占 1/8 个 16 KB 环，尾块碎片也会让丢最旧的判定变粗。切成 200 字节
 * 的段既保持了吞吐，又让丢最旧能以更细的粒度生效。 */
static void push_out(app_t *a, uint8_t port, const void *data, uint32_t len)
{
    if (port >= PORT_COUNT || !a->rb_out_buf[port] || len == 0) {
        return;
    }
    const uint8_t *p = (const uint8_t *)data;
    uint32_t off = 0;
    while (off < len) {
        uint32_t chunk = len - off;
        if (chunk > APP_RB_MAX_PAYLOAD) {
            chunk = APP_RB_MAX_PAYLOAD;
        }
        if (!rb_put(&a->rb_out[port], p + off, chunk)) {
            /* 走到这里说明环里连丢最旧都腾不出空间（记录本身比环还大）。
             * 记一次丢弃，别静默吞掉。 */
            a->stats.drop_oldest[port]++;
            return;
        }
        off += chunk;
    }
}

/* CAN 帧推进 CAN 输出环。
 *
 * 和 push_out() 不同，这里不需要切片：一条 CAN 记录固定 16 字节，
 * 远小于环的单条上限，所以一帧就是一条记录。
 *
 * 理论上 rb_put 不会失败——只有"环容量本身小于一条记录"时才会返回 false，
 * 而 8 KB 的环装 16 字节不可能装不下。但仍然检查返回值：
 * 这个文件里每个 rb_put 的失败都必须被记账，否则将来有人把环改小了，
 * 症状就是"数据发了但收不到"，和 S12 一模一样。 */
static void push_out_can(app_t *a, const can_frame_t *f)
{
    if (!a->rb_out_buf[PORT_CAN]) {
        return;
    }
    uint8_t rec[APP_CAN_REC_LEN];
    can_rec_pack(rec, f);
    if (!rb_put(&a->rb_out[PORT_CAN], rec, APP_CAN_REC_LEN)) {
        a->stats.drop_oldest[PORT_CAN]++;
    }
}

/* ------------------------------------------------------------------ */
/* 链路回调                                                            */
/* ------------------------------------------------------------------ */
static int link_env_send(struct link *l, const uint8_t *frame, size_t len,
                         bool bcast, void *ud)
{
    (void)l;
    app_t *a = (app_t *)ud;
    if (!a->env.radio_send) {
        return -1;
    }
    return a->env.radio_send(frame, len, bcast, a->env.ud);
}

static void link_env_deliver(struct link *l, uint8_t src, const uint8_t *data,
                             size_t len, void *ud)
{
    (void)l;
    app_t *a = (app_t *)ud;
    if (app_cfg_blocked(a)) {
        return;   /* 配置模式（本地或从机态）不投递数据 */
    }
    bool missing = false;
    uint8_t dst = route_from_link(&a->cfg, src, &missing);
    if (dst == 0) {
        if (missing) {
            a->stats.dst_missing++;
        }
        return;
    }
    if (src == PORT_CAN && (dst & PORT_BIT_CAN)) {
        /* 链路消息里的 CAN 载荷是打包的多帧，解包后逐帧推 */
        can_frame_t frames[CAN_MAX_FRAMES_PER_PKT];
        int n = canpack_decode(data, len, frames, CAN_MAX_FRAMES_PER_PKT);
        if (n < 0) {
            a->stats.frame_err++;
        } else {
            for (int i = 0; i < n; i++) {
                if (dst & PORT_BIT_CAN) {
                    push_out_can(a, &frames[i]);
                }
                if (dst & PORT_BIT_UART) {
                    uint8_t rec[APP_CAN_REC_LEN];
                    can_rec_pack(rec, &frames[i]);
                    push_out(a, PORT_UART, rec, APP_CAN_REC_LEN);
                }
                if (dst & PORT_BIT_USB) {
                    uint8_t rec[APP_CAN_REC_LEN];
                    can_rec_pack(rec, &frames[i]);
                    push_out(a, PORT_USB, rec, APP_CAN_REC_LEN);
                }
            }
        }
        return;
    }
    if (dst & PORT_BIT_CAN) {
        /* 非 CAN 来源的数据出 CAN：按单帧或多帧打包发送 */
        can_frame_t f;
        memset(&f, 0, sizeof(f));
        f.flags = 0;
        f.id = a->cfg.can_tx_id;
        size_t off = 0;
        f.dlc = 0;
        while (off < len) {
            size_t chunk = len - off;
            if (chunk > 8) {
                chunk = 8;
            }
            memset(f.data, 0, sizeof(f.data));
            memcpy(f.data, data + off, chunk);
            f.dlc = (uint8_t)chunk;
            push_out_can(a, &f);
            off += chunk;
        }
    }
    if (dst & PORT_BIT_UART) {
        push_out(a, PORT_UART, data, (uint32_t)len);
    }
    if (dst & PORT_BIT_USB) {
        push_out(a, PORT_USB, data, (uint32_t)len);
    }
}

static void link_env_peer_set(const uint8_t mac[6], const uint8_t lmk[16],
                              bool enc, void *ud)
{
    app_t *a = (app_t *)ud;
    if (a->env.radio_peer_set) {
        a->env.radio_peer_set(mac, lmk, enc, a->env.ud);
    }
}

static void link_env_peer_clear(void *ud)
{
    app_t *a = (app_t *)ud;
    if (a->env.radio_peer_clear) {
        a->env.radio_peer_clear(a->env.ud);
    }
}

static int link_env_status_fill(uint8_t *out, size_t cap, void *ud)
{
    app_t *a = (app_t *)ud;
    if (cap < LINK_STATUS_LEN) {
        return -1;
    }
    int16_t temp_x10 = (int16_t)(a->st.temp_C * 10.0f);
    if (a->st.temp_C != a->st.temp_C) {   /* NaN */
        temp_x10 = 0;
    }
    uint32_t drop = 0;
    for (int i = 0; i < PORT_COUNT; i++) {
        drop += a->stats.drop_oldest[i];
    }
    if (drop > 0xFFFFu) {
        drop = 0xFFFFu;
    }
    uint16_t flags = 0;
    if (app_cfg_blocked(a)) {
        flags |= LINK_ST_CFG_MODE;
    }
    if (a->stats.can_state == 1) {
        flags |= LINK_ST_BUS_OFF;
    }
    if (drop) {
        flags |= LINK_ST_RB_OVER;
    }
    if (a->cfg.lr) {
        flags |= LINK_ST_LR;
    }
    if (a->cfg.enc) {
        flags |= LINK_ST_ENC;
    }
    if (a->rc.hosting) {
        flags |= LINK_ST_HOST;
    }
    out[0] = (uint8_t)(temp_x10 & 0xFF);
    out[1] = (uint8_t)((temp_x10 >> 8) & 0xFF);
    put_u32le(&out[2], a->st.uptime_s);
    put_u32le(&out[6], a->stats.rx_bytes);
    put_u32le(&out[10], a->stats.tx_bytes);
    put_u16le(&out[14], (uint16_t)drop);
    put_u16le(&out[16], (uint16_t)(a->stats.tx_fail > 0xFFFFu ? 0xFFFFu
                                                               : a->stats.tx_fail));
    put_u16le(&out[18], (uint16_t)(a->stats.can_err > 0xFFFFu ? 0xFFFFu
                                                              : a->stats.can_err));
    put_u16le(&out[20], flags);
    /* 22..34：配置摘要，让"在一端看到另一端配置"成为可能 */
    out[22] = a->cfg.role;
    put_u32le(&out[23], a->cfg.baud);
    put_u32le(&out[27], a->cfg.can_bitrate);
    out[31] = a->cfg.dst_mask;
    out[32] = a->cfg.route_mode;
    out[33] = a->cfg.loop;
    out[34] = a->cfg.pair_mode;
    return LINK_STATUS_LEN;
}

static void link_env_rng(uint8_t *out, size_t n, void *ud)
{
    app_t *a = (app_t *)ud;
    if (a->env.rng) {
        a->env.rng(out, n, a->env.ud);
        return;
    }
    /* 兜底：线性同余，仅用于仿真 */
    static uint32_t s = 0x12345678u;
    for (size_t i = 0; i < n; i++) {
        s = s * 1664525u + 1013904223u;
        out[i] = (uint8_t)(s >> 24);
    }
}

static void link_env_pair_saved(const uint8_t mac[6], const uint8_t lmk[16],
                                void *ud)
{
    (void)mac;
    (void)lmk;
    app_t *a = (app_t *)ud;
    if (a->env.save_cfg) {
        a->env.save_cfg(&a->cfg, a->env.ud);
    }
}

/* ------------------------------------------------------------------ */
/* §8 远程配置（一端进门，两端联动）                                   */
/* ------------------------------------------------------------------ */
/* 目标：在哪一端插上串口都能同时配两端、看两端。
 *
 * 分工：
 *   主机（hosting）= 进了本地配置模式、并接管了对端的那一端
 *   从机（guest）  = 被对端远程接管、自己没进本地配置模式的那一端
 *
 * 链路层（link.c）只负责把 LINK_T_CFG 帧可靠地送达并做 seq 去重，
 * 它不理解命令内容；所有"这条命令能不能改对端""要不要延迟切换射频参数"
 * 的语义都在本文件里。
 *
 * 时序：
 *   主机进门 → 发 ENTER → 从机进配置态并回 ACK
 *   主机每 5 s 发一次 PING（从机靠它判断主机还活着）
 *   主机每条命令 → 发 CMD → 从机执行后回 ACK/NAK
 *   主机关门 / 掉线 → 发 EXIT，或从机 30 s 收不到 CFG 帧自动恢复
 */

/* 解析对端心跳，填进 a->st.peer_*。
 *
 * 为什么放在 app 层而不是 link 层：link 只存原始字节（peer_status[]），
 * 具体每个字节是什么含义属于"配置语义"，归 app。 */
static void peer_status_parse(app_t *a)
{
    const uint8_t *p = a->link.peer_status;
    uint16_t n = a->link.peer_status_len;
    if (n < 22u) {
        a->st.peer_valid = false;
        return;
    }
    a->st.peer_valid = true;
    int16_t t10 = (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
    a->st.peer_temp_C = (float)t10 / 10.0f;
    a->st.peer_uptime_s = get_u32le(&p[2]);
    a->st.peer_rx_bytes = get_u32le(&p[6]);
    a->st.peer_tx_bytes = get_u32le(&p[10]);
    a->st.peer_drop = get_u16le(&p[14]);
    a->st.peer_tx_fail = get_u16le(&p[16]);
    a->st.peer_can_err = get_u16le(&p[18]);
    a->st.peer_flags = get_u16le(&p[20]);
    a->st.peer_cfg = (a->st.peer_flags & LINK_ST_CFG_MODE) != 0;

    /* 22 字节是旧版心跳，没有配置摘要。这时把 peer_valid 留着（温度和
     * 计数是有效的），但把配置字段标记成"未知"，避免显示成 0 让人误读。 */
    if (n >= LINK_STATUS_LEN) {
        a->st.peer_role = p[22];
        a->st.peer_baud = get_u32le(&p[23]);
        a->st.peer_can_bitrate = get_u32le(&p[27]);
        a->st.peer_dst_mask = p[31];
        a->st.peer_route_mode = p[32];
        a->st.peer_loop = p[33];
        a->st.peer_pair_mode = p[34];
    } else {
        a->st.peer_role = ROLE_UNSET;
        a->st.peer_baud = 0;
        a->st.peer_can_bitrate = 0;
        a->st.peer_dst_mask = 0;
        a->st.peer_route_mode = 0xFF;
        a->st.peer_loop = 0xFF;
        a->st.peer_pair_mode = 0xFF;
    }
}

/* 取下一个配置消息序号。0..255 回绕。 */
static uint8_t rc_next_seq(app_t *a)
{
    uint8_t s = a->rc.seq++;
    return s;
}

/* 发一帧远程配置。text 可以为 NULL。 */
static int rc_send(app_t *a, uint8_t op, uint8_t seq, const char *text)
{
    size_t n = text ? strlen(text) : 0u;
    if (n > LINK_CFG_TEXT_MAX) {
        n = LINK_CFG_TEXT_MAX;
    }
    return link_send_cfg(&a->link, op, seq, (const uint8_t *)text, n);
}

/* 发一条命令给对端并开始等 ACK。
 *
 * 为什么要有 ack_wait：配置期是严格串行的（一条命令一次 ACK），
 * 这样对端执行顺序和我们发出的顺序一致，也不会把 ctrl 队列灌满。 */
static void rc_send_cmd(app_t *a, const char *cmd)
{
    uint8_t seq = rc_next_seq(a);
    if (rc_send(a, LINK_CFG_OP_CMD, seq, cmd) != 0) {
        return;
    }
    a->rc.ack_wait = true;
    a->rc.ack_seq = seq;
    a->rc.ack_deadline = a->now_ms + LINK_CFG_ACK_TO_MS;
}

/* 主机：开始远程配置对端。 */
static void rc_start_hosting(app_t *a)
{
    if (!cfg_has_peer(&a->cfg)) {
        return;   /* 还没配对，没有对端可接管 */
    }
    a->rc.hosting = true;
    a->rc.last_ping_ms = a->now_ms;
    uint8_t seq = rc_next_seq(a);
    if (rc_send(a, LINK_CFG_OP_ENTER, seq, NULL) != 0) {
        return;
    }
    /* ENTER 也要等 ACK。
     *
     * link.c 收到 ENTER 是会回 ACK 的（它代表"对端确实进了配置态"），
     * 但主机原来只把 ENTER 当广播发出去就不管了，于是：
     *   - 对端根本没有上电时，主机无从得知，界面上一片正常；
     *   - "对端没回"这个结论只会在用户发第二条命令时才冒出来。
     * 现在 ENTER 也计入 ack_wait，超时即置 last_result_ok = false，
     * AT 层可以据此打 +WARN PEER TIMEOUT。注意本端依然照常可用——
     * 首次配对前必须能配自己，这一点不受对端死活影响。 */
    a->rc.ack_wait = true;
    a->rc.ack_seq = seq;
    a->rc.ack_deadline = a->now_ms + LINK_CFG_ACK_TO_MS;
}

/* 主机：结束远程接管，让对端恢复透传。 */
static void rc_stop_hosting(app_t *a)
{
    if (!a->rc.hosting) {
        return;
    }
    uint8_t seq = rc_next_seq(a);
    (void)rc_send(a, LINK_CFG_OP_EXIT, seq, NULL);
    a->rc.hosting = false;
}

/* 收到对端的 CFG 帧（由 link.c 去重后转来）。 */
static void link_env_cfg_msg(struct link *l, uint8_t op, uint8_t seq,
                             const uint8_t *text, size_t text_len, void *ud)
{
    app_t *a = (app_t *)ud;
    (void)l;

    switch (op) {
    case LINK_CFG_OP_ENTER:
        /* 对端进门了：本端作为从机进入配置态（暂停透传、清缓冲）。
         * 注意不设置 at.in_cfg_mode —— 那是"本地串口进门"的标志，
         * 从机态由 a->rc.guest 表示，两者互不覆盖。 */
        a->rc.guest = true;
        a->rc.last_rx_ms = a->now_ms;
        a->st.cfg_mode = true;
        cfg_mode_enter(a);
        break;

    case LINK_CFG_OP_EXIT:
        a->rc.guest = false;
        a->rc.last_rx_ms = a->now_ms;
        a->st.cfg_mode = a->at.in_cfg_mode;
        if (!a->at.in_cfg_mode) {
            cfg_mode_leave(a);
        }
        break;

    case LINK_CFG_OP_PING:
        a->rc.last_rx_ms = a->now_ms;
        break;

    case LINK_CFG_OP_CMD: {
        a->rc.last_rx_ms = a->now_ms;
        /* 命令文本不保证有结尾 '\0'，拷进本地缓冲再执行 */
        char cmd[AT_LINE_MAX];
        size_t n = text_len;
        if (n >= sizeof(cmd)) {
            n = sizeof(cmd) - 1u;
        }
        if (n) {
            memcpy(cmd, text, n);
        }
        cmd[n] = '\0';

        /* 从机执行命令：和本地命令行走完全同一套 at_exec，
         * 所以白名单/参数校验只有一份实现，不会两边行为不一致。
         *
         * 但**绕过哨兵**：能进到这里说明是已配对的对端发来的 CFG 帧，
         * 密钥在配对时就已经验证过了（LMK/PMK），再来一次没意义。
         * 注意：这里不能靠 at.in_cfg_mode 让它通过——从机自己从没进过
         * 本地配置模式，那是"本端串口进门"的标志。正确做法是置
         * remote_exec，at.c 的权限检查是 `in_cfg_mode || remote_exec`。
         *
         * 关键：**不能让从机再转发**。主机会把同一条命令发给两端，
         * 从机若按自己的 TGT 再转一次，就会在两端之间来回弹，
         * 直到 seq 去重拦住为止——白烧几十帧。所以先把 tgt 强制成
         * LOCAL，执行完再还原。 */
        uint8_t saved_tgt = a->at.tgt;
        bool saved_remote = a->at.remote_exec;
        a->at.tgt = TGT_LOCAL;
        a->at.remote_exec = true;
        a->at.fwd_pending = false;

        char out[AT_OUT_MAX];
        a->rc.guest = true;
        a->st.cfg_mode = true;
        size_t rn = at_exec(&a->at, cmd, out, sizeof(out));

        /* 只有 '+OK' 开头算成功；'+ERR' / '+WARN' / 空响应都当 NAK。
         *
         * 为什么 '+WARN' 也算 NAK：从机侧出现 WARN 说明这条命令在它
         * 身上没按预期生效（例如 NOT_RECOMMENDED），主机应该知道
         * "对端没顺利执行"，而不是只看到笼统的成功。 */
        bool ok = (rn >= 3u && out[0] == '+' && out[1] == 'O' && out[2] == 'K');
        (void)rc_send(a, ok ? LINK_CFG_OP_ACK : LINK_CFG_OP_NAK, seq, NULL);

        a->at.tgt = saved_tgt;
        a->at.remote_exec = saved_remote;
        a->at.fwd_pending = false;
        /* 命令可能改了本端状态，走和本地命令一样的善后流程 */
        app_apply_at_effects(a);
        break;
    }

    case LINK_CFG_OP_ACK:
    case LINK_CFG_OP_NAK:
        if (a->rc.ack_wait && seq == a->rc.ack_seq) {
            a->rc.ack_wait = false;
            a->rc.ack_ok = (op == LINK_CFG_OP_ACK);
            a->rc.last_result_valid = true;
            a->rc.last_result_timeout = false;   /* 对端回话了，不管好坏都不是超时 */
            a->rc.last_result_ok = a->rc.ack_ok;
            a->rc.last_result_seq = seq;
            /* 只有失败才需要主动告诉用户；成功时命令的 +OK 已经发过了。
             * NAK 代表对端收到了但拒绝执行（比如 LOCALONLY、BADARG），
             * 与"对端没回"是两回事，所以 timeout 标志留着为假。 */
            if (!a->rc.ack_ok) {
                a->rc.report_pending = true;
                a->rc.report_timeout = false;
            }
        }
        break;

    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* 初始化                                                             */
/* ------------------------------------------------------------------ */
void app_init(app_t *a, const app_env_t *env, const cfg_t *initial,
              const uint8_t mac[6], uint8_t *const rb_in_buf[PORT_COUNT],
              uint8_t *const rb_out_buf[PORT_COUNT], uint32_t now_ms)
{
    memset(a, 0, sizeof(*a));
    if (env) {
        a->env = *env;
    }
    if (initial) {
        a->cfg = *initial;
    } else {
        cfg_defaults(&a->cfg);
    }
    stats_reset(&a->stats);

    a->boot_ms = now_ms;
    a->now_ms = now_ms;
    a->rate_slot_ms = now_ms;
    a->led_last_ms = now_ms;
    a->cfg_last_ms = now_ms;
    /* 还没人进过配置模式，先记 UART1：定时类提示（ROLLBACK）在没人
     * 交互过的情况下打到这里，总比打到 USB 上更可能被人看到。 */
    a->cfg_port = PORT_UART;

    if (mac) {
        memcpy(a->local_mac, mac, 6);
    }
    a->have_role = cfg_role_configured(&a->cfg);

    /* 环缓冲 */
    for (int p = 0; p < PORT_COUNT; p++) {
        a->rb_in_buf[p] = rb_in_buf ? rb_in_buf[p] : NULL;
        a->rb_out_buf[p] = rb_out_buf ? rb_out_buf[p] : NULL;
        if (a->rb_in_buf[p]) {
            uint32_t rec = (p == PORT_CAN) ? APP_CAN_REC_LEN : APP_RB_MAX_PAYLOAD;
            rb_init(&a->rb_in[p], a->rb_in_buf[p], APP_RB_IN_BYTES, rec);
        }
        if (a->rb_out_buf[p]) {
            uint32_t rec = (p == PORT_CAN) ? APP_CAN_REC_LEN : APP_RB_MAX_PAYLOAD;
            rb_init(&a->rb_out[p], a->rb_out_buf[p], APP_RB_OUT_BYTES, rec);
        }
    }

    /* 切帧器 */
    seg_init(&a->seg_uart, seg_gap_ms_for_baud(a->cfg.baud));
    seg_init(&a->seg_usb, 3);

    /* 链路 */
    a->lenv.send = link_env_send;
    a->lenv.deliver = link_env_deliver;
    a->lenv.peer_set = link_env_peer_set;
    a->lenv.peer_clear = link_env_peer_clear;
    a->lenv.status_fill = link_env_status_fill;
    a->lenv.rng = link_env_rng;
    a->lenv.pair_saved = link_env_pair_saved;
    a->lenv.cfg_msg = link_env_cfg_msg;
    a->lenv.ud = a;

    link_init(&a->link, &a->lenv, &a->cfg, &a->stats);
    if (mac) {
        link_set_local_mac(&a->link, mac);
    }
    a->link.now = now_ms;

    /* AT */
    at_ctx_init(&a->at, &a->cfg, &a->stats, &a->link, &a->st);
    a->at.tgt = TGT_BOTH;   /* 默认两端同改，这是远程配置的主要用法 */

    /* 射频层"当下真正生效"的参数，初始等于配置值 */
    a->radio_now.channel = a->cfg.channel;
    a->radio_now.lr = a->cfg.lr != 0;
    a->radio_now.enc = a->cfg.enc != 0;
    a->radio_now.ack = a->cfg.ack != 0;

    /* 首次上电没角色：直接进配置模式（§7.1） */
    if (!a->have_role) {
        a->at.in_cfg_mode = true;
    }
    a->st.cfg_mode = a->at.in_cfg_mode;
    a->started = true;
}

/* ------------------------------------------------------------------ */
/* 配置模式进出                                                       */
/* ------------------------------------------------------------------ */
static void cfg_mode_enter(app_t *a)
{
    for (int p = 0; p < PORT_COUNT; p++) {
        if (a->rb_in_buf[p]) {
            rb_clear(&a->rb_in[p]);
        }
        if (a->rb_out_buf[p]) {
            rb_clear(&a->rb_out[p]);
        }
    }
    seg_reset(&a->seg_uart);
    seg_reset(&a->seg_usb);
    memset(&a->cl_uart, 0, sizeof(a->cl_uart));
    memset(&a->cl_usb, 0, sizeof(a->cl_usb));
    /* 丢弃在途分片，避免退出后拼出旧数据 */
    for (int i = 0; i < LINK_SLOTS; i++) {
        if (a->link.slots[i].state != LINK_SLOT_FREE) {
            a->link.slots[i].state = LINK_SLOT_FREE;
        }
    }
}

static void cfg_mode_leave(app_t *a)
{
    for (int p = 0; p < PORT_COUNT; p++) {
        if (a->rb_in_buf[p]) {
            rb_clear(&a->rb_in[p]);
        }
        if (a->rb_out_buf[p]) {
            rb_clear(&a->rb_out[p]);
        }
    }
    seg_reset(&a->seg_uart);
    seg_reset(&a->seg_usb);
    memset(&a->cl_uart, 0, sizeof(a->cl_uart));
    memset(&a->cl_usb, 0, sizeof(a->cl_usb));
}

/* ------------------------------------------------------------------ */
/* 射频参数的延迟切换与自动回滚                                        */
/* ------------------------------------------------------------------ */
/* 哪几项参数属于"两端必须一起切，切歪就彻底失联"：
 *   CH     换信道 → 一端在 11、另一端在 6，物理上再也收不到
 *   LR     长距模式 → 协议不同，收不到
 *   ENC    加密 → 一端加密一端明文，全部被丢
 *   ACK    应用层 ACK → 一边开一边关，发送方每帧等 20 ms、重传 3 次全失败
 *
 * 所以这四项**不能立刻生效**。做法：
 *   1) 记下目标参数和旧值，约定 1500 ms 后再切（给命令的 ACK 留传播时间）
 *   2) 切完之后开一个 60 s 的观察窗
 *   3) 观察窗内只要收到对端任何一帧（心跳就够）就宣告成功、取消回滚
 *   4) 60 s 一帧没有 → 自动切回旧值，并在串口打 +WARN ROLLBACK
 *
 * 为什么 1500 ms 不是 500 ms：命令要经过主机 → 从机执行 → ACK 回主机，
 * 加上从机切完可能还要重建 peer，实测往返在 100 ms 量级，1500 ms 留了
 * 一个数量级的余量，同时又短到用户感觉不出延迟。
 *
 * 为什么回滚期不落盘：见 app.h 里 radio_switch 的注释。 */
static void app_radio_schedule(app_t *a)
{
    if (a->radio_switch.armed) {
        /* 已经有一次待生效的切换：直接把目标换成最新的，不重置计时器。
         * 这样连续改 CH 和 LR 会合并成一次切换，而不是切两次。 */
        a->radio_switch.channel = a->cfg.channel;
        a->radio_switch.lr = a->cfg.lr != 0;
        a->radio_switch.enc = a->cfg.enc != 0;
        a->radio_switch.ack = a->cfg.ack != 0;
        return;
    }
    a->radio_switch.armed = true;
    a->radio_switch.at_ms = a->now_ms + LINK_CFG_RADIO_DELAY_MS;
    a->radio_switch.channel = a->cfg.channel;
    a->radio_switch.lr = a->cfg.lr != 0;
    a->radio_switch.enc = a->cfg.enc != 0;
    a->radio_switch.ack = a->cfg.ack != 0;
    /* 旧值就是"当下正在用的"那一套，从 cfg 里已经记不清了——
     * 因为 at_exec 改的就是 cfg 本身。所以旧值在调度时就得抓，
     * 这也是为什么调度必须紧跟在 at_exec 之后（app_apply_at_effects 里调用）。 */
    a->radio_switch.old_channel = a->radio_now.channel;
    a->radio_switch.old_lr = a->radio_now.lr;
    a->radio_switch.old_enc = a->radio_now.enc;
    a->radio_switch.old_ack = a->radio_now.ack;
}

/* 真正把参数交给射频层 */
static void app_radio_commit(app_t *a, uint32_t now_ms)
{
    a->radio_switch.armed = false;
    if (a->env.apply_radio) {
        a->env.apply_radio(a->cfg.channel, a->cfg.lr != 0, a->env.ud);
    }
    if (cfg_has_peer(&a->cfg) && a->env.radio_peer_set) {
        /* 加密开关变了必须重设 peer：ESP-NOW 的 encrypt 是 peer 属性 */
        a->env.radio_peer_set(a->cfg.peer_mac, a->cfg.lmk,
                              a->cfg.enc != 0, a->env.ud);
    }
    a->radio_now.channel = a->cfg.channel;
    a->radio_now.lr = a->cfg.lr != 0;
    a->radio_now.enc = a->cfg.enc != 0;
    a->radio_now.ack = a->cfg.ack != 0;

    /* 开始 60 s 观察窗。
     *
     * 判据是"切换完成之后，有没有再收到对端的帧"，而不是"现在是否在线"。
     * 用 linked 直接判会立刻成立——切换前两端本来就是连着的，linked 早就是
     * 真，观察窗一开就被判成成功，60 s 回滚保护形同虚设。所以只能比较
     * 时刻：last_rx_ms 严格大于本次切换时刻，才说明切完之后确实又收到了。
     *
     * 也不能用 rx_frames（它只统计业务数据帧）——纯配置期没有业务数据，
     * 心跳才是"链路还活着"的唯一证据，而心跳只更新 last_rx_ms。 */
    a->radio_switch.rolling = true;
    a->radio_switch.roll_deadline = now_ms + LINK_CFG_ROLLBACK_MS;
    a->radio_switch.roll_base_ms = now_ms;
    a->radio_switch.roll_base_link = a->link.linked;
}

/* 周期推进：处理"到点切换"和"回滚判定"。
 * 由 app_tick 每拍调用一次。 */
static void app_radio_tick(app_t *a, uint32_t now_ms)
{
    if (a->radio_switch.armed && ts_reached(now_ms, a->radio_switch.at_ms)) {
        app_radio_commit(a, now_ms);
    }

    if (!a->radio_switch.rolling) {
        return;
    }

    /* 观察窗内又收到对端的帧 = 切换成功。
     *
     * 判据只能用时间戳：last_rx_ms > 切换时刻（比较用绝对时间，
     * 带无符号回绕安全的差值）。不能用 "rx_frames 变了"——那只看业务
     * 数据帧，纯配置期永远不变；更不能用 linked，它切换前后都是真。 */
    if ((int32_t)(a->link.last_rx_ms - a->radio_switch.roll_base_ms) > 0 ||
        (a->link.linked && !a->radio_switch.roll_base_link)) {
        a->radio_switch.rolling = false;
        /* 切换确认成功，这时候才允许落盘（之前一直压着没写） */
        if (a->at.dirty && a->env.save_cfg) {
            a->env.save_cfg(&a->cfg, a->env.ud);
            a->at.dirty = false;
        } else if (a->env.save_cfg) {
            /* dirty 可能已经被前一轮清了，但只要参数是新的就补一次存盘，
             * 保证"切成功了下次重启还是这一套"。 */
            a->env.save_cfg(&a->cfg, a->env.ud);
        }
        return;
    }

    if (!ts_reached(now_ms, a->radio_switch.roll_deadline)) {
        return;
    }

    /* 60 s 一帧都没收到：回滚。
     *
     * 这里不再走延迟路径，立刻生效——链路已经是死的了，多等 1500 ms
     * 只会让用户多等。回滚之后也不落盘：NVS 里留的应该是"上一次确认
     * 成功过的那套"，也就是回滚后的这套。 */
    a->radio_switch.rolling = false;
    a->cfg.channel = a->radio_switch.old_channel;
    a->cfg.lr = a->radio_switch.old_lr ? 1u : 0u;
    a->cfg.enc = a->radio_switch.old_enc ? 1u : 0u;
    a->cfg.ack = a->radio_switch.old_ack ? 1u : 0u;
    a->radio_switch.armed = false;
    if (a->env.apply_radio) {
        a->env.apply_radio(a->cfg.channel, a->cfg.lr != 0, a->env.ud);
    }
    if (cfg_has_peer(&a->cfg) && a->env.radio_peer_set) {
        a->env.radio_peer_set(a->cfg.peer_mac, a->cfg.lmk,
                              a->cfg.enc != 0, a->env.ud);
    }
    a->radio_now.channel = a->cfg.channel;
    a->radio_now.lr = a->cfg.lr != 0;
    a->radio_now.enc = a->cfg.enc != 0;
    a->radio_now.ack = a->cfg.ack != 0;
    a->radio_rollback_warn = true;
    if (a->env.save_cfg) {
        a->env.save_cfg(&a->cfg, a->env.ud);
    }
    a->at.dirty = false;
}

/* ------------------------------------------------------------------ */
/* 配置入口门禁（"进门帧"）                                            */
/* ------------------------------------------------------------------ */
/* 非配置模式下，设备**完全不解析任何命令**。输入里唯一的解析动作是
 * 逐字节比对进门帧：
 *
 *     [ 魔数 6 字节 ][ 密钥 16 字节 ]   共 22 字节
 *
 * 只有这 22 个字节在一段连续输入里顺序正确，才进入配置模式；
 * 任何一位对不上，暂存的字节原封不动当业务数据吐回去，
 * 设备**不回任何错误**——外面看起来和普通透传完全一样。
 *
 * 为什么要这样：口令式的 "AT+CFG=xxx" 有两个问题，
 *   ① 口令在串口抓包里是明文，且要经过"键盘 → 行协议 → 字符串比较"
 *      两跳，常见词库里的密码挡不住；
 *   ② "AT+" 是所有模块的通用前缀，误接的工具、残留脚本都会往里灌。
 * 二进制帧 + 16 字节随机密钥把两个问题一起解决，而代价是
 * 非配置模式下最多 22 字节、最长 CFG_GATE_HOLD_MS 的判别延迟。
 *
 * 暂存不用额外的缓冲：复用 cl->buf（配置模式外它是空闲的），
 * cl->pre 记录已暂存的字节数。 */

/* 把门禁里暂存的字节当普通数据吐回数据通路，并复位门禁状态。 */
static void gate_flush(app_t *a, uint8_t port, app_cfgline_t *cl,
                       uint32_t now_ms)
{
    size_t k = cl->pre;
    cl->pre = 0;
    if (k) {
        feed_data_bytes(a, port, (const uint8_t *)cl->buf, k, now_ms);
    }
}

/* 门禁匹配失败的统一处理：把这一段（暂存 + 当前帧剩余）当数据放行。
 *
 * count_fail 只在"魔数全中、密钥错"时为真。魔数没中说明这压根不是
 * 进门帧（就是普通业务数据），绝不能算作一次"猜错密钥"——否则任何
 * 不匹配魔数的数据流都会把失败计数顶满，三十秒后把门锁上，
 * 使用者会看到设备突然拒收配置，却找不到原因。 */
static void gate_reject(app_t *a, uint8_t port, app_cfgline_t *cl,
                        uint32_t now_ms, bool count_fail)
{
    if (count_fail) {
        /* 连续错 CFG_KEY_FAIL_MAX 次就锁门一段时间：
         * 有人在暴力试密钥时，我们不但不回应，还让每次尝试更没效率。 */
        if (a->cfg_key_fail < 0xFF) {
            a->cfg_key_fail++;
        }
        if (a->cfg_key_fail >= CFG_KEY_FAIL_MAX) {
            a->cfg_key_fail = 0;
            a->cfg_lock_until = now_ms + CFG_KEY_LOCK_MS;
        }
        a->stats.auth_fail++;
    }
    gate_flush(a, port, cl, now_ms);
}

/* 时序安全比较：即使前几位就不同也走完全程，
 * 不因为提前 return 而泄露"错了几个字节"。 */
static bool key_equal(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

/* 把一段文本写回指定的口。
 *
 * 只有 UART1 和 USB 两个口参与配置交互（CAN 只做业务透传，见 app_can_input），
 * 所以这里不需要 CAN 分支。加了这个入口之后，配置命令的响应与进门帧的
 * "+OK" 走的是同一条出口，不会出现两边行为不一致。 */
static void write_port(app_t *a, uint8_t port, const char *s, size_t n)
{
    if (!n) {
        return;
    }
    if (port == PORT_UART) {
        if (a->env.uart_write) {
            (void)a->env.uart_write((const uint8_t *)s, n, a->env.ud);
        }
    } else if (port == PORT_USB) {
        if (a->env.usb_write) {
            (void)a->env.usb_write((const uint8_t *)s, n, a->env.ud);
        }
    }
}

/* 门禁主循环：把一批字节喂进门禁状态机。
 * 吃掉的字节不再透传；一旦确认不是进门帧，剩下的字节原样交给数据通路。 */
static void gate_input(app_t *a, uint8_t port, app_cfgline_t *cl,
                       const uint8_t *d, size_t n, uint32_t now_ms)
{
    size_t i = 0;

    while (i < n) {
        /* 锁门期间不做任何比对，全部当数据放行 */
        if (a->cfg_lock_until &&
            !ts_reached(now_ms, a->cfg_lock_until)) {
            feed_data_bytes(a, port, d + i, n - i, now_ms);
            return;
        }

        uint8_t ch = d[i];
        size_t pre = cl->pre;

        if (pre < CFG_MAGIC_LEN) {
            /* 还在比对魔数 */
            if (ch == CFG_MAGIC[pre]) {
                cl->buf[pre] = (char)ch;
                cl->pre = (uint8_t)(pre + 1);
                cl->pre_ms = now_ms;
                i++;
                continue;
            }
            /* 魔数对不上：暂存的字节是"看起来像但要放行"的数据。
             * 这不算一次密钥失败——它压根不是进门帧。 */
            gate_reject(a, port, cl, now_ms, false);
            feed_data_bytes(a, port, d + i, n - i, now_ms);
            return;
        }

        /* 魔数已经全中，现在收密钥 */
        cl->buf[pre] = (char)ch;
        cl->pre = (uint8_t)(pre + 1);
        cl->pre_ms = now_ms;
        i++;

        if (cl->pre < CFG_GATE_LEN) {
            continue;   /* 密钥还没收齐 */
        }

        /* 22 字节收齐了：比对密钥 */
        if (key_equal((const uint8_t *)&cl->buf[CFG_MAGIC_LEN],
                      a->cfg.cfg_key, CFG_KEY_LEN)) {
            /* 先回 +OK 再进模式。
             *
             * 顺序是"先回复、后切状态"：cfg_mode_enter() 会清空所有环缓冲，
             * 如果先切状态再写回复，这次写出去的就是配置模式下的第一条输出，
             * 而配置模式约定 flush_out 一律不写口——虽然这里是直接调
             * env.uart_write 不受影响，但保持"回复属于进门这一次交互、
             * 不属于配置模式"的语义更清楚，也方便日后改动。
             *
             * 回 +OK 是用户明确要求的：进门帧是二进制、肉眼看不见，
             * 没有回显时上手的人只能靠再发一条 C3+STATUS? 来确认有没有开。
             * 失败仍然一个字都不回——那才是安全要求。 */
            write_port(a, port, "+OK\n", 4u);
            cl->pre = 0;
            cl->len = 0;
            a->cfg_key_fail = 0;
            a->cfg_lock_until = 0;
            a->at.in_cfg_mode = true;
            a->st.cfg_mode = true;
            cfg_mode_enter(a);
            a->cfg_last_ms = now_ms;
            /* 本地进门之后立刻尝试接管对端：这样"在哪一端插串口都能配两端"。
             * 没配对过的话 rc_start_hosting 直接返回，本端照常可用。 */
            rc_start_hosting(a);
            /* 门开了：这批里剩下的字节按命令行解析 */
            if (i < n) {
                cfg_lines_feed(a, port, cl, d + i, n - i);
            }
            return;
        }

        /* 密钥不对：整段 22 字节当数据放行，而且**不回任何错误**。
         * 攻击者无从判断"猜到了魔数但密钥错了"。 */
        gate_reject(a, port, cl, now_ms, true);
        continue;
    }
}

/* 门禁超时：进门帧收到一半就断流，把已收字节当数据吐出去，
 * 不能让业务数据卡在这 22 字节的判别里。
 *
 * 只有 UART1 与 USB 参与配置交互（CAN 只做业务透传），所以这里只有两项。 */
static void gate_tick(app_t *a, uint32_t now_ms)
{
    struct {
        app_cfgline_t *cl;
        uint8_t port;
        uint32_t hold;
    } it[2] = {
        { &a->cl_uart, PORT_UART, CFG_GATE_HOLD_MS },
        { &a->cl_usb, PORT_USB, CFG_GATE_HOLD_MS },
    };

    for (int k = 0; k < 2; k++) {
        app_cfgline_t *cl = it[k].cl;
        if (cl->pre > 0 && cl->pre < CFG_GATE_LEN &&
            (uint32_t)(now_ms - cl->pre_ms) >= it[k].hold) {
            gate_flush(a, it[k].port, cl, now_ms);
        }
    }
}

/* 消化一批字节，直到拼出一整行或字节用尽。
 *
 * 返回 1 = line 里是一整行（不含 '\n'），0 = 还没凑够一行。
 * *consumed 一定会被写入本次实际吃掉的字节数，调用方靠它循环：
 * 一次投递里带多行命令（例如 "C3+BAUD=9600\nC3+JSON?\n"）时，
 * 换行之后的字节必须继续交给下一次调用，不能丢。 */
uint8_t app_cfgline_feed(app_cfgline_t *cl, const uint8_t *d, size_t n,
                         char *line, size_t cap, size_t *consumed)
{
    if (consumed) {
        *consumed = 0;
    }
    for (size_t i = 0; i < n; i++) {
        char ch = (char)d[i];
        if (ch == '\n') {
            if (consumed) {
                *consumed = i + 1;   /* 含这个换行符 */
            }
            if (cl->overflow) {
                cl->overflow = false;
                cl->len = 0;
                return 0;   /* 超长行整行丢弃 */
            }
            if (cl->len == 0) {
                return 0;   /* 空行 */
            }
            size_t k = cl->len;
            if (k >= cap) {
                k = cap - 1;
            }
            memcpy(line, cl->buf, k);
            line[k] = '\0';
            /* 去掉可能的 '\r' */
            if (k && line[k - 1] == '\r') {
                line[k - 1] = '\0';
                k--;
            }
            cl->len = 0;
            return k ? 1 : 0;
        }
        if (ch == '\r') {
            continue;
        }
        if (cl->len + 1 < sizeof(cl->buf)) {
            cl->buf[cl->len++] = ch;
        } else {
            cl->overflow = true;
        }
    }
    if (consumed) {
        *consumed = n;   /* 没遇上换行：整批都吃了 */
    }
    return 0;
}

/* 把一批普通字节喂给该端口的切帧器 */
static void feed_data_bytes(app_t *a, uint8_t src, const uint8_t *d, size_t n,
                            uint32_t now_ms)
{
    if (!n) {
        return;
    }
    if (src == PORT_UART) {
        seg_feed(&a->seg_uart, d, (uint32_t)n, now_ms, seg_emit_cb, a);
    } else if (src == PORT_USB) {
        seg_feed(&a->seg_usb, d, (uint32_t)n, now_ms, seg_emit_usb_cb, a);
    }
}

/* 配置模式内的输入处理：一整批字节可能含多行命令，要循环吃完。 */
static void cfg_lines_feed(app_t *a, uint8_t port, app_cfgline_t *cl,
                           const uint8_t *d, size_t n)
{
    char line[APP_CFGLINE_MAX];
    size_t off = 0;
    while (off < n) {
        size_t used = 0;
        if (app_cfgline_feed(cl, d + off, n - off, line, sizeof(line), &used)) {
            cfg_handle_line(a, port, line);
            /* C3+EXIT / C3+SAVE 之类的命令会让本拍中途退出配置模式，
             * 剩下的字节就该按普通数据透传了，不能再当命令行解析。 */
            if (!a->at.in_cfg_mode) {
                off += used;
                if (off < n) {
                    feed_data_bytes(a, port, d + off, n - off, a->now_ms);
                }
                return;
            }
        }
        if (!used) {
            break;   /* 防御：不该出现，避免死循环 */
        }
        off += used;
    }
}


/* 执行完一行命令（本地或远程）之后的所有"善后"动作：
 * 状态位同步、落盘、外设重配、peer 重设、射频重设。
 *
 * 抽成独立函数的原因是远程配置：从机执行完主机发来的命令后，
 * 必须走**完全相同**的善后流程，否则会出现"本地改了能生效、
 * 远程改了要等重启"这种诡异现象。 */
static void app_apply_at_effects(app_t *a)
{
    /* 命令一旦进入/退出配置模式，状态位与缓冲要立刻跟上 */
    bool cfg_now = a->at.in_cfg_mode || a->rc.guest;
    if (cfg_now != a->st.cfg_mode) {
        a->st.cfg_mode = cfg_now;
        if (cfg_now) {
            cfg_mode_enter(a);
        } else {
            cfg_mode_leave(a);
        }
    }
    if (a->at.reboot_pending) {
        a->need_reboot = true;
        a->at.reboot_pending = false;
    }
    if (a->at.factory_pending) {
        a->need_factory = true;
        a->at.factory_pending = false;
    }
    if (a->at.dirty) {
        /* 回滚期内不落盘：这时参数还处在"可能被回滚"的窗口里，
         * 现在写进 NVS 等于把还没确认的配置钉死（见 radio_switch 注释）。 */
        if (a->env.save_cfg && !a->radio_switch.rolling) {
            a->env.save_cfg(&a->cfg, a->env.ud);
        }
        a->at.dirty = false;
    }
    if (a->at.uart_reconf) {
        a->at.uart_reconf = false;
        seg_init(&a->seg_uart, seg_gap_ms_for_baud(a->cfg.baud));
        if (a->env.reconf_uart) {
            a->env.reconf_uart(a->cfg.baud, a->env.ud);
        }
    }
    if (a->at.can_reconf) {
        a->at.can_reconf = false;
        if (a->env.reconf_can) {
            a->env.reconf_can(a->cfg.can_bitrate, a->env.ud);
        }
    }
    if (a->at.peer_changed) {
        a->at.peer_changed = false;
        if (cfg_has_peer(&a->cfg) && a->env.radio_peer_set) {
            a->env.radio_peer_set(a->cfg.peer_mac, a->cfg.lmk,
                                  a->cfg.enc != 0, a->env.ud);
        }
    }
    if (a->at.radio_changed) {
        a->at.radio_changed = false;
        /* 射频类参数（信道 / LR / 加密 / ACK）是**两端必须协同**的：
         * 立刻切换会让对端失联，所以走延迟切换路径（见 app_radio_schedule）。 */
        app_radio_schedule(a);
    }
}

/* 在某个口上执行一行命令并把响应写回同一个口 */
static void cfg_handle_line(app_t *a, uint8_t port, const char *line)
{
    /* 栈上 512 字节：at_exec 的最长响应（C3+JSON? / C3+HELP?）约 400 字节。
     * 不用 static，避免给 .bss 平白加 512 字节以及隐含的"只能有一个调用者"约束。 */
    char out[AT_OUT_MAX];
    /* 每条命令前清掉上一次留下的转发请求，避免"上一条该转发没转发，
     * 这一条被顺带发出去"。 */
    a->at.fwd_pending = false;
    a->at.asym_warn = false;
    size_t n = at_exec(&a->at, line, out, sizeof(out));
    if (!n) {
        return;
    }
    /* 有人真正执行了一条命令：刷新空闲计时（见 AT_CFG_IDLE_MS）。
     * 放在这里而不是 app_tick 里，是因为只有命令行才算"有人在操作"，
     * 配置模式下的透传数据一进来就被丢弃，不能当活动信号。 */
    a->cfg_last_ms = a->now_ms;
    /* 记住这条命令是从哪个口来的：几十秒后才触发的提示（+WARN ROLLBACK）
     * 要靠它找回同一个口，见 app.h 里 cfg_port 的注释。 */
    a->cfg_port = port;

    /* 远程转发：at_exec 按白名单与 TGT 决定了要不要发给对端 */
    if (a->at.fwd_pending) {
        a->at.fwd_pending = false;
        if (a->rc.hosting) {
            rc_send_cmd(a, a->at.fwd_cmd);
        }
    }

    app_apply_at_effects(a);

    /* 响应一律回写到命令来源的那个口（只可能是 UART1 或 USB）。
     * 注意不能再用 in_cfg_mode 做条件：C3+EXIT / C3+SAVE 执行后已经退出配置模式，
     * 但仍必须把 +OK 回给发起方，否则上位机拿不到确认。 */
    write_port(a, port, out, n);
    /* 非对称参数的提示要排在主响应之后（追加一行 +WARN）。
     * 为什么放这里而不是 at_exec 里：at_exec 只负责"这条命令本身成不成功"，
     * 而"这条命令能不能作用到对端"是 app 层的 TGT 语义。 */
    if (port == PORT_UART || port == PORT_USB) {
        const char *w = NULL;
        if (a->at.asym_warn) {
            w = "+WARN ASYM:LOCAL\n";
        }
        if (w) {
            write_port(a, port, w, strlen(w));
        }
        a->at.asym_warn = false;
        /* 这里**不再**负责 +WARN PEER TIMEOUT / PEER NAK。
         *
         * 那两条的产生时刻和命令响应是两个时刻：命令的 +OK 是同步写出的，
         * 而对端的 ACK/NAK 要等 10~600 ms、超时更是 600 ms 之后。原来把它
         * 们挂在"下一条命令的响应后面"，实际表现是：只有再敲一条不转发的
         * 本地命令（比如 TEMP?）才会把上一条的失败冒出来，而用户看起来
         * 像是那条无关命令失败了。现在由 app_tick 的 report_pending 分支
         * 在结果真正落地的那一拍自己发出去。 */
    }
    /* 已退出配置模式：响应已经通过上面同一路写出，退出后的数据流转下一拍恢复 */
}

/* ------------------------------------------------------------------ */
/* 本地端口输入                                                       */
/* ------------------------------------------------------------------ */
/* 切帧产出的一个"包"进入数据通路 */
static void emit_local(app_t *a, uint8_t src, const uint8_t *pkt, uint32_t len)
{
    if (app_cfg_blocked(a)) {
        return;
    }
    /* 本地回环（默认关） */
    uint8_t loopdst = route_local(&a->cfg, src);
    if (loopdst & PORT_BIT_CAN && src != PORT_CAN) {
        loopdst &= (uint8_t)~PORT_BIT_CAN;
    }
    if (loopdst) {
        if (loopdst & PORT_BIT_UART) {
            push_out(a, PORT_UART, pkt, len);
        }
        if (loopdst & PORT_BIT_USB) {
            push_out(a, PORT_USB, pkt, len);
        }
    }
    /* 入链路 */
    if (!a->rb_in_buf[src]) {
        return;
    }
    if (!rb_put(&a->rb_in[src], pkt, len)) {
        /* rb_put 内部已按"丢最旧"腾了空间，正常情况下不会失败 */
        a->stats.drop_oldest[src]++;
    }
}

static void seg_emit_cb(const uint8_t *pkt, uint32_t len, void *ud)
{
    app_t *a = (app_t *)ud;
    emit_local(a, PORT_UART, pkt, len);
}

static void seg_emit_usb_cb(const uint8_t *pkt, uint32_t len, void *ud)
{
    app_t *a = (app_t *)ud;
    emit_local(a, PORT_USB, pkt, len);
}

void app_uart_input(app_t *a, const uint8_t *data, size_t len, uint32_t now_ms)
{
    if (!a || !data || !len) {
        return;
    }
    a->now_ms = now_ms;
    if (a->at.in_cfg_mode) {
        cfg_lines_feed(a, PORT_UART, &a->cl_uart, data, len);
        return;
    }
    if (a->rc.guest) {
        /* 已被对端接管：本地串口不再开第二个配置入口，数据直接丢。
         * 否则两端可以同时进门、互相转发命令，TGT 语义会彻底乱掉。 */
        return;
    }
    gate_input(a, PORT_UART, &a->cl_uart, data, len, now_ms);
}

void app_usb_input(app_t *a, const uint8_t *data, size_t len, uint32_t now_ms)
{
    if (!a || !data || !len) {
        return;
    }
    a->now_ms = now_ms;
    if (a->at.in_cfg_mode) {
        cfg_lines_feed(a, PORT_USB, &a->cl_usb, data, len);
        return;
    }
    if (a->rc.guest) {
        return;   /* 同上：从机态不再接受本地配置 */
    }
    gate_input(a, PORT_USB, &a->cl_usb, data, len, now_ms);
}

void app_can_input(app_t *a, const can_frame_t *f, uint32_t now_ms)
{
    if (!a || !f) {
        return;
    }
    a->now_ms = now_ms;
    /* CAN 只做业务透传，**不参与配置交互**。
     *
     * 早先的版本让 CAN 也走 22 字节进门帧 + 0x7E0 命令行，出发点是"多一个
     * 配置入口总是方便"。实际用起来是反的：CAN 一帧只有 8 字节，22 字节
     * 进门帧要拆成三帧手发，命令也得手动切成 8 字节一片，而 CAN 分析工具
     * 里根本没有"发一段任意字节流"的地方——这等于让人手工拼装，错一位就
     * 全白费。而 UART1 和 USB 天生就是字节流，串口助手贴一下就完事。
     *
     * 所以现在配置交互统一收口到 UART1 与 USB 两个口（用户 2026-11 明确要求）。
     * CAN 上无论收到什么 ID、什么内容，一律按业务数据进环缓冲；
     * 配置模式下暂停透传，CAN 来的数据直接丢弃——与 UART1/USB 在配置
     * 模式下的待遇一致。 */
    if (app_cfg_blocked(a)) {
        return;   /* 配置模式（含从机态）下暂停透传 */
    }
    if (!a->rb_in_buf[PORT_CAN]) {
        return;
    }
    uint8_t rec[APP_CAN_REC_LEN];
    can_rec_pack(rec, f);
    if (!rb_put(&a->rb_in[PORT_CAN], rec, APP_CAN_REC_LEN)) {
        a->stats.drop_oldest[PORT_CAN]++;
    }
}

/* ------------------------------------------------------------------ */
/* 按键 / 温度                                                       */
/* ------------------------------------------------------------------ */
/* 本机 MAC。真实硬件上要先 esp_wifi_init/start 才能取到 MAC，
 * 所以 plat 层在射频就绪后会再补一次。 */
void app_set_local_mac(app_t *a, const uint8_t mac[6])
{
    if (!a || !mac) {
        return;
    }
    memcpy(a->local_mac, mac, 6);
    link_set_local_mac(&a->link, mac);
}

void app_key(app_t *a, int event, uint32_t now_ms)
{
    if (!a) {
        return;
    }
    a->now_ms = now_ms;
    if (event == APP_KEY_SHORT) {
        link_start_pairing(&a->link, now_ms);
    } else if (event == APP_KEY_LONG) {
        link_unpair(&a->link);
        if (a->env.save_cfg) {
            a->env.save_cfg(&a->cfg, a->env.ud);
        }
        link_start_pairing(&a->link, now_ms);
    }
}

void app_temperature(app_t *a, float celsius)
{
    if (!a) {
        return;
    }
    float off = (float)a->cfg.temp_off_x10 / 10.0f;
    a->st.temp_C = celsius + off;
}

/* ------------------------------------------------------------------ */
/* 射频回调                                                           */
/* ------------------------------------------------------------------ */
void app_radio_rx(app_t *a, const app_radio_rx_t *rx, uint32_t now_ms)
{
    if (!a || !rx || rx->len <= 0 || rx->len > LINK_MAX_FRAME) {
        return;
    }
    a->now_ms = now_ms;
    link_on_recv(&a->link, rx->mac, rx->data, rx->len, rx->rssi, now_ms);
}

void app_radio_send_cb(app_t *a, bool ok, uint32_t now_ms)
{
    if (!a) {
        return;
    }
    a->now_ms = now_ms;
    link_on_send_cb(&a->link, ok, now_ms);
}

/* ------------------------------------------------------------------ */
/* 数据通路：从本地环缓冲灌进链路                                      */
/* ------------------------------------------------------------------ */
/* 把 rb_in（本地端口收到的数据）搬进链路发送队列。
 *
 * 两条路径的差别来自"一帧 CAN 太小"：
 *   - CAN：单个 CAN 帧才 8 字节，若一帧一个分片，光是 9 字节链路头就
 *     占去一半带宽。所以这里一次最多聚 17 帧（编码后 238 字节，
 *     刚好塞满一个 241 字节分片），把开销摊到 17 帧上。
 *   - UART/USB：本来就是字节流，一个切帧包（≤200 字节）当一个分片发。
 *
 * 消费语义（关键）：只有 link_queue_data 返回 LINK_Q_OK 才 rb_get 消费源数据，
 * 其它情况一律"留在缓冲里等下一拍"。这不是保守，是必须——
 * 槽位满时如果先消费再发现没地方放，这段数据就永久丢了。
 *
 * CAN 分支是个例外：环里存的是定长 16 字节记录，没法"peek 第 2、3 条"
 * （rb_peek 只能看队首），所以只能一边取一边攒。进入这里之前已经确认
 * `link_free_slots >= 1`，而 17 帧编码后 238 字节只需 1 个分片槽位，
 * 所以取出来的帧一定能入队——这是"先消费"能站得住的前提。
 * 万一 encode 因容量不足截断，就把这 n 帧都记成丢弃（数据确实没了），
 * 绝不能静默当作成功。
 */
static void drain_in(app_t *a)
{
    if (!cfg_has_peer(&a->cfg)) {
        return;
    }

    /* CAN：一包最多 17 帧（238 字节 = 1 个分片） */
    if (a->rb_in_buf[PORT_CAN] && !rb_empty(&a->rb_in[PORT_CAN]) &&
        link_free_slots(&a->link) >= 1) {
        can_frame_t frames[CAN_MAX_FRAMES_PER_PKT];
        size_t n = 0;
        while (n < CAN_MAX_FRAMES_PER_PKT &&
               !rb_empty(&a->rb_in[PORT_CAN])) {
            uint8_t rec[APP_CAN_REC_LEN];
            uint32_t got = rb_peek(&a->rb_in[PORT_CAN], rec, sizeof(rec));
            if (got != APP_CAN_REC_LEN) {
                /* 环形缓冲里的记录长度不对：说明环本身被破坏过，
                 * rb_get 内部会整体复位。这里丢掉并计数。 */
                (void)rb_get(&a->rb_in[PORT_CAN], rec, sizeof(rec));
                a->stats.frame_err++;
                continue;
            }
            /* 先 peek 校验长度，再消费。注意这里只能取一条攒一条：
             * rb_peek 只看队首，没法"预览第 2、3 条"。
             * 这样做是安全的——进入这个分支之前已经确认
             * link_free_slots >= 1，而最多 17 帧编码后 238 字节
             * 只占 1 个分片槽位，取出来的帧一定入得了队。
             * 万一入队真失败，下面会把整批记成丢弃，不会静默吞掉。 */
            (void)rb_get(&a->rb_in[PORT_CAN], rec, sizeof(rec));
            can_rec_unpack(&frames[n], rec);
            n++;
        }
        if (n) {
            uint8_t buf[CAN_MAX_FRAMES_PER_PKT * CAN_REC_MAX];
            size_t blen = canpack_encode(frames, n, buf, sizeof(buf));
            if (blen) {
                int rc = link_queue_data(&a->link, PORT_CAN, buf, blen);
                if (rc != LINK_Q_OK) {
                    a->stats.drop_oldest[PORT_CAN] += (uint32_t)n;
                }
            } else {
                a->stats.drop_oldest[PORT_CAN] += (uint32_t)n;
            }
        }
    }

    /* UART / USB：一条记录 = 一个切帧包（≤200 字节 = 1 个分片） */
    for (int p = PORT_UART; p <= PORT_USB; p++) {
        if (!a->rb_in_buf[p]) {
            continue;
        }
        while (!rb_empty(&a->rb_in[p]) && link_free_slots(&a->link) >= 1) {
            uint32_t got = rb_peek(&a->rb_in[p], a->tmp, sizeof(a->tmp));
            if (!got || got > APP_RB_MAX_PAYLOAD) {
                (void)rb_get(&a->rb_in[p], a->tmp, sizeof(a->tmp));
                a->stats.frame_err++;
                continue;
            }
            int rc = link_queue_data(&a->link, (uint8_t)p, a->tmp, got);
            if (rc == LINK_Q_OK) {
                (void)rb_get(&a->rb_in[p], a->tmp, sizeof(a->tmp));
            } else {
                break;   /* 等下一拍 */
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* 数据通路：本地环缓冲写物理口                                        */
/* ------------------------------------------------------------------ */
/* 把 rb_out（链路送来的数据）写进物理端口。
 *
 * 三个口的行为**不一样**，这是本文件里最容易改错的地方：
 *   - CAN：帧是原子单位，can_write 只要不返回负值就代表整帧已交给控制器，
 *     必须立刻消费掉。它成功时返回 0，所以**不能**沿用下面
 *     "w == 0 就下拍再来" 的判断，否则同一帧会被无限重发（v0.1 的真实 bug）。
 *   - UART/USB：字节流，write 返回实际写进去的字节数。返回 0 表示这个口
 *     **当前不可写**（平台层在 !s_ready 或 USB 主机未连接时返回 0；驱动
 *     本身是阻塞全量写，不会返回部分长度）。这种情况是暂时的，记录必须
 *     留在环缓冲里等口子恢复——真装不下时 rb_put 会按丢最旧滚动，那些
 *     丢弃由 rb_take_drops() 汇进 stats.drop_oldest[port]，口径依然完整。
 *   - 配置模式下一律不写：这时候输出口只回命令响应。
 */
static void flush_out(app_t *a)
{
    if (app_cfg_blocked(a)) {
        return;
    }
    for (int p = 1; p < PORT_COUNT; p++) {
        if (!a->rb_out_buf[p]) {
            continue;
        }
        while (!rb_empty(&a->rb_out[p])) {
            uint32_t got = rb_peek(&a->rb_out[p], a->tmp, sizeof(a->tmp));
            if (!got) {
                break;
            }
            int w;
            if (p == PORT_CAN) {
                if (got != APP_CAN_REC_LEN || !a->env.can_write) {
                    (void)rb_get(&a->rb_out[p], a->tmp, sizeof(a->tmp));
                    if (got != APP_CAN_REC_LEN) {
                        a->stats.can_out_err++;
                    }
                    continue;
                }
                can_frame_t f;
                can_rec_unpack(&f, a->tmp);
                w = a->env.can_write(&f, a->env.ud);
                if (w < 0) {
                    a->stats.can_out_err++;
                    break;      /* 总线忙（发送队列满 / BUS-OFF），留到下拍重试 */
                }
                /* CAN 帧是原子的：没有"只写进去一半"这回事，
                 * 所以 can_write 只要不返回负值就代表这一帧已经交给控制器，
                 * 必须立刻消费掉，否则每拍都会把同一帧再发一遍。
                 * 注意这里不能沿用下面 UART/USB 的 `w == 0 就下拍再来` 判断——
                 * 平台层 plat_can_write() 成功时返回 0。 */
                (void)rb_get(&a->rb_out[p], a->tmp, sizeof(a->tmp));
                continue;
            } else if (p == PORT_UART) {
                if (!a->env.uart_write) {
                    (void)rb_get(&a->rb_out[p], a->tmp, sizeof(a->tmp));
                    continue;
                }
                w = a->env.uart_write(a->tmp, got, a->env.ud);
                if (w < 0) {
                    a->stats.uart_out_err++;
                    break;
                }
            } else {
                if (!a->env.usb_write) {
                    (void)rb_get(&a->rb_out[p], a->tmp, sizeof(a->tmp));
                    continue;
                }
                w = a->env.usb_write(a->tmp, got, a->env.ud);
                if (w < 0) {
                    a->stats.usb_out_err++;
                    break;
                }
            }
            if (w == 0) {
                /* 平台层写接口返回 0 的语义是"这个口现在根本不可写"，
                 * 而不是"写坏了一条数据"：
                 *   - plat_uart_write() 只在 !s_ready 时返回 0
                 *   - plat_usb_write() 在主机没打开串口（CDC 未连接）时返回 0
                 * 这两种情况都是暂时的，数据留在环缓冲里等口子恢复即可。
                 *
                 * 这里**不消费**记录、也**不计数**，直接跳出本口：
                 * 真到了环缓冲装不下的时候，rb_put 会按"丢最旧"滚动，
                 * 那些丢弃由 rb_take_drops() 汇进 stats.drop_oldest[port]，
                 * 统计口径依然完整。若在这里就消费掉，等于把还能补发的
                 * 数据当垃圾扔了——PC 端打开串口晚了一秒就永久少一段。
                 * 也绝不能像最早那样只 break 而不做任何其他事又不留痕：
                 * 那时的表现是"彩灯正常、状态正常、就是没数据"。 */
                break;
            }
            (void)rb_get(&a->rb_out[p], a->tmp, sizeof(a->tmp));
        }
    }
}

/* ------------------------------------------------------------------ */
/* 速率与彩灯                                                         */
/* ------------------------------------------------------------------ */
static void rate_update(app_t *a, uint32_t now_ms)
{
    uint32_t dt = now_ms - a->rate_slot_ms;
    if (dt < 100u) {
        return;
    }
    uint32_t rx = a->stats.rx_bytes;
    uint32_t tx = a->stats.tx_bytes;
    uint32_t d = (rx - a->rate_last_rx) + (tx - a->rate_last_tx);
    a->rate_last_rx = rx;
    a->rate_last_tx = tx;

    /* 折算成 B/s：一个 slot 可能跨多拍 */
    uint32_t slots = dt / 100u;
    if (slots > APP_RATE_SLOTS) {
        slots = APP_RATE_SLOTS;
    }
    float per_slot = slots ? (float)d / (float)slots : 0.0f;
    a->rate_slot[a->rate_idx] = (uint32_t)(per_slot * 10.0f);
    a->rate_idx = (uint8_t)((a->rate_idx + 1) % APP_RATE_SLOTS);
    a->rate_slot_ms = now_ms;

    uint32_t sum = 0;
    for (int i = 0; i < APP_RATE_SLOTS; i++) {
        sum += a->rate_slot[i];
    }
    a->rate_Bps = (float)sum / 10.0f;
}

static void led_update(app_t *a, uint32_t now_ms)
{
    if (now_ms - a->led_last_ms < LED_REFRESH_MS) {
        return;
    }
    a->led_last_ms = now_ms;
    led_input_t in;
    in.cfg_mode = a->at.in_cfg_mode || a->rc.guest;
    in.pairing = link_is_pairing(&a->link);
    in.linked = link_is_linked(&a->link);
    in.rate_Bps = a->rate_Bps;
    in.rate_tier = a->led_rate_tier;
    /* 档位要在这里推进并保存：led_render() 是纯函数，不接受出参，
     * 而迟滞必须跨帧记住"上一拍在哪一档"，所以状态放在 app 里。 */
    a->led_rate_tier = (uint8_t)led_rate_classify(in.rate_Bps, a->led_rate_tier);
    in.rate_tier = a->led_rate_tier;
    uint8_t rgb[3];
    led_render(&in, now_ms, a->cfg.led_max, rgb);
    if (a->env.led_write) {
        a->env.led_write(rgb, a->env.ud);
    }
}

/* ------------------------------------------------------------------ */
/* 周期驱动                                                           */
/* ------------------------------------------------------------------ */
void app_tick(app_t *a, uint32_t now_ms)
{
    if (!a) {
        return;
    }
    a->now_ms = now_ms;

    /* 状态同步 */
    a->st.linked = link_is_linked(&a->link);
    a->st.pairing = link_is_pairing(&a->link);
    a->st.cfg_mode = a->at.in_cfg_mode || a->rc.guest;
    a->st.rssi = a->link.peer_rssi;
    a->st.uptime_s = (now_ms - a->boot_ms) / 1000u;
    a->st.peer_linked = a->st.linked;
    /* 这里必须用 app_peer_cfg_active() 而不是 link_peer_cfg_active()：
     * 后者只反映"收到过对端的 ENTER 帧"，主机自己发 ENTER、把对端拉进
     * 配置态时是收不到自己那帧的，于是会显示成 peercfg=0。对外可见的
     * 语义只有一处定义（app_peer_cfg_active），STATUS?/JSON? 与它对齐，
     * 否则同一个概念在两个地方有两种答案。 */
    a->st.peer_cfg_active = app_peer_cfg_active(a);
    peer_status_parse(a);

    /* 出口 --物理--> 下一输入 的顺序由平台层决定；
     * 这里先排空输出，再把输入灌进链路，最后泵链路。 */
    flush_out(a);

    /* 配置模式空闲自动退出（《需求规格说明书》§7「5 分钟无命令自动退出」）。
     *
     * 放在 flush_out 之后：最后一条命令的响应此刻已经写出去了，
     * 接着退出并清缓冲，退出后的透传数据不会和响应混在一个批次里。
     * 必须调 cfg_mode_leave() 而不是只清标志——否则进入配置模式时被暂停的
     * 半包数据（seg 里的残字节、拼了一半的命令行）会跟着恢复透传一起发出去，
     * 对端会收到一段莫名其妙的碎片。 */
    if (a->at.in_cfg_mode &&
        (uint32_t)(now_ms - a->cfg_last_ms) >= AT_CFG_IDLE_MS) {
        a->at.in_cfg_mode = false;
        a->at.exit_requested = true;
        cfg_mode_leave(a);
        a->st.cfg_mode = a->rc.guest;
    }

    /* ---- 远程配置调度 ---- */
    if (a->rc.hosting) {
        /* 主机每 5 s 发一次 PING，从机靠它判断主机还活着 */
        if ((uint32_t)(now_ms - a->rc.last_ping_ms) >= LINK_CFG_PING_MS) {
            a->rc.last_ping_ms = now_ms;
            uint8_t seq = rc_next_seq(a);
            (void)rc_send(a, LINK_CFG_OP_PING, seq, NULL);
        }
        /* ACK 等超时：不算失败，只是"对端没回"。
         * 对端真的不在时，主机依然能配自己（首次配对前必须能配）。 */
        if (a->rc.ack_wait && ts_reached(now_ms, a->rc.ack_deadline)) {
            a->rc.ack_wait = false;
            a->rc.last_result_valid = true;
            a->rc.last_result_ok = false;
            a->rc.last_result_timeout = true;   /* 没等到任何回应 */
            /* 把"没回话"这件事排进待上报。不能在这里直接 write_port：
             * 这一拍没有命令上下文，也不知道用户还在不在配置模式里，
             * 统一交给下面 report_pending 的分支处理。 */
            a->rc.report_pending = true;
            a->rc.report_timeout = true;
        }
        /* 主机关门了：顺带结束远程接管 */
        if (!a->at.in_cfg_mode) {
            rc_stop_hosting(a);
        }
    }
    if (a->rc.guest) {
        /* 从机：30 s 收不到任何 CFG 帧就自己恢复透传。
         * 主机断电 / 拔串口 / 崩溃都会走到这里，设备总能自己回到工作状态。 */
        if ((uint32_t)(now_ms - a->rc.last_rx_ms) >= LINK_CFG_PEER_TO_MS) {
            a->rc.guest = false;
            a->st.cfg_mode = a->at.in_cfg_mode;
            if (!a->at.in_cfg_mode) {
                cfg_mode_leave(a);
            }
        }
    }

    /* 射频参数延迟切换与回滚 */
    app_radio_tick(a, now_ms);

    /* 回滚告警必须真发到串口上。
     *
     * 原来只在 app_take_rollback_warn() 里留了一面旗，而那个函数只有测试
     * 在调——真实固件里没有任何地方读它，于是手册和规格里写的
     * "+WARN ROLLBACK" 从来不会出现在用户眼前。回滚发生在切换后 60 s，
     * 那一刻没有任何命令在执行、也没有 port 上下文，所以用 cfg_port
     * （最近一次真正有人敲命令的那个口）作为目的地。
     *
     * 只在配置模式下发：退出配置后串口就是业务数据流，往里插一行文本
     * 会把对端收到的数据搅坏。 */
    if (a->radio_rollback_warn) {
        if (a->at.in_cfg_mode) {
            static const char rb_msg[] = "+WARN ROLLBACK\n";
            write_port(a, a->cfg_port, rb_msg, sizeof(rb_msg) - 1u);
            a->radio_rollback_warn = false;
        } else {
            /* 不在配置模式就把旗子留着：下次进门后第一拍补发，
             * 否则用户永远不知道参数已经被回滚了。 */
        }
    }

    /* 远程命令的结果要自己发出去，不能等下一帧命令的响应捎带。
     *
     * 时序是这样的：用户敲 C3+BAUD=9600 → 本端立刻回 +OK → 命令被转发
     * 给对端 → 几十毫秒后对端回 ACK，或者 600 ms 后超时。用户拿到 +OK
     * 时其实还不知道对端到底改没改。这里在结果落地的那一拍补一行
     * +WARN，问题才不会拖到下一条命令才暴露、也不会让用户误以为是
     * 后面那条命令失败的。
     *
     * 只在配置模式内发：退出配置后串口/ USB 上跑的是业务数据，
     * 插一行文本会把它搅坏（和上面 +WARN ROLLBACK 同一个理由）。
     * 不在配置模式就保留待发标记，下次进门补发。 */
    if (a->rc.report_pending) {
        if (a->at.in_cfg_mode) {
            static const char to_msg[] = "+WARN PEER TIMEOUT\n";
            static const char nak_msg[] = "+WARN PEER NAK\n";
            const char *msg = a->rc.report_timeout ? to_msg : nak_msg;
            size_t mlen = a->rc.report_timeout ? sizeof(to_msg) - 1u
                                               : sizeof(nak_msg) - 1u;
            write_port(a, a->cfg_port, msg, mlen);
            a->rc.report_pending = false;
            a->rc.report_timeout = false;
        }
    }

    /* 配置态下暂停全部透传：本地进门或远程被接管都算 */
    bool cfg_blocked = a->at.in_cfg_mode || a->rc.guest;
    if (!cfg_blocked) {
        gate_tick(a, now_ms);
        seg_poll(&a->seg_uart, now_ms, seg_emit_cb, a);
        seg_poll(&a->seg_usb, now_ms, seg_emit_usb_cb, a);
        drain_in(a);
    }

    link_pump(&a->link, now_ms);
    link_tick(&a->link, now_ms);

    /* 链路泵可能又产生了新的控制帧，再泵一次（心跳/ACK 有突发） */
    link_pump(&a->link, now_ms);

    /* 丢弃计数搬进统计 */
    for (int p = 0; p < PORT_COUNT; p++) {
        if (a->rb_in_buf[p]) {
            a->stats.drop_oldest[p] += rb_take_drops(&a->rb_in[p]);
        }
        if (a->rb_out_buf[p]) {
            a->stats.drop_oldest[p] += rb_take_drops(&a->rb_out[p]);
        }
    }

    rate_update(a, now_ms);
    a->st.rate_Bps = a->rate_Bps;
    led_update(a, now_ms);
}

bool app_in_cfg_mode(const app_t *a)
{
    return a && a->at.in_cfg_mode;
}

bool app_peer_cfg_active(const app_t *a)
{
    if (!a) {
        return false;
    }
    /* 三种情况都算"对端也在配置态"：
     *   rc.guest              本端被对端接管（对端必定是主机）
     *   link.peer_cfg_active  收到过对端的 ENTER 帧
     *   rc.hosting            本端是主机，对端已被本端接管
     *
     * 第三种是后来补上的：主机不会收到自己发出去的 ENTER，所以
     * 只看前两项时主机的 peercfg 永远是 0，可它明明已经把对端拉进了
     * 配置态——STATUS?/JSON? 会显示成"对端没在配置"，与事实相反。 */
    return a->rc.guest || a->link.peer_cfg_active || a->rc.hosting;
}

bool app_remote_hosting(const app_t *a)
{
    return a && a->rc.hosting;
}

bool app_radio_rollback_pending(const app_t *a)
{
    return a && (a->radio_switch.rolling || a->radio_switch.armed);
}

bool app_take_rollback_warn(app_t *a)
{
    if (!a || !a->radio_rollback_warn) {
        return false;
    }
    a->radio_rollback_warn = false;
    return true;
}
