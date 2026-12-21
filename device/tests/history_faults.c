// Production core with deterministic Flash, clock, CAN, USB and UART faults.
#define main original_main
#include "nodes.c"
#undef main

enum { CAN_BASE = 384 * 1024, LIFE_BASE = 768 * 1024 };
static uint8_t page[HISTORY_PAGE];

static uint8_t *latest(unsigned kind)
{
    unsigned n;
    assert(history_read(kind, 0, page, &n) == 0);
    assert(n == 8u + page[2] * (kind == HIST_LIFE ? JOURNAL_LIFE_BYTES : JOURNAL_RECORD_BYTES));
    return page + 8;
}

static void fresh(void)
{
    fresh_pair();
    online = 1;
    cfg_now.mode = 6;
    apply_hw();
    run(100);
}

static void seconds(unsigned n)
{
    while (n--) {
        g.now = now += 1000;
        history_tick();
    }
}

static void transitions(void)
{
    fresh();
    // Input arrives before c3_tick() catches up with the 300th second.
    seconds(299);
    now += 1000;
    c3_can_fault(C3_CAN_BUS_OFF, 1, now);
    history_tick();
    assert(rd32(g.stats.history + 1) == 300);
    c3_can_recovered(now += 2700);
    history_tick();
    c3_can_fault(C3_CAN_BUS_OFF, 1, now += 2700);
    history_tick();
    uint8_t *p = latest(HIST_CAN);
    assert(page[2] == 3);
    assert(p[12] == 22 && rd32(p + 8) == 305 && rd32(p + 20) == 1);
    assert(p[44] == 31 && rd32(p + 40) == 302);
    assert(p[76] == 22 && rd32(p + 72) == 300 && rd32(p + 84) == 1);
    assert(rd32(latest(HIST_LIFE) + 104) == 2);
    puts("PASS CAN Bus-Off, recovered, Bus-Off in order, shared clock at 300 s boundary");
}

static void fault_counts(void)
{
    fresh();
    c3_temperature(1320, now);
    c3_fault(12, 37, now);
    run(500);
    c3_temperature_fault(now);
    run(500);
    c3_temperature(1320, now);
    uint8_t *p = latest(HIST_EVENT);
    assert(page[2] == 4 && p[12] == HIST_ADC && rd32(p + 20) == 1);
    assert((p[14] & 32) && (int16_t)rd16(p + 16) == INT16_MIN);
    p += 32;
    assert(p[12] == IO_ERROR && rd32(p + 20) == 37 && !(p[14] & 32));
    p = latest(HIST_LIFE);
    assert(rd32(p + 56) == 38 && rd32(p + 144) == 1 && rd32(p + 40) == 12);
    puts("PASS batch of 37 interface faults, distinct ADC failure with invalid sensor snapshot");
}

static unsigned erase_failures;
static bool bad_sector(const void *ctx, uint32_t off)
{
    if (off != CAN_BASE)
        return log_erase(ctx, off);
    ++erase_failures;
    return false;
}

static void quarantine(void)
{
    fresh();
    JournalIO io = log_io;
    io.erase = bad_sector;
    g.history.rings[HIST_CAN - 1].io = &io;
    c3_can_fault(C3_CAN_BUS_OFF, 1, now);
    seconds(30);
    assert(erase_failures == 1);
    event(WARNING);
    seconds(2);
    assert(g.history.rings[HIST_EVENT - 1].latest == 2); // during CAN backoff
    seconds(668);
    assert(erase_failures == 1 && !g.history.backoff && !g.history.used);
    assert(g.history.rings[HIST_TREND - 1].latest == 2);
    assert(latest(HIST_EVENT)[12] == WARNING && (page[3] & 2));
    assert(latest(HIST_CAN)[12] == 22 && rd32(page + 8) == 129);
    boot(0);
    assert(latest(HIST_CAN)[12] == 22 && page[2] == 1);
    puts("PASS failed CAN sector quarantined, one erase attempt in 700 s, warning and both trends saved");
}

static unsigned erase_calls;
static bool refuse_erase(const void *ctx, uint32_t off)
{
    (void)ctx;
    assert(off > LIFE_BASE); // never sacrifice the last good checkpoint
    ++erase_calls;
    return false;
}

static void preserve_latest(void)
{
    fresh();
    Journal *j = &g.history.rings[HIST_LIFE - 1];
    uint8_t payload[JOURNAL_LIFE_BYTES] = {0};
    for (unsigned i = 2; i <= 25; ++i) {
        wr32(payload + 4, i);
        assert(journal_append(j, payload));
    }
    JournalIO io = log_io;
    io.erase = refuse_erase;
    j->io = &io;
    for (unsigned i = 0; i < 40; ++i)
        assert(!journal_append(j, payload));
    assert(erase_calls == 31 && j->latest == 25);
    uint32_t cursor;
    unsigned n;
    assert(journal_page(j, 0, 1, payload, &n, &cursor));
    assert(n == 1 && rd32(payload) == 25 && rd32(payload + 4) == 25);
    puts("PASS all other sectors unavailable, newest valid checkpoint preserved");
}

