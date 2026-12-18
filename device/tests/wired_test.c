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
    ESP_OK = 0,
    ESP_ERR_NO_MEM = 1,
    pdFALSE = 0,
    pdTRUE = 1
};
#define ESP_ERROR_CHECK(x) assert((x) == 0)
typedef int QueueHandle_t, BaseType_t, uart_parity_t;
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
} twai_event_callbacks_t;
static unsigned attempts, fail_once, nevents, received, tx_calls, usb_n;
static twai_timing_advanced_config_t bt;
static twai_onchip_node_config_t node_config;
static twai_event_callbacks_t cbs;
static twai_frame_t current_rx;
static const twai_frame_t *pending;
static C3Can queue[48];
static uint8_t usb_buf[1024];
static int twai_new_node_onchip(const twai_onchip_node_config_t *c, void **out)
{
    attempts++;
    if (fail_once) {
        fail_once--;
        return 1;
    }
    *out = &node_config;
    node_config = *c;
    return ESP_OK;
}
static int twai_node_transmit(void *handle, const twai_frame_t *t, int timeout)
{
    assert(handle == &node_config && timeout == 0 && !pending);
    pending = t;
    tx_calls++;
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
static int push_rx(const C3Can *f)
{
    if (nevents == 48)
        return pdFALSE;
    queue[nevents++] = *f;
    return pdTRUE;
}
static int pop_rx_checked(int handle, void *out, size_t len)
{
    if (handle != 2 || len < sizeof(C3Can) || !nevents)
        return pdFALSE;
    memcpy(out, queue, sizeof(C3Can));
    memmove(queue, queue + 1, (--nevents) * sizeof(C3Can));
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
#define xQueueSendFromISR(h, f, w) push_rx(f)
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
#define twai_node_disable(h) ((void)0)
#define twai_node_delete(h) (pending = NULL, 0)
#define twai_node_reconfig_timing(h, b, c) (bt = *(b), 0)
#define twai_node_register_event_callbacks(h, c, ctx) (cbs = *(c), 0)
#define twai_node_enable(h) 0
#define twai_node_get_info(h, s, d) ((s)->state = 0, 0)
#define twai_node_recover(h) 0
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
#define uart_tx_chars(h, b, n) 0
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
    cbs.on_rx_done(wired_bus, NULL, NULL);
    received++;
}
static void complete_tx(bool ok)
{
    assert(pending);
    pending = NULL;
    cbs.on_tx_done(wired_bus, &(twai_tx_done_event_data_t){.is_tx_success = ok}, NULL);
}
static void usb_in(unsigned id)
{
    uint8_t b[14] = {0, 8, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7};
    wr32(b + 2, id);
    usb_n = frame(usb_buf, CAN_FRAME, 0, b, 14);
}
int main(void)
{
    static const uint8_t mac[] = {2, 1, 2, 3, 4, 0};
    fresh_pair();
    wired_init();
    test_hal = hal;
    test_hal.apply = wired_apply;
    test_hal.flush = wired_flush;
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
        usb_in(0x123);
        wr16(usb_buf + 10, 44 + i);
        wr32(usb_buf + 28, checksum(usb_buf + 8, 20));
        tick_hw(10);
        assert(pending && !A.n);
        if (i)
            cbs.on_error(wired_bus, &(twai_error_event_data_t){.err_flags = {.ack_err = true}}, NULL);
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
    return 0;
}
