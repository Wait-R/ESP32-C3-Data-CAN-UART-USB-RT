// Deterministic clock, two separate flash chips and the production wired/radio state machines.
#define main original_main
#include "nodes.c"
#undef main

static uint64_t u64(const uint8_t *p)
{
    return rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

static uint8_t *page(unsigned remote, unsigned kind, uint32_t before)
{
    uint8_t req[6] = {remote, kind};
    wr32(req + 2, before);
    cmd(HISTORY, req, sizeof req, 0);
    uint8_t *p = A.data + 15;
    assert(p[0] == 1 && p[1] == kind && p[2] <= 8);
    assert(A.n == 27u + (kind == 4 ? 160u : 32u) * p[2]);
    if (kind != HIST_LIFE)
        for (unsigned i = 0; i < p[2]; ++i) {
            uint8_t *r = p + 8 + i * 32;
            assert(rd32(r) && rd32(r + 28) == checksum(r, 28));
        }
    return p;
}

static uint8_t *lifetime(void)
{
    uint8_t *p = page(0, HIST_LIFE, 0);
    assert(p[2] == 1 && !rd32(p + 4));
    return p + 8;
}

static void counters(void)
{
    fresh_pair();
    online = 1;
    g.rx = UINT32_MAX - 2;
    g.tx = 99;
    g.stats.retries = 5;
    c3_can_complete(1, now);
    c3_can_complete(-1, now);
    c3_can_fault(C3_CAN_BUS_OFF, 7, now);
    c3_temperature(1320, now);
    run(1100);
    g.rx += 14;
    g.tx += 33;
    c3_temperature(0, now);
    c3_temperature(0, now);
    c3_temperature(1320, now);
    c3_temperature_fault(now);
    enter();
    cmd(CLEAR, NULL, 0, 0);
    uint8_t *p = lifetime();
    assert(!g.rx && !g.tx && !g.stats.errors);
    assert(rd32(p+4) == 1 && rd16(p+8) == 250 && u64(p+16) >= 1);
    assert(u64(p+24) == UINT32_MAX + UINT64_C(12) && u64(p+32) == 132);
    assert(u64(p+48) == 5 && u64(p+88) == 1 && u64(p+96) == 1 && u64(p+104) == 7);
    assert(u64(p+144) == 2);
    uint8_t reset = 1;
    cmd(RESET, &reset, 1, 0);
    assert(A.reboot);
    boot(0);
    enter();
    p = lifetime();
    assert(rd32(p+4) == 2 && u64(p+24) == UINT32_MAX + UINT64_C(12));
    assert(u64(p+48) == 5 && u64(p+96) == 1 && rd16(p+8) == 250);
    p = page(0, HIST_EVENT, 0);
    bool factory_seen = false, clear_seen = false;
    for (unsigned i = 0; i < p[2]; ++i) {
        factory_seen |= p[20+i*32] == HIST_FACTORY;
        clear_seen |= p[20+i*32] == HIST_CLEAR;
    }
    assert(factory_seen && clear_seen);
    puts("PASS 64-bit deltas, counter wrap, NTC episodes, CLEAR and factory preserve lifetime");
}

static void curves(void)
{
    fresh_pair();
    online = 1;
    // Advance the clock without adding any imaginary temperature or RSSI samples.
    for (unsigned i = 0; i < 300; ++i) {
        now += 1000;
        g.now = now;
        g.nv.bound = g.radio_on = true;
        g.linked = g.synced = i < 225;
        g.rssi = i < 150 ? -50 : -80;
        if (i == 0)
            c3_temperature(1320, now);
        if (i == 1)
            c3_temperature(1000, now);
        if (i == 2)
            c3_temperature(3300, now);
        if (i == 225)
            ++g.stats.disconnects;
        if (i == 240)
            g.stats.retries += 5;
        history_tick();
    }
    uint8_t buf[HISTORY_PAGE];
    unsigned n;
    assert(!history_read(HIST_TREND, 0, buf, &n) && n == 40 && buf[3] == 1);
    uint8_t *p = buf+8;
    assert(rd32(p+8) == 300 && rd16(p+26) == 300);
    assert(rd16(p+14) == 250 && rd16(p+16) > 250 && rd16(p+12) == (250+rd16(p+16))/2);
    assert((int8_t)p[18] == -60 && (int8_t)p[19] == -80 && (int8_t)p[20] == -50);
    assert(p[21] == 75 && rd16(p+22) == 5 && rd16(p+24) == 1);
    g.standalone = true;
    g.radio_on = false;
    g.now = now += 300000;
    history_tick();
    assert(!history_read(HIST_TREND, 0, buf, &n) && n == 72);
    assert((int16_t)rd16(p+12) == INT16_MIN && !p[18] && p[21] == 255);
    assert(!history_read(HIST_LIFE, 0, buf, &n));
    assert(u64(p+112) == 225 && u64(p+120) == 300 && u64(p+16) == 600);
    puts("PASS paired RSSI range, 75 percent uptime, retries, invalid sensor and RF-off gaps");
}

static void storms(void)
{
    fresh_pair();
    online = 1;
    cfg_now.mode = 6;
    cfg_now.can = 125000;
    cfg_now.listen = true;
    apply_hw();
    for (unsigned i = 0; i < 10000; ++i) {
        c3_can_fault(C3_CAN_NO_ACK, 2, ++now);
        c3_can_complete(-1, now);
        c3_tick(now);
    }
    assert(A.log_writes <= 3);
    c3_can_recovered(now);
    c3_can_rx_lost(9, now);
    enter();
    uint8_t *p = page(0, HIST_CAN, 0);
    assert(p[2] == 4 && p[3] == 1);
    unsigned seen = 0;
    for (unsigned i = 0; i < 4; ++i) {
        uint8_t *b = p+8+i*32;
        assert(b[13] == 6 && (b[14] & 8) && rd32(b+24) == 125000);
        unsigned c = rd32(b+20);
        if (b[12] == 19 && c == 20000) seen |= 1;
        if (b[12] == 25 && c == 10000) seen |= 2;
        if (b[12] == 31 && c == 1) seen |= 4;
        if (b[12] == 32 && c == 9) seen |= 8;
    }
    assert(seen == 15);
    p = lifetime();
    assert(u64(p+96) == 10000 && u64(p+128) == 9);
    p = page(0, HIST_EVENT, 0);
    for (unsigned i = 0; i < p[2]; ++i)
        assert(p[20+32*i] < 19 || p[20+32*i] == HIST_BOOT);
    puts("PASS 30,000 CAN faults coalesced, exact counters, bitrate, listen, recovery and RX loss");
}

static void remote_history(void)
{
    fresh_pair();
    assert(pair_start());
    run(4000);
    assert(g.synced);
    uint8_t req[6] = {1, HIST_EVENT};
    command(C3_USB, HISTORY, 9, req, 6);
    assert(!g.req_n && !g.answer_n);
    enter();
    pick(1);
    for (unsigned i = 0; i < 13; ++i)
        history_event(SAVED, 1);
    pick(0);
    uint8_t *p = page(1, HIST_EVENT, 0);
    uint32_t next = rd32(p+4);
    assert(p[2] == 8 && next && next == rd32(p+8+7*32));
    assert(p[20] == SAVED && p[20+7*32] == SAVED);
    pick(1);
    history_event(BOUND, 1);
    pick(0);
    p = page(1, HIST_EVENT, next);
    assert(p[2] >= 5 && rd32(p+8) == next-1 && p[20] == SAVED);
    req[0] = 2;
    cmd(HISTORY, req, 6, 1);
    req[0] = 1;
    cmd(HISTORY, req, 5, 1);
    req[1] = 5;
    cmd(HISTORY, req, 6, 1);
    req[1] = HIST_LIFE;
    req[2] = 1;
    cmd(HISTORY, req, 6, 1);
    req[2] = 0;
    A.n = 0;
    disconnected = true;
    command(C3_USB, HISTORY, 341, req, 6);
    assert(g.req_n == 6);
    uint8_t fake[400] = {HISTORY, 0, 1, HIST_LIFE, 1};
    remote_reply(g.rpc, fake, sizeof fake);
    assert(g.req_n && !g.answer_n);
    run(1020);
    assert(A.n == 19 && A.data[9] == (HISTORY|128) && A.data[14] == 4 && !g.req_n);
    puts("PASS two-node full page, exclusive cursor, session checks and no local fallback on RPC timeout");
}

static void degradation(void)
{
    fresh_pair();
    online = 1;
    C3Hal old = hal;
    old.trend = NULL;
    uint8_t mac[6];
    memcpy(mac, g.mac, 6);
    A.powered = false;
    c3_init(&old, mac, now);
    g.rx = 42;
    unsigned saved = A.log_writes;
    enter();
    uint8_t *p = page(0, HIST_EVENT, 0);
    assert(!p[2] && !p[3]);
    p = page(0, HIST_LIFE, 0);
    assert(!p[3] && u64(p+8+24) == 42 && saved == A.log_writes);
    leave();
    boot(0);
    A.fail_history = true;
    g.rx = 999;
    run(1200);
    assert(g.history.fault && !c3_paused());
    A.fail_history = false;
    run(6100);
    assert(!g.history.backoff);
    run(55000);
    boot(0);
    enter();
    p = lifetime();
    assert(u64(p+24) == 999);
    // Cross the 32-bit millisecond wrap, followed by a torn checkpoint.
    uint64_t seconds = u64(p+16);
    for (unsigned i = 0; i < 4300; ++i) {
        g.now = now += 1000000;
        history_tick();
    }
    p = lifetime();
    assert(u64(p+16) >= seconds + 4300000);
    seconds = u64(p+16);
    g.rx = 900;
    A.fail_history = true;
    g.now = now += 61000;
    history_tick();
    A.fail_history = false;
    boot(0);
    enter();
    p = lifetime();
    assert(u64(p+16) <= seconds && u64(p+24) == 999);
    puts("PASS legacy table fallback, journal retry, checkpoint power cut and 49-day clock wrap");
}

// M05: drive the full core with a 921600 8N1-equivalent byte schedule for one window.
// This verifies scheduling/queues only, not the real flash chip's erase latency.
static void stream(void)
{
    fresh_pair();
    online = 1;
    cfg_now.mode = 5;
    cfg_now.baud = 921600;
    apply_hw();
    uint8_t payload[93];
    unsigned total = 0;
    for (unsigned i = 0; i < 306000; ++i) {
        unsigned n = (i + 1) * 9216 / 100 - i * 9216 / 100;
        memset(payload, 1 + i % 100, n);
        c3_input(C3_USB, payload, n, ++now);
        c3_tick(now);
        assert(A.n == n && A.port == C3_UART && !memcmp(A.data, payload, n));
        A.n = 0;
        total += n;
    }
    assert(g.rx == total && g.tx == total && !g.stats.drops && A.log_writes <= 10);
    enter();
    uint8_t *p = lifetime();
    assert(u64(p+24) == total && u64(p+32) == total);
    assert(page(0, HIST_TREND, 0)[2] > 0);
    printf("PASS M05 loaded for 306 s, %u bytes ordered, %u diagnostic writes (simulated)\n",
           total, A.log_writes);
}

static void recovery_events(void)
{
    fresh_pair();
    assert(pair_start());
    run(4000);
    disconnected = true;
    run(2200);
    assert(g.link_timed_out && !g.linked);
    disconnected = false;
    run(1100);
    assert(g.synced && !g.link_timed_out);
    enter();
    uint8_t *p = page(0, HIST_EVENT, 0);
    bool down = false, up = false;
    for (unsigned i = 0; i < p[2]; ++i) {
        uint8_t *r = p + 8 + 32*i;
        if (r[12] == DISCONNECTED) down = up && (int8_t)r[18] == -53;
        if (r[12] == RECOVERED) up = (int8_t)r[18] == -53;
    }
    assert(up && down);
    leave();
    run(11000);
    enter(); // persist ordinary counters
    leave();
    boot(0);
    run(2200);
    assert(g.stats.disconnects && g.synced);
    enter();
    p = page(0, HIST_EVENT, 0);
    for (unsigned i = 0; i < p[2]; ++i) {
        uint8_t *r = p + 8 + 32*i;
        if (rd32(r+4) == g.history.boot)
            assert(r[12] != RECOVERED);
    }
    puts("PASS offline/recovery pair and no false recovery from previous NVS disconnects");
}

int main(void)
{
    recovery_events();
    stream();
    counters();
    curves();
    storms();
    remote_history();
    degradation();
    return 0;
}
