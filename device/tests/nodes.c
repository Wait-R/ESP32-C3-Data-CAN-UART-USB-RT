#include "internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>

// 2.0.6 persistent slots. The thermal latch must not resize or repurpose them.
_Static_assert(sizeof(Settings) == 132 && sizeof(Stats) == 64 && sizeof(ChangeRecord) == 276,
               "Legacy NVS layouts changed");

typedef struct {
    Node node;
    unsigned n, port, count;
    uint8_t data[65536], nv[C3_STORAGE_COUNT][384], air[C3_MTU];
    unsigned nv_len[C3_STORAGE_COUNT], size;
    bool fail_thermal;
    unsigned thermal_writes;
    uint8_t diag[JOURNAL_BYTES], trend[JOURNAL_TREND_BYTES];
    bool formatted, fail_history;
    unsigned log_writes;
    uint8_t rgb[3];
    C3Can can;
    bool tx_pending, tx_fail;
    bool reboot, bound, enc, powered;
    unsigned starts;
    uint8_t peer[6], key[16];
} Sim;
static Sim bank[3];
static unsigned current, online = 2, drop_kind, blackhole;
static uint32_t now;
static bool disconnected, uart_blocked;
static int fail_config = -1, fail_guard = -1, cut_at_write = -1;
static bool fail_radio, fail_power, force_balanced, drop_decision, drop_accepted;
static unsigned applied_rate[3];
#define me bank[current]
#define A bank[0]
#define B bank[1]
static void pick(unsigned i)
{
    me.node = g;
    current = i;
    g = me.node;
}
static bool load(unsigned k, void *p, size_t n)
{
    assert(k < C3_STORAGE_COUNT);
    if (k == C3_STORAGE_THERMAL && !me.nv_len[k] && n == sizeof(uint8_t)) {
        *(uint8_t *)p = 0;
        return true;
    }
    if (me.nv_len[k] != n)
        return false;
    memcpy(p, me.nv[k], n);
    return true;
}
static bool save(unsigned k, const void *p, size_t n)
{
    assert(k < C3_STORAGE_COUNT && n <= sizeof me.nv[0]);
    if (k == C3_STORAGE_THERMAL) {
        ++me.thermal_writes;
        if (me.fail_thermal) {
            me.fail_thermal = false;
            return false;
        }
    }
    if ((k == 0 && fail_config == (int)current) || (k == 2 && fail_guard == (int)current)) {
        fail_config = fail_guard = -1;
        return false;
    }
    memcpy(me.nv[k], p, n);
    me.nv_len[k] = n;
    if (k == 0 && cut_at_write == (int)current) {
        disconnected = true;
        cut_at_write = -1;
    }
    return true;
}
static bool apply(const C3Config *c)
{
    return c->led <= 100;
}
static bool radio_power(bool enabled)
{
    assert(enabled != me.powered);
    if (enabled && !current && fail_power) {
        fail_power = false;
        return false;
    }
    me.powered = enabled;
    me.starts += enabled;
    me.bound = false;
    return true;
}
static bool radio(const uint8_t *p, const uint8_t *l, bool e, unsigned r)
{
    assert(me.powered);
    if (!current && fail_radio) {
        fail_radio = false;
        return false;
    }
    applied_rate[current] = !current && force_balanced ? 2 : r;
    me.bound = p != NULL;
    me.enc = e;
    if (p)
        memcpy(me.peer, p, 6);
    if (e)
        memcpy(me.key, l, 16);
    return r <= 3;
}
static bool send_air(const uint8_t *p, size_t n, bool broadcast)
{
    (void)broadcast;
    assert(me.powered && !me.size && n <= C3_MTU);
    me.size = n;
    memcpy(me.air, p, n);
    return true;
}
static size_t wire(unsigned port, const uint8_t *p, size_t n)
{
    if (uart_blocked && port == C3_UART)
        return 0;
    if (n > 93)
        n = 93;
    assert(me.n + n <= sizeof me.data);
    memcpy(me.data + me.n, p, n);
    me.n += n;
    me.port = port;
    return n;
}
static bool bus(const C3Can *f)
{
    if (me.tx_pending)
        return false;
    me.tx_pending = true;
    me.can = *f;
    me.count++;
    return true;
}
static void flush(void)
{
    me.tx_pending = false;
}
static void color(uint8_t r, uint8_t v, uint8_t b)
{
    me.rgb[0] = r;
    me.rgb[1] = v;
    me.rgb[2] = b;
}
static uint32_t rng(void)
{
    static uint32_t i = 134;
    return (i += 7);
}
static void restart(void)
{
    me.reboot = true;
}
// Deterministic HAL for protocol tests. Cryptography is provided only by the real board.
static void digest(const uint8_t *b, size_t n, uint8_t out[32])
{
    uint32_t v = checksum(b, n);
    for (int i = 0; i < 8; i++)
        wr32(out + i * 4, v + i);
}
static bool pub(uint8_t p[65])
{
    memset(p, 3, 65);
    return true;
}
static bool secret(const uint8_t p[65], uint8_t s[32])
{
    memcpy(s, p, 32);
    return true;
}
static unsigned actual_rate(void)
{
    return applied_rate[current];
}
static uint8_t *flash_region(const void *ctx, uint32_t off, size_t n)
{
    bool curve = ctx != NULL;
    size_t size = curve ? sizeof me.trend : sizeof me.diag;
    assert(off < size && n <= size - off);
    return (curve ? me.trend : me.diag) + off;
}
static bool log_read(const void *ctx, uint32_t off, void *dst, size_t n)
{
    memcpy(dst, flash_region(ctx, off, n), n);
    return true;
}
static bool log_write(const void *ctx, uint32_t off, const void *src, size_t n)
{
    uint8_t *dest = flash_region(ctx, off, n);
    ++me.log_writes;
    for (unsigned i = 0; i < n; ++i)
        assert(dest[i] == 0xff);
    memcpy(dest, src, me.fail_history ? n / 2 : n);
    return !me.fail_history;
}
static bool log_erase(const void *ctx, uint32_t off)
{
    assert(!(off % 4096));
    memset(flash_region(ctx, off, 4096), 0xff, 4096);
    return true;
}
static const JournalIO log_io = {NULL, log_read, log_write, log_erase};
static const JournalIO trend_io = {"trend", log_read, log_write, log_erase};
static const C3Hal hal = {load,  save,  apply, radio,   send_air, wire, bus,
                          flush, color, rng,   restart, digest,   pub,  secret, radio_power, actual_rate,
                          &log_io, &trend_io, NULL, NULL, NULL};
