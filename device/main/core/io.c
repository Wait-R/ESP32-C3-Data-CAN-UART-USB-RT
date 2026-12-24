/**
 * @file io.c
 * @brief 有线输入解析、管理/协议帧封装、业务入队和输出队列写出。
 *
 * 本文件把 UART1、USB 和 CAN 的字节流转换成统一业务块，并处理本地直通
 * 与无线链路两种路径。有线管理帧格式为 9 字节固定头（C3 7A 4C 32 A5 5A
 * 81 7E 02）+ 类型 + uint16 序号 + uint16 负载长度 + 负载 + 小端 CRC32；
 * CRC 覆盖偏移 8 开始的“类型/序号/长度/负载”共 len+6 字节。USB 在包模式
 * 或模式 M02/M04/M06 下把业务输出封装成同样格式（类型为业务块类型、
 * ID 固定为 0）。UART1 七位模式只对管理帧做二次编码，其余端口/业务
 * 保持原始格式。
 */
#include "internal.h"

/** @brief 有线协议固定头（含版本 2），共 9 字节。 */
static const uint8_t magic[] = {0xc3, 0x7a, 0x4c, 0x32, 0xa5, 0x5a, 0x81, 0x7e, 2};

/**
 * @brief 在已有 14 字节头空间的缓冲区中封装完整有线帧。
 *
 * 写入 9 字节固定头、类型、序号、长度和 4 字节小端 CRC，CRC 覆盖
 * out+8 开始的 n+6 字节。
 * @param out 输出缓冲区；调用者需预留 18 字节额外空间。
 * @param k 帧类型（管理命令/应答或业务块类型）。
 * @param id 请求序号；USB 业务帧固定为 0。
 * @param n 负载字节数，负载已位于 out+14。
 * @return 封装后的总字节数 n+18。
 */
static unsigned seal_frame(uint8_t *out, uint8_t k, uint16_t id, unsigned n)
{
    memcpy(out, magic, sizeof magic);
    out[9] = k;
    wr16(out + 10, id);
    wr16(out + 12, n);
    wr32(out + 14 + n, checksum(out + 8, n + 6));
    return n + 18;
}

/**
 * @brief 生成一帧带负载的有线协议帧（管理应答等）。
 * @param out 输出缓冲区，至少 n+18 字节。
 * @param k 帧类型。
 * @param id 请求序号。
 * @param b 负载，可为 NULL（n=0 时）。
 * @param n 负载字节数。
 * @return 总帧长 n+18。
 */
unsigned frame(uint8_t *out, uint8_t k, uint16_t id, const uint8_t *b, unsigned n)
{
    if (n)
        memcpy(out + 14, b, n);
    return seal_frame(out, k, id, n);
}

/** @brief 当前业务模式是否传输压缩 CAN 帧（M02、M04、M06）。 */
static bool can_mode(void)
{
    return cfg_now.mode == 2 || cfg_now.mode == 4 || cfg_now.mode == 6;
}
/** @brief 目标端口是否使用 18 字节协议帧封装（仅 USB 的包模式或 CAN 模式）。 */
static bool framed(unsigned port)
{
    return port == C3_USB && (cfg_now.packet || can_mode());
}
/**
 * @brief 返回非直通模式下的本端业务入口端口。
 *
 * M01=UART1，M02=CAN，M03=usb_end?USB:UART1，M04=usb_end?USB:CAN；
 * 本地直通模式 M05～M07 返回 0（由 deliver() 按输入源决定目标）。
 */
static unsigned endpoint(void)
{
    switch (cfg_now.mode) {
    case 1:
        return C3_UART;
    case 2:
        return C3_CAN;
    case 3:
        return cfg_now.usb_end ? C3_USB : C3_UART;
    case 4:
        return cfg_now.usb_end ? C3_USB : C3_CAN;
    default:
        return 0;
    }
}

/**
 * @brief 校验压缩 CAN 帧格式。
 *
 * 布局：byte0 bit0=扩展帧、bit1=远程帧；byte1=DLC（0～8）；byte2..5 为
 * 小端报文 ID；byte6.. 为数据（远程帧没有数据）。总长度必须精确等于
 * 6（远程帧）或 6+DLC（数据帧），ID 必须落在 11 位或 29 位范围内。
 */
bool valid_can(const uint8_t *b, unsigned n)
{
    return n >= 6 && b[0] <= 3 && b[1] <= 8 && n == 6u + ((b[0] & 2) ? 0 : b[1]) &&
           rd32(b + 2) <= ((b[0] & 1) ? 0x1fffffffu : 0x7ffu);
}

