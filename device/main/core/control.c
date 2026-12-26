/**
 * @file control.c
 * @brief 有线配置会话、口令校验、两端配置同步和链路测试命令处理。
 *
 * 主机通过 ENTER 进入配置后，本端处于 host 状态；已配对的对端可通过
 * 无线 REQUEST/RESPONSE 在本端处于 guest 状态时进行限时远程配置。APPLY
 * 支持单端 52 字节配置和双端 104 字节配置（本端在前、对端在后）：双端
 * 模式先检查两端兼容性。所有双端修改都由 change.c 在两端预写、确认后启用。
 * READ 仅在非本地直通、已绑定且链路连通时异步向对端读取并合并两端快照，
 * 否则或远端超时只返回本端快照。本文件只更新核心状态和待发应答缓冲，
 * 实际写出由 wire_tick() 完成。
 */
#include "internal.h"

/** @brief 所有有线管理请求共用的 16 字节固定识别码。ENTER 在其后附带可选口令。 */
static const uint8_t gate[] = {0x1b, 0xf2, 0x65, 0x96, 0xe7, 0x04, 0x21, 0x3a,
                               0xb8, 0x09, 0x17, 0xc5, 0x30, 0xdf, 0x77, 0x94};

bool enter_gate_matches(const uint8_t *data, unsigned n)
{
    return n >= sizeof gate && n <= sizeof gate + 32 && !memcmp(data, gate, sizeof gate);
}

/**
 * @brief 解码并校验 52 字节有线配置。
 *
 * 布局：name[24]、mode/usb_end/bits/stop/parity/listen/packet/radio/reliable/
 * enc/led/warn/protect/resume 依次位于偏移 24～37，偏移 38～39 保留，偏移
 * 40/44/48 为小端 uint32 的 baud/can/resistor。
 *
 * 校验条件：CAN 速率属于 20k/50k/100k/125k/250k/500k/800k/1M；名称首字节
 * 非 0；mode 1～7；开关字段为 0/1；数据位 7/8；停止位 1/2；校验位 0～2；
 * 无线档位 0～3；LED 亮度 0～100；波特率 9600～921600；NTC 上拉电阻
 * 3300～100000 Ω；温度阈值满足 0<resume<warn<protect≤120。
 * @param c 输出配置；函数先清零再填入解码字段，校验失败时内容不得使用。
 * @param p 52 字节线格式配置。
 * @return 所有字段合法返回 true。
 */
static bool decode(C3Config *c, const uint8_t *p)
{
    static const uint32_t rates[] = {20000, 50000, 100000, 125000, 250000, 500000, 800000, 1000000};
    memset(c, 0, sizeof *c);
    memcpy(c->name, p, 24);
    c->mode = p[24];
    c->usb_end = p[25];
    c->bits = p[26];
    c->stop = p[27];
    c->parity = p[28];
    c->listen = p[29];
    c->packet = p[30];
    c->radio = p[31];
    c->reliable = p[32];
    c->enc = p[33];
    c->led = p[34];
    c->warn = p[35];
    c->protect = p[36];
    c->resume = p[37];
    c->baud = rd32(p + 40);
    c->can = rd32(p + 44);
    c->resistor = rd32(p + 48);
    bool valid = false;
    for (unsigned i = 0; i < sizeof rates / sizeof *rates; i++)
        if (c->can == rates[i])
            valid = true;
    return valid && c->name[0] && c->mode >= 1 && c->mode <= 7 && c->usb_end <= 1 &&
           (c->bits == 7 || c->bits == 8) && (c->stop == 1 || c->stop == 2) && c->parity <= 2 &&
           c->listen <= 1 && c->packet <= 1 && c->radio <= 3 && c->reliable <= 1 && c->enc <= 1 &&
           c->led <= 100 && c->baud >= 9600 && c->baud <= 921600 && c->resistor >= 3300 &&
           c->resistor <= 100000 && c->resume > 0 && c->resume < c->warn && c->warn < c->protect &&
           c->protect <= 120;
}

