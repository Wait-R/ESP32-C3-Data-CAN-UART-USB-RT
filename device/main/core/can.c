// All queues, tickets and counters belong to the core task. ISR events are handed
// over by wired.c before the next submission. A radio ACK never completes a ticket.
#include "internal.h"

static void advance(OutputCursor *q)
{
    q->out = (q->out + 1) % CAN_DEPTH;
    --q->used;
}

static void result(uint16_t ticket, uint8_t status)
{
    if (!ticket)
        return;
    if (cfg_now.mode == 4 && !cfg_now.usb_end) {
        uint8_t data[3];
        wr16(data, ticket);
        data[2] = status;
        // Never evict a received CAN frame just to deliver telemetry.
        if (g.count < UP)
            enqueue_air(C3_CAN, CAN_RESULT, data, sizeof data);
        else
            lost(1, OVERFLOW);
        return;
    }
    OutputCursor *q = &g.cq.results;
    if (q->used == CAN_DEPTH) {
        lost(1, OVERFLOW);
        advance(q);
    }
    g.can.results[(q->out + q->used++) % CAN_DEPTH] = (CanResult){ticket, status};
}

void c3_can_complete(int outcome, uint32_t now)
{
    g.now = now;
    if (outcome > 0)
        can_count(CAN_OK, 1);
    else if (outcome < 0)
        c3_can_fault(C3_CAN_TX_ERROR, 1, now);
    else
        can_count(CAN_ABORTED, 1);
    result(g.cq.active, outcome > 0 ? TX_OK : outcome < 0 ? TX_FAILED : TX_ABORTED);
    g.cq.active = 0;
}

void c3_can_rx_lost(unsigned count, uint32_t now)
{
    g.now = now;
    can_count(CAN_RX_LOST, count);
    c3_fault(count, 1, now);
}

void c3_can_recovered(uint32_t now)
{
    g.now = now;
    can_count(CAN_RECOVERED, 1);
}

static void discard(bool tx, uint16_t ticket, unsigned status)
{
    can_count(tx ? CAN_TX_LOST : CAN_RX_LOST, 1);
    lost(1, status == TX_LISTEN ? IO_ERROR : OVERFLOW);
    result(ticket, status);
}

bool can_enqueue(unsigned port, const uint8_t *body, unsigned n, uint16_t ticket)
{
    bool tx = port == C3_CAN;
    if (tx && cfg_now.listen) {
        discard(true, ticket, TX_LISTEN);
        return true;
    }
    OutputCursor *q = tx ? &g.cq.tx : &g.cq.rx;
    CanEntry *slots = tx ? g.can.tx : g.can.rx;
    if (q->used == CAN_DEPTH) {
        if (!local() && cfg_now.reliable)
            return false;
        discard(tx, slots[q->out].ticket, TX_FULL);
        advance(q);
    }
    CanEntry *e = &slots[(q->out + q->used++) % CAN_DEPTH];
    e->stamp = g.now;
    e->n = n;
    e->ticket = ticket;
    memcpy(e->data, body, n);
    return true;
}

static void snapshot(uint8_t *out)
{
    for (unsigned i = 0; i < CAN_COUNTERS; ++i)
        wr32(out + i * 4, g.can_counts[i]);
}

// Capture at request time, even if USB is stalled. This ring shares the memory
// reserved for byte-stream mode; exhausting it cannot displace any CAN data.
static void queue_stats(uint16_t ticket, const uint8_t *remote)
{
    OutputCursor *q = &g.cq.stats;
    if (q->used == CAN_STATS_DEPTH) {
        lost(1, OVERFLOW);
        return;
    }
    CanSnapshot *s = &g.can.snapshots[(q->out + q->used++) % CAN_STATS_DEPTH];
    s->ticket = ticket;
    if (remote)
        memcpy(s->data, remote, sizeof s->data);
    else
        snapshot(s->data);
}

void can_usb(uint8_t kind, uint16_t ticket, const uint8_t *body, unsigned n)
{
    if (c3_paused() || !(cfg_now.mode == 6 || (cfg_now.mode == 4 && cfg_now.usb_end)))
        return;
    uint8_t data[16];
    wr16(data, ticket);
    if (kind == CAN_STATS) {
        if (!ticket || n)
            return;
        if (local()) {
            queue_stats(ticket, NULL);
        } else if (g.linked && g.synced && g.compatible) {
            if (g.count < UP - 1)
                enqueue_air(C3_USB, CAN_STATS, data, 2);
            else
                lost(1, OVERFLOW);
        }
        return;
    }
    if (!valid_can(body, n)) {
        can_count(CAN_INVALID, 1);
        c3_fault(0, 1, g.now);
        return;
    }
    g.rx += n;
    activity(n);
    if (local())
        can_enqueue(C3_CAN, body, n, ticket);
    else if (ticket) {
        memcpy(data + 2, body, n);
        enqueue_air(C3_USB, CAN_TRACK, data, n + 2);
    } else
        enqueue_air(C3_USB, CAN_FRAME, body, n);
}

