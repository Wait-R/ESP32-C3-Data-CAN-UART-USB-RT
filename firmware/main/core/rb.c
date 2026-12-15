/*
 * rb.c - 单生产者/单消费者条目式环形缓冲区
 *
 * 与 FreeRTOS 的 xRingbufferCreate(BYTEBUF) 不同，这里按"条目"存储：
 * 满载时整条丢弃最旧记录（而不是丢最新或把一条切成两半），符合《需求规格说明书》§2.3。
 *
 * 记录格式：len(u16, 小端, 含本 2 字节头) | payload
 * 读写指针都以字节为单位在同一块内存上环绕。
 *
 * 线程模型：本实现的函数本身不加锁，由调用方保证同一时刻只有一个生产者
 * 和一个消费者（ESP-IDF 侧用 portMUX_TYPE 自旋锁包住）。
 */
#include "app_core.h"
#include <string.h>

#define RB_HDR 2u

static inline uint32_t rb_mask_wrap(const rb_t *r, uint32_t pos)
{
    return (pos >= r->cap) ? (pos - r->cap) : pos;
}

void rb_init(rb_t *r, uint8_t *buf, uint32_t cap, uint32_t max_payload)
{
    r->buf = buf;
    r->cap = cap;
    r->max_payload = max_payload;
    r->head = 0;
    r->used = 0;
    r->cnt = 0;
    r->drops = 0;
    r->drops_reported = 0;
    if (buf && cap) {
        memset(buf, 0, cap);
    }
}

void rb_clear(rb_t *r)
{
    r->head = 0;
    r->used = 0;
    r->cnt = 0;
}

bool rb_empty(const rb_t *r)
{
    return r->used == 0;
}

uint32_t rb_count(const rb_t *r)
{
    return r->cnt;
}

uint32_t rb_free_bytes(const rb_t *r)
{
    return r->cap - r->used;
}

uint32_t rb_take_drops(rb_t *r)
{
    uint32_t d = r->drops - r->drops_reported;
    r->drops_reported = r->drops;
    return d;
}

/* 读取位于物理偏移 pos 的一个 u16（可能跨环尾） */
static uint16_t rb_read_u16(const rb_t *r, uint32_t pos)
{
    uint8_t lo, hi;
    lo = r->buf[pos];
    pos = rb_mask_wrap(r, pos + 1);
    hi = r->buf[pos];
    return (uint16_t)(lo | (hi << 8));
}

static void rb_write_u16(const rb_t *r, uint32_t pos, uint16_t v)
{
    r->buf[pos] = (uint8_t)(v & 0xFF);
    pos = rb_mask_wrap(r, pos + 1);
    r->buf[pos] = (uint8_t)((v >> 8) & 0xFF);
}

/* 从记录起始位置开始拷出 len 字节到 dst（dst 可为 NULL，表示只跳过） */
static void rb_copy_out(const rb_t *r, uint32_t pos, uint8_t *dst, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++) {
        if (dst) {
            dst[i] = r->buf[pos];
        }
        pos = rb_mask_wrap(r, pos + 1);
    }
}

/* 从 src 拷入 len 字节到物理位置 pos */
static void rb_copy_in(const rb_t *r, uint32_t pos, const uint8_t *src, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++) {
        r->buf[pos] = src[i];
        pos = rb_mask_wrap(r, pos + 1);
    }
}

/* 丢弃最旧的一条记录，并计入 drops。
 *
 * 这是本文件存在的**全部理由**：FreeRTOS 自带的 xRingbufferCreate(BYTEBUF)
 * 满了是"丢新来的"，而需求要求"丢最旧的、保留最新的"——在数据转发场景里，
 * 旧数据已经过时了，新数据才有价值。BYTEBUF 还有一个致命问题：它是字节流，
 * 无法按"条目"整条丢弃，只能按字节截断，那会把一条记录切成两半。
 *
 * 防御：如果读到的长度头本身就不合法（total < 2 或超过已用字节数），
 * 说明缓冲区已经被写坏了（例如两个写者并发）。这时候继续按错误的长度
 * 跳转只会越跳越乱，直接整体复位反而是损失最小的选择。
 */
