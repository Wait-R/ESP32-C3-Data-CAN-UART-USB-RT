// Host simulation. Only the SDK and peripheral events are mocked.
#define main original_main
#include "nodes.c"
#undef main
#include <stdatomic.h>
#define IRAM_ATTR
enum {
    GPIO_NUM_7 = 7,
    GPIO_NUM_6 = 6,
    GPIO_NUM_5 = 5,
    GPIO_NUM_4 = 4,
    GPIO_NUM_NC = -1,
    GPIO_MODE_OUTPUT = 1,
    UART_NUM_1 = 1,
    UART_PIN_NO_CHANGE = -1,
    UART_PARITY_DISABLE,
    UART_PARITY_ODD,
    UART_PARITY_EVEN,
    UART_DATA_7_BITS,
    UART_DATA_8_BITS,
    UART_STOP_BITS_1,
    UART_STOP_BITS_2,
    UART_HW_FLOWCTRL_DISABLE,
    UART_SCLK_DEFAULT,
    UART_FIFO_OVF,
    UART_DATA,
    TWAI_CLK_SRC_APB,
    TWAI_ERROR_BUS_OFF,
    TWAI_ERROR_ACTIVE = 0,
    ESP_OK = 0,
    ESP_ERR_NO_MEM = 1,
    ESP_ERR_INVALID_STATE = 2,
    pdFALSE = 0,
    pdTRUE = 1
};
#define ESP_ERROR_CHECK(x) assert((x) == 0)
typedef int QueueHandle_t, BaseType_t, uart_parity_t, esp_err_t;
typedef void *twai_node_handle_t;
typedef struct {
    int rx_buffer_size, tx_buffer_size;
} usb_serial_jtag_driver_config_t;
typedef struct {
    int type;
} uart_event_t;
typedef struct {
    int baud_rate, data_bits, parity, stop_bits, flow_ctrl, source_clk;
} uart_config_t;
typedef struct {
    bool arb_lost, ack_err, bit_err, form_err, stuff_err;
} twai_error_flags_t;
typedef struct {
    twai_error_flags_t err_flags;
} twai_error_event_data_t;
typedef struct {
    bool is_tx_success;
} twai_tx_done_event_data_t;
typedef struct {
    int unused;
} twai_rx_done_event_data_t;
typedef struct {
    struct {
        unsigned id, ide, rtr, dlc, fdf;
    } header;
    uint8_t *buffer;
    unsigned buffer_len;
} twai_frame_t;
typedef struct {
    int state;
} twai_node_status_t;
typedef struct {
    int old_sta, new_sta;
} twai_state_change_event_data_t;
typedef struct {
    unsigned brp, tseg_1, tseg_2, sjw;
} twai_timing_advanced_config_t;
typedef struct {
    struct {
        int tx, rx, bus_off_indicator, quanta_clk_out;
    } io_cfg;
    int clk_src;
    struct {
        unsigned bitrate;
    } bit_timing;
    int fail_retry_cnt, tx_queue_depth;
    struct {
        bool enable_listen_only;
    } flags;
} twai_onchip_node_config_t;
typedef struct {
    bool (*on_rx_done)(void *, const twai_rx_done_event_data_t *, void *);
    bool (*on_tx_done)(void *, const twai_tx_done_event_data_t *, void *);
    bool (*on_error)(void *, const twai_error_event_data_t *, void *);
    bool (*on_state_change)(void *, const twai_state_change_event_data_t *, void *);
} twai_event_callbacks_t;
static unsigned attempts, fail_once, nevents, received, tx_calls, usb_n;
static unsigned recover_calls;
static bool fail_recovery, resume_on_delete;
static int hw_state;
static twai_timing_advanced_config_t bt;
static twai_onchip_node_config_t node_config;
static twai_event_callbacks_t cbs;
static twai_frame_t current_rx;
static const twai_frame_t *pending;
static void *callback_cookie;
static uint8_t queue[48][sizeof(C3Can) + sizeof(unsigned)];
static uint8_t usb_buf[1024];
static int twai_new_node_onchip(const twai_onchip_node_config_t *c, void **out)
{
    attempts++;
    if (fail_once) {
        fail_once--;
        return 1;
    }
    *out = &node_config;
    hw_state = TWAI_ERROR_ACTIVE;
    node_config = *c;
    return ESP_OK;
}
static int twai_node_transmit(void *handle, const twai_frame_t *t, int timeout)
{
    assert(handle == &node_config && timeout == 0 && !pending);
    if (hw_state == TWAI_ERROR_BUS_OFF)
        return 1;
    pending = t;
    tx_calls++;
    return ESP_OK;
}
static int twai_node_recover(void *handle)
{
    assert(handle == &node_config && hw_state == TWAI_ERROR_BUS_OFF);
    ++recover_calls;
    return fail_recovery ? 1 : ESP_OK;
}
static void change_state(int target);
static int twai_node_disable(void *handle)
{
    assert(handle == &node_config);
    if (hw_state == TWAI_ERROR_BUS_OFF)
        return ESP_ERR_INVALID_STATE;
    hw_state = TWAI_ERROR_BUS_OFF;
    return ESP_OK;
}
static int twai_node_delete(void *handle)
{
    assert(handle == &node_config);
    if (resume_on_delete) {
        resume_on_delete = false;
        change_state(TWAI_ERROR_ACTIVE);
    }
    if (hw_state != TWAI_ERROR_BUS_OFF)
        return ESP_ERR_INVALID_STATE;
    pending = NULL;
    return ESP_OK;
}
static int twai_node_receive_from_isr(void *handle, twai_frame_t *m)
{
    assert(handle == &node_config);
    m->header = current_rx.header;
    if (m->header.dlc <= 8 && !m->header.rtr)
        memcpy(m->buffer, current_rx.buffer, m->header.dlc);
    return ESP_OK;
}
static int push_rx(const void *f, size_t len)
{
    assert(len == sizeof queue[0]);
    if (nevents == 48)
        return pdFALSE;
    memcpy(queue[nevents++], f, len);
    return pdTRUE;
}
static int pop_rx_checked(int handle, void *out, size_t len)
{
    if (handle != 2 || len != sizeof queue[0] || !nevents)
        return pdFALSE;
    memcpy(out, queue, len);
    memmove(queue, queue + 1, (--nevents) * len);
    return pdTRUE;
}
static int read_usb(uint8_t *b, unsigned n)
{
    if (usb_n > 0) {
        unsigned u = usb_n;
        assert(u <= n);
        memcpy(b, usb_buf, u);
        usb_n = 0;
        return u;
    }
    return 0;
}
#define xQueueSendFromISR(h, f, w) push_rx(f, sizeof(*(f)))
#define xQueueReceiveFromISR(h, f, w) pop_rx_checked(h, f, sizeof(*(f)))
#define xQueueReceive(h, f, t) pop_rx_checked(h, f, sizeof(*(f)))
#define xQueueReset(h)                                                                                       \
    do {                                                                                                     \
        if ((h) == 2)                                                                                        \
            nevents = 0;                                                                                     \
    } while (0)
