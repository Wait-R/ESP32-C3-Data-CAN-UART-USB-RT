// Classic CAN only. Mutating these queues is confined to the core task.
#include "internal.h"

static void advance(OutputCursor *q)
{
    q->out = (q->out + 1) % CAN_DEPTH;
    --q->used;
}

bool can_enqueue(unsigned port, const uint8_t *body, unsigned n)
{
    bool tx = port == C3_CAN;
    if (tx && cfg_now.listen) {
        lost(1, IO_ERROR);
        return true;
    }
    OutputCursor *q = tx ? &g.cq.tx : &g.cq.rx;
    CanEntry *slots = tx ? g.can.tx : g.can.rx;
    if (q->used == CAN_DEPTH) {
        if (!local() && cfg_now.reliable)
            return false; // withhold the radio ACK
        lost(1, OVERFLOW);
        advance(q);
    }
    CanEntry *e = &slots[(q->out + q->used++) % CAN_DEPTH];
    e->stamp = g.now;
    e->n = n;
    memcpy(e->data, body, n);
    return true;
}

static CanEntry *next_entry(OutputCursor *q, CanEntry *slots)
{
    while (q->used) {
        CanEntry *e = &slots[q->out];
        if (cfg_now.reliable || age(e->stamp) <= 100)
            return e;
        lost(1, OVERFLOW);
        advance(q);
    }
    return NULL;
}

static void sent(unsigned n)
{
    g.tx += n;
    activity(n);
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
        sent(e->n);
        advance(&q->tx);
    }
    for (unsigned i = 0; i < 8; ++i) {
        if (!q->n) {
            CanEntry *e = next_entry(&q->rx, g.can.rx);
            if (!e)
                break;
            // Stage partial writes outside the ring so even overflow cannot split a USB frame.
            q->n = frame(q->wire, CAN_FRAME, 0, e->data, e->n);
            advance(&q->rx);
        }
        q->off += g.h->write(C3_USB, q->wire + q->off, q->n - q->off);
        if (!q->off) {
            // A zero write has not started a frame. Keep its TTL and eviction policy.
            q->rx.out = (q->rx.out + CAN_DEPTH - 1) % CAN_DEPTH;
            ++q->rx.used;
            q->n = 0;
            break;
        }
        if (q->off < q->n)
            break;
        sent(q->n - 18);
        q->n = q->off = 0;
    }
}

void can_purge(void)
{
    lost(g.cq.tx.used + g.cq.rx.used + !!g.cq.n, PURGED);
    g.cq = (CanQueues){0};
}
