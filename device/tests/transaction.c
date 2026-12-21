// Ordinary two-device controls and generation barriers against the production core.
#define main protocol_main
#include "nodes.c"
#undef main

static uint8_t settings[2 * CFG];

static void connected(void)
{
    fresh_pair();
    assert(pair_start());
    run(4200);
    check_binding();
}

static void prepare(unsigned mode)
{
    connected();
    enter();
    cmd(READ, NULL, 0, 0);
    assert(A.n == 19 + 2 * SNAP);
    memcpy(settings, A.data + 15, CFG);
    memcpy(settings + CFG, A.data + 15 + SNAP, CFG);
    settings[24] = settings[CFG + 24] = mode;
    settings[25] = 1;
    settings[CFG + 25] = 0;
    settings[CFG + 26] = 7;
}

static void submit(void)
{
    A.n = 0;
    unsigned n = management_frame(host, APPLY, 35, settings, sizeof settings);
    c3_input(C3_USB, host, n, now);
}

static void check_result(unsigned mode)
{
    assert(cfg_now.mode == mode && B.node.nv.cfg.mode == mode);
    assert(!c3_paused() && !B.node.guest && !B.node.delayed && !B.node.fault);
    assert(B.node.uart7 == (mode != 1));
    assert(!change_pending());
    if (mode == 5 || mode == 6) {
        assert(!A.powered && !B.powered && g.standalone && B.node.standalone);
    } else {
        assert(g.synced && B.node.synced && g.compatible && B.node.compatible);
        assert(!g.route_mismatch && !B.node.route_mismatch);
    }
}

static void failures(unsigned mode)
{
    for (unsigned fault = 0; fault < 8; ++fault) {
        prepare(mode);
        if (fault < 2)
            fail_guard = fault;
        else if (fault < 4)
            fail_config = fault - 2;
        else if (fault < 6)
            blackhole = fault == 4 ? REQUEST : RESPONSE;
        else
            cut_at_write = fault - 6;
        submit();
        run(1200);
        assert(A.n == 19 && A.data[14] == (fault < 4 ? 7 + fault % 2 : 4));
        assert(fail_guard == -1 && fail_config == -1 && cut_at_write == -1);
        assert(cfg_now.mode == 1 && B.node.nv.cfg.mode == 1);
        disconnected = false;
        blackhole = 0;
        leave();
        run(3000);
        check_result(1);
        boot(0);
        boot(1);
        run(3000);
        check_result(1);
    }
}

// Reset both units while the replacement is in flight. The only legal
// boundary for retaining the replacement is a durable coordinator decision.
static void power_cut(unsigned mode)
{
    bool before = false, after = false;
    for (unsigned tick = 0; tick < 12; ++tick) {
        prepare(mode);
        submit();
        run(tick);
        bool decided = g.change.phase == DECIDED || g.change.phase == COMMITTED;
        before |= !decided;
        after |= decided;
        boot(0);
        boot(1);
        run(4500);
        check_result(decided ? mode : 1);
    }
    assert(before && after);
}

// Selectively lose the decision or its receipt, then interrupt both radios
// past the normal local-mode grace period. Neither unit has to be re-paired.
static void late_decision(unsigned mode)
{
    for (unsigned receipt = 0; receipt < 2; ++receipt) {
        prepare(mode);
        drop_decision = !receipt;
        drop_accepted = receipt;
        submit();
        run(1200);
        assert(A.n == 19 && A.data[14] == 4 && g.change.phase == DECIDED);
        disconnected = true;
        drop_accepted = drop_decision = false;
        leave();
        run(65000);
        assert(g.change.phase == DECIDED);
        assert(B.node.change.phase == (receipt ? ACCEPTED : STANDBY));
        disconnected = false;
        run(4500);
        check_result(mode);
        boot(0);
        boot(1);
        run(3000);
        check_result(mode);
    }
}

static unsigned terminal_drops;

static bool suppress_terminal(const uint8_t *p, size_t n, bool broadcast)
{
    if (n == HEAD + 28 && p[3] == CHANGE && p[HEAD + 7] == COMMITTED && terminal_drops) {
        --terminal_drops;
        drop_kind = CHANGE;
    }
    return send_air(p, n, broadcast);
}

