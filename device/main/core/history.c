/** @file history.c
 * 采集在核心任务完成。中断、无线回调和每帧收发都不直接写 Flash。
 * 计数器按无符号差值扩展到 64 位，老快照和清统计命令仍可独立使用。
 */
#include "internal.h"

enum {
    SECONDS, RX, TX, DROPS, RETRIES, ERRORS, BREAKS, STOPS, BUS_RX, BUS_OK, BUS_FAILED,
    BUS_OFFS, ONLINE, EXPECTED, RX_LOSS, TX_LOSS, NTC_FAULTS, TOTALS
};
enum { WINDOW = 300, CHECKPOINT_MS = 60000, MERGE_SECONDS = 30 };
#define LIFE_FORMAT UINT32_C(0x3146494c) // LIF1
_Static_assert(16 + 8 * TOTALS + 8 == JOURNAL_LIFE_BYTES, "lifetime layout");
_Static_assert(HISTORY_PAGE <= 2 * SNAP, "management response too large");

static uint16_t narrow(uint32_t value)
{
    return value > UINT16_MAX ? UINT16_MAX : (uint16_t)value;
}

static void collect(void)
{
    History *h = &g.history;
    uint32_t now[TOTALS] = {
        [RX] = g.rx, [TX] = g.tx, [DROPS] = g.stats.drops,
        [RETRIES] = g.stats.retries, [ERRORS] = g.stats.errors, [BREAKS] = g.stats.disconnects,
        [BUS_RX] = g.can_counts[CAN_RECEIVED], [BUS_OK] = g.can_counts[CAN_OK],
        [BUS_FAILED] = g.can_counts[CAN_FAILED], [BUS_OFFS] = g.can_counts[CAN_BUS_OFF],
        [RX_LOSS] = g.can_counts[CAN_RX_LOST], [TX_LOSS] = g.can_counts[CAN_TX_LOST]
    };
    for (unsigned i = 0; i < TOTALS; ++i) {
        uint32_t delta = now[i] - h->previous[i];
        h->total[i] += delta;
        if (i == RETRIES)
            h->window.retries += delta;
        if (i == BREAKS)
            h->window.disconnects += delta;
        h->previous[i] = now[i];
    }
}

void history_clear(void)
{
    collect();
    memset(g.history.previous, 0, sizeof g.history.previous);
}

static void encode_life(uint8_t *p)
{
    History *h = &g.history;
    memset(p, 0, JOURNAL_LIFE_BYTES);
    wr32(p + 4, h->boot);
    wr16(p + 8, h->peak);
    wr32(p + 12, h->dropped);
    for (unsigned i = 0; i < TOTALS; ++i) {
        wr32(p + 16 + i * 8, h->total[i]);
        wr32(p + 20 + i * 8, h->total[i] >> 32);
    }
}

static unsigned bit(unsigned kind)
{
    return 1u << (kind - 1);
}

static void failed(unsigned kind)
{
    History *h = &g.history;
    h->fault = true;
    h->backoff |= bit(kind);
    h->failed_at[kind - 1] = g.now;
}

static bool delayed(unsigned kind)
{
    History *h = &g.history;
    return (h->backoff & bit(kind)) && age(h->failed_at[kind - 1]) < 5000;
}

static bool store(unsigned kind, const uint8_t *p)
{
    History *h = &g.history;
    // Give the lifetime index a first retry before using the boot ID from
    // other journals. A persistent fault must not block their healthy lanes.
    if (!h->ready || (h->opening & bit(kind)) || delayed(kind) ||
        ((h->opening & bit(HIST_LIFE)) && h->seconds < 5))
        return false;
    Journal *ring = &h->rings[kind - 1];
    bool saved = journal_append(ring, p);
    // A write with a lost verify reply may already be visible on Flash.
    if (kind != HIST_LIFE && !h->record_boot && (saved || ring->uncertain))
        h->record_boot = rd32(p + 4);
    if (!saved) {
        failed(kind);
        return false;
    }
    h->backoff &= ~bit(kind);
    h->last_write = g.now;
    return true;
}

static void checkpoint(void)
{
    History *h = &g.history;
    uint8_t p[JOURNAL_LIFE_BYTES];
    collect();
    encode_life(p);
    wr32(p + 152, LIFE_FORMAT);
    h->checkpoint = !store(HIST_LIFE, p);
    if (!h->checkpoint)
        h->saved = g.now;
}

