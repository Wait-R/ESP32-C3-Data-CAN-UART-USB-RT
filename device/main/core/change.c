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

// Clear the stored result for unbind/factory reset, or to undo a failed staging persist.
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

// An ordinary transaction can move both participants to a radio-off
// route. Keep a recovery path until the participant has seen COMMITTED.
// A lost receipt must not strand a COMMITTED coordinator after M05/M06 sleeps.
static bool local_target(const ChangeRecord *r)
{
    return r->kind == CHANGE_CONFIG && (r->next.cfg.mode == 5 || r->next.cfg.mode == 6);
}

static bool confirming(const ChangeRecord *r)
{
    return local_target(r) && (r->phase == ACCEPTED || (r->phase == COMMITTED && r->receipt_due));
}

static void arm_receipt(void)
{
    g.receipt_retry = confirming(&g.change);
    g.receipt_at = g.now + 30000;
}

static void finish_receipt(void)
{
    ChangeRecord done = g.change;
    done.receipt_due = 0;
    if (write_record(&done))
        g.change_send = g.receipt_retry = false;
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
    // Check the canonical write *before* advertising readiness. The old RAM
    // configuration stays visible while the RPC is pending; activate() installs
    // the next one and synchronizes CAN.
    if (!persist(&r.next)) {
        if (!change_reset()) {
            g.rollback_phase = ABORTED;
            g.rollback_at = g.now + 500;
        }
        return false;
    }
    if (kind == CHANGE_CONFIG)
        g.nv = r.before;
    if (!leader)
        repeat();
    return true;
}

// The journal belongs to one link. Ordinary config and password writes can
// legitimately be newer than its snapshots, even after a power cycle.
static bool same_binding(const Settings *a, const Settings *b)
{
    return a->version == b->version && a->bound == b->bound && a->cfg.enc == b->cfg.enc &&
           !memcmp(a->peer, b->peer, sizeof a->peer) && !memcmp(a->lmk, b->lmk, sizeof a->lmk);
}

void change_restore(void)
{
    ChangeRecord r;
    if (!g.h->load(2, &r, sizeof r) || r.crc != checksum(&r, offsetof(ChangeRecord, crc)) ||
        !r.id || (r.kind != CHANGE_PAIR && r.kind != CHANGE_CONFIG))
        return;
    // A missing or invalid config falls back to defaults, not a saved identity.
    if (g.nv.crc != checksum(&g.nv, offsetof(Settings, crc)))
        return;
    if (r.phase == ACCEPTED || r.phase == COMMITTED) {
        if (!same_binding(&g.nv, &r.next))
            return;
        r.next = g.nv;
    } else if (r.phase == STANDBY || memcmp(&g.nv, &r.next, sizeof g.nv)) {
        // A reset between rollback writes can leave PREPARED on disk even
        // after the participant resumes serving (and editing) the old link.
        // Retain the decision without voting again on a later restart.
        if (r.leader || (r.phase != PREPARED && r.phase != STANDBY) ||
            !same_binding(&g.nv, &r.before))
            return;
        r.phase = STANDBY;
    }
    g.change = r;
    g.change_start = g.now;
    arm_receipt();
    if (r.phase == PREPARED && r.kind == CHANGE_CONFIG)
        g.nv = r.before;
    if (r.phase == PREPARED && r.leader) {
        g.rollback_phase = ABORTED;
        g.rollback_at = g.now;
    }
    if (r.phase == DECIDED || confirming(&r) ||
        (!r.leader && (r.phase == PREPARED || r.phase == ACCEPTED)))
        repeat();
}

static bool set_phase(unsigned phase)
{
    ChangeRecord r = g.change;
    r.phase = phase;
    r.receipt_due = phase == COMMITTED && r.leader && local_target(&r);
    if (phase == ACCEPTED || phase == COMMITTED)
        memset(&r.before, 0, sizeof r.before);
    return write_record(&r);
}