/**
 * @brief 生成 140 字节状态快照。
 *
 * 前 52 字节为当前配置的线格式（偏移 38 存本机绑定代次）；随后 88 字节为状态：
 * 本端 MAC(6)、绑定对端 MAC(6，未绑定为 0)、标志字节（bit0=非本地直通且
 * 链路已连接并同步，bit1=正在配对发现、握手或试连，bit2=告警或 NTC 故障，
 * bit3=过温，bit4=已设口令，bit5=管理会话端口为 USB，bit6=射频已启动，
 * bit7=扩展状态有效且恒为 1）、RSSI（int8）、当前温度及历史最高温度（各为
 * 小端 int16，单位 0.1℃，-32768 表示无效）、固件版本字节 0x22 与修订号 1。
 * 随后是 7 个小端 uint32：开机秒数、rx/tx 字节数、drops/retries/errors/
 * disconnects 各计数；最后是 40 字节近期事件（8 条，由新到旧，每条 1 字节
 * 事件码加 4 字节小端开机秒数，全 0 为空记录）。
 */
static void snapshot(uint8_t *p)
{
    const C3Config *c = &cfg_now;
    memset(p, 0, SNAP);
    memcpy(p, c->name, 24);
    p[24] = c->mode;
    p[25] = c->usb_end;
    p[26] = c->bits;
    p[27] = c->stop;
    p[28] = c->parity;
    p[29] = c->listen;
    p[30] = c->packet;
    p[31] = c->radio;
    p[32] = c->reliable;
    p[33] = c->enc;
    p[34] = c->led;
    p[35] = c->warn;
    p[36] = c->protect;
    p[37] = c->resume;
    wr16(p + 38, g.binding);
    wr32(p + 40, c->baud);
    wr32(p + 44, c->can);
    wr32(p + 48, c->resistor);
    p += CFG;
    memcpy(p, g.mac, 6);
    if (g.nv.bound)
        memcpy(p + 6, g.nv.peer, 6);
    p[12] = (!g.standalone && g.linked && g.synced) | ((g.pair.seeking || g.pair.stage) << 1) | ((g.alarm || g.sensor) << 2) |
            (g.hot << 3) | (g.nv.locked << 4);
    if (g.port == C3_USB)
        p[12] |= 32;
    p[12] |= 0x80 | (g.radio_on ? 0x40 : 0);
    p[13] = g.rssi;
    wr16(p + 14, g.temp);
    wr16(p + 16, g.stats.peak);
    p[18] = 0x22;
    p[19] = 1;
    wr32(p + 20, g.history.seconds + age(g.history.second_at) / 1000);
    wr32(p + 24, g.rx);
    wr32(p + 28, g.tx);
    wr32(p + 32, g.stats.drops);
    wr32(p + 36, g.stats.retries);
    wr32(p + 40, g.stats.errors);
    wr32(p + 44, g.stats.disconnects);
    memcpy(p + 48, g.stats.history, 40);
}

/**
 * @brief 组装管理应答并安排写出。
 *
 * 应答类型为请求类型 | 0x80，负载首字节为结果码。以下长度均不含结果码。
 * RADIO_STATUS 本端或远端超时回退为 4 字节，双端合并为 8 字节。
 * READ 单端快照为 140 字节，双端为 280 字节。TEST 报告为 44 字节。
 * HISTORY 为 8 字节页头加最多 8 条记录（最大 264 字节）。失败时无数据。
 * 生成完整帧后，如果端口处于七位 UART 模式，就把每个字节拆成
 * 0x40|高半字节、0x50|低半字节两字节；因此应答缓冲的 640 字节足以容纳
 * 最大 281+18=299 字节帧（7 位下 598 字节）。最后记录端口、清空写偏移、
 * 设置总长并把 last_cmd 更新为当前时间（供写超时放弃使用）。
 */