/**
 * @brief 丢弃上行业务队首块。
 * @param drop 为 true 时把该块有效负载字节数计入 OVERFLOW 丢弃统计；
 *             收到正常 ACK 时传 false。
 */
void dequeue(bool drop)
{
    if (!g.count)
        return;
    if (drop) {
        Block *d = &g.up[g.first];
        if (d->kind == CAN_FRAME || d->kind == CAN_TRACK)
            can_count(cfg_now.mode == 4 && cfg_now.usb_end ? CAN_TX_LOST : CAN_RX_LOST, 1);
        lost(d->kind == BYTES ? d->n : 1, OVERFLOW);
    }
    g.first = (g.first + 1) % UP;
    g.count--;
}

/** @brief 弹出下行业务队首块（已完整写出或已丢弃）。 */
static void pop(OutputCursor *q, unsigned capacity)
{
    q->out = (q->out + 1) % capacity;
    q->used--;
}

// Only downstream USB frames have started set. Offset includes the header
// and possibly CRC. Base accounting on the block, not on a new configuration.
unsigned output_remaining(const Block *d)
{
    if (!d->started)
        return d->n - d->off;
    unsigned payload = d->n - 18;
    unsigned sent = d->off <= 14 ? 0 : d->off - 14;
    return sent < payload ? payload - sent : 0;
}

/**
 * @brief 把一块业务负载放入目标端口的输出队列或本地回环。
 *
 * 暂停业务、负载为空/超过 PAYLOAD、块类型与当前模式不匹配（CAN 模式只
 * 接受格式合法的 CAN_FRAME，其他模式只接受 BYTES）时返回 false。
 *
 * 目标端口：普通模式取 endpoint()；M05 在 USB 与 UART1 间互转，M06 在
 * USB 与 CAN 间互转，M07 原端口回环。没有可用目标或目标为只监听 CAN 时，
 * 按 IO_ERROR 记录丢弃并返回 true（表示该块已处理，不应再重传）。
 *
 * 若队尾块同端口、同类型、尚未开始写出且容量足够，并且处于可靠模式或
 * 队尾入队不足 5 ms，则尝试合并负载。M05 两方向独立排队，发到 UART
 * 的字节流可以连续填满队尾。CAN 帧和需要保留边界的协议包不合并。
 *
 * 队列满时：可靠链路的非本地模式返回 false，让无线对端保留该块并重传；
 * 否则丢弃数据腾出槽位。若队首已经被部分写出，不能回退硬件，因此把队首
 * 复制到下一槽、丢弃原本下一槽的完整块再弹出旧槽，使未写完的块继续作为
 * 队首；若队首尚未写出则直接丢弃队首。
 *
 * 新块在 data 前按目标端口预留 14 字节（USB 帧封装）或 0 字节头空间，
 * 记录端口、时间、类型与长度，负载先保持在未封装形态。
 */
bool deliver(uint8_t k, const uint8_t *b, unsigned n, unsigned src)
{
    if (!n || n > PAYLOAD || c3_paused())
        return false;
    if (can_mode() ? (k != CAN_FRAME || !valid_can(b, n)) : k != BYTES)
        return false;
    unsigned port = endpoint();
    if (cfg_now.mode == 5)
        port = src == C3_USB ? C3_UART : C3_USB;
    if (cfg_now.mode == 6)
        port = src == C3_USB ? C3_CAN : C3_USB;
    if (cfg_now.mode == 7)
        port = src;
    if (k == CAN_FRAME)
        return can_enqueue(port, b, n, 0);
    if (!port) {
        lost(n, IO_ERROR);
        return true;
    }
    bool uart = cfg_now.mode == 5 && port == C3_UART;
    OutputCursor *q = uart ? &g.local_uart : &g.output;
    Block *slots = uart ? g.up : g.down;
    unsigned capacity = uart ? UP : DOWN;
    unsigned headroom = framed(port) ? 14 : 0;
    if (q->used && k == BYTES && (uart || !framed(src))) {
        Block *tail = &slots[(q->out + q->used - 1) % capacity];
        if (tail->port == port && !tail->started && tail->kind == k && (uart || tail->n + n <= PAYLOAD) &&
            (cfg_now.reliable || age(tail->stamp) < 5)) {
            unsigned take = PAYLOAD - tail->n;
            if (take > n)
                take = n;
            memcpy(tail->data + headroom + tail->n, b, take);
            tail->n += take;
            if (take == n)
                return true;
            b += take;
            n -= take;
        }
    }
    if (q->used == capacity) {
        if (!local() && cfg_now.reliable)
            return false;
        Block *d = &slots[q->out];
        if (d->off) {
            // Finish the partial frame, discard the oldest complete one instead.
            Block *next = &slots[(q->out + 1) % capacity];
            lost(output_remaining(next), OVERFLOW);
            *next = *d;
        } else
            lost(output_remaining(d), OVERFLOW);
        pop(q, capacity);
    }
    Block *d = &slots[(q->out + q->used++) % capacity];
    d->off = 0;
    d->port = port;
    d->stamp = g.now;
    d->kind = k;
    d->started = false;
    memcpy(d->data + headroom, b, n);
    d->n = n;
    return true;
}