void rb_drop_oldest(rb_t *r)
{
    if (r->used < RB_HDR) {
        return;
    }
    uint16_t total = rb_read_u16(r, r->head);
    if (total < RB_HDR || total > r->used) {
        /* 数据被破坏，整体复位更安全 */
        r->head = 0;
        r->used = 0;
        r->cnt = 0;
        return;
    }
    r->head = rb_mask_wrap(r, r->head + total);
    r->used -= total;
    if (r->cnt) {
        r->cnt--;
    }
    r->drops++;
}

/* 写入一条记录（长度头 2 字节 + 数据）。
 *
 * 空间不够时**先丢最旧腾地方**，而不是直接返回失败：
 * 上游是物理端口的接收任务，它写不进来就只能丢新数据，
 * 那等于又退回了"丢最新"的语义。这里丢旧留新，保证缓冲里
 * 永远是最近的一批数据。
 *
 * 循环而不是只丢一条：单条记录最长 200 字节，而一次可能差好几百字节，
 * 只丢一条可能仍然放不下。`r->used == 0` 的兜底是防御死循环
 * （正常路径上 total <= cap 已由上面的判断保证）。
 */
bool rb_put(rb_t *r, const void *data, uint32_t len)
{
    if (!r->buf || len > r->max_payload) {
        return false;
    }
    uint32_t total = len + RB_HDR;
    if (total > r->cap) {
        return false;
    }

    /* 满载：反复丢最旧直到放得下 */
    while (r->cap - r->used < total) {
        if (r->used == 0) {
            return false;
        }
        rb_drop_oldest(r);
    }

    uint32_t pos = rb_mask_wrap(r, r->head + r->used);
    rb_write_u16(r, pos, (uint16_t)total);
    pos = rb_mask_wrap(r, pos + RB_HDR);
    if (len) {
        rb_copy_in(r, pos, (const uint8_t *)data, len);
    }
    r->used += total;
    r->cnt++;
    return true;
}

/* 取出队首一条记录到 dst。
 *
 * 返回的是**实际拷出的字节数**，它可能小于记录本身的长度（当 cap 不够时）：
 * 此时剩余部分会被静默丢弃，因为记录已经整体出队，无法再"续读"。
 * 这不是疏漏——所有调用方传的都是 sizeof(app_t::tmp) = 216 字节，
 * 而写入侧用 max_payload 把单条记录限制在 200 字节以内，永远不会触发截断。
 * 若将来要支持更大的记录，必须同时提高 max_payload 和调用方的缓冲。 */
uint32_t rb_get(rb_t *r, void *dst, uint32_t cap)
{
    if (r->used < RB_HDR) {
        return 0;
    }
    uint16_t total = rb_read_u16(r, r->head);
    if (total < RB_HDR || total > r->used) {
        r->head = 0;
        r->used = 0;
        r->cnt = 0;
        return 0;
    }
    uint32_t len = (uint32_t)total - RB_HDR;
    uint32_t n = (len < cap) ? len : cap;
    if (n) {
        rb_copy_out(r, rb_mask_wrap(r, r->head + RB_HDR), (uint8_t *)dst, n);
    }
    r->head = rb_mask_wrap(r, r->head + total);
    r->used -= total;
    if (r->cnt) {
        r->cnt--;
    }
    return n;
}

uint32_t rb_peek(const rb_t *r, void *dst, uint32_t cap)
{
    if (r->used < RB_HDR) {
        return 0;
    }
    uint16_t total = rb_read_u16(r, r->head);
    if (total < RB_HDR || total > r->used) {
        return 0;
    }
    uint32_t len = (uint32_t)total - RB_HDR;
    uint32_t n = (len < cap) ? len : cap;
    if (n) {
        rb_copy_out(r, rb_mask_wrap(r, r->head + RB_HDR), (uint8_t *)dst, n);
    }
    return n;
}