#define xQueueCreate(n, s) 2
static uint32_t clock_ms(void) { return now; }
#define gpio_reset_pin(h) 0
#define gpio_set_level(h, v) 0
#define gpio_set_direction(h, d) 0
#define twai_node_reconfig_timing(h, b, c) (bt = *(b), 0)
#define twai_node_register_event_callbacks(h, c, ctx) (callback_cookie = (ctx), cbs = *(c), 0)
#define twai_node_enable(h) 0
#define twai_node_get_info(h, s, d) ((s)->state = hw_state, 0)
#define usb_serial_jtag_driver_install(c) ((void)(c), 0)
#define usb_serial_jtag_driver_uninstall() 0
#define usb_serial_jtag_wait_tx_done(t) 0
#define usb_serial_jtag_is_connected() true
static size_t usb_limit = 1024;
#define usb_serial_jtag_write_bytes(b, n, t) wire(C3_USB, b, (n) < usb_limit ? (n) : usb_limit)
#define usb_serial_jtag_read_bytes(b, n, t) read_usb(b, n)
#define uart_param_config(h, c) ((void)(c), 0)
#define uart_driver_install(u, a, b, c, q, f) (*(q) = 1, 0)
#define uart_set_pin(a, b, c, d, e) 0
#define uart_set_rx_full_threshold(h, l) 0
#define uart_set_rx_timeout(h, n) 0
#define uart_tx_chars(h, b, n) wire(C3_UART, (const uint8_t *)(b), n)
#define uart_flush_input(h) ((void)0)
#define uart_ll_txfifo_rst(h) ((void)0)
#define uart_read_bytes(h, b, n, t) 0
#define current wired_current
#define bus wired_bus
#define C3_WIRED_TEST
#include "../main/wired.c"
#undef current
#undef bus
static C3Hal test_hal;
static void tick_hw(unsigned ms)
{
    while (ms--) {
        now++;
        wired_poll();
        c3_tick(now);
    }
}
static void rx_in(unsigned id)
{
    static uint8_t b[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    current_rx = (twai_frame_t){.header = {.id = id, .dlc = 8}, .buffer = b, .buffer_len = 8};
    cbs.on_rx_done(wired_bus, NULL, callback_cookie);
    received++;
}
static void complete_tx(bool ok)
{
    assert(pending);
    pending = NULL;
    cbs.on_tx_done(wired_bus, &(twai_tx_done_event_data_t){.is_tx_success = ok}, callback_cookie);
}
static void usb_in(unsigned id)
{
    uint8_t b[14] = {0, 8, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7};
    wr32(b + 2, id);
    usb_n = frame(usb_buf, CAN_FRAME, 0, b, 14);
}
static void ticket_in(unsigned id, uint16_t ticket)
{
    usb_in(id);
    wr16(usb_buf + 10, ticket);
    wr32(usb_buf + 28, checksum(usb_buf + 8, 20));
}

static void change_state(int target)
{
    twai_state_change_event_data_t event = {.old_sta = hw_state, .new_sta = target};
    hw_state = target;
    assert(cbs.on_state_change);
    cbs.on_state_change(wired_bus, &event, callback_cookie);
    if (target == TWAI_ERROR_ACTIVE)
        pending = NULL; // IDF releases the previous TX slot when recovery completes
}

static void recovery_test(void)
{
    A.n = 0;
    clear_stats();
    cfg_now.reliable = 1;
    last_status = now;
    ticket_in(0x123, 51);
    tick_hw(1);
    assert(pending);
    change_state(TWAI_ERROR_BUS_OFF);
    tick_hw(249);
    assert(recover_calls == 1 && recovering && !A.n);
    tick_hw(8);
    change_state(TWAI_ERROR_ACTIVE);
    tick_hw(1);
    assert(g.can_counts[CAN_ABORTED] == 1 && !recovering && !transmitting);
    assert(A.n == 19 && rd16(A.data + 10) == 51 && A.data[14] == TX_ABORTED);

    // Controller recovered at t+259, then entered bus-off again at t+323.
    // The t+250 and t+500 status reads both see bus-off.
    for (unsigned i = 0; i < 32; ++i) {
        usb_in(0x123);
        tick_hw(1);
        cbs.on_error(wired_bus, &(twai_error_event_data_t){.err_flags = {.bit_err = true}}, callback_cookie);
        complete_tx(false);
        tick_hw(1);
    }
    change_state(TWAI_ERROR_BUS_OFF);
    usb_in(0x124);
    tick_hw(177);
    assert(recover_calls == 2 && recovering && g.cq.tx.used == 1);
    assert(g.can_counts[CAN_BUS_OFF] == 2 && g.can_counts[CAN_RECOVERED] == 1);
    tick_hw(500);
    assert(recover_calls == 2 && !pending);
    change_state(TWAI_ERROR_ACTIVE);
    tick_hw(1);
    assert(pending && pending->header.id == 0x124);
    complete_tx(true);
    tick_hw(1);
    assert(g.can_counts[CAN_RECOVERED] == 2 && g.can_counts[CAN_OK] == 1);

    // A failed API call must retry. Two transitions between core polls
    // must count independently and a real TX outcome supersedes an abort.
    A.n = 0;
    last_status = now;
    ticket_in(0x125, 52);
    tick_hw(1);
    change_state(TWAI_ERROR_BUS_OFF);
    complete_tx(false);
    fail_recovery = true;
    tick_hw(249);
    assert(recover_calls == 3 && !recovering && g.can_counts[CAN_BUS_OFF] == 3);
    fail_recovery = false;
    tick_hw(250);
    assert(recover_calls == 4 && recovering && g.can_counts[CAN_BUS_OFF] == 3);
    change_state(TWAI_ERROR_ACTIVE);
    change_state(TWAI_ERROR_BUS_OFF);
    tick_hw(250);
    assert(recover_calls == 5 && recovering && g.can_counts[CAN_BUS_OFF] == 4);
    change_state(TWAI_ERROR_ACTIVE);
    tick_hw(1);
    assert(!recovering && g.can_counts[CAN_RECOVERED] == 4 && g.can_counts[CAN_ABORTED] == 1);
    assert(A.n == 19 && rd16(A.data + 10) == 52 && A.data[14] == TX_FAILED);
    puts("PASS rapid bus-off recurrence, failed recovery retry, TX retirement and queued send after recovery");
}

static void recovery_stop_test(void)
{
    A.n = 0;
    clear_stats();
    recover_calls = 0;
    last_status = now;
    hw_state = TWAI_ERROR_BUS_OFF; // Initial state sampled by enable(), no ISR.
    tick_hw(250);
    assert(recover_calls == 1 && recovering && g.can_counts[CAN_BUS_OFF] == 1);
    change_state(TWAI_ERROR_BUS_OFF); // Duplicate notification for this outage.
    change_state(TWAI_ERROR_ACTIVE);
    tick_hw(1);
    assert(!recovering && g.can_counts[CAN_BUS_OFF] == 1 && g.can_counts[CAN_RECOVERED] == 1);

    ticket_in(0x126, 53);
    tick_hw(1);
    assert(pending);
    change_state(TWAI_ERROR_BUS_OFF);
    tick_hw(248);
    assert(recover_calls == 2 && recovering);
    resume_on_delete = true; // Recovered between disable() and delete().
    purge(false);
    assert(!wired_bus && !pending && !recovering && !resume_on_delete);
    assert(g.can_counts[CAN_RECOVERED] == 2 && g.can_counts[CAN_ABORTED] == 1);
    tick_hw(1);
    assert(wired_bus);
    ticket_in(0x127, 54);
    tick_hw(10);
    assert(!A.n && pending && pending->header.id == 0x127);
    complete_tx(true);
    tick_hw(1);
    assert(A.n == 19 && rd16(A.data + 10) == 54 && A.data[14] == TX_OK);
    puts("PASS initial bus-off and recovery racing a route change, no stale TX outcome");
}

static void event_test(void)
{
    clear_stats();
    c3_can_fault(C3_CAN_BUS_OFF, 1, now);
    for (int i = 0; i < 32; ++i) {
        c3_can_fault(C3_CAN_TX_ERROR, 1, now);
        c3_can_fault(C3_CAN_BIT_ERROR, 1, now);
    }
    const uint8_t *h = g.stats.history;
    assert(h[0] == 20 && h[5] == 25 && h[10] == 22 && h[15] == 0);
    assert(g.can_counts[CAN_FAILED] == 32 && g.can_counts[CAN_BIT_ERR] == 32);
    assert(g.stats.errors == 33 && g.stats.drops == 32);
    g.dirty = false; // A save finished in the middle of the same second.
    c3_can_fault(C3_CAN_BIT_ERROR, 1, now);
    assert(g.dirty && g.stats.errors == 34 && h[5] == 25);
    now += 1000;
    c3_can_fault(C3_CAN_BIT_ERROR, 1, now);
    assert(h[0] == 20 && h[5] == 20 && rd32(h + 1) == rd32(h + 6) + 1);
    clear_stats();
    c3_can_fault(C3_CAN_BIT_ERROR, 1, now);
    assert(h[0] == 20 && h[5] == 0);
    puts("PASS interleaved CAN events deduplicate per second, counters retain every failure");
}

static void stats_queue_test(void)
{
    enum { SIZE = 18 + 4 * CAN_COUNTERS };
    clear_stats();
    A.n = 0;
    usb_n = frame(usb_buf, CAN_STATS, 101, NULL, 0);
    usb_n += frame(usb_buf + usb_n, CAN_STATS, 102, NULL, 0);
    tick_hw(1);
    assert(A.n == 2 * SIZE && rd16(A.data + 10) == 101 && rd16(A.data + SIZE + 10) == 102);

    // Full FIFO under backpressure: bound telemetry, preserve data and tickets.
    A.n = 0;
    usb_limit = 0;
    ticket_in(0x123, 99);
    tick_hw(1);
    complete_tx(true);
    rx_in(0x124);
    assert((CAN_STATS_DEPTH + 1) * 18 <= sizeof usb_buf);
    for (unsigned i = 0; i <= CAN_STATS_DEPTH; ++i)
        usb_n += frame(usb_buf + usb_n, CAN_STATS, 201 + i, NULL, 0);
    tick_hw(1);
    assert(!A.n && g.stats.drops == 1 && g.stats.history[0] == OVERFLOW);
    usb_limit = 3;
    tick_hw(1000);
    assert(A.n == SIZE * CAN_STATS_DEPTH + 32 + 19);
    unsigned stats = 0, receipts = 0, frames = 0;
    for (unsigned pos = 0; pos < A.n;) {
        const uint8_t *p = A.data + pos;
        unsigned len = 18 + rd16(p + 12);
        assert(pos + len <= A.n && rd32(p + len - 4) == checksum(p + 8, len - 12));
        if (p[9] == CAN_STATS) {
            assert(len == SIZE && rd16(p + 10) == 201 + stats++);
            // Snapshot captured before the main loop consumed the TX ISR.
            assert(rd32(p + 14 + CAN_OK * 4) == 0);
        } else if (p[9] == CAN_RESULT) {
            assert(stats <= 2 && rd16(p + 10) == 99 && p[14] == TX_OK);
            ++receipts;
        } else {
            assert(stats <= 2 && p[9] == CAN_FRAME && rd32(p + 16) == 0x124);
            ++frames;
        }
        pos += len;
    }
    assert(stats == CAN_STATS_DEPTH && frames == 1 && receipts == 1 && g.can_counts[CAN_OK] == 1);

    A.n = 0;
    usb_limit = 1024;
    cfg_now.mode = 4;
    cfg_now.usb_end = 1;
    uint8_t reply[2 + 4 * CAN_COUNTERS] = {0};
    for (unsigned i = 0; i < 3; ++i) {
        wr16(reply, 301 + i);
        wr32(reply + 2, 5000 + i);
        assert(can_remote(CAN_STATS, reply, sizeof reply));
    }
    memset(reply, 0, sizeof reply);
    can_tick();
    assert(A.n == 3 * SIZE);
    for (unsigned i = 0; i < 3; ++i) {
        assert(rd16(A.data + SIZE * i + 10) == 301 + i);
        assert(rd32(A.data + SIZE * i + 14) == 5000 + i);
    }
    // A configuration transition clears both the active partial reply and FIFO.
    A.n = 0;
    usb_limit = 3;
    wr16(reply, 304);
    assert(can_remote(CAN_STATS, reply, sizeof reply));
    wr16(reply, 305);
    assert(can_remote(CAN_STATS, reply, sizeof reply));
    can_tick();
    assert(A.n == 3 && g.cq.off == 3 && g.cq.stats.used == 1);
    can_purge();
    usb_limit = 1024;
    can_tick();
    assert(A.n == 3 && !g.cq.off && !g.cq.stats.used);
    cfg_now.mode = 6;
    cfg_now.usb_end = 0;
    puts("PASS M06 and M04 stats FIFO, bounded overflow, partial USB writes, data and receipt fairness");
}
// Exercise the USB parser, acknowledgments, and the actual 110 ms release window.
static void manage_usb(unsigned op, const void *data, unsigned len, unsigned code)
{
    A.n = 0;
    usb_n = management_frame(usb_buf, op, 99, data, len);
    tick_hw(1);
    if (g.answer_n)
        tick_hw(3);
    assert(A.n >= 19 && A.data[9] == (op | 128) && A.data[14] == code);
    assert(rd32(A.data + A.n - 4) == checksum(A.data + 8, A.n - 12));
    A.n = 0;
}

static void read_config(uint8_t cfg[CFG])
{
    manage_usb(READ, NULL, 0, 0);
    memcpy(cfg, A.data + 15, CFG);
    cfg[38] = cfg[39] = 0;
}

static void session_history_test(void)
{
    const twai_error_event_data_t format = {.err_flags = {.form_err = true}};
    const twai_error_event_data_t bit = {.err_flags = {.bit_err = true}};
    uint8_t page[HISTORY_PAGE];
    unsigned len, starts = attempts;
    unsigned old_format = g.can_counts[CAN_FORMAT_ERR], old_bit = g.can_counts[CAN_BIT_ERR];
    // No poll between an IRQ and the USB command consuming its counters.
    cbs.on_error(wired_bus, &format, callback_cookie);
    manage_usb(ENTER, key, sizeof key, 0);
    cbs.on_error(wired_bus, &format, callback_cookie);
    cbs.on_error(wired_bus, &bit, callback_cookie);
    manage_usb(LEAVE, NULL, 0, 0);
    cbs.on_error(wired_bus, &bit, callback_cookie);
    tick_hw(111);
    assert(!c3_paused() && wired_bus && attempts == starts);
    assert(g.can_counts[CAN_FORMAT_ERR] == old_format + 2 && g.can_counts[CAN_BIT_ERR] == old_bit + 2);
    assert(history_read(HIST_CAN, 0, page, &len) == 0);
    unsigned counts[2][2] = {0};
    for (unsigned j = 0; j < page[2]; ++j) {
        const uint8_t *p = page + 8 + j * JOURNAL_RECORD_BYTES;
        if (p[12] == 20 || p[12] == 21) {
            assert(p[13] == 6 && rd32(p + 24) == 500000);
            counts[p[12] - 20][!!(p[14] & 16)] += rd32(p + 20);
        }
    }
    for (unsigned i = 0; i < 2; ++i)
        assert(counts[i][0] == 1 && counts[i][1] == 1);
    puts("PASS CAN history separates pre-ENTER, in-session and post-LEAVE interrupts without restarting TWAI");
}

static void apply_transition_test(void)
{
    uint8_t cfg[CFG];
    unsigned starts = attempts;
    manage_usb(ENTER, key, sizeof key, 0);
    read_config(cfg);
    manage_usb(APPLY, cfg, CFG, 0);
    cfg[0] = 'X';
    cfg[34] = 12;
    manage_usb(APPLY, cfg, CFG, 0);
    assert(wired_bus && attempts == starts && cfg_now.led == 12);
    wr32(cfg + 44, 250000);
    cfg[29] = 1;
    fail_config = 0;
    manage_usb(APPLY, cfg, CFG, 5);
    assert(wired_bus && cfg_now.can == 500000 && !cfg_now.listen && attempts == starts);
    // IRQ belongs to the old node even when consumed by the successful save.
    cbs.on_error(wired_bus, &(twai_error_event_data_t){.err_flags = {.form_err = true}}, callback_cookie);
    manage_usb(APPLY, cfg, CFG, 0);
    assert(!wired_bus && cfg_now.can == 250000 && cfg_now.listen);
    bool found = false;
    for (unsigned j = 0; j < g.history.used; ++j) {
        const HistoryItem *item = &g.history.queue[j];
        const uint8_t *p = item->bytes;
        if (item->kind == HIST_CAN && p[12] == 21) {
            assert(p[13] == 6 && rd32(p + 24) == 500000 && !(p[14] & 8));
            found = true;
        }
    }
    assert(found);
    wr32(cfg + 44, 125000);
    manage_usb(APPLY, cfg, CFG, 0);
    wr32(cfg + 44, 250000);
    manage_usb(APPLY, cfg, CFG, 0);
    tick_hw(300);
    assert(!wired_bus && attempts == starts);
    manage_usb(LEAVE, NULL, 0, 0);
    tick_hw(109);
    assert(g.delayed && !wired_bus);
    tick_hw(2);
    assert(wired_bus && attempts == starts + 1 && node_config.bit_timing.bitrate == 250000);
    assert(node_config.flags.enable_listen_only && node_config.io_cfg.tx == GPIO_NUM_NC);
    manage_usb(ENTER, key, sizeof key, 0);
    cfg[29] = 0;
    manage_usb(APPLY, cfg, CFG, 0);
    assert(!wired_bus);
    c3_usb_lost(now);
    tick_hw(111);
    assert(wired_bus && !node_config.flags.enable_listen_only);
    manage_usb(ENTER, key, sizeof key, 0);
    cfg[24] = 5;
    manage_usb(APPLY, cfg, CFG, 0);
    assert(!wired_bus);
    manage_usb(LEAVE, NULL, 0, 0);
    tick_hw(111);
    assert(!wired_bus && wired_current.mode == 5);
    manage_usb(ENTER, key, sizeof key, 0);
    cfg[24] = 6;
    wr32(cfg + 44, 500000);
    manage_usb(APPLY, cfg, CFG, 0);
    tick_hw(59999);
    assert(g.host && !wired_bus);
    tick_hw(112);
    assert(!c3_paused() && wired_bus && node_config.bit_timing.bitrate == 500000);
    starts = attempts;
    unsigned ops[] = {ENTER, APPLY, LEAVE};
    for (unsigned i = 0; i < 3; ++i) {
        A.n = 0;
        unsigned n = management_frame(host, ops[i], 45, i == 0 ? key : cfg, i == 0 ? 16 : i == 1 ? CFG : 0);
        c3_input(C3_UART, host, n, now);
        tick_hw(1);
        assert(A.port == C3_UART && A.n == 19 && !A.data[14] && A.data[9] == (ops[i] | 128));
    }
    tick_hw(111);
    assert(!c3_paused() && wired_bus && starts == attempts);
    manage_usb(ENTER, key, sizeof key, 0);
    g.hot = true;
    manage_usb(LEAVE, NULL, 0, 0);
    tick_hw(111);
    assert(c3_paused() && !wired_bus && !c3_config_holds_can());
    g.hot = false;
    tick_hw(1);
    assert(wired_bus);
    g.guest = true;
    end_guest();
    assert(g.delayed && !c3_config_holds_can());
    tick_hw(1);
    assert(!wired_bus);
    tick_hw(110);
    assert(!c3_paused() && wired_bus);
    A.n = 0;
    puts("PASS real USB/UART APPLY, NVS failure, old fault context, multiple saves, listen, timeout and USB loss");
}

static void rx_pause_test(void)
{
    apply_hw();
    const unsigned bursts[] = {48, 1, 32, 256};
    unsigned starts = attempts;
    for (unsigned i = 0; i < 1000; i++) {
        unsigned seen = g.can_counts[CAN_RECEIVED], drops = g.can_counts[CAN_RX_LOST];
        BusRx stale = {.generation = atomic_load(&rx_generation)};
        rx_in(0x112); // already queued when the host enters
        manage_usb(ENTER, key, sizeof key, 0);
        assert(wired_bus && c3_paused());
        rx_in(0x113);
        manage_usb(READ, NULL, 0, 0);
        manage_usb(LEAVE, NULL, 0, 0);
        tick_hw(109);
        assert(g.delayed && c3_paused());
        for (unsigned j = 0; j < bursts[i % 4]; ++j)
            rx_in(0x201);
        now++;
        wired_poll();
        rx_in(0x5aa); // ISR between the final poll and release tick
        c3_tick(now);
        assert(!c3_paused() && attempts == starts);
        assert(push_rx(&stale, sizeof stale)); // simulate a late queue insertion
        rx_in(0x304);
        tick_hw(3);
        assert(g.can_counts[CAN_RECEIVED] == seen + 1 && g.can_counts[CAN_RX_LOST] == drops);
        assert(A.n == 32 && rd32(A.data + 16) == 0x304 && !nevents);
    }
    puts("PASS 1000 real ENTER/READ/LEAVE cycles, paused RX bursts, release ISR and fresh first frame");
}

static void tx_pause_test(void)
{
    // M06, M02 and the CAN end of M04 share the same hardware slot.
    for (unsigned mode = 6; mode >= 2; mode -= 2) {
        cfg_now.mode = mode;
        cfg_now.usb_end = 0;
        A.powered = g.radio_on;
        apply_hw();
        const uint8_t body[] = {0, 1, 0x23, 1, 0, 0, 42};
        assert(wired_bus && node_config.fail_retry_cnt == (mode == 6 ? 0 : -1));
        assert(can_enqueue(C3_CAN, body, sizeof body, mode == 2 ? 0 : 67));
        can_tick();
        assert(pending && transmitting);
        unsigned aborts = g.can_counts[CAN_ABORTED];
        void *old = callback_cookie;
        manage_usb(ENTER, key, sizeof key, 0);
        tick_hw(300);
        assert(!pending && !transmitting && !wired_bus && !g.cq.active);
        assert(g.can_counts[CAN_ABORTED] == aborts + 1);
        manage_usb(LEAVE, NULL, 0, 0);
        tick_hw(111);
        assert(!pending && wired_bus && !A.n);
        assert(can_enqueue(C3_CAN, body, sizeof body, mode == 2 ? 0 : 68));
        can_tick();
        cbs.on_tx_done(wired_bus, &(twai_tx_done_event_data_t){.is_tx_success = true}, old);
        tick_hw(1);
        assert(pending && transmitting && g.cq.active == (mode == 2 ? 0 : 68));
        complete_tx(true);
        tick_hw(1);
    }
    cfg_now.mode = 6;
    apply_hw();
    unsigned ok = g.can_counts[CAN_OK], aborted = g.can_counts[CAN_ABORTED];
    ticket_in(0x123, 75);
    tick_hw(1);
    complete_tx(true); // completion latched before ENTER, consumed during flush
    manage_usb(ENTER, key, sizeof key, 0);
    assert(g.can_counts[CAN_OK] == ok + 1 && g.can_counts[CAN_ABORTED] == aborted);
    manage_usb(LEAVE, NULL, 0, 0);
    tick_hw(111);
    assert(!A.n && !g.cq.results.used);
    ticket_in(0x123, 76);
    tick_hw(1);
    change_state(TWAI_ERROR_BUS_OFF);
    tick_hw(250);
    assert(recovering && pending);
    manage_usb(ENTER, key, sizeof key, 0);
    assert(!wired_bus && !recovering && !pending && g.can_counts[CAN_ABORTED] == aborted + 1);
    manage_usb(LEAVE, NULL, 0, 0);
    tick_hw(111);
    assert(wired_bus && !pending && !A.n);
    puts("PASS M02/M04/M06 in-flight TX cancelled, completed TX counted once, no stale receipts");
}

int main(void)
{
    static const uint8_t mac[] = {2, 1, 2, 3, 4, 0};
    fresh_pair();
    wired_init();
    test_hal = hal;
    test_hal.apply = wired_apply;
    test_hal.flush = wired_flush;
    test_hal.sync_can = wired_sync_can;
    test_hal.can_runtime = wired_can_runtime;
    test_hal.can_boundary = wired_can_boundary;
    test_hal.write = wired_write;
    test_hal.can = wired_can;
    cfg_now.mode = 6;
    cfg_now.can = 500000;
    cfg_now.listen = 0;
    cfg_now.reliable = 1;
    assert(persist(&g.nv));
    c3_init(&test_hal, mac, now);
    tick_hw(500);
    assert(!g.fault && wired_bus && !g.radio_on);
    unsigned rates[] = {20000, 50000, 100000, 125000, 250000, 800000, 1000000, 500000};
    for (unsigned i = 0; i < 8; i++) {
        cfg_now.can = rates[i];
        apply_hw();
        assert(node_config.clk_src == TWAI_CLK_SRC_APB && node_config.io_cfg.tx == 7 &&
               node_config.io_cfg.rx == 6);
        assert(bt.brp >= 2 && bt.brp <= 16384 && !(bt.brp % 2) && bt.tseg_1 >= 1 && bt.tseg_1 <= 16 &&
               bt.tseg_2 >= 1 && bt.tseg_2 <= 8 && bt.sjw >= 1 && bt.sjw <= 4);
        assert(rates[i] * bt.brp * (1 + bt.tseg_1 + bt.tseg_2) == 80000000);
        printf("PASS %u brp=%u tseg1=%u tseg2=%u sjw=%u\n", rates[i], bt.brp, bt.tseg_1, bt.tseg_2, bt.sjw);
    }
    assert(node_config.fail_retry_cnt == 0);
    session_history_test();
    apply_transition_test();
    // A local configuration session must not add a stop pulse to the bus when
    // CAN settings are unchanged. Keep this distinct from all other pauses.
    uint8_t host_frame[1042];
    unsigned host_len = management_frame(host_frame, ENTER, 35, key, sizeof key);
    for (unsigned i = 0; i < host_len; ++i)
        c3_input(C3_USB, host_frame + i, 1, now);
    tick_hw(160);
    assert(g.host && wired_bus && c3_paused() && c3_config_holds_can());
    unsigned attempts_before = attempts;
    apply_hw();
    tick_hw(1);
    assert(g.host && wired_bus && attempts == attempts_before && node_config.bit_timing.bitrate == 500000);
    // A changed CAN rate still stops the old node, but the replacement must
    // wait until the host has left and the 110 ms release window has elapsed.
    cfg_now.can = 250000;
    apply_hw();
    tick_hw(300);
    assert(g.host && !wired_bus && attempts == attempts_before && wired_current.can == 250000);
    host_len = management_frame(host_frame, LEAVE, 36, NULL, 0);
    for (unsigned i = 0; i < host_len; ++i)
        c3_input(C3_USB, host_frame + i, 1, now);
    tick_hw(160);
    assert(!g.host && !g.delayed && wired_bus && wired_current.can == 250000);
    // A non-configuration pause reason (overtemperature) still drops the node
    // during a host session; the queued replacement waits for the session exit.
    host_len = management_frame(host_frame, ENTER, 37, key, sizeof key);
    for (unsigned i = 0; i < host_len; ++i)
        c3_input(C3_USB, host_frame + i, 1, now);
    tick_hw(160);
    assert(g.host && wired_bus);
    g.hot = true;
    tick_hw(1);
    assert(g.host && !wired_bus);
    g.hot = false;
    tick_hw(1);
    assert(g.host && !wired_bus);
    host_len = management_frame(host_frame, LEAVE, 38, NULL, 0);
    for (unsigned i = 0; i < host_len; ++i)
        c3_input(C3_USB, host_frame + i, 1, now);
    tick_hw(160);
    assert(!g.host && wired_bus && wired_current.can == 250000);
    cfg_now.can = 500000;
    apply_hw();
    tick_hw(1);
    assert(wired_bus && node_config.bit_timing.bitrate == 500000);
    puts("PASS config host keeps same-CAN node alive; changes and other pauses still stop/restart");
    A.n = 0;
    stop_bus();
    attempts = 0;
    fail_once = 1;
    c3_init(&test_hal, mac, now);
    tick_hw(249);
    assert(attempts == 1 && !wired_bus && !g.fault && g.stats.history[0] == 24);
    tick_hw(1);
    assert(wired_bus && attempts == 2 && !c3_paused());
    stop_bus();
    attempts = 0;
    fail_once = 1;
    c3_init(&test_hal, mac, now);
    g.hot = true;
    tick_hw(500);
    assert(!wired_bus && attempts == 1);
    g.hot = false;
    tick_hw(1);
    assert(wired_bus && attempts == 2);
    puts("PASS TWAI retry after 250ms, other pause reasons retained");
    for (unsigned i = 0; i < 1000; i++) {
        usb_in(i);
        rx_in(1000 + i);
        tick_hw(1);
        assert(pending && pending->header.id == i && pending->buffer_len == 8 && pending->buffer[7] == 7);
        complete_tx(true);
        tick_hw(9);
        assert(A.n == (i + 1) * 32 && rd32(A.data + A.n - 16) == i + 1000);
    }
    A.n = 0;
    const unsigned bad[] = {1024, 78, 15, 5, 14};
    for (unsigned i = 0; i < sizeof bad / sizeof *bad; i++) {
        usb_in(1);
        memcpy(usb_buf + 32, usb_buf, 32);
        memcpy(usb_buf + 64, usb_buf, 32);
        wr16(usb_buf + 12, bad[i]);
        usb_buf[31] ^= 1;
        usb_n = 96;
        unsigned before = tx_calls;
        tick_hw(1);
        assert(pending && pending->header.id == 1);
        complete_tx(true);
        tick_hw(1);
        assert(pending && pending->header.id == 1);
        complete_tx(true);
        tick_hw(1);
        assert(tx_calls == before + 2);
    }
    assert(g.stats.errors >= 5);
    puts("PASS wired M06 duplex, corrupt length/CRC followed by two valid frames");
    for (unsigned i = 0; i < 32; ++i) {
        rx_in(i);
        usb_in(i);
        c3_input(C3_USB, usb_buf, usb_n, now);
        usb_n = 0;
    }
    for (unsigned i = 0; i < 32; ++i) {
        tick_hw(1);
        assert(pending && pending->header.id == i);
        complete_tx(true);
    }
    tick_hw(1);
    assert(A.n == 32 * 32);
    for (unsigned i = 0; i < 32; ++i)
        assert(rd32(A.data + i * 32 + 16) == i);
    A.n = 0;
    usb_in(100);
    tick_hw(1);
    usb_in(101);
    rx_in(77);
    tick_hw(500);
    assert(pending && pending->header.id == 100 && A.n == 32 && rd32(A.data + 16) == 77);
    complete_tx(true);
    tick_hw(1);
    assert(pending && pending->header.id == 101);
    complete_tx(true);
    A.n = 0;
    usb_limit = 0;
    rx_in(78);
    tick_hw(1);
    usb_in(102);
    tick_hw(500);
    assert(pending && pending->header.id == 102 && !A.n);
    complete_tx(true);
    usb_limit = 3;
    tick_hw(1);
    assert(A.n == 3);
    usb_limit = 0;
    unsigned before = g.stats.drops;
    for (unsigned i = 0; i < CAN_DEPTH + 1; ++i) {
        rx_in(i);
        tick_hw(1);
    }
    assert(g.stats.drops == before + 1);
    usb_limit = 1024;
    tick_hw(50);
    assert(A.n == 32 * (CAN_DEPTH + 1) && rd32(A.data + 16) == 78);
    for (unsigned i = 0; i <= CAN_DEPTH; ++i) {
        const uint8_t *p = A.data + i * 32;
        assert(rd32(p + 28) == checksum(p + 8, 20));
        if (i)
            assert(rd32(p + 16) == i);
    }
    A.n = 0;
    usb_limit = 0;
    cfg_now.reliable = 0;
    rx_in(99);
    tick_hw(150);
    usb_limit = 1024;
    tick_hw(1);
    assert(!A.n && !g.cq.rx.used);
    puts("PASS 32-frame bursts, independent CAN/USB stalls, partial writes, overflow and realtime expiry");
    clear_stats();
    for (unsigned i = 0; i < 2; ++i) {
        A.n = 0;
        ticket_in(0x123, 44 + i);
        tick_hw(10);
        assert(pending && !A.n);
        if (i)
            cbs.on_error(wired_bus, &(twai_error_event_data_t){.err_flags = {.ack_err = true}}, callback_cookie);
        complete_tx(!i);
        tick_hw(1);
        assert(A.n == 19 && A.data[9] == CAN_RESULT && rd16(A.data + 10) == 44 + i);
        assert(A.data[14] == (i ? TX_FAILED : TX_OK) && rd32(A.data + 15) == checksum(A.data + 8, 7));
    }
    A.n = 0;
    usb_n = frame(usb_buf, CAN_STATS, 90, NULL, 0);
    tick_hw(1);
    assert(A.n == 18 + CAN_COUNTERS * 4 && A.data[9] == CAN_STATS && rd16(A.data + 10) == 90);
    assert(rd32(A.data + 14 + CAN_SUBMITTED * 4) == 2 && rd32(A.data + 14 + CAN_OK * 4) == 1);
    assert(rd32(A.data + 14 + CAN_ACK_ERR * 4) == 1 && rd32(A.data + 14 + CAN_FAILED * 4) == 1);
    assert(g.tx == 28 && g.rx == 28);
    puts("PASS M06 no early receipt, successful/failed ISR results, counters, no telemetry in payload totals");
    recovery_test();
    recovery_stop_test();
    event_test();
    stats_queue_test();
    rx_pause_test();
    tx_pause_test();
    return 0;
}