// Open lifetime last. Only a verified baseline may be extended. Until it is
// available, collect into RAM and add these deltas to the recovered totals once.
static void open_ring(unsigned kind)
{
    History *h = &g.history;
    Journal *j = &h->rings[kind - 1];
    const JournalIO *io = kind == HIST_TREND ? g.h->trend : g.h->diag;
    uint8_t p[JOURNAL_LIFE_BYTES];
    uint32_t next;
    unsigned n;
    if (!journal_open(j, io, kind) || !journal_page(j, 0, 1, p, &n, &next) ||
        (kind == HIST_LIFE && n && rd32(p + 152) != LIFE_FORMAT)) {
        failed(kind);
        return;
    }
    h->opening &= ~bit(kind);
    h->backoff &= ~bit(kind);
    h->fault |= j->damaged;
    uint32_t previous = n ? rd32(p + 4) : 0;
    bool rollback = kind == HIST_LIFE ? previous < h->boot - 1 :
                    !(h->opening & bit(HIST_LIFE)) && previous >= h->boot;
    if (previous >= h->boot) {
        h->boot = previous == UINT32_MAX ? 1 : previous + 1;
        if (h->record_boot) {
            // Advance the lifetime counter for the next startup, but do not
            // relabel this session after it has emitted a persistent event.
            rollback = true;
        } else {
            for (unsigned i = 0; i < h->used; ++i)
                wr32(h->queue[i].bytes + 4, h->boot);
        }
    }
    if (kind == HIST_LIFE && n) {
        int16_t peak = (int16_t)rd16(p + 8);
        if (peak > h->peak)
            h->peak = peak;
        h->dropped += rd32(p + 12);
        for (unsigned i = 0; i < TOTALS; ++i)
            h->total[i] += rd32(p + 16 + i * 8) | ((uint64_t)rd32(p + 20 + i * 8) << 32);
    }
    if (rollback) {
        h->fault = h->checkpoint = true;
        history_event(HIST_ROLLBACK, 1);
    }
}

void history_init(void)
{
    History *h = &g.history;
    h->peak = INT16_MIN;
    h->boot = 1;
    h->second_at = h->saved = g.now;
    // 旧 NVS 内已累计的值没有可追溯的起点，不作为新寿命计数的增量。
    collect();
    memset(h->total, 0, sizeof h->total);
    h->window = (Trend){0};
    if (!g.h->diag || !g.h->trend)
        return;
    h->ready = true;
    h->opening = (1u << HIST_LIFE) - 1;
    for (unsigned k = HIST_EVENT; k <= HIST_LIFE; ++k)
        open_ring(k);
    checkpoint();
}

static void remove_item(unsigned index)
{
    History *h = &g.history;
    --h->used;
    if (index < h->flush)
        --h->flush;
    memmove(h->queue + index, h->queue + index + 1, (h->used - index) * sizeof *h->queue);
}

static bool can_transition(unsigned code)
{
    return code == HIST_BUS_OFF || code == HIST_BUS_RECOVERED;
}

static unsigned priority(unsigned kind, unsigned code)
{
    if (kind == HIST_TREND || code == HIST_BOOT || code == HIST_ROLLBACK)
        return 3;
    if (code == HOT || code == COOL)
        return 2;
    if (kind == HIST_CAN && can_transition(code))
        return 1;
    return 0;
}

static uint8_t *reserve(unsigned kind, unsigned code)
{
    History *h = &g.history;
    if (!h->ready)
        return NULL;
    if (h->used == HISTORY_DEPTH) {
        // 先丢优先级最低的记录，同级取最早。已尝试写入的条目保留原字节以供消歧。
        unsigned victim = h->used;
        unsigned threshold = priority(kind, code) + 1;
        for (unsigned i = 0; i < h->used; ++i) {
            HistoryItem *item = &h->queue[i];
            unsigned rank = priority(item->kind, item->bytes[12]);
            if (!item->pending && rank < threshold) {
                victim = i;
                threshold = rank;
                if (!rank)
                    break;
            }
        }
        ++h->dropped;
        if (victim == h->used)
            return NULL;
        remove_item(victim);
    }
    HistoryItem *item = &h->queue[h->used++];
    item->kind = kind;
    item->pending = false;
    uint8_t *p = item->bytes;
    memset(p, 0, JOURNAL_RECORD_BYTES);
    wr32(p + 4, h->record_boot ? h->record_boot : h->boot);
    wr32(p + 8, history_seconds());
    return p;
}

static bool noisy(unsigned kind, unsigned code)
{
    return kind == HIST_CAN ||
           (kind == HIST_EVENT && (code == RETRY || code == OVERFLOW || code == PURGED ||
                                   code == IO_ERROR || code == STORAGE || code == BAD_PASS ||
                                   code == SHORT_NTC || code == OPEN_NTC || code == HIST_ADC));
}