bool can_remote(uint8_t kind, const uint8_t *body, unsigned n)
{
    if (cfg_now.mode != 4 || n < 2 || !rd16(body))
        return false;
    uint16_t ticket = rd16(body);
    if (cfg_now.usb_end) {
        if (kind == CAN_RESULT && n == 3 && body[2] <= TX_ABORTED)
            result(ticket, body[2]);
        else if (kind == CAN_STATS && n == 2 + 4 * CAN_COUNTERS)
            queue_stats(ticket, body + 2);
        else
            return false;
    } else if (kind == CAN_TRACK && valid_can(body + 2, n - 2)) {
        return can_enqueue(C3_CAN, body + 2, n - 2, ticket);
    } else if (kind == CAN_STATS && n == 2) {
        if (g.count < UP - 1) {
            uint8_t data[2 + 4 * CAN_COUNTERS];
            wr16(data, ticket);
            snapshot(data + 2);
            enqueue_air(C3_CAN, CAN_STATS, data, sizeof data);
        } else
            lost(1, OVERFLOW);
    } else
        return false;
    return true;
}

static CanEntry *next_entry(OutputCursor *q, CanEntry *slots)
{
    while (q->used) {
        CanEntry *e = &slots[q->out];
        if (cfg_now.reliable || age(e->stamp) <= 100)
            return e;
        discard(q == &g.cq.tx, e->ticket, TX_EXPIRED);
        advance(q);
    }
    return NULL;
}

static void sent(unsigned n)
{
    g.tx += n;
    activity(n);
}

// Alternate receipts and data. Only take a data entry out of the ring when
// USB has accepted its first byte. Once started, a frame is never interleaved.
static bool stage(CanQueues *q)
{
    CanEntry *e = next_entry(&q->rx, g.can.rx);
    // Give data and receipts every other slot even during continuous polling.
    if (q->stats.used && (!q->defer_stats || (!e && !q->results.used))) {
        CanSnapshot *s = &g.can.snapshots[q->stats.out];
        q->n = frame(q->wire, CAN_STATS, s->ticket, s->data, sizeof s->data);
        q->stats.out = (q->stats.out + 1) % CAN_STATS_DEPTH;
        --q->stats.used;
        q->defer_stats = true;
        return true;
    }
    q->defer_stats = false;
    if (q->results.used && (!e || !q->prefer_rx)) {
        CanResult r = g.can.results[q->results.out];
        q->n = frame(q->wire, CAN_RESULT, r.ticket, &r.result, 1);
        advance(&q->results);
        q->prefer_rx = true;
    } else if (e) {
        q->n = frame(q->wire, CAN_FRAME, 0, e->data, e->n);
        q->prefer_rx = false;
    } else
        return false;
    return true;
}

void can_tick(void)
{
    CanQueues *q = &g.cq;
    for (unsigned i = 0; i < 8; ++i) {
        CanEntry *e = next_entry(&q->tx, g.can.tx);
        if (!e)
            break;
        C3Can f = {.id = rd32(e->data + 2), .ext = e->data[0] & 1,
                   .rtr = e->data[0] >> 1, .dlc = e->data[1]};
        if (!f.rtr)
            memcpy(f.data, e->data + 6, f.dlc);
        if (!g.h->can(&f))
            break;
        q->active = e->ticket;
        can_count(CAN_SUBMITTED, 1);
        sent(e->n);
        advance(&q->tx);
    }
    for (unsigned i = 0; i < 8; ++i) {
        if (!q->n && !stage(q))
            break;
        bool data = q->wire[9] == CAN_FRAME;
        unsigned wrote = g.h->write(C3_USB, q->wire + q->off, q->n - q->off);
        if (data && !q->off) {
            if (!wrote) {
                q->n = 0;
                break;
            }
            advance(&q->rx);
        }
        q->off += wrote;
        if (q->off < q->n)
            break;
        if (data)
            sent(q->n - 18);
        q->n = q->off = 0;
    }
}

void can_purge(void)
{
    lost(g.cq.tx.used + g.cq.rx.used + (g.cq.n && g.cq.wire[9] == CAN_FRAME), PURGED);
    g.cq = (CanQueues){0};
}