static void boot(unsigned i)
{
    pick(i);
    const uint8_t mac[] = {2, 1, 2, 3, 4, (uint8_t)i};
    me.size = me.n = me.count = 0;
    me.tx_pending = false;
    me.reboot = false;
    if (!me.formatted) {
        memset(me.diag, 0xff, sizeof me.diag);
        memset(me.trend, 0xff, sizeof me.trend);
        me.formatted = true;
    }
    me.powered = me.bound = false;
    c3_init(&hal, mac, now);
}
static void run(unsigned ms)
{
    while (ms--) {
        now++;
        for (unsigned i = 0; i < online; i++) {
            pick(i);
            if (me.tx_pending) {
                if (me.tx_fail)
                    c3_can_fault(C3_CAN_NO_ACK, 1, now);
                c3_can_complete(me.tx_fail ? -1 : 1, now);
                me.tx_pending = false;
            }
            c3_tick(now);
            if (!me.size)
                continue;
            uint8_t mac[6];
            memcpy(mac, g.mac, 6);
            bool drop = disconnected || drop_kind == me.air[3] || blackhole == me.air[3];
            if (me.air[3] == CHANGE && me.size == HEAD + 28)
                drop |= (drop_decision && me.air[HEAD + 7] == DECIDED) ||
                        (drop_accepted && me.air[HEAD + 7] == ACCEPTED);
            if (drop_kind == me.air[3])
                drop_kind = 0;
            c3_sent(!disconnected, now);
            if (!drop)
                for (unsigned j = 0; j < online; j++)
                    if (i != j) {
                        pick(j);
                        if (bank[i].air[3] < DISCOVER &&
                            (!me.bound || !bank[i].bound || memcmp(mac, me.peer, 6) ||
                             memcmp(g.mac, bank[i].peer, 6) || me.enc != bank[i].enc ||
                             (me.enc && memcmp(me.key, bank[i].key, 16))))
                            continue;
                        c3_receive(mac, bank[i].air, bank[i].size, -53, now);
                    }
            bank[i].size = 0;
        }
    }
    pick(0);
    A.node = g;
}
static const uint8_t key[] = {0x1b, 0xf2, 0x65, 0x96, 0xe7, 0x04, 0x21, 0x3a,
                              0xb8, 0x09, 0x17, 0xc5, 0x30, 0xdf, 0x77, 0x94};
