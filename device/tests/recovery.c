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

static void participant_cmd(unsigned op, const void *data, unsigned n)
{
    pick(1);
    B.n = 0;
    unsigned len = management_frame(host, op, 37, data, n);
    c3_input(C3_USB, host, len, now);
    run(160);
    assert(B.n >= 19 && B.data[9] == (op | 128) && !B.data[14]);
    assert(rd32(B.data + B.n - 4) == checksum(B.data + 8, B.n - 12));
}

static void delay_change(bool encryption, bool accepted)
{
    ready();
    drop_decision = !accepted;
    drop_accepted = accepted;
    if (encryption) {
        uint8_t c[2 * CFG];
        enter();
        parameters(c);
        c[33] = c[CFG + 33] = 0;
        // The remote baud rate should survive, but the newer LED and
        // temperature edits should win over this candidate.
        wr32(c + CFG + 40, 57600);
        c[CFG + 34] = 35;
        c[CFG + 35] = 78;
        c[CFG + 37] = 76;
        A.n = 0;
        unsigned n = management_frame(host, APPLY, 37, c, sizeof c);
        c3_input(C3_USB, host, n, now);
        run(1100);
        assert(A.n == 19 && A.data[14] == 4);
        leave();
        run(2400);
    } else {
        renew();
        run(34500);
    }
    assert(g.change.phase == DECIDED);
    assert(B.node.change.phase == (accepted ? ACCEPTED : STANDBY));
    disconnected = true;
    run(2400);
}

static void edits_during_recovery(void)
{
    for (unsigned i = 0; i < 5; ++i) {
        bool encryption = i == 2 || i == 3, accepted = i % 2;
        delay_change(encryption, accepted);
        participant_cmd(ENTER, key, sizeof key);
        participant_cmd(RADIO_STATUS, NULL, 0);
        assert(B.n == 23 && (B.data[17] & 0x30) == 0x20);
        participant_cmd(READ, NULL, 0);
        uint8_t c[CFG];
        assert(B.n == 19 + SNAP);
        memcpy(c, B.data + 15, CFG);
        memcpy(c, "New name", 9);
        c[34] = 23;
        c[35] = 70;
        c[37] = 65;
        participant_cmd(APPLY, c, CFG);
        participant_cmd(PASSWORD, "test", 4);
        participant_cmd(LEAVE, NULL, 0);
        Settings edited = B.node.nv;
        assert(edited.cfg.led == 23 && edited.locked);
        // Retry a late decision in place and a lost ACCEPTED after rebooting
        // only the participant. Also exercise both restarts for encryption.
        if (accepted || encryption) {
            if (encryption)
                boot(0);
            boot(1);
            run(200);
            assert(B.node.change.phase == (accepted ? ACCEPTED : STANDBY));
        }
        drop_decision = drop_accepted = disconnected = false;
        if (i == 4) {
            // First replay without a reboot. A failed config write rolls back
            // to the edited values, even if power fails before the next retry.
            fail_config = 1;
            for (int t = 0; t < 1500 && fail_config != -1; ++t)
                run(1);
            assert(fail_config == -1 && B.node.change.phase == STANDBY);
            assert(!memcmp(&edited, &B.node.nv, sizeof edited));
            boot(1);
        }
        run(4300);
        for (int reboot = 0; reboot < 2; ++reboot) {
            assert(g.change.phase == COMMITTED && B.node.change.phase == COMMITTED);
            assert(g.synced && B.node.synced && !c3_paused());
            assert(A.enc == !encryption && B.enc == A.enc);
            assert(!memcmp(g.nv.lmk, B.node.nv.lmk, sizeof g.nv.lmk));
            const Settings *s = &B.node.nv;
            assert(s->locked && !memcmp(s->hash, edited.hash, sizeof s->hash));
            assert(!memcmp(s->salt, edited.salt, sizeof s->salt));
            assert(!strcmp(s->cfg.name, "New name") && s->cfg.led == 23);
            assert(s->cfg.warn == 70 && s->cfg.resume == 65);
            assert(s->cfg.baud == (encryption ? 57600u : 115200u));
            B.n = 0;
            input(0, "ABC");
            run(100);
            assert(B.n == 3 && !memcmp(B.data, "ABC", 3));
            if (!reboot) {
                boot(0);
                boot(1);
                run(3200);
            }
        }
    }
    puts("PASS late decisions and lost receipts retain newer edits, password, and staged fields");
}

static void receipt_ownership(void)
{
    delay_change(false, true);
    drop_accepted = disconnected = false;
    for (unsigned t = 0; t < 2000 && g.change.phase != COMMITTED; ++t)
        run(1);
    assert(g.change.phase == COMMITTED && B.node.change.phase == ACCEPTED);
    disconnected = true; // the last COMMITTED has not gone out yet
    run(2500);
    enter();
    cmd(READ, NULL, 0, 0);
    uint8_t c[CFG];
    memcpy(c, A.data + 15, CFG);
    c[34] = 67;
    cmd(APPLY, c, CFG, 0);
    leave();
    boot(0);
    boot(1);
    disconnected = false;
    run(4200);
    check_binding();
    assert(g.nv.cfg.led == 67 && B.node.change.phase == COMMITTED);

    delay_change(false, false);
    participant_cmd(ENTER, key, sizeof key);
    participant_cmd(UNPAIR, NULL, 0);
    participant_cmd(LEAVE, NULL, 0);
    boot(1);
    drop_decision = disconnected = false;
    run(3500);
    assert(!B.node.nv.bound && !B.node.change.phase);
    puts("PASS committed peer can confirm after an edit, explicit unbind discards old decisions");
}

static void passive_retry_window(void)
{
    // The old passive timer expired between OFFER and INVITE at 28.5/28.6 s.
    for (unsigned delay = 28000; delay <= 29000; delay += 100)
        for (unsigned i = 0; i < 2; ++i) {
            fresh_pair();
            pick(i);
            assert(pair_start());
            run(400);
            boot(i);
            // Both nodes are idle and unbound until the next local press.
            now += delay - 401;
            run(1);
            pick(i);
            assert(pair_start());
            run(4200);
            check_binding();
        }
    fresh_pair();
    blackhole = OFFER;
    renew();
    run(29999);
    assert(g.pair.seeking && B.node.pair.seeking);
    run(1);
    assert(!g.pair.seeking && !B.node.pair.seeking && !g.nv.bound && !B.node.nv.bound);
    blackhole = 0;
    puts("PASS repeat discovery 28.0-29.0 s in both MAC orders, active deadline stays at 30 s");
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
        if (reboot) {
            boot(1);
            assert(g.change.phase == STANDBY);
            C3Config edited = cfg_now;
            edited.led = 23;
            assert(save_config(&edited));
            // The guard still says PREPARED because its rollback write failed.
            boot(1);
            assert(g.change.phase == STANDBY && cfg_now.led == 23);
        }
        drop_decision = false;
        run(4400);
        check_binding();
        assert(!memcmp(g.nv.lmk, B.node.nv.lmk, 16) && memcmp(old.lmk, g.nv.lmk, 16));
        boot(0);
        boot(1);
        run(3000);
        check_binding();
        assert(B.node.nv.cfg.led == (reboot ? 23 : 20));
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
            unsigned len = management_frame(host, APPLY, 37, c, sizeof c);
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
    edits_during_recovery();
    receipt_ownership();
    passive_retry_window();
    interrupted_rollback();
    local_recovery();
    encryption_tests();
    radio_tests();
    return 0;
}
