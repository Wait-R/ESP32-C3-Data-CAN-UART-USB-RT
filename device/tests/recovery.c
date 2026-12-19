// Fault injection against the production core, with the same two virtual
// devices, deterministic time and NVS slots as the protocol tests.
#define main protocol_main
#include "nodes.c"
#undef main

static void ready(void)
{
    fresh_pair();
    assert(pair_start());
    run(4200);
    check_binding();
}

static void renew(void)
{
    assert(pair_start());
    pick(1);
    assert(pair_start());
    pick(0);
}

static void parameters(uint8_t *c)
{
    cmd(READ, NULL, 0, 0);
    assert(A.n == 19 + 2 * SNAP);
    memcpy(c, A.data + 15, CFG);
    memcpy(c + CFG, A.data + 15 + SNAP, CFG);
}

static void rollback_tests(void)
{
    for (int i = 0; i < 6; i++) {
        ready();
        Settings old = g.nv;
        if (i < 2)
            fail_config = i;
        else if (i < 4)
            fail_guard = i - 2;
        else
            cut_at_write = 0;
        renew();
        if (i == 5) {
            for (int j = 0; j < 4000 && !disconnected; ++j)
                run(1);
            assert(disconnected);
            boot(0);
            boot(1);
        }
        run(36000);
        assert(fail_config == -1 && fail_guard == -1 && cut_at_write == -1);
        disconnected = false;
        run(4500);
        check_binding();
        assert(!memcmp(g.nv.lmk, old.lmk, 16));
        boot(0);
        boot(1);
        run(4200);
        check_binding();
        assert(!memcmp(g.nv.lmk, old.lmk, 16));
    }
    puts("PASS re-pair: either NVS slot fails on either board, first write interrupted, power cycle");
}

static void replay_tests(void)
{
    for (int i = 0; i < 2; ++i) {
        ready();
        Settings old = g.nv;
        drop_decision = !i;
        drop_accepted = i;
        renew();
        run(34500);
        assert(g.change.phase == DECIDED);
        assert(B.node.change.phase == (i ? ACCEPTED : STANDBY));
        boot(0);
        boot(1);
        run(300);
        drop_decision = drop_accepted = false;
        run(4300);
        check_binding();
        assert(!change_pending());
        assert(memcmp(old.lmk, g.nv.lmk, 16));
    }
    puts("PASS delayed commit and lost final receipt resume after both devices reboot");
}

static void interrupted_rollback(void)
{
    for (int reboot = 0; reboot < 2; ++reboot) {
        ready();
        Settings old = g.nv;
        // Previous firmware has only settings and stats. Missing journal is normal.
        A.nv_len[2] = B.nv_len[2] = 0;
        boot(0);
        boot(1);
        run(3800);
        check_binding();
        assert(!memcmp(&old, &g.nv, sizeof old));
        drop_decision = true;
        renew();
        run(4000);
        assert(B.node.change.phase == PREPARED && g.change.phase == DECIDED);
        // The old settings reach slot 0 but the STANDBY write fails.
        fail_guard = 1;
        for (unsigned t = 0; t < 32000 && fail_guard != -1; ++t)
            run(1);
        assert(fail_guard == -1 && B.node.change.phase == PREPARED);
        assert(!memcmp(B.node.nv.lmk, old.lmk, 16));
        if (reboot)
            boot(1);
        drop_decision = false;
        run(4400);
        check_binding();
        assert(!memcmp(g.nv.lmk, B.node.nv.lmk, 16) && memcmp(old.lmk, g.nv.lmk, 16));
        boot(0);
        boot(1);
        run(3000);
        check_binding();
    }
    puts("PASS legacy no-journal boot, interrupted rollback, delayed decision before and after reboot");
}