/**
 * @brief 把已通过格式校验的输入块送入本地回环或上行队列。
 *
 * 本地直通模式（M05～M07）不经过无线：先过滤不支持的源（M05 的 CAN、
 * M06 的 UART），再按 PAYLOAD 分片调用 deliver()，每片成功后累计收字节数
 * 和业务活动时间。
 *
 * 无线模式要求 src 等于 endpoint()，统计 rx 和活动后把字节流装入 up 队尾：
 * 队尾尚未开始发送、未满、块类型不是 CAN、源端口未做协议帧封装，且可靠
 * 模式或队尾入队至今不超过 100 ms 时才合并；否则新建一块并分配递增序号
 * ++next_seq，阻塞时丢弃最旧块。CAN 帧始终一帧一块；超过 PAYLOAD 的原始
 * 字节流按 900 字节拆分到多块。新块初始 started=false。
 */
static void ingest(unsigned src, unsigned k, const uint8_t *b, unsigned n)
{
    if (!n || c3_paused())
        return;
    if (can_mode() ? (k != CAN_FRAME || !valid_can(b, n)) : k != BYTES)
        return;
    if (local()) {
        if ((cfg_now.mode == 5 && src == C3_CAN) || (cfg_now.mode == 6 && src == C3_UART))
            return;
        while (n) {
            unsigned m = n > PAYLOAD ? PAYLOAD : n;
            if (deliver(k, b, m, src)) {
                activity(m);
                g.rx += m;
            }
            n -= m;
            b += m;
        }
        return;
    }
    if (src != endpoint())
        return;
    g.rx += n;
    activity(n);
    enqueue_air(src, k, b, n);
}

void enqueue_air(unsigned src, unsigned k, const uint8_t *b, unsigned n)
{
    while (n) {
        Block *tail = g.count ? &g.up[(g.first + g.count - 1) % UP] : NULL;
        if (!tail || tail->started || tail->n == PAYLOAD || k != BYTES || framed(src) ||
            (!cfg_now.reliable && age(tail->stamp) > 100)) {
            if (g.count == UP)
                dequeue(true);
            tail = &g.up[(g.first + g.count++) % UP];
            tail->stamp = g.now;
            tail->kind = k;
            tail->n = 0;
            tail->started = false;
            tail->seq = ++g.next_seq;
        }
        unsigned m = PAYLOAD - tail->n;
        if (m > n)
            m = n;
        memcpy(tail->data + tail->n, b, m);
        tail->n += m;
        b += m;
        n -= m;
    }
}

/**
 * @brief 接收一帧来自 TWAI 的 CAN 报文。
 *
 * 丢弃 DLC>8 或暂停业务时的帧；把帧压缩成 valid_can() 说明的 6 字节头/
 * 可选数据格式，再按 CAN 入口送入 ingest()。
 */
void c3_can(const C3Can *f, uint32_t now)
{
    g.now = now;
    if (f->dlc > 8 || c3_paused())
        return;
    can_count(CAN_RECEIVED, 1);
    uint8_t body[14] = {f->ext | (f->rtr << 1), f->dlc};
    wr32(body + 2, f->id);
    if (!f->rtr)
        memcpy(body + 6, f->data, f->dlc);
    ingest(C3_CAN, CAN_FRAME, body, 6 + (f->rtr ? 0 : f->dlc));
}

/**
 * @brief 把未命中管理帧的字节作为透明业务数据送入核心。
 *
 * 使用协议帧封装的端口不接受裸字节；业务暂停时也直接丢弃。
 */
static void raw(unsigned port, const uint8_t *b, unsigned n)
{
    if (!framed(port) && !c3_paused())
        ingest(port, BYTES, b, n);
}