static void terminal_receipt(void)
{
    C3Hal muted = hal;
    muted.send = suppress_terminal;
    for (unsigned i = 0; i < 2; ++i) {
        prepare(6);
        terminal_drops = i ? 10000 : 1;
        pick(1);
        g.h = &muted; // Only the participant's last acknowledgement is lost.
        pick(0);
        cmd(APPLY, settings, sizeof settings, 0);
        assert(g.change.phase == COMMITTED && B.node.change.phase == COMMITTED);
        assert(g.change.receipt_due == i);
        leave();
        run(i ? 96000 : 2000);
        check_result(6);
        assert(!g.change.receipt_due);
        unsigned a = A.starts, b = B.starts;
        run(40000);
        boot(0);
        boot(1);
        run(35000);
        check_result(6);
        assert(A.starts == a && B.starts == b);
    }
    prepare(5);
    drop_accepted = true;
    submit();
    run(1200);
    assert(g.change.phase == DECIDED && B.node.change.phase == ACCEPTED);
    disconnected = true;
    drop_accepted = false;
    leave();
    run(96000);
    assert(A.powered && !B.powered);
    disconnected = false;
    // An unresolved participant wakes on reboot. The coordinator still owns
    // the original decision, so no new settings or replacement peer are needed.
    boot(1);
    run(4300);
    check_result(5);
}

static void unbind_guest(unsigned mode)
{
    prepare(mode);
    cmd(APPLY, settings, sizeof settings, 0);
    pick(1);
    assert(g.guest && !g.uart7);
    c3_key(false, 5500, now);
    assert(!g.guest && !g.nv.bound && c3_paused());
    run(1000);
    pick(1);
    assert(!c3_paused() && cfg_now.mode == mode && g.uart7);
    assert(g.standalone == (mode >= 5) && B.powered == (mode < 5));
}

static void delayed_packets(void)
{
    connected();
    A.n = B.n = 0;
    g.last_heart = now - 1000;
    run(1);
    assert(A.air[3] == HEART);
    uint8_t heart[HEAD];
    memcpy(heart, A.air, HEAD);
    input(0, "OLD");
    for (int i = 0; i < 10 && A.air[3] != DATA; ++i)
        run(1);
    assert(A.air[3] == DATA);
    uint8_t data[HEAD + 4];
    memcpy(data, A.air, sizeof data);
    run(4);
    assert(B.n == 3 && !memcmp(B.data, "OLD", 3));
    enter();
    leave();
    pick(1);
    uint32_t seen = g.seen, contact = g.contact;
    assert(rd32(data + 4) != seen && rd32(data + 8) == g.epoch);
    c3_receive(A.node.mac, data, sizeof data, -55, now);
    c3_receive(A.node.mac, heart, sizeof heart, -55, now);
    assert(g.epoch_probe && seen == g.seen && contact == g.contact);
    uint32_t challenge = g.epoch_probe;
    heart[3] = EPOCH_ECHO;
    wr32(heart + 12, challenge + 1);
    c3_receive(A.node.mac, heart, sizeof heart, -55, now);
    c3_receive(A.node.mac, data, sizeof data, -55, now);
    assert(g.epoch_probe == challenge && seen == g.seen && contact == g.contact);
    drop_kind = EPOCH_ECHO;
    run(400);
    pick(1);
    assert(!drop_kind && !B.n && !g.epoch_probe && g.seen == seen);
    wr32(heart + 12, challenge);
    c3_receive(A.node.mac, heart, sizeof heart, -55, now);
    c3_receive(A.node.mac, data, sizeof data, -55, now);
    run(200);
    assert(!B.n && B.node.seen == seen);
    input(0, "NEW");
    run(100);
    assert(B.n == 3 && !memcmp(B.data, "NEW", 3));
    // Random epoch on a reboot need not increase. A lost challenge and
    // simultaneous restarts must not prevent fresh traffic or replay OLD.
    B.n = 0;
    boot(0);
    g.epoch = 1;
    drop_kind = EPOCH_PROBE;
    run(1300);
    assert(!drop_kind && B.node.seen == 1 && g.synced && B.node.synced);
    input(0, "OK");
    run(100);
    assert(B.n == 2 && !memcmp(B.data, "OK", 2));
}

int main(void)
{
    setbuf(stdout, NULL);
    failures(3);
    failures(6);
    puts("PASS dual M03/M06 configuration rollback on guard, settings, RPC and cut failures");
    power_cut(3);
    power_cut(6);
    puts("PASS ordinary configuration cut at every exchange, restart before and after decision");
    unbind_guest(3);
    unbind_guest(5);
    puts("PASS guest key unbind applies staged UART7 and local radio power state");
    delayed_packets();
    puts("PASS delayed old DATA, HEART and stale echo, lost challenge/echo and lower boot epoch");
    late_decision(3);
    late_decision(6);
    puts("PASS dual M03 and M06 restore delayed decisions or receipts after extended outage");
    terminal_receipt();
    puts("PASS bounded terminal receipt retry, committed cold RF-off and unresolved manual wake");
    return 0;
}