void history_event(unsigned code, unsigned count)
{
    History *h = &g.history;
    if (!count)
        return;
    if (code == HOT) {
        ++h->total[STOPS];
        h->checkpoint = true;
    }
    if (!h->ready)
        return;
    unsigned kind = ((code >= 19 && code <= 25) || (code >= 30 && code <= 35)) ? HIST_CAN : HIST_EVENT;
    // A saved target can differ from the retiring controller. An initial
    // start failure has no active controller and belongs to the target.
    const C3Config *ctx = kind == HIST_CAN && g.h->can_runtime ? g.h->can_runtime() : NULL;
    if (!ctx)
        ctx = &cfg_now;
    unsigned flags = (g.synced && g.linked && !g.standalone) | (g.radio_on << 1) |
                     (g.hot << 2) | (ctx->listen << 3) | ((g.host || g.guest) << 4) |
                     ((g.sensor != 0) << 5);
    // 同种风暴只更新次数；保留首次观测的时间和环境，不合并跨模式/速率的故障。
    if (noisy(kind, code)) {
        uint32_t seconds = history_seconds();
        for (unsigned i = h->used; i; --i) {
            HistoryItem *item = &h->queue[i - 1];
            uint8_t *p = item->bytes;
            if (seconds - rd32(p + 8) >= MERGE_SECONDS)
                break;
            if (item->kind != kind)
                continue;
            // Never rewrite a completed state transition by folding a new
            // Bus-Off into one that preceded a recovery, or vice versa.
            if (kind == HIST_CAN && can_transition(p[12]) && p[12] != code)
                break;
            if (!item->pending && p[12] == code && p[13] == ctx->mode &&
                !((p[14] ^ flags) & (4 | 8 | 16 | 32)) && rd32(p + 24) == ctx->can) {
                uint32_t old = rd32(p + 20);
                wr32(p + 20, count > UINT32_MAX - old ? UINT32_MAX : old + count);
                return;
            }
        }
    }
    uint8_t *p = reserve(kind, code);
    if (!p)
        return;
    p[12] = code;
    p[13] = ctx->mode;
    p[14] = flags;
    p[15] = g.radio_on ? g.active_rate : 0;
    wr16(p + 16, g.temp);
    p[18] = (g.linked || code == DISCONNECTED) && !g.standalone ? g.rssi : 0;
    wr32(p + 20, count);
    wr32(p + 24, ctx->can);
    if (code == HOT || code == COOL || code == HIST_BOOT)
        h->flush = h->used;
}

// Keep the volatile CAN assistant counters and the persistent fault classification together.
void can_count(unsigned counter, unsigned count)
{
    static const uint8_t codes[CAN_COUNTERS] = {
        [CAN_ACK_ERR] = 19, [CAN_BIT_ERR] = 20, [CAN_FORMAT_ERR] = 21,
        [CAN_BUS_OFF] = HIST_BUS_OFF, [CAN_ARB] = 23, [CAN_START_ERR] = 24, [CAN_FAILED] = 25,
        [CAN_OTHER_ERR] = 30, [CAN_RECOVERED] = HIST_BUS_RECOVERED, [CAN_RX_LOST] = 32,
        [CAN_TX_LOST] = 33, [CAN_INVALID] = 34, [CAN_ABORTED] = 35
    };
    g.can_counts[counter] += count;
    if (codes[counter])
        history_event(codes[counter], count);
}

void history_temperature(void)
{
    History *h = &g.history;
    Trend *t = &h->window;
    if (g.temp > h->peak)
        h->peak = g.temp;
    if (!t->samples || g.temp < t->low)
        t->low = g.temp;
    if (!t->samples || g.temp > t->high)
        t->high = g.temp;
    ++t->samples;
    t->sum += g.temp;
}

void history_ntc_fault(void)
{
    ++g.history.total[NTC_FAULTS];
}

static void end_window(void)
{
    History *h = &g.history;
    Trend *t = &h->window;
    uint32_t seconds = h->seconds - t->start;
    if (!seconds)
        return;
    uint8_t *p = reserve(HIST_TREND, 0);
    if (p) {
        wr16(p + 12, t->samples ? t->sum / (int32_t)t->samples : INT16_MIN);
        wr16(p + 14, t->samples ? t->low : INT16_MIN);
        wr16(p + 16, t->samples ? t->high : INT16_MIN);
        p[18] = t->signals ? t->signal_sum / (int32_t)t->signals : 0;
        p[19] = t->weak;
        p[20] = t->strong;
        p[21] = t->expected ? (100 * t->online + t->expected / 2) / t->expected : 255;
        wr16(p + 22, narrow(t->retries));
        wr16(p + 24, narrow(t->disconnects));
        wr16(p + 26, narrow(seconds));
    }
    *t = (Trend){.start = h->seconds};
    h->short_window = true;
}