/**
 * @brief 在解析缓存中尝试匹配一个完整管理帧。
 *
 * 先把缓存按端口格式解码：UART1 七位模式要求物理字节成对（奇数个时
 * 末字节高半字节必须为 4，偶数个时末字节高半字节必须为 5），每两字节
 * 还原为一个字节；临时缓冲为 160 字节，故解码后的整帧和七位模式的 payload
 * 分别最多为 160 和 142 字节。其他端口按原样解释。随后按 9 字节固定头
 * 逐字节匹配前缀，不足时返回等待后续字节。
 *
 * 非管理会话的原生透明口只接受 ENTER～HISTORY 类型码；启用协议封装的端口
 * 在非管理会话只放行业务块：普通口为负载不超过 PAYLOAD 的 BYTES，CAN 模式
 * 仅 CAN_FRAME/CAN_STATS。USB 的 CAN 直通还要求 CAN_FRAME 负载为 6～14
 * 字节、CAN_STATS 为空，异常帧记 CAN_INVALID 并报接口错误。迟到且不符合
 * 业务类型/长度的封装口帧同样按错误丢弃，不能混入透明业务。
 *
 * 读到长度后拒绝超过 1024 字节、编码后超过临时缓冲及管理负载越界（ENTER
 * 为 16～48 字节，其他管理命令为 16～128 字节）的帧。完整帧还须通过 CRC，
 * 管理帧负载入口的 16 字节必须匹配本机口令。通过后按类型直通 USB CAN、
 * 送入 ingest() 或交给命令处理，并消费该帧。失败只回退一个物理字节并重试；
 * raw() 仅在非协议封装且未暂停时把字节当作透明业务，暂停时直接丢弃。
 */
static void parse(unsigned port, Parser *p)
{
    bool low = seven(port);
    unsigned factor = low ? 2 : 1;
    uint8_t tmp[160];
    while (p->n) {
        const uint8_t *b = p->data;
        unsigned n = p->n / factor;
        if (low) {
            if (n > sizeof tmp || (p->data[p->n - 1] >> 4) != ((p->n & 1) ? 4 : 5))
                goto miss;
            for (unsigned i = 0; i < n; i++)
                tmp[i] = (uint8_t)((b[2 * i] << 4) | (b[2 * i + 1] & 15));
            b = tmp;
        }
        if (memcmp(b, magic, n < 9 ? n : 9))
            goto miss;
        if (n < 10)
            return;
        bool management = b[9] >= ENTER && b[9] <= HISTORY;
        if (!g.host && !framed(port) && !management)
            goto miss;
        if (n < 14)
            return;
        unsigned len = rd16(b + 12);
        if (port == C3_USB && can_mode() &&
            ((b[9] == CAN_FRAME && (len < 6 || len > 14)) || (b[9] == CAN_STATS && len))) {
            can_count(CAN_INVALID, 1);
            c3_fault(0, 1, g.now);
            goto miss;
        }
        // A stale management request must never be treated as a USB business frame.
        if (framed(port) && !g.host && !management &&
            (can_mode() ? (b[9] != CAN_FRAME && b[9] != CAN_STATS) : (b[9] != BYTES || len > PAYLOAD))) {
            c3_fault(0, 1, g.now);
            goto miss;
        }
        if (len > 1024 || (low && len + 18 > sizeof tmp) ||
            (management && (len < 16 || len > (b[9] == ENTER ? 48 : 128))))
            goto miss;
        if (n < len + 18)
            return;
        if (checksum(b + 8, len + 6) != rd32(b + 14 + len)) {
            if (framed(port)) {
                if (can_mode() && b[9] == CAN_FRAME)
                    can_count(CAN_INVALID, 1);
                c3_fault(0, 1, g.now);
            }
            goto miss;
        }
        uint8_t k = b[9];
        // Transparent traffic is reserved only by the full gate. A matching gate
        // with an incorrect password is still a private management request.
        if (management && !enter_gate_matches(b + 14, 16))
            goto miss;
        unsigned consumed = (len + 18) * factor;
        if (port == C3_USB && can_mode() && (k == CAN_FRAME || k == CAN_STATS))
            can_usb(k, rd16(b + 10), b + 14, len);
        else if ((k == BYTES || k == CAN_FRAME) && framed(port) && len <= PAYLOAD)
            ingest(port, k, b + 14, len);
        else if (k == ENTER)
            command(port, k, rd16(b + 10), b + 14, len);
        else if (management)
            guarded_command(port, k, rd16(b + 10), b + 14, len);
        // A management command may already have purged the parser.
        if (p->n <= consumed) {
            p->n = 0;
            return;
        }
        p->n -= consumed;
        memmove(p->data, p->data + consumed, p->n);
        continue;
    miss:
        raw(port, p->data, 1);
        memmove(p->data, p->data + 1, --p->n);
    }
}