static unsigned read_failures;
static uint32_t reject_at;
static bool reject_read(const void *ctx, uint32_t off, void *dst, size_t n)
{
    if (off == reject_at && read_failures) {
        --read_failures;
        return false;
    }
    return log_read(ctx, off, dst, n);
}

static void restart_with(const C3Hal *test_hal)
{
    uint8_t mac[6];
    memcpy(mac, g.mac, sizeof mac);
    A.powered = false;
    c3_init(test_hal, mac, now);
}

static void open_retry(void)
{
    fresh();
    C3Hal test_hal = hal;
    JournalIO io = trend_io;
    io.read = reject_read;
    test_hal.trend = &io;
    reject_at = 0;
    read_failures = 1;
    restart_with(&test_hal);
    assert(g.history.fault && g.history.opening && !read_failures);
    c3_can_fault(C3_CAN_NO_ACK, 10, now);
    seconds(601);
    assert(!g.history.opening && !g.history.backoff && !g.history.used);
    assert(g.history.rings[HIST_TREND - 1].latest == 2);
    assert(latest(HIST_CAN)[12] == 19 && rd32(page + 28) == 10);
    read_failures = 100;
    restart_with(&test_hal);
    c3_can_fault(C3_CAN_BUS_OFF, 2, now);
    seconds(60);
    assert(g.history.opening && read_failures >= 87);
    assert(latest(HIST_CAN)[12] == 22 && latest(HIST_EVENT)[12] == HIST_BOOT);
    assert(rd32(latest(HIST_LIFE) + 104) == 2);
    read_failures = 0;
    seconds(6);
    assert(!g.history.opening);
    puts("PASS startup trend read retry after 5 s, continued CAN, events and lifetime during outage");
}

static void lifetime_retry(void)
{
    fresh();
    g.rx = 400;
    seconds(60);
    C3Hal test_hal = hal;
    JournalIO io = log_io;
    io.read = reject_read;
    test_hal.diag = &io;
    reject_at = LIFE_BASE;
    read_failures = 1;
    restart_with(&test_hal);
    unsigned writes = A.log_writes;
    g.rx = 70;
    c3_temperature(1320, now);
    c3_temperature_fault(now);
    seconds(4);
    assert(A.log_writes == writes && g.history.opening);
    seconds(5);
    uint8_t *p = latest(HIST_LIFE);
    assert(!g.history.opening && rd32(p + 4) == 2 && rd32(p + 24) == 470);
    assert(rd16(p + 8) == 250 && rd32(p + 144) == 1);
    boot(0);
    p = latest(HIST_LIFE);
    assert(rd32(p + 4) == 3 && rd32(p + 24) == 470 && rd32(p + 144) == 1);
    run(100);
    read_failures = 100;
    restart_with(&test_hal);
    g.rx = 20;
    c3_can_fault(C3_CAN_BUS_OFF, 1, now);
    seconds(306);
    assert(rd32(latest(HIST_LIFE) + 24) == 20 && page[3] == 2);
    assert(latest(HIST_CAN)[12] == 22 && page[3] == 3);
    assert(rd32(latest(HIST_EVENT) + 4) == 4 && rd32(latest(HIST_TREND) + 4) == 4);
    read_failures = 0;
    seconds(6);
    p = latest(HIST_LIFE);
    assert(rd32(p + 4) == 4 && rd32(p + 24) == 490 && !g.history.opening);
    puts("PASS no zero lifetime save during read fault, pre-recovery RAM counters added once");
}

static void interrupted_startup(void)
{
    fresh();
    boot(0); // lifetime #2 written, startup event still only in RAM
    C3Hal test_hal = hal;
    JournalIO io = log_io;
    io.read = reject_read;
    test_hal.diag = &io;
    reject_at = LIFE_BASE;
    read_failures = 4;
    restart_with(&test_hal);
    seconds(10);
    assert(g.history.opening);
    uint32_t id = rd32(latest(HIST_EVENT) + 4);
    assert(id == 2);
    read_failures = 0;
    seconds(8);
    assert(!g.history.opening && g.history.fault);
    assert(rd32(latest(HIST_LIFE) + 4) == 3);
    assert(latest(HIST_EVENT)[12] == HIST_ROLLBACK && rd32(page + 12) == id);
    c3_can_fault(C3_CAN_BUS_OFF, 1, now);
    assert(rd32(latest(HIST_CAN) + 4) == id);
    boot(0);
    assert(g.history.boot == 4);
    puts("PASS interrupted startup with delayed lifetime recovery keeps one history session");
}

static void rollback(void)
{
    fresh();
    run(200);
    boot(0);
    run(400);
    assert(g.history.boot == 2);
    A.diag[LIFE_BASE + JOURNAL_LIFE_BYTES + 12] ^= 1;
    boot(0);
    run(400);
    assert(g.history.boot == 3 && g.history.fault);
    uint8_t *p = latest(HIST_EVENT);
    assert(page[2] == 4 && page[3] == 3 && p[12] == HIST_BOOT && rd32(p + 4) == 3);
    assert(p[44] == HIST_ROLLBACK && rd32(p + 36) == 3);
    assert(p[76] == HIST_BOOT && rd32(p + 68) == 2);
    assert(p[108] == HIST_BOOT && rd32(p + 100) == 1);
    boot(0);
    assert(g.history.boot == 4);
    puts("PASS corrupt latest lifetime recovered with consecutive boot IDs and rollback event");
}