static void respond(unsigned port, unsigned k, unsigned id, unsigned code, const uint8_t *data,
                    unsigned n)
{
    uint8_t body[2 * SNAP + 1];
    body[0] = code;
    if (n)
        memcpy(body + 1, data, n);
    unsigned size = frame(g.answer, k | 128, id, body, n + 1);
    if (seven(port)) {
        for (unsigned i = size; i > 0; i--) {
            uint8_t v = g.answer[i - 1];
            g.answer[2 * i - 2] = 64 + (v >> 4);
            g.answer[2 * i - 1] = 80 + (v & 15);
        }
        size *= 2;
    }
    g.answer_port = port;
    g.offset = 0;
    g.answer_n = size;
    g.last_cmd = g.now;
}

// Only complete, CRC-checked frames with the management marker reach here.
// The marker reserves a namespace on the transparent line. It is not a password.
void guarded_command(unsigned port, uint8_t k, uint16_t id, const uint8_t *data, unsigned n)
{
    if (!g.host || g.port != port || g.answer_n || g.req_n || g.reboot || n < sizeof gate)
        return;
    data += sizeof gate;
    n -= sizeof gate;
    bool target = (k == APPLY && n != CFG) || k == START ||
                  (k == HISTORY && (n > 6 || (n == 6 && data[0] == 1)));
    if (target) {
        unsigned expected = k == APPLY ? 2 * CFG : k == START ? 1 : 6;
        if (n != 8 + expected || (k == HISTORY && data[8] != 1)) {
            respond(port, k, id, 1, NULL, 0);
            return;
        }
        if (rd16(data) != g.binding || memcmp(data + 2, g.nv.peer, 6)) {
            respond(port, k, id, 10, NULL, 0);
            return;
        }
        if (g.pair.seeking || g.pair.stage) {
            respond(port, k, id, 6, NULL, 0);
            return;
        }
        data += 8;
        n -= 8;
    }
    command(port, k, id, data, n);
}

/**
 * @brief 退出本端配置会话。
 *
 * 清除 host/端口、待发远端请求、测试状态和 LED 试色，立即清空业务队列
 * 并更新代次，同时进入 110 ms 释放窗口。c3_tick() 在窗口超时且没有待发
 * 应答时重新应用硬件配置并同步 CAN。
 */
void leave_config(void)
{
    if (g.h->can_boundary)
        g.h->can_boundary();
    g.host = false;
    g.port = 0;
    if (g.req_n && g.req[0] == APPLY)
        change_cancel();
    g.req_n = 0;
    g.test.kind = 0;
    g.active_led = false;
    g.local_release = true;
    g.delayed = true;
    g.deadline = g.now + 110;
    purge(true);
}

/**
 * @brief 处理 USB 主机断开事件。
 *
 * 只有当前配置主机正使用 USB 时才有影响：放弃尚未写完的应答并退出配置。
 * 其他端口或其他状态下断开不做处理。
 */
void c3_usb_lost(uint32_t now)
{
    g.now = now;
    if (g.host && g.port == C3_USB) {
        g.answer_n = 0;
        leave_config();
    }
}

/**
 * @brief 计算口令摘要：SHA-256(salt 16 字节 || 口令 n 字节)。
 * @param s 包含 salt 的设置记录。
 * @param pw 口令字节，可为空。
 * @param n 口令长度，最大 32。
 * @param digest 输出 32 字节摘要。
 * 栈上临时输入缓冲在返回前清零。
 */
static void hash(const Settings *s, const uint8_t *pw, unsigned n, uint8_t *digest)
{
    uint8_t in[48];
    memcpy(in, s->salt, 16);
    memcpy(in + 16, pw, n);
    g.h->digest(in, 16 + n, digest);
    memset(in, 0, sizeof in);
}

void end_guest(void)
{
    g.guest = false;
    g.reply_n = 0;
    g.active_test = false;
    g.local_release = false;
    g.delayed = true;
    g.deadline = g.now + 110;
}

