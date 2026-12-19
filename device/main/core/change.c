// A prepared replacement is guarded by a second NVS key. The coordinator alone
// decides. A lost unicast link cannot strand the final acknowledgement because
// CHANGE messages use the discovery channel and a tag under the candidate LMK.
#include "internal.h"

static bool write_record(ChangeRecord *r)
{
    r->crc = checksum(r, offsetof(ChangeRecord, crc));
    if (!g.h->save(2, r, sizeof *r)) {
        event(STORAGE);
        return false;
    }
    g.change = *r;
    return true;
}

bool change_pending(void)
{
    return g.change.phase == PREPARED || g.change.phase == DECIDED;
}

// Discard a previous result only for an explicit replacement, reset or unbind.
bool change_reset(void)
{
    if (g.change.phase) {
        ChangeRecord empty = {0};
        if (!write_record(&empty))
            return false;
    }
    g.change_send = g.change_ready = g.change_reply = false;
    g.rollback_phase = 0;
    return true;
}

static void repeat(void)
{
    g.change_send = true;
    g.change_at = g.now;
    if (g.standalone)
        g.radio_sleep_at = g.now + 900;
}

bool change_stage(const Settings *before, const Settings *next, unsigned kind, bool leader, uint32_t id)
{
    if (!id || change_pending())
        return false;
    ChangeRecord r = {.before = *before, .next = *next, .id = id,
                      .kind = kind, .phase = PREPARED, .leader = leader};
    r.before.crc = checksum(&r.before, offsetof(Settings, crc));
    r.next.crc = checksum(&r.next, offsetof(Settings, crc));
    if (!write_record(&r))
        return false;
    g.change_send = g.change_ready = g.change_reply = false;
    g.change_start = g.now;
    // Check the canonical write *before* advertising readiness. The old active
    // encryption stays installed for the RPC until the configuration session ends.
    if (!persist(&r.next)) {
        if (!change_reset()) {
            g.rollback_phase = ABORTED;
            g.rollback_at = g.now + 500;
        }
        return false;
    }
    if (kind == CHANGE_ENC)
        g.nv = r.before;
    if (!leader)
        repeat();
    return true;
}

void change_restore(void)
{
    ChangeRecord r;
    if (!g.h->load(2, &r, sizeof r) || r.crc != checksum(&r, offsetof(ChangeRecord, crc)) ||
        !r.id || (r.kind != CHANGE_PAIR && r.kind != CHANGE_ENC))
        return;
    // PREPARED + old config may be either side of an interrupted rollback.
    // The participant must accept a late decision but must not vote again.
    if (memcmp(&g.nv, &r.next, sizeof g.nv)) {
        if (r.leader || (r.phase != PREPARED && r.phase != STANDBY) ||
            memcmp(&g.nv, &r.before, sizeof g.nv))
            return;
        r.phase = STANDBY;
    }
    g.change = r;
    g.change_start = g.now;
    if (r.phase == PREPARED && r.kind == CHANGE_ENC)
        g.nv = r.before;
    if (r.phase == PREPARED && r.leader) {
        g.rollback_phase = ABORTED;
        g.rollback_at = g.now;
    }
    if (r.phase == DECIDED || (!r.leader && (r.phase == PREPARED || r.phase == ACCEPTED)))
        repeat();
}

static bool set_phase(unsigned phase)
{
    ChangeRecord r = g.change;
    r.phase = phase;
    if (phase == ACCEPTED || phase == COMMITTED)
        memset(&r.before, 0, sizeof r.before);
    return write_record(&r);
}

static void activate(void)
{
    g.nv = g.change.next;
    g.change_start = g.now;
    if (g.change.kind == CHANGE_PAIR)
        pair_finish(true);
    else {
        event(SAVED);
        if (!g.guest && !g.host) {
            purge(true);
            g.delayed = true;
            g.deadline = g.now + 110;
        }
        if (g.change.leader)
            change_response(0);
    }
}

// Only a participant that already voted can see a late decision. In that
// case retain the guarded candidate while returning service to the old peer.
static void rollback(bool standby)
{
    // Block new decisions while only one of the two rollback writes has landed.
    g.change_send = g.change_ready = false;
    g.rollback_phase = standby ? STANDBY : ABORTED;
    g.rollback_at = g.now + 500;
    if (!persist(&g.change.before))
        return;
    bool binding = g.change.kind == CHANGE_PAIR;
    if (!set_phase(g.rollback_phase))
        return;
    g.rollback_phase = 0;
    g.change_start = g.now;
    g.change_send = false;
    if (g.change.leader)
        repeat();
    if (binding)
        pair_finish(false);
    else if (g.change.leader)
        change_response(4);
}