// Search only expired USB packets. A nested header in a complete payload
// belongs to the payload. Transparent input must be returned byte-for-byte.
static void expire_parser(unsigned port, Parser *p)
{
    if (!p->n || age(p->stamp) < 90)
        return;
    if (!framed(port)) {
        raw(port, p->data, p->n);
        p->n = 0;
        return;
    }
    c3_fault(0, 1, g.now);
    for (unsigned i = 1; i + 18 <= p->n; ++i) {
        const uint8_t *b = p->data + i;
        if (memcmp(b, magic, sizeof magic))
            continue;
        unsigned len = rd16(b + 12);
        if (len > 1024 || i + 18 + len > p->n || checksum(b + 8, len + 6) != rd32(b + 14 + len))
            continue;
        memmove(p->data, b, p->n - i);
        p->n -= i;
        parse(port, p);
        i = 0; // Another incomplete candidate can precede a valid frame.
    }
    p->n = 0;
}

/**
 * @brief 向指定端口喂入原始字节并执行流式分帧。
 *
 * 仅接受 UART1/USB。缓存中已有未完成候选且最后一个字节距今达到 90 ms
 * 时，透明口原样回退，封装口重新查找 CRC 有效帧。主循环中，解析器空闲时先用
 * memchr 查找帧起始字节（普通端口为 0xC3，七位 UART 为 0x4C），起始之前
 * 的字节直接作为透明流送出；找到后逐字节写入解析缓存、更新接收时间并
 * 调用 parse()；只有发现可能的帧起始字节后才进入解析缓存。
 */
void c3_input(unsigned port, const uint8_t *b, size_t n, uint32_t now)
{
    if (port != C3_USB && port != C3_UART)
        return;
    g.now = now;
    Parser *p = &g.parser[port - 1];
    uint8_t sync = seven(port) ? 0x4c : magic[0];
    expire_parser(port, p);
    while (n) {
        if (!p->n) {
            const uint8_t *next = memchr(b, sync, n);
            unsigned m = next ? (unsigned)(next - b) : (unsigned)n;
            if (m) {
                raw(port, b, m);
                b += m;
                n -= m;
            }
            if (!n)
                break;
        }
        p->stamp = now;
        p->data[p->n++] = *b++;
        --n;
        parse(port, p);
    }
}

static void drain(OutputCursor *q, Block *slots, unsigned capacity);

/**
 * @brief 推进有线输出、解析超时和管理应答写出。
 *
 * 先检查两个输入解析器：候选字节超过 90 ms 未补齐则按端口回退或重新同步。
 * 有待写管理应答时只写应答，写完后清空；若距最近一条命令超过 1800 ms，
 * 即使未写完也放弃剩余应答，避免主机不再读取时阻塞业务。随后在业务暂停
 * 时直接返回。
 *
 * 每个 tick 每个独立队列最多输出 8 块数据。非可靠链路中等待超过 100 ms 且从未
 * 写出的块会丢弃。CAN 块交给平台发送，驱动忙时停止本轮；UART1/USB 块
 * 在首次写出前若需要协议封装，就先封好完整帧并置 started（长度和 CRC
 * 此后不再变化，短写只重试同一段字节）。按每次写出的实际业务字节数
 * 累计流量并更新活动时间，头尾不计。块全部写完后弹队。
 */
void wire_tick(void)
{
    for (unsigned i = 0; i < 2; i++)
        expire_parser(i + 1, &g.parser[i]);
    if (g.answer_n) {
        g.offset += g.h->write(g.answer_port, g.answer + g.offset, g.answer_n - g.offset);
        if (g.offset == g.answer_n || age(g.last_cmd) > 1800)
            g.answer_n = g.offset = 0;
        return;
    }
    if (c3_paused())
        return;
    if (can_mode()) {
        can_tick();
        return;
    }
    if (g.local_uart.used)
        drain(&g.local_uart, g.up, UP);
    drain(&g.output, g.down, DOWN);
}

static void drain(OutputCursor *q, Block *slots, unsigned capacity)
{
    for (unsigned i = 0; i < 8 && q->used; i++) {
        Block *d = &slots[q->out];
        if (!cfg_now.reliable && !d->off && age(d->stamp) > 100) {
            lost(output_remaining(d), OVERFLOW);
            pop(q, capacity);
            continue;
        }
        // A short write retries the same bytes, never a rebuilt frame.
        if (framed(d->port) && !d->started) {
            d->n = seal_frame(d->data, d->kind, 0, d->n);
            d->started = true;
        }
        unsigned before = output_remaining(d);
        d->off += g.h->write(d->port, d->data + d->off, d->n - d->off);
        unsigned bytes = before - output_remaining(d);
        g.tx += bytes;
        if (bytes)
            activity(bytes);
        if (d->off < d->n)
            break;
        pop(q, capacity);
    }
}