/**
 * @brief 输出 4 字节本端射频状态。
 *
 * out[0] 为已确认的驱动档位（射频未启动为 0）；out[1] 为目标档位（未启动
 * 为 0，试连或临时绑定为 3）；out[2] 为状态位：bit0=射频已启动，bit1=驱动
 * 故障，bit2=处于故障状态，bit3=已确认档位为均衡但目标非均衡，bit4=变更
 * 待确认，bit5=保留待确认事务记录（STANDBY/ACCEPTED 或等待回执），bit6=
 * 非本地直通且两端已同步但路由不兼容；out[3] 为已保存配置的无线档位预设。
 */
static void radio_status(uint8_t *out)
{
    unsigned active = g.radio_on ? g.active_rate : 0;
    unsigned target = (g.pair.trial || g.pair.provisional) ? 3 : g.rate;
    bool retained = g.change.phase == STANDBY || g.change.phase == ACCEPTED || g.change.receipt_due;
    out[0] = active;
    out[1] = g.radio_on ? target : 0;
    out[2] = g.radio_on | (g.radio_fault << 1) | (g.fault << 2) |
             ((active == 2 && target != 2) << 3) | (change_pending() << 4) | (retained << 5);
    if (!local() && g.linked && g.synced && g.route_mismatch)
        out[2] |= 1u << 6;
    out[3] = cfg_now.radio;
}

void change_response(unsigned code)
{
    if (g.host && g.req_n && g.req[0] == APPLY) {
        respond(g.port, APPLY, g.req_id, code, NULL, 0);
        g.req_n = 0;
    }
}

static void begin_rpc(unsigned k, unsigned id, const uint8_t *data, unsigned n)
{
    g.req[0] = k;
    if (n)
        memcpy(g.req + 1, data, n);
    g.req_n = 1 + n;
    g.req_start = g.now;
    g.req_at = g.now - 500;
    g.req_id = id;
    ++g.rpc;
}

/**
 * @brief 处理对端主机发来的远端配置请求。
 *
 * 仅在本端为 guest、不是本端主机且没有临时配对绑定时处理；否则忽略。
 * 先记录请求序号 reply_id，并构造操作码与结果码 0 的两字节应答头；未知
 * 操作码或负载长度不符时清空应答。READ（1 字节）追加 140 字节快照；
 * RADIO_STATUS（1 字节）追加 4 字节状态。HISTORY（6 字节）返回历史读取
 * 结果，配对进行中或变更待确认时返回忙码 6。APPLY 携带 52 字节配置和
 * 4 字节事务号，事务号为零、配置非法、与待确认事务不符、对端不支持
 * 2.0.7 或暂存失败时返回 8。应答由 radio_tick() 以 RESPONSE 帧优先发出。
 */
void remote_req(uint32_t id, const uint8_t *p, unsigned n)
{
    if (!g.guest || !n || g.host || g.pair.provisional)
        return;
    g.reply_id = id;
    g.reply[0] = p[0];
    g.reply[1] = 0;
    g.reply_n = 2;
    if (p[0] == READ && n == 1) {
        snapshot(g.reply + 2);
        g.reply_n += SNAP;
    } else if (p[0] == RADIO_STATUS && n == 1) {
        radio_status(g.reply + 2);
        g.reply_n += 4;
    } else if (p[0] == HISTORY && n == 6) {
        unsigned len = 0;
        g.reply[1] = (g.pair.seeking || g.pair.stage || change_pending()) ? 6 :
                     history_read(p[1], rd32(p + 2), g.reply + 2, &len);
        g.reply_n += len;
    } else if (p[0] == APPLY && n == 1 + CFG + 4) {
        Settings next = g.nv;
        uint32_t tx = rd32(p + 1 + CFG);
        if (!tx || !decode(&next.cfg, p + 1))
            g.reply[1] = 8;
        else if (tx == g.change.id && g.change.kind == CHANGE_CONFIG && !g.change.leader) {
            if (g.change.phase != PREPARED || memcmp(&next.cfg, &g.change.next.cfg, sizeof next.cfg))
                g.reply[1] = 8;
        } else if (!g.remote_v6 || !change_stage(&g.nv, &next, CHANGE_CONFIG, false, tx))
            g.reply[1] = 8;
    } else
        g.reply_n = 0;
}