static void local_recovery(void)
{
    uint8_t c[2 * CFG];
    for (int i = 0; i < 2; i++) {
        ready();
        enter();
        parameters(c);
        c[24] = c[CFG+24] = 5 + i;
        cmd(APPLY, c, sizeof c, 0);
        leave();
        run(1000);
        assert(!A.powered && !B.powered);
        Settings old = g.nv;
        drop_decision = !i;
        drop_accepted = i;
        renew();
        run(34500);
        assert(g.change.phase == DECIDED && B.node.change.phase == (i ? ACCEPTED : STANDBY));
        boot(0);
        boot(1);
        run(300);
        assert(A.powered && B.powered == (bool)i);
        if (!i) {
            // The timed-out local participant sleeps until a user wakes it.
            pick(1);
            assert(pair_start());
        }
        drop_decision = drop_accepted = false;
        run(4200);
        assert(g.change.phase == COMMITTED && B.node.change.phase == COMMITTED);
        assert(!A.powered && !B.powered && !c3_paused());
        assert(memcmp(old.lmk, g.nv.lmk, 16) && !memcmp(g.nv.lmk, B.node.nv.lmk, 16));
        boot(0);
        boot(1);
        run(1000);
        assert(!A.powered && !B.powered && !memcmp(g.nv.lmk, B.node.nv.lmk, 16));
    }
    puts("PASS local M05/M06 delayed decision on manual wake, lost receipt on restart, RF sleeps again");
}

static void encryption_tests(void)
{
    uint8_t c[2 * CFG];
    for (int i = 0; i < 5; ++i) {
        ready();
        enter();
        parameters(c);
        c[33] = c[CFG+33] = 0;
        if (i == 0) {
            blackhole = RESPONSE;
            A.n = 0;
            unsigned len = frame(host, APPLY, 37, c, sizeof c);
            c3_input(C3_USB, host, len, now);
            run(1100);
            assert(A.n == 19 && A.data[14] == 4);
            blackhole = 0;
        } else if (i <= 2) {
            fail_config = i-1;
            cmd(APPLY, c, sizeof c, i == 1 ? 7 : 8);
        } else if (i == 3) {
            g.remote_v6 = false;
            cmd(APPLY, c, sizeof c, 9);
        } else {
            cmd(APPLY, c, sizeof c, 0);
        }
        leave();
        boot(0);
        boot(1);
        run(4500);
        assert(g.linked && B.node.linked && g.synced && B.node.synced);
        assert(g.nv.cfg.enc == (i < 4) && A.enc == B.enc && A.enc == (i < 4));
        assert(!change_pending());
        if (i == 4) {
            enter();
            parameters(c);
            c[33] = c[CFG+33] = 1;
            cmd(APPLY, c, sizeof c, 0);
            leave();
            run(1000);
            check_binding();
        }
    }
    puts("PASS dual encryption changes, lost response, mixed-version rejection, storage failures");
}

static void radio_tests(void)
{
    ready();
    fail_power = true;
    boot(0);
    assert(g.radio_fault && !g.radio_on);
    run(4000);
    check_binding();
    assert(!c3_paused());
    disconnected = true;
    fail_radio = true;
    for (int i = 0; i < 4000 && fail_radio; ++i)
        run(1);
    assert(!fail_radio && g.radio_fault && c3_paused());
    g.fault = true; // independent UART failure must survive radio recovery
    run(700);
    assert(g.fault && !g.radio_fault && c3_paused() && g.active_rate == 3);
    g.fault = false;
    disconnected = false;
    run(4500);
    assert(g.synced && g.compatible && !c3_paused());
    B.n = 0;
    input(0,"live");
    run(80);
    assert(B.n == 4 && !memcmp(B.data,"live",4));

    uint8_t c[2 * CFG];
    for (unsigned preset = 0; preset <= 3; ++preset) {
        enter();
        parameters(c);
        c[31] = c[CFG+31] = preset;
        cmd(APPLY, c, sizeof c, 0);
        leave();
        run(2200);
        enter();
        cmd(START, "\2", 1, 0);
        cmd(RADIO_STATUS,NULL,0,0);
        assert(A.n == 27);
        for (int pos = 15; pos <= 19; pos += 4) {
            assert(A.data[pos] == (preset ? preset : 1) && A.data[pos+1] == A.data[pos]);
            assert(A.data[pos+2] == 1 && A.data[pos+3] == preset);
        }
        cmd(STOP,NULL,0,0);
        leave();
    }
    force_balanced = true;
    configure_radio();
    enter();
    cmd(RADIO_STATUS,NULL,0,0);
    assert(A.n == 27 && A.data[15] == 2 && A.data[16] == 3 && A.data[17] == 9);
    leave();
    force_balanced = false;
    puts("PASS RF wake and automatic retry, wired fault retained, live rate on both ends, fallback");
}

int main(void)
{
    setbuf(stdout,NULL);
    rollback_tests();
    replay_tests();
    interrupted_rollback();
    local_recovery();
    encryption_tests();
    radio_tests();
    return 0;
}