static uint8_t host[1042];
static unsigned management_frame(uint8_t *out, unsigned k, unsigned id, const void *data, unsigned n)
{
    if (k == ENTER)
        return frame(out, k, id, data, n);
    uint8_t body[16 + 8 + 2 * CFG];
    memcpy(body, key, 16);
    unsigned off = 16;
    if ((k == APPLY && n == CFG * 2) || k == START ||
        (k == HISTORY && n == 6 && ((const uint8_t *)data)[0] == 1)) {
        wr16(body + 16, g.binding);
        memcpy(body + 18, g.nv.peer, 6);
        off += 8;
    }
    assert(off + n <= sizeof body);
    if (n)
        memcpy(body + off, data, n);
    return frame(out, k, id, body, off + n);
}
static void cmd(unsigned op, const void *data, unsigned n, unsigned code)
{
    pick(0);
    A.n = 0;
    unsigned len = management_frame(host, op, 35, data, n);
    for (unsigned i = 0; i < len; i++)
        c3_input(C3_USB, host + i, 1, now);
    run(160);
    if (A.n < 19 || A.data[9] != (op | 128) || A.data[14] != code)
        fprintf(stderr, "op %u, n=%u code %u expected %u, t=%u\n", op, A.n, A.data[14], code, now);
    assert(A.n >= 19 && A.data[9] == (op | 128) && A.data[14] == code);
    assert(rd32(A.data + A.n - 4) == checksum(A.data + 8, A.n - 12));
}
static void input(unsigned i, const char *s)
{
    pick(i);
    c3_input(C3_UART, (const uint8_t *)s, strlen(s), now);
}
static void enter(void)
{
    cmd(ENTER, key, 16, 0);
    run(400);
    assert(g.host);
}
static void leave(void)
{
    cmd(LEAVE, NULL, 0, 0);
    run(500);
    A.n = B.n = 0;
    assert(!g.host);
}
static void join(void)
{
    boot(0);
    boot(1);
    pick(0);
    c3_key(false, 100, now);
    run(3600);
    assert(g.nv.bound && B.node.nv.bound && g.synced && B.node.synced);
    assert(!memcmp(g.nv.lmk, B.node.nv.lmk, 16));
    assert(cfg_now.baud == 115200 && cfg_now.resistor == 15000);
}
static void traffic(void)
{
    boot(0);
    boot(1);
    run(900);
    drop_kind = ACK;
    input(0, "hello");
    input(1, "abc");
    run(100);
    assert(A.n == 3 && B.n == 5 && !memcmp(B.data, "hello", 5) && !memcmp(A.data, "abc", 3));
    run(180);
    assert(g.stats.retries + B.node.stats.retries > 0);
    A.n = B.n = 0;
    const uint8_t raw[] = {0xc3, 0x7a, 0x4c, 0xc3, 0x7a, 0x4c, 0x32, 0x55, 0xc3};
    c3_input(C3_UART, raw, sizeof raw, now);
    run(200);
    assert(B.n == sizeof raw && !memcmp(B.data, raw, sizeof raw));
    B.n = 0;
    disconnected = true;
    run(2000);
    input(0, "A");
    run(61001);
    input(0, "B");
    disconnected = false;
    run(1000);
    assert(B.n == 2 && !memcmp(B.data, "AB", 2));
    disconnected = true;
    run(2100);
    for (unsigned i = 0; i < UP + 2; i++) {
        uint8_t x[PAYLOAD];
        memset(x, i, sizeof x);
        c3_input(C3_UART, x, sizeof x, now);
    }
    assert(g.count == UP && g.stats.drops == 1800 && g.up[g.first].data[0] == 2);
    B.n = 0;
    input(1, "must discard");
    enter();
    leave();
    input(0, "before sync");
    input(1, "more stale");
    disconnected = false;
    run(1000);
    assert(A.n == 0 && B.n == 0 && g.count == 0 && B.node.count == 0);
    input(0, "new");
    run(80);
    assert(B.n == 3);
    // Rejoin within the prefix timeout. Neither queue contains a whole block.
    disconnected = true;
    run(2000);
    enter();
    leave();
    input(0, "\xc3");
    g.last_heart = now - 1000;
    disconnected = false;
    run(700);
    assert(!B.n);
    // A final prefix received while hardware settings are being switched
    // must not be released as a business byte once the switch completes.
    enter();
    leave_config();
    run(90);
    assert(g.delayed);
    input(0, "\xc3");
    run(750);
    assert(!B.n);
    puts("PASS pairing, restart, bidirectional, lost ACK, prefix, reliable TTL, overflow and offline "
         "purge");
}
static void config(void)
{
    enter();
    assert(B.node.guest);
    cmd(READ, NULL, 0, 0);
    assert(A.n == 19 + 2 * SNAP);
    uint8_t values[CFG * 2];
    memcpy(values, A.data + 15, CFG);
    memcpy(values + CFG, A.data + 15 + SNAP, CFG);
    wr32(values + 40, 921600);
    wr32(values + 40 + CFG, 57600);
    cmd(APPLY, values, sizeof values, 0);
    assert(cfg_now.baud == 921600 && B.node.nv.cfg.baud == 57600);
    cmd(PASSWORD, "abc", 3, 0);
    cmd(START, "\1", 1, 0);
    run(500);
    cmd(TEST, NULL, 0, 0);
    assert(A.n == 19 + 44 && rd32(A.data + 23) > 0);
    cmd(STOP, NULL, 0, 0);
    leave();
    cmd(ENTER, key, 16, 2);
    assert(!g.host && !B.n);
    uint8_t pass[19];
    memcpy(pass, key, 16);
    memcpy(pass + 16, "abc", 3);
    cmd(ENTER, pass, 19, 0);
    cmd(PASSWORD, NULL, 0, 0);
    run(40000);
    cmd(PING, NULL, 0, 0);
    run(30000);
    assert(g.host && B.node.guest);
    run(31000);
    assert(!g.host && !B.node.guest);
    puts("PASS two-end apply, password, test probe, heartbeat and idle timeout");
}
static void cool_samples(unsigned ms)
{
    while (ms) {
        unsigned step = ms > C3_NTC_SAMPLE_MS ? C3_NTC_SAMPLE_MS : ms;
        run(step);
        c3_temperature(1320, now);
        ms -= step;
    }
}
static void heat(void)
{
    A.n = B.n = 0;
    c3_temperature(1320, now);
    assert(g.temp == 250);
    c3_temperature(3300, now);
    assert(g.sensor == OPEN_NTC && g.stats.peak == 250);
    c3_temperature(0, now);
    assert(g.sensor == SHORT_NTC && g.stats.peak == 250);
    disconnected = true;
    run(2100);
    input(1, "drop me");
    pick(0);
    c3_temperature(180, now);
    assert(g.hot && c3_paused());
    enter();
    leave();
    assert(c3_paused());
    c3_temperature(1320, now);
    cool_samples(4999);
    assert(g.hot);
    run(1);
    c3_temperature(1320, now);
    assert(!g.hot);
    disconnected = false;
    run(1000);
    assert(!A.n && !B.n);
    enter();
    c3_temperature(170, now);
    c3_temperature(1320, now);
    cool_samples(5200);
    assert(g.host && !g.hot && c3_paused());
    leave();
    puts("PASS NTC, hot stop, 5 s cool-down, offline purge and overlapping pauses");
}
static void packet_uart(bool seven_bits)
{
    // Prefix lookahead repeatedly hands one byte back to the stream. Split the last
    // prefix at an arbitrary boundary and force short writes in the USB simulator.
    uint8_t raw[2 * PAYLOAD + 47];
    memset(raw, seven_bits ? 0x4c : 0xc3, sizeof raw);
    const uint32_t drops = g.stats.drops;
    const uint32_t before = g.tx;
    A.n = 0;
    cfg_now.packet = 1;
    g.uart7 = seven_bits;
    c3_input(C3_UART, raw, 301, now);
    run(1);
    for (unsigned off = 301; off < sizeof raw;) {
        unsigned chunk = (off % 53) + 1;
        if (chunk > sizeof raw - off)
            chunk = sizeof raw - off;
        c3_input(C3_UART, raw + off, chunk, now);
        off += chunk;
    }
    run(125);
    assert(g.stats.drops == drops && g.tx - before == sizeof raw);
    assert(A.port == C3_USB);
    unsigned consumed = 0;
    for (unsigned off = 0; off < A.n;) {
        const uint8_t *p = A.data + off;
        assert(A.n - off >= 18 && p[9] == BYTES);
        unsigned len = rd16(p + 12);
        assert(len && len <= PAYLOAD && len + 18 <= A.n - off && len <= sizeof raw - consumed);
        assert(rd32(p + 14 + len) == checksum(p + 8, len + 6));
        assert(!memcmp(p + 14, raw + consumed, len));
        consumed += len;
        off += len + 18;
    }
    assert(consumed == sizeof raw);
    cfg_now.packet = 0;
    g.uart7 = false;
}

// A valid CRC and ENTER opcode do not reserve a byte sequence without the gate.
static void transparent_gate(unsigned port, bool seven)
{
    uint8_t wrong[sizeof key], encoded[96], wire_bytes[192];
    memcpy(wrong, key, sizeof key);
    wrong[sizeof wrong - 1] ^= 1;
    unsigned n = frame(encoded, ENTER, 12, wrong, sizeof wrong);
    unsigned len = 0;
    wire_bytes[len++] = 0x31;
    for (unsigned i = 0; i < n; ++i) {
        if (seven) {
            wire_bytes[len++] = 0x40 | (encoded[i] >> 4);
            wire_bytes[len++] = 0x50 | (encoded[i] & 15);
        } else
            wire_bytes[len++] = encoded[i];
    }
    wire_bytes[len++] = 0x32;
    g.uart7 = seven;
    A.n = 0;
    for (unsigned i = 0; i < len; ++i)
        c3_input(port, wire_bytes + i, 1, now);
    run(120);
    assert(!g.host && A.port == port && A.n == len && !memcmp(A.data, wire_bytes, len));
    g.uart7 = false;
    A.n = 0;
}

static void duplex_uart(void)
{
    unsigned drops = g.stats.drops;
    uint8_t usb[8192], uart[2048];
    A.n = 0;
    uart_blocked = true;
    for (unsigned i = 0; i < 32; ++i) {
        memset(usb + i * 256, i, 256);
        memset(uart + i * 64, 127 - i, 64);
        c3_input(C3_USB, usb + i * 256, 256, now);
        c3_input(C3_UART, uart + i * 64, 64, now);
        run(1);
    }
    assert(A.port == C3_USB && A.n == sizeof uart && !memcmp(A.data, uart, sizeof uart));
    uart_blocked = false;
    A.n = 0;
    run(120);
    assert(A.port == C3_UART && A.n == sizeof usb && !memcmp(A.data, usb, sizeof usb));
    assert(g.stats.drops == drops);
    A.n = 0;
    c3_input(C3_USB, usb, 256, now);
    run(1);
    assert(A.n == 93);
    purge(true);
    run(10);
    assert(A.n == 93 && g.stats.drops == drops + 256 - 93);
    A.n = 0;
    puts("PASS M05 simultaneous traffic, blocked UART, independent USB drain and partial purge");
}

