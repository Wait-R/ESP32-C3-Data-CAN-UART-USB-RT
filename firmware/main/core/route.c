/*
 * route.c - 端口适配与路由规则
 *
 * 包含：
 *   §3.2 CAN 帧打包/解包
 *   §3.1/§3.3 字节流切帧（CAN 以外）
 *   §5   路由矩阵与应用顺序
 */
#include "app_core.h"
#include <string.h>

/* ---------------- §3.2 CAN 打包 ---------------- */

/* 把多个 CAN 帧序列化成一包字节（线路格式：flags|dlc|id[4]|data[dlc]）。
 *
 * 每帧 6+dlc 字节（最小 6 = 空帧，最大 14 = 8 字节数据帧），
 * 所以一个 241 字节的链路分片最多装 17 帧 —— 这就是 CAN_MAX_FRAMES_PER_PKT。
 * 打包的意义在于摊薄开销：一帧一包时 9 字节链路头占 40% 带宽，
 * 17 帧一包时降到 2.6%。
 *
 * **容量不足时截断而不是失败**：返回实际装入的字节数，
 * 不足一帧的空间直接不写（绝不会写出半帧）。
 * 这与解码端的严格校验配合：宁可少一帧，也不能让对端解析出错误边界。
 */
size_t canpack_encode(const can_frame_t *f, size_t n, uint8_t *out, size_t cap)
{
    size_t pos = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t dlc = f[i].dlc;
        if (dlc > 8) {
            dlc = 8;
        }
        uint8_t flags = f[i].flags;
        if (f[i].id & 0x80000000u) {
            flags |= CAN_FLAG_EXT;
        }
        size_t need = 1u + 1u + 4u + dlc;   /* flags+dlc+id+data */
        if (pos + need > cap) {
            break;
        }
        out[pos++] = flags;
        out[pos++] = dlc;
        uint32_t id = f[i].id & 0x1FFFFFFFu;
        out[pos++] = (uint8_t)(id & 0xFF);
        out[pos++] = (uint8_t)((id >> 8) & 0xFF);
        out[pos++] = (uint8_t)((id >> 16) & 0xFF);
        out[pos++] = (uint8_t)((id >> 24) & 0xFF);
        for (uint8_t b = 0; b < dlc; b++) {
            out[pos++] = f[i].data[b];
        }
    }
    return pos;
}

/* 反序列化：严格模式，任何异常都返回 -1（整包丢弃）。
 *
 * 为什么不"尽量多解出几帧"：CAN 帧边界一旦错位，后面的每一帧
 * 都会是垃圾，但表面上长度都对得上——这种错误会静默传到总线上，
 * 比丢一包严重得多。所以宁可整包丢、记一次 frame_err。
 *
 * 校验项：① 至少 6 字节（flags+dlc+id）② dlc 不得 > 8
 *        ③ 数据部分不得越界 ④ max 帧数上限
 */
int canpack_decode(const uint8_t *in, size_t len, can_frame_t *out, size_t max)
{
    size_t pos = 0;
    size_t n = 0;
    if (len == 0) {
        return 0;
    }
    while (pos < len) {
        if (pos + 6 > len) {      /* flags+dlc+id 至少 6 字节 */
            return -1;
        }
        uint8_t flags = in[pos];
        uint8_t dlc = in[pos + 1];
        if (dlc > 8) {
            return -1;
        }
        if (pos + 6 + dlc > len) {
            return -1;
        }
        uint32_t id = (uint32_t)in[pos + 2]
                    | ((uint32_t)in[pos + 3] << 8)
                    | ((uint32_t)in[pos + 4] << 16)
                    | ((uint32_t)in[pos + 5] << 24);
        if (n < max) {
            out[n].flags = flags;
            out[n].dlc = dlc;
            out[n].id = id;
            memset(out[n].data, 0, sizeof(out[n].data));
            for (uint8_t b = 0; b < dlc; b++) {
                out[n].data[b] = in[pos + 6 + b];
            }
        }
        n++;
        pos += 6 + dlc;
    }
    return (int)n;
}

/* ---------------- §3.1/§3.3 字节流切帧 ---------------- */

uint32_t seg_gap_ms_for_baud(uint32_t baud)
{
    if (baud == 0) {
        baud = 115200;
    }
    /* 一字符 = 10 bit（8N1）。3.5 字符时间，向上取整到毫秒，最小 1 ms */
    /* ms = 3.5 * 10 * 1000 / baud = 35000 / baud */
    uint32_t ms = (35000u + baud - 1u) / baud;
    if (ms < 1) {
        ms = 1;
    }
    return ms;
}

void seg_init(seg_t *s, uint32_t gap_ms)
{
    memset(s, 0, sizeof(*s));
    s->gap_ms = gap_ms ? gap_ms : 1;
}

void seg_reset(seg_t *s)
{
    s->len = 0;
}

static void seg_flush(seg_t *s, seg_emit_fn fn, void *ud)
{
    if (s->len && fn) {
        fn(s->buf, s->len, ud);
    }
    s->len = 0;
}