/**
 * @brief 处理对端返回的远端配置应答。
 *
 * 只接受本端处于主机、存在待处理请求、响应序号等于当前 RPC 序号、长度
 * 至少 2 且操作码与请求一致、应答负载长度匹配的帧；不匹配或格式错误的
 * 应答被忽略，由超时逻辑兜底。
 * - READ：接受 140 字节对端快照，与本端快照拼接成 280 字节后返回成功；
 * - RADIO_STATUS：接受 4 字节对端状态，与本端状态合并为 8 字节后返回成功；
 * - HISTORY：非零结果只接受 2 字节应答并返回该错误码；成功时校验版本、
 *   类别、条数（寿命仅 1 条）和精确长度，再返回结果码、页头及记录；
 * - APPLY：对端失败时返回码 8 并取消待确认变更；成功时只标记 change_reply
 *   并保留待处理请求，等两端确认后由 change_response() 返回最终结果。
 * READ、RADIO_STATUS 和成功 HISTORY 处理后清除待处理请求；APPLY 由
 * change_response() 清除。
 */
void remote_reply(uint32_t id, const uint8_t *p, unsigned n)
{
    if (!g.host || !g.req_n || id != g.rpc || n < 2 || g.req[0] != p[0])
        return;
    if (p[0] == READ && n == SNAP + 2) {
        uint8_t buf[SNAP * 2];
        snapshot(buf);
        memcpy(buf + SNAP, p + 2, SNAP);
        respond(g.port, READ, g.req_id, 0, buf, sizeof buf);
    } else if (p[0] == RADIO_STATUS && n == 6) {
        uint8_t buf[8];
        radio_status(buf);
        memcpy(buf + 4, p + 2, 4);
        respond(g.port, RADIO_STATUS, g.req_id, 0, buf, sizeof buf);
    } else if (p[0] == HISTORY && g.req_n == 6) {
        // Untrusted peer lengths must fit both the USB and expanded UART7 answer.
        if (p[1]) {
            if (n != 2)
                return;
        } else {
            if (n < 10 || n > HISTORY_PAGE + 2 || p[2] != 1 || p[3] != g.req[1])
                return;
            if (p[3] == HIST_LIFE ? (p[4] != 1 || n != 10 + JOURNAL_LIFE_BYTES) :
                (p[4] > 8 || n != 10u + p[4] * JOURNAL_RECORD_BYTES))
                return;
        }
        respond(g.port, HISTORY, g.req_id, p[1], p + 2, n - 2);
    } else if (p[0] == APPLY && n == 2 && g.req_n == CFG + 5) {
        if (p[1]) {
            change_response(8);
            change_cancel();
        } else
            g.change_reply = true;
        return;
    } else
        return;
    g.req_n = 0;
}

/**
 * @brief 生成 44 字节链路测试报告。
 *
 * 布局：byte0=测试类型，byte1=RSSI，byte2～3 保留；随后 10 个小端 uint32：
 * tx、rx、lost、retries、disconnects、平均 RTT（total/rx，毫秒，rx=0 时为 0）、
 * 最大 RTT（毫秒）、测试持续时间（毫秒）、有效吞吐（B/s，dt=0 时为 0，
 * 否则为 rx × (kind==1 ? 32000 : 900000) ÷ dt 毫秒，即分别按每应答 32/900
 * 字节计算）、最近一次断线的恢复耗时（毫秒，未断线为 0）。
 */