// Exercise mixed DATA, radio ACKs, CAN receipts and polling on one M04 link.
static void can_duplex(void)
{
    unsigned before = B.count;
    A.n = 0;
    for (unsigned i = 0; i < 1000; ++i) {
        uint8_t p[32], data[14] = {0, 8};
        wr32(data + 2, i);
        c3_input(C3_USB, p, frame(p, CAN_FRAME, i + 1, data, 14), now);
        if (i % 100 == 0)
            c3_input(C3_USB, p, frame(p, CAN_STATS, 2000 + i, NULL, 0), now);
        pick(1);
        C3Can reply = {.id = 1000 + i, .dlc = 8};
        c3_can(&reply, now);
        run(10);
        assert(B.count == before + i + 1 && B.can.id == i);
    }
    run(500);
    unsigned rx = 0, tickets = 0, stats = 0;
    for (unsigned off = 0; off < A.n;) {
        const uint8_t *p = A.data + off;
        assert(A.n - off >= 18);
        unsigned n = rd16(p + 12);
        assert(n + 18 <= A.n - off && rd32(p + 14 + n) == checksum(p + 8, n + 6));
        if (p[9] == CAN_FRAME) {
            assert(n == 14 && rd32(p + 16) == 1000 + rx);
            rx++;
        } else if (p[9] == CAN_RESULT) {
            assert(n == 1 && p[14] == TX_OK && rd16(p + 10) == tickets + 1);
            tickets++;
        } else {
            assert(p[9] == CAN_STATS && n == 64 && rd16(p + 10) == 2000 + 100 * stats);
            stats++;
        }
        off += n + 18;
    }
    assert(rx == 1000 && tickets == 1000 && stats == 10);
    A.n = 0;
    puts("PASS M04 1000 duplex pairs / 10 ms with 1000 ordered receipts and 10 counter responses");
}