/* 喂入字节，必要时切出一包交给 fn。
 *
 * 两个切包条件，先到者生效：
 *   ① 距上一字节的空闲已达 gap_ms —— 串口协议里"帧间隔"的等价物；
 *   ② 攒满 SEG_MAX_PKT（200 字节）—— 防止对端一口气狂发时我们永远不封包，
 *      把延迟无限拉大。
 *
 * 注意这里必须在**每个字节入队之前**判断空闲，而不是之后：
 * 否则一个长间隔会被算到新包的第一个字节上，导致该分包的切点错一位。
 *
 * 关于时间戳：整批字节共用调用方给的 now_ms。真实的串口会在字节之间推进
 * 时间，但 plat_uart/plat_usb 的读循环一次最多拿 256 字节、两批之间至少隔
 * 一个读超时（3~10 ms），所以"同一批 = 同一时刻到达"这个近似是成立的——
 * 空隙达到 gap_ms 的字节一定落在两个批次之间，会被上面的空闲判断切开。
 * 反过来，若在批次内也编造递增时间戳，驱动偶发的大块读入反而会把本该
 * 分开的两个包错误地粘在一起。
 */
void seg_feed(seg_t *s, const uint8_t *d, uint32_t n, uint32_t now_ms,
              seg_emit_fn fn, void *ud)
{
    for (uint32_t i = 0; i < n; i++) {
        /* 若距上一字节的空闲已达到 gap，先把已有的封成一包 */
        if (s->len && (uint32_t)(now_ms - s->last_ms) >= s->gap_ms) {
            seg_flush(s, fn, ud);
        }
        s->buf[s->len++] = d[i];
        s->last_ms = now_ms;
        if (s->len >= SEG_MAX_PKT) {
            seg_flush(s, fn, ud);
        }
    }
}

/* 空闲超时轮询：没有新字节进来时，靠这一拍把"已经收完"的包切出来。
 *
 * seg_feed 只在有字节到达时才会跑，而"最后一包"永远等不到下一个字节，
 * 所以必须有这条独立路径。主循环每 20 ms 调一次，gap 通常只有 1~5 ms，
 * 因此最坏情况下包会晚 ~20 ms 才发出去——对透传可以接受。
 */
void seg_poll(seg_t *s, uint32_t now_ms, seg_emit_fn fn, void *ud)
{
    if (s->len && (uint32_t)(now_ms - s->last_ms) >= s->gap_ms) {
        seg_flush(s, fn, ud);
    }
}

/* ---------------- §5 路由 ---------------- */

/*
 * 本地回环：本地口收到数据后是否也要写回本地口。
 * 按 §5.3，仅 CFG 模式且 dst_mask 含源端口时生效，默认关（loop=0）。
 */
uint8_t route_local(const cfg_t *c, uint8_t src)
{
    if (!c->loop) {
        return 0;
    }
    if (c->route_mode != ROUTE_CFG) {
        return 0;
    }
    uint8_t dst = c->dst_mask;
    dst &= cfg_port_mask(c);
    if (src != PORT_CAN) {
        dst &= (uint8_t)~PORT_BIT_CAN;   /* 硬约束：非 CAN 来源不出 CAN */
    }
    if (!(dst & PORT_BIT(src))) {
        return 0;
    }
    return (uint8_t)PORT_BIT(src);
}

/*
 * 从链路收到的消息，按 §5.2 的五步顺序计算目标端口。
 *
 * 五步缺一不可，顺序也不能换：
 *   ① 按策略取初始掩码：SRC = 跟着来源走（发射机默认），CFG = 用配置的 dst_mask（接收机默认）
 *   ② 与本板实际存在的端口取交集 —— 发射机没有 USB 数据通路，必须在这里剔掉
 *   ③ 硬约束：非 CAN 来源不得出 CAN —— 这是需求方明确要求的单向限制，
 *      原因是 CAN 总线上的设备只认 CAN 帧，把串口字节流灌进去是灾难
 *   ④ 掩码为 0 表示没有出口，调用方据此丢弃并计 dst_missing
 *   ⑤ （调用方做）对每个置位的端口推一份副本
 *
 * 注意 ①→③ 的顺序：SRC 策略下 dst 只有来源那一位，若来源是 UART，
 * ③ 的清除动作其实什么也没做；但如果先做 ③ 再取 SRC 掩码，
 * 就会把"来源是 CAN"这个信息丢掉。所以策略必须放在最前面。
 */
uint8_t route_from_link(const cfg_t *c, uint8_t src, bool *missing)
{
    uint8_t dst;
    if (src < PORT_CAN || src > PORT_USB) {
        if (missing) {
            *missing = true;
        }
        return 0;
    }

    /* ① 策略取掩码 */
    if (c->route_mode == ROUTE_SRC) {
        dst = (uint8_t)PORT_BIT(src);
    } else {
        dst = c->dst_mask;
    }
    /* ② 与本板实际端口取交集 */
    dst &= cfg_port_mask(c);
    /* ③ 硬约束：CAN 输出口只接受 CAN 来源 */
    if (src != PORT_CAN) {
        dst &= (uint8_t)~PORT_BIT_CAN;
    }
    /* ④ 无目标 */
    if (dst == 0) {
        if (missing) {
            *missing = true;
        }
        return 0;
    }
    if (missing) {
        *missing = false;
    }
    return dst;
}