static void report(uint8_t *p)
{
    TestState *t = &g.test;
    uint32_t dt = age(t->since);
    p[0] = t->kind;
    p[1] = g.rssi;
    wr32(p + 4, t->tx);
    wr32(p + 8, t->rx);
    wr32(p + 12, t->lost);
    wr32(p + 16, t->retries);
    wr32(p + 20, t->disconnects);
    wr32(p + 24, t->rx ? t->total / t->rx : 0);
    wr32(p + 28, t->max);
    wr32(p + 32, dt);
    wr32(p + 36, dt ? (uint64_t)t->rx * (t->kind == 1 ? 32000 : 900000) / dt : 0);
    wr32(p + 40, t->reconnect);
}

/**
 * @brief 执行一条有线管理命令并生成应答。
 *
 * 已有待发应答、待处理远端 RPC 或待重启时直接忽略新命令。ENTER 需
 * 16～48 字节且前 16 字节匹配固定识别码，否则不产生应答；进入时检查
 * 其他会话/切换延迟（忙 6）、口令摘要（失败码 2 并记 BAD_PASS），成功后
 * 设置主机端口、更新活动时间、停止测试、清空队列并更新代次。其他命令
 * 必须来自当前主机端口，否则忽略；链路测试进行中只允许 STOP/TEST/LEAVE/
 * RADIO_STATUS，其余命令返回忙码 6；试连临时绑定或变更待确认期间禁止
 * APPLY/PASSWORD/PAIR/START，也返回忙码 6。
 *
 * READ：非本地直通、已绑定且已收到对端帧（linked）时异步向对端读取，
 * 成功合并两端快照，950 ms 超时只返回本端快照；否则立即返回本端快照。
 * RADIO_STATUS 无参数（否则码 1）：非本地直通、链路已连接并同步且对端
 * 支持 2.0.7 时异步查询，成功合并两端状态，950 ms 超时只返回本端 4 字节；
 * 否则立即返回本端 4 字节。
 * HISTORY 需 6 字节：目标（0 本端、1 对端）、类别 1～4 和小端 u32 游标，
 * 生命周期类别游标须为 0，否则码 1。目标 0 直接读本端；目标 1 要求非本地
 * 直通、已绑定且链路已连接并同步，否则码 4；配对中或变更待确认时码 6；
 * 否则异步向对端读取，对端错误码原样返回，950 ms 超时码 4。
 * APPLY：只接受 52 或 104 字节；长度或首段配置非法返回码 1。52 字节为
 * 单端应用，已绑定或存在 STANDBY 待确认变更时修改加密开关返回不一致码 9，
 * 保存失败码 5；104 字节为两端应用，要求第二段配置合法、两端模式与加密
 * 开关相同且 M03/M04 的 usb_end 相反（否则码 9），本地直通或链路未连通
 * 返回码 4，对端不支持 2.0.7 或尚未同步返回码 9，否则暂存本端配置并向
 * 对端发起 APPLY RPC（对端失败码 8，超时码 4，本地预写失败码 7）。
 * LEAVE 退出会话；PAIR 发起配对（失败码 5）；UNPAIR 解除绑定，若仍处于
 * 绑定状态返回存储失败码 5；PASSWORD 设置/清除口令（长度≤32，超长码 1，
 * 重生成盐值并持久化，失败码 5）；CLEAR 清普通统计和近期事件，保留长期
 * 历史并尝试记录 HIST_CLEAR 事件（统计保存失败码 5）；RESET 需 1 字节
 * （长度不符码 1）：0 记录 HIST_RESTART 并安排 150 ms 后重启，非 0 恢复
 * 出厂并同样延时重启（失败码 5）；LED 需 3 字节 RGB（否则码 1）并启动
 * 试色；START 需 1 字节类型 1/2，类型非 1/2 或长度不符返回码 1，本地直通、
 * 链路未连接或未同步、任一方过温时码 4，成功时重置测试状态并随机起始序号；
 * STOP 停止测试；TEST 仅在测试进行中返回 44 字节报告，否则码 1；PING
 * 无操作；未知命令返回码 1。成功执行后更新 last_host 活动时间（异步 RPC
 * 路径在发起前已更新），最后通过 respond() 写出成功/错误应答。
 */