static void paths(void)
{
    C3Can f = {.id = 0x18eff3aa, .ext = 1, .dlc = 8, .data = {1, 2, 3, 4, 5, 6, 7, 8}};
    cfg_now.mode = 2;
    pick(1);
    cfg_now.mode = 2;
    run(750);
    for (int i = 0; i < 100; i++) {
        c3_can(&f, now);
        run(10);
    }
    assert(B.count == 100 && B.can.id == f.id && !memcmp(B.can.data, f.data, 8));
    pick(1);
    cfg_now.listen = 1;
    pick(0);
    c3_can(&f, now);
    run(10);
    assert(B.count == 100);
    cfg_now.mode = 3;
    cfg_now.usb_end = 1;
    pick(1);
    cfg_now.mode = 3;
    cfg_now.usb_end = 0;
    run(800);
    c3_input(C3_USB, (uint8_t *)"usb", 3, now);
    run(40);
    assert(B.n == 3 && B.port == C3_UART);
    B.n = 0;
    cfg_now.mode = 4;
    pick(1);
    cfg_now.mode = 4;
    cfg_now.listen = 0;
    run(800);
    pick(1);
    f.rtr = 1;
    c3_can(&f, now);
    run(40);
    assert(A.port == C3_USB && A.n == 24 && A.data[14] == 3 && A.data[15] == 8 &&
           rd32(A.data + 16) == f.id);
    c3_input(C3_USB, A.data, A.n, now);
    run(40);
    assert(B.count == 101 && B.can.rtr);
    A.n = 0;
    uint8_t msg[32], body[6] = {3, 8};
    wr32(body + 2, f.id);
    for (unsigned i = 0; i < 2; i++) {
        B.tx_fail = i;
        drop_kind = ACK;
        unsigned n = frame(msg, CAN_FRAME, 0x2200 + i, body, sizeof body);
        c3_input(C3_USB, msg, n, now);
        run(300);
        assert(B.count == 102 + i && B.can.rtr);
        assert(A.n == 19 && A.data[9] == CAN_RESULT && rd16(A.data + 10) == 0x2200 + i);
        assert(A.data[14] == (i ? TX_FAILED : TX_OK));
        A.n = 0;
    }
    B.tx_fail = false;
    c3_input(C3_USB, msg, frame(msg, CAN_STATS, 77, NULL, 0), now);
    run(80);
    assert(A.n == 18 + 4 * CAN_COUNTERS && A.data[9] == CAN_STATS && rd16(A.data + 10) == 77);
    assert(rd32(A.data + 14 + 4 * CAN_SUBMITTED) == 103 && rd32(A.data + 14 + 4 * CAN_FAILED) == 1);
    assert(rd32(A.data + 14 + 4 * CAN_OK) == 102);
    A.n = 0;
    puts("PASS M04 remote success/failure tickets, lost radio ACK, no duplicate CAN TX, remote counters");
    can_duplex();
    cfg_now.mode = 5;
    input(0, "usb");
    run(10);
    assert(A.port == C3_USB && A.n == 3);
    packet_uart(false);
    packet_uart(true);
    duplex_uart();
    puts("PASS M05 USB packet stream, split 8-bit/7-bit UART prefixes and partial writes");
    A.n = 0;
    cfg_now.mode = 6;
    c3_can(&f, now);
    run(10);
    assert(A.n == 24 && A.data[9] == CAN_FRAME);
    A.n = 0;
    cfg_now.mode = 7;
    input(0, "self");
    run(10);
    assert(A.port == C3_UART && A.n == 4);
    A.n = 0;
    uint8_t repeated[810];
    memset(repeated, 0xc3, sizeof repeated);
    c3_input(C3_UART, repeated, sizeof repeated, now);
    run(120);
    assert(A.n == sizeof repeated && !memcmp(A.data, repeated, sizeof repeated));
    transparent_gate(C3_USB, false);
    transparent_gate(C3_UART, false);
    transparent_gate(C3_UART, true);
    puts("PASS transparent USB and 8/7-bit UART preserve ENTER lookalikes with a wrong gate");
    g.uart7 = true;
    A.n = 0;
    unsigned len = frame(host, ENTER, 1, key, sizeof key);
    for (unsigned i = 0; i < len; i++) {
        uint8_t two[] = {64 + (host[i] >> 4), 80 + (host[i] & 15)};
        c3_input(C3_UART, two, 2, now);
    }
    run(10);
    assert(g.host && A.n == 38);
    puts("PASS M01-M07, 100 CAN frames, listen-only, RTR, USB encapsulation, UART 7-bit");
}
static void failure(void)
{
    boot(0);
    boot(1);
    run(1000);
    Settings old = g.nv;
    blackhole = TRIAL_OK;
    pair_start();
    pick(1);
    pair_start();
    run(36000);
    blackhole = 0;
    assert(!g.pair.seeking && !g.pair.trial && !B.node.pair.trial);
    assert(!memcmp(&g.nv, &old, sizeof old) && !memcmp(g.nv.lmk, B.node.nv.lmk, 16));
    assert(g.synced && B.node.synced);
    cfg_now.reliable = 0;
    disconnected = true;
    input(0, "stale");
    run(250);
    assert(!g.count);
    disconnected = false;
    run(500);
    assert(!B.n);
    puts("PASS association timeout rolls back, realtime drops stale data");
}
static void fresh_pair(void)
{
    memset(bank, 0, sizeof bank);
    memset(&g, 0, sizeof g);
    online = 2;
    blackhole = drop_kind = 0;
    disconnected = false;
    boot(0);
    boot(1);
    pick(0);
}
static void thermal_reboot(void)
{
    fresh_pair();
    online = 1;
    C3Config c = cfg_now;
    c.mode = 5;
    assert(save_config(&c));
    c3_temperature(1320, now);
    clear_stats();
    assert(!A.nv_len[C3_STORAGE_THERMAL]);
    boot(0); // Legacy settings and stats, no thermal record.
    assert(!c3_paused() && !A.thermal_writes && g.stats.peak == 250 && cfg_now.mode == 5);
    uart_blocked = true;
    c3_input(C3_USB, (const uint8_t *)"queued", 6, now);
    run(10);
    assert(g.local_uart.used && !A.n);
    c3_temperature(180, now);
    uart_blocked = false;
    assert(c3_paused() && A.thermal_writes == 1);
    assert(!g.local_uart.used && g.stats.drops == 6);
    c3_temperature(300, now);
    assert(g.temp == 849 && g.temp > cfg_now.resume * 10 && g.temp < cfg_now.protect * 10);
    boot(0);
    assert(g.hot && c3_paused() && !g.cooling);
    assert(g.stats.drops == 6 && g.stats.history[0] == HOT && g.stats.peak >= 850);
    c3_temperature(300, now);
    c3_input(C3_USB, (const uint8_t *)"old", 3, now);
    run(10);
    assert(!A.n && g.hot);
    enter();
    cmd(CLEAR, NULL, 0, 0);
    c3_temperature(1320, now);
    cool_samples(4750);
    cmd(RESET, "\0", 1, 0);
    assert(A.reboot && g.hot && g.cooling);
    boot(0);
    assert(g.hot && c3_paused() && !g.cooling && A.thermal_writes == 1);
    int16_t peak = g.stats.peak;
    assert(!g.stats.drops && !g.stats.history[0] && peak == 849);
    c3_temperature(1320, now);
    for (int i = 0; i < 20; ++i) {
        run(C3_NTC_SAMPLE_MS);
        c3_temperature_fault(now);
    }
    assert(g.hot && !g.cooling && g.sensor == IO_ERROR && g.temp == INT16_MIN);
    assert(g.stats.errors == 20 && g.stats.peak == peak);
    enter();
    cmd(READ, NULL, 0, 0);
    const uint8_t *status = A.data + 15 + CFG;
    assert((status[12] & 12) == 12 && rd16(status + 14) == 0x8000);
    leave();
    c3_temperature(1320, now);
    assert(!g.sensor && g.hot);
    run(5000); // A sampling gap must not count as five seconds of cooling.
    c3_temperature(1320, now);
    cool_samples(4999);
    assert(g.hot && c3_paused() && A.thermal_writes == 1);
    cool_samples(1);
    assert(!g.hot && !c3_paused() && !A.n && A.thermal_writes == 2);
    c3_input(C3_USB, (const uint8_t *)"new", 3, now);
    run(10);
    assert(A.n == 3 && !memcmp(A.data, "new", 3));
    boot(0);
    assert(!c3_paused() && cfg_now.mode == 5 && g.stats.errors == 20);
    puts("PASS hot latch across restart and CLEAR, invalid ADC, interrupted sampling and fresh traffic");
}
static void thermal_storage(void)
{
    fresh_pair();
    online = 1;
    enter();
    A.fail_thermal = true;
    c3_temperature(180, now);
    assert(g.hot && g.thermal_pending && g.stats.history[0] == STORAGE);
    cmd(RESET, "\0", 1, 0);
    run(999 - 160);
    assert(A.thermal_writes == 1 && c3_paused() && !A.reboot);
    run(1);
    assert(A.thermal_writes == 2 && !g.thermal_pending && A.reboot);
    boot(0);
    assert(g.hot && c3_paused());
    factory();
    boot(0);
    assert(g.hot && c3_paused());
    A.fail_thermal = true;
    c3_temperature(1320, now);
    cool_samples(5000);
    assert(g.hot && c3_paused() && g.stats.history[0] == STORAGE);
    boot(0);
    assert(g.hot);
    c3_temperature(1320, now);
    cool_samples(5000);
    assert(!c3_paused());
    A.nv[C3_STORAGE_THERMAL][0] = 0x7f;
    boot(0);
    assert(g.hot && g.stats.history[0] == STORAGE);
    A.nv_len[C3_STORAGE_THERMAL] = 2;
    boot(0);
    assert(g.hot && g.stats.history[0] == STORAGE);
    puts("PASS hot latch write retry, factory reset, failed release and invalid storage");
}
static void check_binding(void)
{
    for (unsigned i = 0; i < 2; i++) {
        const Sim *s = &bank[i];
        const Node *n = &s->node;
        assert(n->linked && n->synced && n->nv.bound);
        assert(!n->pair.seeking && !n->pair.stage && !n->pair.trial && !n->pair.provisional);
        assert(!memcmp(n->nv.peer, bank[1 - i].node.mac, 6));
        assert(s->bound && s->enc && !memcmp(s->key, n->nv.lmk, sizeof s->key));
        assert(s->nv_len[0] == sizeof(Settings));
        assert(!memcmp(s->nv[0], &n->nv, sizeof(Settings)));
    }
    assert(!memcmp(A.node.nv.lmk, B.node.nv.lmk, sizeof A.node.nv.lmk));
}
static void usb_pairing(void)
{
    enum { FLAGS = 15 + CFG + 12 };
    fresh_pair();
    enter();
    cmd(PAIR, NULL, 0, 0);
    cmd(READ, NULL, 0, 0);
    assert(A.n == 19 + SNAP && (A.data[FLAGS] & 3) == 2);
    run(3600);
    check_binding();
    assert(g.host && B.node.guest);
    cmd(READ, NULL, 0, 0);
    assert(A.n == 19 + 2 * SNAP);
    assert((A.data[FLAGS] & 3) == 1 && (A.data[FLAGS + SNAP] & 3) == 1);
    assert(!memcmp(A.data + 15 + CFG + SNAP, B.node.mac, 6));
    leave();
    assert(!B.node.guest);
    boot(0);
    boot(1);
    run(1200);
    check_binding();
    puts("PASS USB pairing, two-end read while paused, NVS commit and reconnect after restart");

    // Read the passive side before it is a guest. Hold the handshake at PROOF.
    fresh_pair();
    enter();
    blackhole = PROOF;
    pick(1);
    c3_key(false, 100, now);
    run(2000);
    assert(g.host && !g.pair.seeking && g.pair.stage == PROOF);
    cmd(READ, NULL, 0, 0);
    assert(A.n == 19 + SNAP && (A.data[FLAGS] & 3) == 2);
    assert(!A.nv_len[0] && !B.nv_len[0]);
    for (unsigned i = 0; i < 2; i++) {
        pick(i);
        const uint32_t nonce = g.pair.nonce, other = g.pair.other;
        const unsigned stage = g.pair.stage;
        assert(stage == (i ? INVITE : PROOF));
        c3_key(false, 100, now);
        assert(g.pair.stage == stage && g.pair.nonce == nonce && g.pair.other == other);
    }
    blackhole = 0;
    run(2000);
    check_binding();
    leave();
    puts("PASS passive pairing status, repeated short presses preserve the active handshake");
}
static void management_guard(void)
{
    fresh_pair();
    assert(pair_start());
    run(3800);
    check_binding();
    enter();
    cmd(READ, NULL, 0, 0);
    assert(A.n == 19 + 2 * SNAP && rd16(A.data + 15 + 38) == g.binding);
    uint8_t config[2 * CFG];
    memcpy(config, A.data + 15, CFG);
    memcpy(config + CFG, A.data + 15 + SNAP, CFG);
    config[34] = config[CFG + 34] = 77;
    c3_key(false, 100, now);
    assert(!g.pair.seeking);
    for (unsigned i = 0; i < 3; ++i) {
        unsigned op = i == 0 ? APPLY : i == 1 ? HISTORY : START;
        uint8_t req[6] = {1, HIST_LIFE};
        unsigned len = management_frame(host, op, 77, i ? req : config,
                                        i == 0 ? sizeof config : i == 1 ? 6 : 1);
        for (unsigned pos = 30; pos <= 32; pos += 2) {
            host[pos] ^= 1; // stale generation, then stale MAC, with a valid CRC
            wr32(host + len - 4, checksum(host + 8, len - 12));
            A.n = 0;
            c3_input(C3_USB, host, len, now);
            run(100);
            assert(!g.req_n && !g.test.kind && A.n == 19 && A.data[14] == 10);
            assert(cfg_now.led != 77 && B.node.nv.cfg.led != 77);
            host[pos] ^= 1;
        }
    }
    leave();
    unsigned len = management_frame(host, READ, 99, NULL, 0);
    c3_input(C3_UART, host, len, now);
    run(500);
    assert(!B.n && !g.host);
    host[14] ^= 1;
    wr32(host + len - 4, checksum(host + 8, len - 12));
    c3_input(C3_UART, host, len, now);
    run(500);
    assert(B.n == len && !memcmp(B.data, host, len));
    puts("PASS management marker after exit, transparent lookalike, stale MAC and generation rejected");
}
static void management_status(void)
{
    fresh_pair();
    join();
    enter();
    cmd(RADIO_STATUS, NULL, 0, 0);
    assert(A.n == 19 + 8 && rd16(A.data + 12) == 9);
    assert((A.data[17] & 1) && (A.data[21] & 1));

    // Lose only the peer's reply. Wait for the RPC timeout and check fallback framing.
    blackhole = RESPONSE;
    A.n = 0;
    unsigned n = management_frame(host, RADIO_STATUS, 77, NULL, 0);
    c3_input(C3_USB, host, n, now);
    run(900);
    assert(g.req_n && !A.n);
    run(160);
    assert(!g.req_n && A.n == 19 + 4 && A.data[9] == (RADIO_STATUS | 128));
    assert(rd16(A.data + 10) == 77 && rd16(A.data + 12) == 5 && !A.data[14]);
    assert((A.data[17] & 1) && rd32(A.data + 19) == checksum(A.data + 8, 11));
    blackhole = 0;
    leave();

    // A framed USB port must accept ENTER before a session exists, even when locked.
    fresh_pair();
    C3Config c = cfg_now;
    c.mode = 6;
    assert(save_config(&c));
    boot(0);
    enter();
    cmd(PASSWORD, "abc", 3, 0);
    leave();
    uint8_t pass[19];
    memcpy(pass, key, 16);
    memcpy(pass + 16, "abc", 3);
    pass[0] ^= 1;
    n = management_frame(host, ENTER, 78, pass, sizeof pass);
    c3_input(C3_USB, host, n, now);
    run(160);
    assert(!g.host && !A.n);
    cmd(ENTER, key, 16, 2);
    assert(!g.host && A.n == 19);
    pass[0] ^= 1;
    cmd(ENTER, pass, sizeof pass, 0);
    cmd(RADIO_STATUS, NULL, 0, 0);
    assert(g.host && A.n == 19 + 4 && rd16(A.data + 12) == 5 && !(A.data[17] & 1));
    leave();
    puts("PASS framed USB marker and password, local, paired and timed-out RADIO_STATUS lengths");
}
static void staggered_pairing(void)
{
    for (unsigned first = 0; first < 2; first++) {
        fresh_pair();
        pick(first);
        drop_kind = INVITE;
        c3_key(false, 100, now);
        // Release the other button after the first lost invitation but before its retry.
        for (unsigned i = 0; i < 60 && drop_kind; i++)
            run(50);
        assert(!drop_kind && bank[first].node.pair.stage == INVITE);
        pick(1 - first);
        assert(!g.pair.stage && !g.pair.seeking);
        c3_key(false, 100, now);
        run(4000);
        check_binding();
    }
    puts("PASS lost first INVITE and staggered buttons in both MAC orders");
}
static void standalone(void)
{
    uint8_t values[CFG * 2];
    fresh_pair();
    c3_key(false, 100, now);
    run(3600);
    check_binding();
    enter();
    cmd(READ, NULL, 0, 0);
    assert(A.n == 19 + 2 * SNAP);
    memcpy(values, A.data + 15, CFG);
    memcpy(values + CFG, A.data + 15 + SNAP, CFG);
    values[24] = values[24 + CFG] = 6;
    cmd(APPLY, values, sizeof values, 0);
    assert(A.powered && B.powered && B.node.guest);
    drop_kind = HEART;
    leave();
    run(700);
    assert(!A.powered && !B.powered && !B.node.guest && !c3_paused());
    assert(A.node.nv.bound && B.node.nv.bound && !A.bound && !B.bound);
    boot(0);
    boot(1);
    run(3000);
    assert(!A.powered && !B.powered && A.starts == 1 && B.starts == 1);
    enter();
    cmd(READ, NULL, 0, 0);
    assert(A.n == 19 + SNAP && !A.powered && !B.node.guest);
    assert((A.data[15 + CFG + 12] & 0xc0) == 0x80);
    unsigned errors = g.stats.errors, drops = g.stats.drops;
    c3_can_fault(C3_CAN_TX_ERROR, 1, now);
    assert(g.stats.history[0] == 25 && g.stats.drops == drops + 1);
    for (int kind = C3_CAN_NO_ACK; kind <= C3_CAN_START_ERROR; ++kind) {
        c3_can_fault((C3CanFault)kind, 2, now);
        assert(g.stats.history[0] == 19 + kind);
    }
    assert(g.stats.errors == errors + 12);
    c3_can_fault(C3_CAN_OTHER, 1, now);
    assert(g.stats.history[0] == IO_ERROR);
    cmd(PAIR, NULL, 0, 0);
    assert(A.powered && !B.powered);
    cmd(READ, NULL, 0, 0);
    assert((A.data[15 + CFG + 12] & 0xc0) == 0xc0);
    pick(1);
    c3_key(false, 100, now);
    run(4200);
    assert(g.host && !B.node.guest && !A.powered && !B.powered);
    assert(g.stats.history[0] == BOUND && B.node.stats.history[0] == BOUND);
    assert(!memcmp(g.nv.lmk, B.node.nv.lmk, 16));
    cmd(READ, NULL, 0, 0);
    assert(A.n == 19 + SNAP);
    values[24] = 5;
    cmd(APPLY, values, CFG, 0);
    leave();
    assert(!A.powered && !B.powered);
    Settings old = g.nv;
    c3_key(false, 100, now);
    run(31000);
    assert(!A.powered && !B.powered && !memcmp(&old, &g.nv, sizeof old));
    enter();
    values[24] = 1;
    cmd(APPLY, values, CFG, 0);
    leave();
    assert(A.powered && !B.powered && !B.node.guest);
    pick(1);
    cfg_now.mode = 1;
    apply_hw();
    run(1600);
    assert(A.powered && B.powered && g.synced && B.node.synced);
    puts("PASS M05/M06 radio off, guest release, direct configuration, temporary pairing and wake");
}
static void choices(void)
{
    memset(bank, 0, sizeof bank);
    memset(&g, 0, sizeof g);
    online = 3;
    boot(0);
    boot(1);
    boot(2);
    pick(0);
    pair_start();
    run(2700);
    assert(!g.nv.bound);
    pick(1);
    pair_start();
    run(4000);
    assert(g.nv.bound && B.node.nv.bound && !bank[2].node.nv.bound);
    c3_key(true, 5500, now);
    assert(g.nv.bound);
    c3_key(false, 5100, now);
    assert(!g.nv.bound && !A.reboot);
    c3_key(false, 10500, now);
    run(200);
    assert(A.reboot);
    puts("PASS multi-candidate confirmation, release-only key, unpair and factory reset");
}
// Test-only serial adapter. A is connected by USB, B by UART1. Each request
// advances virtual time and returns the bytes that came out of each port.
static int pipe_session(void)
{
    join();
    char line[4100];
    while (fgets(line, sizeof line, stdin)) {
        if (line[0] == 'X') {
            boot(1);
            run(3000);
            A.n = B.n = 0;
            puts(" ");
            fflush(stdout);
            continue;
        }
        unsigned side = line[0] == 'B';
        unsigned len = 0, byte = 0;
        for (const char *p = line + 1; len < sizeof host && sscanf(p, "%2x", &byte) == 1; p += 2)
            host[len++] = byte;
        A.n = B.n = 0;
        pick(side);
        // F injects a missing ACK and failed completion for this virtual USB request.
        me.tx_fail = line[0] == 'F';
        for (unsigned i = 0; i < len; i++)
            c3_input(side ? C3_UART : C3_USB, host + i, 1, now);
        run(720);
        for (unsigned i = 0; i < 2; i++) {
            for (unsigned j = 0; j < bank[i].n; j++)
                printf("%02x", bank[i].data[j]);
            putchar(i == 0 ? ' ' : '\n');
        }
        fflush(stdout);
    }
    return 0;
}
// Bound simulated UART egress to the line rate. USB keeps its usual short writes.
static unsigned allowance;
static size_t speed_limit(unsigned port, const uint8_t *p, size_t n)
{
    if (port == C3_UART) {
        if (n > allowance)
            n = allowance;
        allowance -= n;
    }
    return wire(port, p, n);
}
static void simulate_uart_path(unsigned mode, unsigned packet, unsigned reliable, unsigned bits)
{
    fresh_pair();
    online = 1;
    C3Config c = cfg_now;
    c.mode = mode;
    c.reliable = reliable;
    c.packet = packet;
    c.bits = bits;
    c.baud = bits == 7 ? 9600 : 115200;
    c.parity = bits == 7 ? 2 : 0;
    c.stop = bits == 7 ? 2 : 1;
    unsigned bit_ms = (1 + c.bits + !!c.parity + c.stop) * 1000;
    assert(save_config(&c));
    boot(0);
    static C3Hal h;
    h = hal;
    h.write = speed_limit;
    g.h = &h;
    uint8_t sample[4096], uart[4096], sent[4400];
    unsigned n = bits == 7 ? 129 : sizeof(sample);
    for (unsigned i = 0; i < n; ++i)
        sample[i] = (i * 61 + 5) % (1u << bits);
    unsigned total = 0;
    if (packet) {
        for (unsigned i = 0; i < n; i += 900)
            total += frame(sent + total, BYTES, 0, sample + i, n - i < 900 ? n - i : 900);
    } else {
        memcpy(sent, sample, n);
        total = n;
    }
    enter();
    cmd(READ, NULL, 0, 0);
    unsigned rx = rd32(A.data + 15 + 52 + 24), tx = rd32(A.data + 15 + 52 + 28);
    leave();
    for (unsigned i = 0; i < 650; ++i) {
        allowance = (i + 1) * c.baud / bit_ms - i * c.baud / bit_ms;
        if (i * 128 < total)
            c3_input(C3_USB, sent + i * 128, total - i * 128 < 128 ? total - i * 128 : 128, now);
        run(1);
    }
    assert(!g.local_uart.used && !g.output.used);
    if (!reliable) {
        assert(A.n < n && A.n + g.stats.drops == n);
        printf("M05 realtime UART=%u expired=%u\n", A.n, g.stats.drops);
        return;
    }
    assert(A.n == n && !memcmp(A.data, sample, n) && !g.stats.drops);
    if (mode == 5) {
        assert(A.port == C3_UART);
        // Feed the exact UART output back into the UART input, once.
        memcpy(uart, A.data, A.n);
        A.n = 0;
        unsigned chunk = bits == 7 ? 8 : 64;
        for (unsigned i = 0; i < n; i += chunk) {
            c3_input(C3_UART, uart + i, n - i < chunk ? n - i : chunk, now);
            run((chunk * bit_ms + c.baud - 1) / c.baud);
        }
        run(100);
    }
    assert(!g.local_uart.used && !g.output.used && !g.stats.drops);
    assert(A.port == C3_USB);
    if (packet) {
        unsigned valid = 0;
        for (unsigned off = 0; off < A.n;) {
            assert(A.n - off >= 18 && A.data[off + 9] == BYTES && rd16(A.data + off + 10) == 0);
            unsigned count = rd16(A.data + off + 12);
            assert(count && count <= 900 && count + 18 <= A.n - off);
            assert(rd32(A.data + off + 14 + count) == checksum(A.data + off + 8, count + 6));
            assert(valid + count <= n && !memcmp(A.data + off + 14, sample + valid, count));
            valid += count;
            off += 18 + count;
        }
        assert(valid == n);
    } else
        assert(A.n == n && !memcmp(A.data, sample, n));
    enter();
    cmd(READ, NULL, 0, 0);
    rx = rd32(A.data + 15 + 52 + 24) - rx;
    tx = rd32(A.data + 15 + 52 + 28) - tx;
    assert(rx == n * (mode == 5 ? 2 : 1) && tx == rx);
    printf("M0%u reliable bits=%u packet=%u returned=%u rx=%u tx=%u\n", mode, bits, packet, n, rx, tx);
}