// Preserve edits made while the participant was serving its old binding.
// A dual configuration transaction can also contain new settings: apply its changes
// only where the user has not since edited that field. Route and temperature
// limits are groups so a merge cannot produce an invalid combination.
static bool prepare_late_decision(void)
{
    ChangeRecord r = g.change;
    const C3Config *before = &r.before.cfg;
    const C3Config *now = &g.nv.cfg;
    C3Config *next = &r.next.cfg;
    if (memcmp(now->name, before->name, sizeof now->name))
        memcpy(next->name, now->name, sizeof next->name);
    if (now->mode != before->mode || now->usb_end != before->usb_end) {
        next->mode = now->mode;
        next->usb_end = now->usb_end;
    }
    if (now->warn != before->warn || now->protect != before->protect ||
        now->resume != before->resume) {
        next->warn = now->warn;
        next->protect = now->protect;
        next->resume = now->resume;
    }
#define KEEP_EDIT(field) if (now->field != before->field) next->field = now->field
    KEEP_EDIT(bits);
    KEEP_EDIT(stop);
    KEEP_EDIT(parity);
    KEEP_EDIT(listen);
    KEEP_EDIT(packet);
    KEEP_EDIT(radio);
    KEEP_EDIT(reliable);
    KEEP_EDIT(led);
    KEEP_EDIT(baud);
    KEEP_EDIT(can);
    KEEP_EDIT(resistor);
#undef KEEP_EDIT
    r.next.locked = g.nv.locked;
    memcpy(r.next.salt, g.nv.salt, sizeof r.next.salt);
    memcpy(r.next.hash, g.nv.hash, sizeof r.next.hash);
    r.next.crc = checksum(&r.next, offsetof(Settings, crc));
    // Publish both updated snapshots before overwriting config. A reset or
    // failed write can now roll back without reverting the user's edits.
    r.before = g.nv;
    r.phase = PREPARED;
    return write_record(&r);
}

static void activate(void)
{
    g.nv = g.change.next;
    g.change_start = g.now;
    arm_receipt();
    if (g.change.kind == CHANGE_PAIR)
        pair_finish(true);
    else {
        if (g.h->sync_can)
            g.h->sync_can(&cfg_now);
        event(SAVED);
        if (!g.guest && !g.host) {
            purge(true);
            g.local_release = false;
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
    // Block new decisions until both rollback writes have landed.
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
        if (phase == COMMITTED && r->phase == COMMITTED && r->receipt_due)
            finish_receipt();
        if (phase == PREPARED && r->phase == PREPARED)
            g.change_ready = true;
        if (phase == ACCEPTED) {
            if (r->phase == DECIDED && set_phase(COMMITTED))
                activate();
            if (r->phase == COMMITTED)
                repeat();
        }
    } else if (phase == COMMITTED && (r->phase == ACCEPTED || r->phase == COMMITTED)) {
        if (r->phase == ACCEPTED && !set_phase(COMMITTED))
            return;
        if (local_target(r))
            repeat();
        else
            g.change_send = false;
    } else if (phase == ABORTED) {
        if (r->phase == PREPARED)
            rollback(false);
        else if (r->phase == STANDBY)
            set_phase(ABORTED);
    } else if (phase == DECIDED) {
        if (r->phase == STANDBY) {
            // A short press may have just woken the M05/M06 radio. Permit
            // completion until an actual handshake with another peer begins.
            if (!same_binding(&g.nv, &r->before) || g.pair.stage ||
                (g.pair.seeking && !g.standalone))
                return;
            if (!prepare_late_decision())
                return;
            if (!persist(&r->next)) {
                rollback(true);
                return;
            }
            // In local modes the short press woke RF for this replay. Do
            // not continue looking for a different peer after accepting it.
            if (g.standalone && g.pair.seeking)
                memset(&g.pair, 0, sizeof g.pair);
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
    // Silence cannot distinguish a sleeping peer from a lost final echo.
    // Never keep waking a local route forever. The actual decision (DECIDED)
    // remains retryable. An ACCEPTED participant can resume on a manual wake.
    if (confirming(r) && g.receipt_retry && age(g.change_start) >= 90000) {
        g.receipt_retry = g.change_send = false;
        if (r->leader)
            finish_receipt();
    }
    if (!g.change_send && confirming(r) && g.receipt_retry && due(g.receipt_at)) {
        // After a long outage, the wider coordinator window overlaps the
        // shorter participant cycle regardless of clock alignment.
        g.receipt_at = g.now + (r->leader ? 5000 : 1000);
        g.change_at = g.now;
        g.change_send = true;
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
    if (confirming(r)) {
        if (!g.receipt_retry || due(g.receipt_at)) {
            g.change_send = false;
            g.receipt_at = g.now + (r->leader ? 30000 : 3000);
        }
    } else {
        unsigned tail = r->phase == ACCEPTED ? 30000 : 600;
        if (!change_pending() && age(g.change_start) >= tail)
            g.change_send = false;
    }
    return true;
}