void command(unsigned port, uint8_t k, uint16_t id, const uint8_t *data, unsigned n)
{
    if (g.answer_n || g.req_n || g.reboot)
        return;
    unsigned code = 0, len = 0;
    uint8_t buf[HISTORY_PAGE] = {0};
    if (k == ENTER) {
        if (!enter_gate_matches(data, n))
            return;
        if (g.guest || g.delayed || (g.host && g.port != port))
            code = 6;
        else if (g.nv.locked) {
            uint8_t digest[32];
            hash(&g.nv, data + 16, n - 16, digest);
            unsigned diff = 0;
            for (unsigned i = 0; i < 32; i++)
                diff |= digest[i] ^ g.nv.hash[i];
            if (diff) {
                code = 2;
                event(BAD_PASS);
            }
        }
        if (!code) {
            if (!g.host && g.h->can_boundary) {
                // Retire the business ticket before draining a latched TX result.
                // purge() below still clears queues after the host flag is set.
                g.cq.active = 0;
                g.h->can_boundary();
            }
            g.port = port;
            g.host = true;
            g.last_host = g.now;
            g.test.kind = 0;
            purge(true);
        }
    } else if (!g.host || g.port != port)
        return;
    else if (g.test.kind && k != STOP && k != TEST && k != LEAVE && k != RADIO_STATUS)
        code = 6;
    else if ((g.pair.provisional || change_pending()) &&
             (k == APPLY || k == PASSWORD || k == PAIR || k == START))
        code = 6;
    else {
        switch (k) {
        case HISTORY:
            if (n != 6 || data[0] > 1 || data[1] < HIST_EVENT || data[1] > HIST_LIFE ||
                (data[1] == HIST_LIFE && rd32(data + 2))) {
                code = 1;
            } else if (!data[0]) {
                code = history_read(data[1], rd32(data + 2), buf, &len);
            } else if (g.standalone || !g.nv.bound || !g.linked || !g.synced) {
                code = 4;
            } else if (g.pair.seeking || g.pair.stage || change_pending()) {
                code = 6;
            } else {
                g.last_host = g.now;
                begin_rpc(k, id, data + 1, 5);
                return;
            }
            break;
        case RADIO_STATUS:
            if (n) {
                code = 1;
                break;
            }
            if (!g.standalone && g.linked && g.synced && g.remote_v6) {
                g.last_host = g.now;
                begin_rpc(k, id, NULL, 0);
                return;
            }
            radio_status(buf);
            len = 4;
            break;
        case READ:
            if (!g.standalone && g.nv.bound && g.linked) {
                g.last_host = g.now;
                begin_rpc(k, id, NULL, 0);
                return;
            }
            snapshot(buf);
            len = SNAP;
            break;
        case APPLY: {
            C3Config c;
            if ((n != CFG && n != CFG * 2) || !decode(&c, data)) {
                code = 1;
                break;
            }
            if (n == CFG) {
                if ((g.nv.bound || g.change.phase == STANDBY) && c.enc != cfg_now.enc) {
                    code = 9;
                    break;
                }
                if (!save_config(&c))
                    code = 5;
            } else {
                C3Config peer;
                if (!decode(&peer, data + CFG) || c.mode != peer.mode || c.enc != peer.enc ||
                    ((c.mode == 3 || c.mode == 4) && c.usb_end == peer.usb_end)) {
                    code = 9;
                    break;
                }
                if (g.standalone || !g.linked) {
                    code = 4;
                    break;
                }
                if (!g.remote_v6 || !g.synced) {
                    code = 9;
                    break;
                }
                // A route change may disable the radio. Neither side may install it
                // until both have durable candidates and the coordinator has decided.
                g.last_host = g.now;
                Settings next = g.nv;
                next.cfg = c;
                uint32_t tx = g.h->random() | 1;
                if (!change_stage(&g.nv, &next, CHANGE_CONFIG, true, tx)) {
                    code = 7;
                    break;
                }
                uint8_t body[CFG + 4];
                memcpy(body, data + CFG, CFG);
                wr32(body + CFG, tx);
                begin_rpc(k, id, body, sizeof body);
                return;
            }
            break;
        }
        case LEAVE:
            leave_config();
            break;
        case PAIR:
            if (!pair_start())
                code = 5;
            break;
        case UNPAIR:
            disconnect_peer();
            if (g.nv.bound)
                code = 5;
            break;
        case PASSWORD: {
            if (n > 32) {
                code = 1;
                break;
            }
            Settings next = g.nv;
            next.locked = n != 0;
            for (unsigned i = 0; i < 16; i += 4)
                wr32(next.salt + i, g.h->random());
            hash(&next, data, n, next.hash);
            if (!persist(&next))
                code = 5;
            break;
        }
        case CLEAR:
            clear_stats();
            history_event(HIST_CLEAR, 1);
            if (g.dirty)
                code = 5;
            break;
        case RESET:
            if (n != 1) {
                code = 1;
                break;
            }
            if (data[0]) {
                factory();
                if (!g.reboot)
                    code = 5;
            } else {
                history_event(HIST_RESTART, 1);
                g.reboot = true;
                g.deadline = g.now + 150;
            }
            break;
        case LED:
            if (n != 3) {
                code = 1;
                break;
            }
            memcpy(g.rgb, data, 3);
            g.test_led = g.now;
            g.active_led = true;
            break;
        case START:
            if (n != 1 || !data[0] || data[0] > 2) {
                code = 1;
                break;
            }
            if (g.standalone || !g.linked || !g.synced || g.hot || g.remote_hot) {
                code = 4;
                break;
            }
            g.test = (TestState){.kind = data[0], .since = g.now, .seq = g.h->random()};
            break;
        case STOP:
            g.test.kind = 0;
            break;
        case TEST:
            if (g.test.kind) {
                report(buf);
                len = 44;
            } else
                code = 1;
            break;
        case PING:
            break;
        default:
            code = 1;
            break;
        }
        if (!code)
            g.last_host = g.now;
    }
    respond(port, k, id, code, buf, len);
}