static void packet_recovery(void)
{
    uint8_t broken[1024], data[900] = {0}, valid[64];
    for (int m = 5; m <= 6; m++) {
        fresh_pair();
        online = 1;
        C3Config c = cfg_now;
        c.mode = m;
        c.packet = m == 5;
        assert(save_config(&c));
        boot(0);
        unsigned n;
        if (m == 5) {
            frame(broken, BYTES, 1, data, sizeof data);
            n = frame(valid, BYTES, 0, (const uint8_t *)"ok", 2);
        } else {
            uint8_t can[] = {0, 1, 1, 0, 0, 0, 0x42};
            frame(broken, APPLY, 1, data, 104);
            n = frame(valid, CAN_FRAME, 2, can, sizeof can);
        }
        c3_input(C3_USB, broken, 14, now);
        c3_input(C3_USB, valid, n, now);
        c3_input(C3_USB, valid, n, now);
        run(110);
        assert(g.stats.errors && (m == 5 ? A.n == 4 && !memcmp(A.data, "okok", 4) : A.count == 2));
        if (m == 5) {
            c3_input(C3_USB, broken, 14, now);
            c3_input(C3_USB, valid, n, now);
            now += 95;
            c3_input(C3_USB, valid, n, now);
            run(5);
            assert(A.n == 8);
            unsigned len = frame(broken, BYTES, 0, valid, n);
            c3_input(C3_USB, broken, len, now);
            run(110);
            assert(A.n == 8 + n && !memcmp(A.data + 8, valid, n));
        }
    }
    puts("PASS USB incomplete packet recovery, M05/M06, expired input, nested valid payload");
}
static void route_warning(void)
{
    fresh_pair();
    join();
    for (int m = 2; m <= 4; m++) {
        for (int i = 0; i < 2; ++i) {
            pick(i);
            C3Config c = cfg_now;
            c.mode = m == 2 && !i ? 1 : m;
            c.usb_end = true;
            assert(save_config(&c));
            boot(i);
        }
        run(3200);
        pick(0);
        assert(g.synced && g.route_mismatch && B.node.route_mismatch && !g.compatible);
        assert(A.rgb[0] && !A.rgb[1] && A.rgb[2] && B.rgb[0] && !B.rgb[1] && B.rgb[2]);
        enter();
        cmd(RADIO_STATUS, NULL, 0, 0);
        assert(A.n == 27 && (A.data[17] & 64) && (A.data[21] & 64));
        leave();
    }
    pick(1);
    C3Config c = cfg_now;
    c.usb_end = false;
    assert(save_config(&c));
    boot(1);
    run(3400);
    pick(0);
    assert(g.synced && g.compatible && !g.route_mismatch && A.rgb[1] && !A.rgb[0] && !A.rgb[2]);
    puts("PASS mismatched modes and USB directions, purple status, management, green recovery");
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--pipe"))
        return pipe_session();
    if (argc == 2) {
        online = 1;
        boot(0);
        unsigned len = 0, v;
        const char *p = argv[1];
        while (len < sizeof host && sscanf(p, "%2x", &v) == 1) {
            host[len++] = v;
            p += 2;
        }
        if (host[0] == 0x4c)
            g.uart7 = true;
        c3_input(g.uart7 ? C3_UART : C3_USB, host, len, 1);
        run(10);
        for (unsigned i = 0; i < A.n; i++)
            printf("%02x", A.data[i]);
        if (g.uart7)
            return 0;
        A.n = 0;
        cmd(READ, NULL, 0, 0);
        puts("");
        for (unsigned i = 0; i < A.n; i++)
            printf("%02x", A.data[i]);
        return 0;
    }
    printf("Core RAM: %zu bytes\n", sizeof(Node));
    fflush(stdout);
    join();
    traffic();
    config();
    heat();
    paths();
    failure();
    usb_pairing();
    staggered_pairing();
    standalone();
    management_guard();
    management_status();
    thermal_reboot();
    thermal_storage();
    choices();
    packet_recovery();
    route_warning();
    simulate_uart_path(5, 0, 0, 8);
    simulate_uart_path(5, 0, 1, 8);
    simulate_uart_path(5, 0, 1, 7);
    simulate_uart_path(5, 1, 1, 8);
    simulate_uart_path(7, 0, 1, 8);
    puts("PASS M05 reliable and realtime, M05 vs M07 RX/TX totals and empty output queues");
    return 0;
}