void change_cancel(void)
{
    if (g.change.phase == PREPARED)
        rollback(false);
}

// HMAC-SHA256 with the 16-byte link key, domain, sender, destination,
// operation, phase and transaction id. Only the first 16 bytes go on air.
static void tag(const uint8_t mac[6], const uint8_t msg[12], uint8_t out[16])
{
    uint8_t block[96] = {0}, digest[32];
    memcpy(block, g.change.next.lmk, 16);
    for (unsigned i = 0; i < 64; ++i)
        block[i] ^= 0x36;
    memcpy(block + 64, "C3Link/txn1", 11);
    memcpy(block + 75, mac, 6);
    memcpy(block + 81, msg, 12);
    g.h->digest(block, 93, digest);
    for (unsigned i = 0; i < 64; ++i)
        block[i] ^= 0x36 ^ 0x5c;
    memcpy(block + 64, digest, 32);
    g.h->digest(block, sizeof block, digest);
    memcpy(out, digest, 16);
    memset(block, 0, sizeof block);
}

void change_receive(const uint8_t *mac, const uint8_t *data, unsigned n)
{
    ChangeRecord *r = &g.change;
    if (g.rollback_phase || !r->phase || n != 28 || memcmp(mac, r->next.peer, 6) ||
        memcmp(data, g.mac, 6) || data[6] != r->kind || rd32(data + 8) != r->id)
        return;
    uint8_t check[16];
    tag(mac, data, check);
    unsigned diff = 0;
    for (unsigned i = 0; i < 16; i++)
        diff |= check[i] ^ data[12 + i];
    if (diff)
        return;
    unsigned phase = data[7];
    if (r->leader) {
        if (phase == PREPARED && r->phase == PREPARED)
            g.change_ready = true;
        if (phase == ACCEPTED) {
            if (r->phase == DECIDED && set_phase(COMMITTED))
                activate();
            if (r->phase == COMMITTED)
                repeat();
        }
    } else if (phase == COMMITTED && r->phase == ACCEPTED) {
        if (set_phase(COMMITTED))
            g.change_send = false;
    } else if (phase == ABORTED && r->phase == PREPARED) {
        rollback(false);
    } else if (phase == DECIDED) {
        if (r->phase == STANDBY) {
            // A short press may have just woken the M05/M06 radio. Permit
            // completion until an actual handshake with another peer begins.
            if (memcmp(&g.nv, &r->before, sizeof g.nv) || g.pair.stage ||
                (g.pair.seeking && (!g.standalone || r->kind != CHANGE_PAIR)))
                return;
            if (!set_phase(PREPARED))
                return;
            if (!persist(&r->next)) {
                rollback(true);
                return;
            }
            g.change_start = g.now;
            g.linked = g.synced = false;
        }
        if ((r->phase == PREPARED || r->phase == STANDBY) && set_phase(ACCEPTED))
            activate();
        if (r->phase == ACCEPTED)
            repeat();
    }
}

bool change_tick(void)
{
    ChangeRecord *r = &g.change;
    if (g.rollback_phase) {
        if (due(g.rollback_at))
            rollback(g.rollback_phase == STANDBY);
        return false;
    }
    if (r->phase == PREPARED) {
        if (r->leader && g.change_ready && (r->kind == CHANGE_PAIR || g.change_reply)) {
            if (set_phase(DECIDED))
                repeat();
            else
                rollback(false);
        } else if (age(g.change_start) >= (r->kind == CHANGE_PAIR ? 30000u : 1800u)) {
            rollback(!r->leader);
        }
    }
    if (!g.change_send || g.busy || !g.radio_on || !due(g.change_at))
        return false;
    uint8_t msg[28];
    memcpy(msg, r->next.peer, 6);
    msg[6] = r->kind;
    msg[7] = r->phase;
    wr32(msg + 8, r->id);
    tag(g.mac, msg, msg + 12);
    g.change_at = g.now + (age(g.change_start) < 2000 ? 40 : 500);
    if (!air(CHANGE, 0, msg, sizeof msg))
        return false;
    // Continue acknowledging through a brief outage before sleeping in M05/M06.
    unsigned tail = r->phase == ACCEPTED ? 30000 : 600;
    if (!change_pending() && age(g.change_start) >= tail)
        g.change_send = false;
    return true;
}