/**
 * @brief 检查配置会话、远端配置会话和 RPC 超时。
 *
 * 本端主机超过 60 秒无有效命令时记录 EXPIRED 并退出配置。被配置方到达
 * guest_end 时清除 guest 和待发应答、记录 EXPIRED、清空队列并进入
 * 110 ms 切换延迟。远端 RPC 超过 950 ms 未完成时：READ 以成功码返回仅含
 * 本端快照的应答；RADIO_STATUS 以成功码返回仅含本端 4 字节状态的应答；
 * HISTORY 返回码 4（无数据）；APPLY 返回码 4（对端未确认），随后清除
 * 待处理请求并取消待确认变更。各分支超时均清除待处理请求。
 */
void control_tick(void)
{
    if (g.host && age(g.last_host) >= 60000) {
        event(EXPIRED);
        leave_config();
    }
    if (g.guest && due(g.guest_end)) {
        end_guest();
        event(EXPIRED);
        purge(true);
    }
    if (g.req_n && age(g.req_start) >= 950) {
        if (g.req[0] == READ) {
            uint8_t buf[SNAP];
            snapshot(buf);
            respond(g.port, READ, g.req_id, 0, buf, SNAP);
        } else if (g.req[0] == RADIO_STATUS) {
            uint8_t status[4];
            radio_status(status);
            respond(g.port, RADIO_STATUS, g.req_id, 0, status, sizeof status);
        } else if (g.req[0] == HISTORY) {
            respond(g.port, HISTORY, g.req_id, 4, NULL, 0);
        } else {
            respond(g.port, APPLY, g.req_id, 4, NULL, 0);
            g.req_n = 0;
            change_cancel();
        }
        g.req_n = 0;
    }
}