static void verify_retry(void)
{
    fresh();
    JournalIO io = log_io;
    io.read = reject_read;
    g.history.rings[HIST_CAN - 1].io = &io;
    reject_at = CAN_BASE;
    read_failures = 1;
    c3_can_fault(C3_CAN_BUS_OFF, 1, now);
    assert(latest(HIST_CAN)[12] == 22 && page[2] == 1 && page[3] == 3);
    assert(!read_failures && g.history.used == 1);
    run(5700);
    assert(latest(HIST_CAN)[12] == 22 && page[2] == 1 && page[3] == 3);
    assert(!g.history.used && rd32(page + 8) == 1 && rd32(latest(HIST_LIFE) + 104) == 1);
    // A real subsequent row with exactly the same payload is still allowed.
    fresh();
    g.history.rings[HIST_CAN - 1].io = &io;
    read_failures = 1;
    for (unsigned i = 0; i < 2; ++i) {
        c3_can_fault(C3_CAN_BUS_OFF, 1, now);
        assert(latest(HIST_CAN)[12] == 22 && page[2] == 1);
    }
    run(5700);
    assert(latest(HIST_CAN)[12] == 22 && page[2] == 2);
    assert(rd32(page + 28) == 1 && rd32(page + 60) == 1);
    assert(rd32(latest(HIST_LIFE) + 104) == 2);
    puts("PASS lost verify read is idempotent, two identical real events retained");
}

static void loaded(void)
{
    fresh();
    cfg_now.mode = 5;
    cfg_now.baud = 921600;
    apply_hw();
    uint8_t payload[93];
    for (unsigned i = 0; i < 700000; ++i) {
        ++now;
        if (!(i % 250))
            c3_temperature((i / 250 & 1) ? 0 : 1320, now);
        unsigned n = ((i % 100) + 1) * 9216 / 100 - (i % 100) * 9216 / 100;
        memset(payload, 1 + i % 100, n);
        c3_input(C3_USB, payload, n, now);
        c3_tick(now);
        assert(A.n == n && A.port == C3_UART && !memcmp(A.data, payload, n));
        A.n = 0;
    }
    assert(g.rx == 64512000 && g.tx == g.rx && !g.stats.drops && !g.history.dropped);
    assert(g.history.rings[HIST_TREND - 1].latest == 2);
    assert(rd32(latest(HIST_LIFE) + 144) == 1400);
    // Simulate a separate burst of non-mergeable events while a trend waits.
    g.now = now += 200000;
    history_tick();
    for (unsigned i = 0; i < HISTORY_DEPTH * 2; ++i)
        history_event(SAVED, 1);
    assert(g.history.dropped);
    uint8_t *p = latest(HIST_TREND);
    assert(page[2] == 3 && rd16(p + 26) == 300);
    puts("PASS M05 64,512,000 bytes in 700 s, 1400 NTC episodes, no lost trends under pressure");
}

static size_t quota;
static size_t usb_writer(unsigned port, const uint8_t *p, size_t n)
{
    (void)p;
    assert(port == C3_USB);
    if (n > quota)
        n = quota;
    quota -= n;
    return n;
}

static void usb_accounting(void)
{
    C3Hal test_hal = hal;
    test_hal.write = usb_writer;
    fresh();
    g.h = &test_hal;
    cfg_now.mode = 5;
    cfg_now.packet = 1;
    cfg_now.reliable = 0;
    apply_hw();
    quota = 0;
    input(0, "A");
    run(120);
    assert(g.rx == 1 && g.tx == 0 && g.stats.drops == 1 && !g.output.used);
    assert(rd32(latest(HIST_LIFE) + 40) == 1);
    cfg_now.reliable = 1;
    uint8_t full[PAYLOAD] = {1};
    for (unsigned i = 0; i <= DOWN; ++i) {
        c3_input(C3_UART, full, PAYLOAD, ++now);
        c3_tick(now);
    }
    assert(g.stats.drops == 1 + PAYLOAD);
    purge(false);
    assert(g.stats.drops == 1 + (DOWN + 1) * PAYLOAD);
    for (unsigned i = 0; i <= 22; ++i) {
        quota = i;
        clear_stats();
        input(0, "ABCD");
        run(1);
        purge(false);
        unsigned sent = i <= 14 ? 0 : i >= 18 ? 4 : i - 14;
        assert(g.rx == 4 && g.tx == sent && g.stats.drops == 4 - sent);
    }
    puts("PASS USB expiry, overflow and purge at every header, payload and CRC offset");
}

int main(void)
{
    transitions();
    fault_counts();
    quarantine();
    preserve_latest();
    open_retry();
    lifetime_retry();
    interrupted_startup();
    rollback();
    verify_retry();
    loaded();
    usb_accounting();
    return 0;
}