static void sample_clock(void)
{
    History *h = &g.history;
    Trend *t = &h->window;
    uint32_t delta = age(h->second_at) / 1000;
    if (!delta)
        return;
    h->second_at += delta * 1000;
    h->seconds += delta;
    h->total[SECONDS] += delta;
    collect();
    // 已绑定且应保持无线的时段才进入分母，射频故障也算离线。
    if (!g.standalone && g.nv.bound && !g.pair.trial && !g.pair.provisional) {
        h->total[EXPECTED] += delta;
        t->expected += delta;
        if (g.linked && g.synced && g.radio_on && !g.radio_fault) {
            h->total[ONLINE] += delta;
            t->online += delta;
            if (g.rssi < 0) {
                if (!t->signals || g.rssi < t->weak)
                    t->weak = g.rssi;
                if (!t->signals || g.rssi > t->strong)
                    t->strong = g.rssi;
                t->signal_sum += g.rssi;
                ++t->signals;
            }
        }
    }
    if (h->seconds - t->start >= WINDOW)
        end_window();
}

// 保持每类记录按时间有序。故障风暴不挡住其他环，普通运行每次只写一条。
static bool drain(unsigned only, bool force)
{
    History *h = &g.history;
    unsigned blocked = 0;
    for (unsigned i = 0; i < h->used; ++i) {
        HistoryItem *item = &h->queue[i];
        unsigned k = item->kind;
        uint8_t *p = item->bytes;
        if ((only && k != only) || (blocked & bit(k)))
            continue;
        if (!force && i >= h->flush && noisy(k, p[12]) && h->seconds - rd32(p + 8) < MERGE_SECONDS) {
            blocked |= bit(k);
            continue;
        }
        if (!store(k, p)) {
            item->pending = h->rings[k - 1].uncertain != 0;
            blocked |= bit(k);
            continue;
        }
        remove_item(i);
        return true;
    }
    return false;
}

void history_tick(void)
{
    History *h = &g.history;
    sample_clock();
    bool paused = g.host || g.guest;
    if (paused && !h->paused) {
        collect();
        if (!h->short_window || h->seconds - h->window.start >= 60)
            end_window();
        if (age(h->saved) >= 10000)
            h->checkpoint = true;
        h->flush = h->used;
    }
    h->paused = paused;
    if (!h->ready)
        return;
    if (h->opening) {
        for (unsigned k = HIST_EVENT; k <= HIST_LIFE; ++k) {
            if ((h->opening & bit(k)) && !delayed(k)) {
                open_ring(k);
                return;
            }
        }
    }
    // 优先利用业务空隙。连续满载时也给寿命快照和历史有限的写入机会。
    bool busy = !paused && !g.hot && (g.busy || age(g.last_data) < 100);
    if (busy && age(h->last_write) < 5000)
        return;
    if ((age(h->saved) >= CHECKPOINT_MS || h->checkpoint) &&
        !(h->opening & bit(HIST_LIFE)) && !delayed(HIST_LIFE)) {
        checkpoint();
        return;
    }
    if (h->used && (h->flush || (age(h->last_poll) >= 100 && age(h->last_write) >= 250))) {
        h->last_poll = g.now;
        drain(0, false);
    }
}

void history_shutdown(void)
{
    if (!g.history.ready)
        return;
    sample_clock();
    collect();
    end_window();
    checkpoint();
    while (drain(0, true)) {}
    g.history.ready = false;
}

unsigned history_read(unsigned kind, uint32_t before, uint8_t *out, unsigned *size)
{
    History *h = &g.history;
    if (kind < HIST_EVENT || kind > HIST_LIFE || (kind == HIST_LIFE && before))
        return 1;
    unsigned count = 0;
    uint32_t next = 0;
    if (kind == HIST_LIFE) {
        collect();
        encode_life(out + 8);
        count = 1;
    } else if (h->ready) {
        if (h->opening & bit(kind))
            return 5;
        if (!before)
            while (drain(kind, true)) {}
        if (!journal_page(&h->rings[kind - 1], before, 8, out + 8, &count, &next)) {
            h->fault = true;
            return 5;
        }
    }
    out[0] = 1;
    out[1] = kind;
    out[2] = count;
    out[3] = (h->ready && !(h->opening & bit(kind))) | (h->fault << 1);
    wr32(out + 4, next);
    *size = 8 + count * (kind == HIST_LIFE ? JOURNAL_LIFE_BYTES : JOURNAL_RECORD_BYTES);
    return 0;
}
