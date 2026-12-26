/**
 * @file wired.c
 * @brief UART1、USB Serial/JTAG 与 TWAI 有线驱动适配。
 *
 * 引脚：UART1 TX=GPIO5、RX=GPIO4；CAN TX=GPIO7、RX=GPIO6；USB 使用芯片
 * 内置 Serial/JTAG。UART1 只安装 8 KB 接收缓冲和事件队列（发送缓冲为 0），
 * 尚未进入 FIFO 的字节由核心输出队列保存，避免驱动层与核心队列重复缓存。
 * CAN 接收中断只把带接收许可代次的帧送入 48 槽队列；许可关闭时仍取走
 * 硬件帧但不交给核心。CAN 发送通过 transmitting 保证同时只有一帧在途。
 * USB 连接状态在此做 40 ms 去抖后通知核心。
 */
#ifndef C3_WIRED_TEST
#include "platform.h"

#include <stdatomic.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "esp_attr.h"
#include "esp_twai.h"
#include "esp_twai_onchip.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "hal/uart_ll.h"
#endif

#define TRAFFIC UART_NUM_1
#define UART_TX GPIO_NUM_5
#define UART_RX GPIO_NUM_4
#define CAN_TX GPIO_NUM_7
#define CAN_RX GPIO_NUM_6

static usb_serial_jtag_driver_config_t usb_config = {
    .rx_buffer_size = 8192, .tx_buffer_size = 2048,
};
static QueueHandle_t uart_events, bus_frames;
static bool uart_payload, usb_payload;
static C3Config current;
static twai_node_handle_t bus;
static bool transmitting; // core task only, released after consuming the ISR outcome
typedef struct {
    atomic_int completion;
    atomic_uint drops, faults[C3_CAN_OTHER + 1], recovered;
} BusEvents;
static BusEvents batches[2];
static atomic_uint active_batch, bus_off_seen;

static inline BusEvents *IRAM_ATTR bus_events(void)
{
    return &batches[atomic_load(&active_batch)];
}
static uint32_t last_start, last_status;
static bool recovering; // only the core task starts and retires a recovery

// Only the main task changes these generations. The ISR never reads core state.
// Odd RX generations accept payloads. Preserve the generation across the queue
// in case an ISR sampled the old permission just before a flush.
typedef struct {
    C3Can frame;
    unsigned generation;
} BusRx;
static atomic_uint rx_generation, node_generation;

static void close_rx(void)
{
    unsigned generation = atomic_load(&rx_generation);
    if (generation & 1U)
        atomic_store(&rx_generation, generation + 1U);
    xQueueReset(bus_frames);
}

static void wired_resume_can(void)
{
    if (bus && !c3_paused())
        atomic_fetch_or(&rx_generation, 1U);
}

static bool IRAM_ATTR bus_state(twai_node_handle_t node, const twai_state_change_event_data_t *event,
                                void *ctx)
{
    (void)node;
    if ((uintptr_t)ctx != atomic_load(&node_generation))
        return false;
    if (event->new_sta == TWAI_ERROR_BUS_OFF) {
        if (!atomic_exchange(&bus_off_seen, 1))
            atomic_fetch_add(&bus_events()->faults[C3_CAN_BUS_OFF], 1);
    } else if (event->old_sta == TWAI_ERROR_BUS_OFF && event->new_sta == TWAI_ERROR_ACTIVE) {
        // This is the edge on which IDF 6.1 releases the interrupted TX slot.
        atomic_store(&bus_off_seen, 0);
        atomic_store(&bus_events()->recovered, 1);
    }
    return false;
}

static bool IRAM_ATTR bus_error(twai_node_handle_t node, const twai_error_event_data_t *event, void *ctx)
{
    (void)node;
    if ((uintptr_t)ctx != atomic_load(&node_generation))
        return false;
    twai_error_flags_t f = event->err_flags;
    C3CanFault kind = f.arb_lost ? C3_CAN_ARB_LOST : f.ack_err ? C3_CAN_NO_ACK :
                      f.bit_err ? C3_CAN_BIT_ERROR : (f.form_err || f.stuff_err) ? C3_CAN_FRAME_ERROR :
                      C3_CAN_OTHER;
    atomic_fetch_add(&bus_events()->faults[kind], 1);
    return false;
}

static void report_events(BusEvents *events, uint32_t now)
{
    unsigned n = atomic_exchange(&events->drops, 0);
    if (n)
        c3_can_rx_lost(n, now);
    // The controller can recover and enter bus-off again between two status
    // polls. Only another explicit recover() can produce a second completion.
    bool resumed = atomic_exchange(&events->recovered, 0) && recovering;
    if (resumed) {
        c3_can_recovered(now);
        recovering = false;
    }
    // 先记失败帧数，最后记控制器给出的具体原因。
    int done = atomic_exchange(&events->completion, 0);
    if ((done || resumed) && transmitting) {
        // IDF releases the old TX slot on recovery. If the controller never
        // reported TX_DONE, retire that ticket as aborted, never as success.
        c3_can_complete(done, now);
        transmitting = false;
    }
    for (int i = C3_CAN_OTHER; i >= 0; --i) {
        unsigned count = atomic_exchange(&events->faults[i], 0);
        if (count)
            c3_can_fault((C3CanFault)i, count, now);
    }
}

static void report_bus(uint32_t now)
{
    report_events(bus_events(), now);
}

void wired_can_boundary(void)
{
    // ESP32-C3 is single-core. Once the task swaps banks, no ISR is still
    // writing the old one. Interrupts during the drain belong to the new
    // session and are consumed after the core changes its host flag.
    unsigned previous = atomic_fetch_xor(&active_batch, 1U);
    report_events(&batches[previous], clock_ms());
}

/**
 * @brief TWAI 接收中断回调。
 *
 * 回调 cookie 与当前节点代次不符时直接忽略。立即取走节点中的一帧，
 * 并随帧保存当前接收许可代次。许可关闭（偶数代次）时取走硬件帧但不计
 * 丢弃；许可有效时拒绝 DLC>8、CAN FD 帧（fdf）及驱动读取失败的帧并
 * 计入当前批次的 drops。接收队列满时丢弃最旧一帧再放入新帧，同时累计丢弃数。
 * 返回是否有更高优先级任务被唤醒。
 */
static bool IRAM_ATTR rx_done(twai_node_handle_t node, const twai_rx_done_event_data_t *event, void *ctx)
{
    (void)event;
    if ((uintptr_t)ctx != atomic_load(&node_generation))
        return false;
    BusRx item = {.generation = atomic_load(&rx_generation)};
    twai_frame_t msg = {.buffer = item.frame.data, .buffer_len = sizeof item.frame.data};
    esp_err_t err = twai_node_receive_from_isr(node, &msg);
    if (!(item.generation & 1U))
        return false; // drained intentionally, not a peripheral overflow
    if (err != ESP_OK || msg.header.dlc > 8 || msg.header.fdf) {
        atomic_fetch_add(&bus_events()->drops, 1);
        return false;
    }
    item.frame.id = msg.header.id;
    item.frame.dlc = msg.header.dlc;
    item.frame.ext = msg.header.ide;
    item.frame.rtr = msg.header.rtr;
    BaseType_t wake = pdFALSE;
    if (xQueueSendFromISR(bus_frames, &item, &wake) != pdTRUE) {
        BusRx discarded;
        xQueueReceiveFromISR(bus_frames, &discarded, &wake);
        xQueueSendFromISR(bus_frames, &item, &wake);
        atomic_fetch_add(&bus_events()->drops, 1);
    }
    return wake == pdTRUE;
}

/**
 * @brief TWAI 发送完成中断回调。
 *
 * 回调 cookie 与当前节点代次不符时直接忽略。仅发布成功或失败状态，
 * 主任务消费后才允许提交下一帧，避免覆盖在途序号。
 */
static bool IRAM_ATTR tx_done(twai_node_handle_t node, const twai_tx_done_event_data_t *event, void *ctx)
{
    (void)node;
    if ((uintptr_t)ctx != atomic_load(&node_generation))
        return false;
    atomic_store(&bus_events()->completion, event->is_tx_success ? 1 : -1);
    return false;
}

/**
 * @brief 将 CAN_TX 引脚释放为普通输出并保持高电平（总线隐性）。
 *
 * 在监听模式、当前路径不使用 CAN 或节点停止时调用，确保外部收发器
 * 不会把已删除/禁用的控制器输出误驱动为显性。
 */
static void recessive(void)
{
    // Listen-only and inactive nodes leave TX recessive.
    ESP_ERROR_CHECK(gpio_reset_pin(CAN_TX));
    ESP_ERROR_CHECK(gpio_set_level(CAN_TX, 1));
    ESP_ERROR_CHECK(gpio_set_direction(CAN_TX, GPIO_MODE_OUTPUT));
}

/**
 * @brief 停止并删除当前 TWAI 节点，清空接收队列。
 *
 * 无论节点是否存在，都先关闭接收许可，使已入队但未被取走的帧不再交付
 * 核心，并清空接收队列。删除后使旧回调失效，上报已收到的状态，再把 TX
 * 引脚释放为隐性总线；仍有在途发送时按失败完成该票据。
 *
 * Bus-Off 期间 disable 可能返回已停用。若恢复中断恰好在删除前到达，
 * 需再次停用刚恢复的节点。删除节点可避免重新使能时恢复旧发送。
 */
static void stop_bus(void)
{
    close_rx();
    if (bus) {
        // Merely disabling a node can resume its previous transmission when re-enabled.
        esp_err_t disabled = twai_node_disable(bus);
        esp_err_t deleted = twai_node_delete(bus);
        if (disabled == ESP_ERR_INVALID_STATE && deleted == ESP_ERR_INVALID_STATE &&
            recovering && atomic_load(&bus_events()->recovered)) {
            twai_node_disable(bus);
            deleted = twai_node_delete(bus);
        }
        ESP_ERROR_CHECK(deleted);
        atomic_fetch_add(&node_generation, 1U);
        report_bus(clock_ms());
        bus = NULL;
        recovering = false;
        atomic_store(&bus_off_seen, 0);
        recessive();
        if (transmitting) {
            c3_can_complete(0, clock_ms());
            transmitting = false;
        }
    }
}

/** @brief 当前配置是否需要启用 CAN 节点（M02，或用 CAN 作为本端入口的 M04、M06）。 */
static bool bus_selected(void)
{
    return current.mode == 2 || (current.mode == 4 && !current.usb_end) || current.mode == 6;
}

const C3Config *wired_can_runtime(void)
{
    return bus ? &current : NULL;
}

// M02 and M06 ignore the saved M04 role. Changing modes also changes retries.
void wired_sync_can(const C3Config *target)
{
    if (!bus)
        return;
    if (current.mode != target->mode || (current.mode == 4 && current.usb_end != target->usb_end) ||
        current.can != target->can || current.listen != target->listen)
        stop_bus();
    else
        wired_resume_can();
}

/**
 * @brief 按比特率配置 TWAI 位时序。
 *
 * 不使用 IDF 自动分频，因为 80 MHz 下自动分频可能选出 25 个时间量，而
 * C3 的第一段最多 16 个时间量，会把采样点降到约 68%。这里按速率手工
 * 选择时间量：<500k 用 16，800k 用 10，其余用 20；tseg2 在 1M/500k/其余
 * 分别为 5/4/2；要求 80 MHz 能被 quanta×bitrate 整除，否则拒绝配置。
 * @return 时序写入节点成功返回 true。
 */
static bool set_bus_timing(void)
{
    // At 80 MHz the IDF automatic divider can select 25 quanta. On the C3 the
    // first segment is limited to 16, moving the sample point down to 68%.
    unsigned quanta = current.can < 500000 ? 16 : current.can == 800000 ? 10 : 20;
    unsigned tseg2 = current.can == 1000000 ? 5 : current.can == 500000 ? 4 : 2;
    unsigned divisor = quanta * current.can;
    if (!divisor || 80000000U % divisor) {
        return false;
    }
    twai_timing_advanced_config_t timing = {
        .brp = 80000000U / divisor,
        .tseg_1 = quanta - tseg2 - 1,
        .tseg_2 = tseg2,
        .sjw = tseg2 / 2,
    };
    return twai_node_reconfig_timing(bus, &timing, NULL) == ESP_OK;
}

/**
 * @brief 创建、配置并使能一个 TWAI 节点。
 *
 * M06 单次发送，避免缺少 ACK 时旧报文持续占用总线。无线桥接沿用硬件重试。
 * 监听模式不接管 TX 引脚（由 recessive() 保持隐性）。创建节点失败时
 * 保持 TX 隐性并记 CAN_START_ERROR；后续位时序、回调注册或使能失败则
 * 先 stop_bus() 清理，再记 CAN_START_ERROR。成功使能后恢复接收许可，
 * 实际是否接收仍取决于暂停状态。
 * @param now 当前毫秒时间戳，用于记录启动与状态轮询时刻。
 */
static bool start_bus(uint32_t now)
{
    last_start = now;
    last_status = now;
    recovering = false;
    twai_onchip_node_config_t config = {
        .io_cfg = {
            .tx = current.listen ? GPIO_NUM_NC : CAN_TX, .rx = CAN_RX,
            .bus_off_indicator = GPIO_NUM_NC, .quanta_clk_out = GPIO_NUM_NC,
        },
        .clk_src = TWAI_CLK_SRC_APB, .bit_timing.bitrate = current.can,
        .fail_retry_cnt = current.mode == 6 ? 0 : -1, .tx_queue_depth = 1,
        .flags.enable_listen_only = current.listen,
    };
    const twai_event_callbacks_t callbacks = {
        .on_rx_done = rx_done, .on_tx_done = tx_done, .on_error = bus_error, .on_state_change = bus_state,
    };
    if (twai_new_node_onchip(&config, &bus) != ESP_OK) {
        bus = NULL;
        recessive();
        c3_can_fault(C3_CAN_START_ERROR, 1, now);
        return false;
    }
    void *cookie = (void *)(uintptr_t)atomic_load(&node_generation);
    if (!set_bus_timing() || twai_node_register_event_callbacks(bus, &callbacks, cookie) != ESP_OK
        || twai_node_enable(bus) != ESP_OK) {
        stop_bus();
        c3_can_fault(C3_CAN_START_ERROR, 1, now);
        return false;
    }
    wired_resume_can();
    return true;
}

/**
 * @brief 提交一帧 CAN 数据帧或远程帧。
 *
 * 仅在节点已启动、非监听模式、CAN 未暂停且没有在途发送时接受。驱动在
 * 发送完成中断前借用 twai_frame_t 和 payload 缓冲区，因此使用静态变量
 * 保存当前帧，并用 transmitting 防止覆盖。处于 Bus-Off 或恢复期间，
 * 或帧的 DLC>8 时也拒绝。发送提交失败立即释放该标志。
 * @return 驱动接受发送请求返回 true。
 */
bool wired_can(const C3Can *f)
{
    // The driver borrows both pointers until the TX completion interrupt.
    static twai_frame_t tx;
    static uint8_t payload[8];
    if (!bus || current.listen || f->dlc > 8 || c3_paused() || transmitting || recovering ||
        atomic_load(&bus_off_seen)) {
        return false;
    }
    memcpy(payload, f->data, f->dlc);
    tx = (twai_frame_t){
        .header = {.id = f->id, .ide = f->ext, .rtr = f->rtr, .dlc = f->dlc},
        .buffer = payload, .buffer_len = f->rtr ? 0 : f->dlc,
    };
    transmitting = true;
    if (twai_node_transmit(bus, &tx, 0) != ESP_OK) {
        transmitting = false;
        return false;
    }
    return true;
}

/**
 * @brief 维护 CAN 节点并读取接收帧。
 *
 * 每次调用先上报中断错误及丢弃计数。普通本机配置可保留空闲节点。
 * 非暂停状态下节点不存在时每 250 ms 尝试重建一次。运行中每 250 ms 检查
 * 是否需要发起恢复，恢复结果由状态回调通知。每次最多从接收队列取
 * 32 帧，只把接收许可代次仍有效的帧送入 c3_can()，避免单次轮询占用过久。
 */
static void poll_bus(uint32_t now)
{
    report_bus(now);
    // A configuration session only pauses payload forwarding. Keep an already
    // configured CAN node alive (still ACKing the peer) until APPLY changes a
    // CAN-related field, so merely opening or closing configuration does not
    // stop TWAI and disturb the other board's error counters.
    if (!bus_selected() || (c3_paused() && !c3_config_holds_can())) {
        if (bus) {
            stop_bus();
        }
        return;
    }
    if (!bus) {
        // A configuration session only keeps an existing node alive. If APPLY
        // changed CAN settings and stopped it, wait for the session and its
        // release window to finish before creating the replacement node.
        if (!c3_paused() && now - last_start >= 250) {
            start_bus(now);
        }
        return;
    }
    if (!recovering && now - last_status >= 250) {
        last_status = now;
        twai_node_status_t status;
        if (twai_node_get_info(bus, &status, NULL) == ESP_OK && status.state == TWAI_ERROR_BUS_OFF) {
            // twai_node_enable() samples the initial state without a callback.
            if (!atomic_exchange(&bus_off_seen, 1))
                c3_can_fault(C3_CAN_BUS_OFF, 1, now);
            recovering = twai_node_recover(bus) == ESP_OK;
        }
    }
    BusRx item;
    for (int i = 0; i < 32 && xQueueReceive(bus_frames, &item, 0) == pdTRUE; ++i) {
        if (item.generation == atomic_load(&rx_generation) && (item.generation & 1U))
            c3_can(&item.frame, now);
    }
}

/**
 * @brief 初始化有线驱动。
 *
 * 先把 CAN TX 置为隐性，创建 48 槽 CAN 接收队列，安装 USB Serial/JTAG
 * 驱动（RX 8192、TX 2048），安装 UART1 驱动（RX 8192、TX 缓冲 0、事件队列
 * 48），并绑定 UART1 引脚。
 */
void wired_init(void)
{
    recessive();
    bus_frames = xQueueCreate(48, sizeof(BusRx));
    ESP_ERROR_CHECK(bus_frames ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb_config));
    // No software TX queue on UART1. The core owns all bytes not yet handed to the FIFO.
    ESP_ERROR_CHECK(uart_driver_install(TRAFFIC, 8192, 0, 48, &uart_events, 0));
    ESP_ERROR_CHECK(uart_set_pin(TRAFFIC, UART_TX, UART_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
}

/**
 * @brief 应用新的有线接口配置。
 *
 * 先校验数据位和校验位，配置 UART1 的波特率、数据位、校验、停止位，并将
 * 接收阈值设为 64 字节、接收超时设为 2 个符号。随后同步已有 CAN 节点：
 * 模式（含 M04 的 USB 入口角色）、速率和监听模式都相同才保留并尝试恢复
 * 接收许可，否则停止节点。本函数不因暂停停止同参数节点；核心暂停期间，
 * 仅普通本机配置且未在发送时可由 poll_bus() 保留该节点。最后记录新配置，
 * 若当前路径需要 CAN、核心未暂停且没有节点，立即尝试启动。CAN 创建失败
 * 单独记事件，由 poll_bus() 每 250 ms 重试；是否真正暂停以核心状态为准。
 * @return UART 配置成功时返回 true，不表示 CAN 节点当前已启动。
 */
bool wired_apply(const C3Config *cfg)
{
    static const uart_parity_t parity[] = {UART_PARITY_DISABLE, UART_PARITY_ODD, UART_PARITY_EVEN};
    if (cfg->parity > 2 || !(cfg->bits == 7 || cfg->bits == 8)) {
        return false;
    }
    uart_config_t config = {
        .baud_rate = (int)cfg->baud,
        .data_bits = cfg->bits == 7 ? UART_DATA_7_BITS : UART_DATA_8_BITS,
        .parity = parity[cfg->parity],
        .stop_bits = cfg->stop == 1 ? UART_STOP_BITS_1 : UART_STOP_BITS_2,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_DEFAULT,
    };
    if (uart_param_config(TRAFFIC, &config) != ESP_OK
        || uart_set_rx_full_threshold(TRAFFIC, 64) != ESP_OK
        || uart_set_rx_timeout(TRAFFIC, 2) != ESP_OK) {
        return false;
    }
    wired_sync_can(cfg);
    current = *cfg;
    // A transient TWAI failure must not set g.fault: that latch pauses poll_bus itself.
    if (bus_selected() && !c3_paused() && !bus)
        start_bus(clock_ms());
    return true;
}

/**
 * @brief 非阻塞写出一段业务或管理数据。
 *
 * UART1 通过 uart_tx_chars() 最多写入 FIFO 可容纳的字节数；USB 仅在主机
 * 已连接时调用 usb_serial_jtag_write_bytes() 非阻塞写入。核心暂停时不把
 * 写入计为业务负载，防止随后 flush 重置管理应答等仍需保留的硬件缓冲。
 * @return 实际写入的字节数，0 表示端口不可写或已满。
 */
size_t wired_write(unsigned port, const uint8_t *data, size_t size)
{
    int n = 0;
    if (port == C3_UART) {
        n = uart_tx_chars(TRAFFIC, (const char *)data, size);
        if (n > 0 && !c3_paused()) {
            uart_payload = true;
        }
    } else if (port == C3_USB && usb_serial_jtag_is_connected()) {
        n = usb_serial_jtag_write_bytes(data, size, 0);
        if (n > 0 && !c3_paused()) {
            usb_payload = true;
        }
    }
    return n > 0 ? (size_t)n : 0;
}

/**
 * @brief 清空有线端口的在途数据。
 *
 * 先关闭 CAN 接收许可、清空接收队列并上报已收到的状态。仅普通本机配置
 * 保持节点且没有在途发送时保留该节点；其他情况或有在途发送时停止并删除
 * 节点。把 last_start 回拨 250 ms，使下一次 poll_bus() 若路径仍需要 CAN
 * 时可立即重建。清空 UART1 接收 FIFO 和事件队列；只有上次在非暂停期写
 * 出过业务数据时才复位 UART TX FIFO。USB 先尝试不等待地确认发送完成：
 * 若仍有在途数据则卸载并重新安装软件驱动环形缓冲（不卸载 USB 外设）；
 * 否则有界排空接收环形缓冲。最后清除业务负载标志。保留的节点已停止接收，
 * 由后续 wired_resume_can() 在允许时重新开启。
 */
void wired_flush(void)
{
    close_rx();
    // A latched completion is final. Otherwise delete the node to cancel
    // outstanding hardware retries. Disabling alone could replay the frame.
    report_bus(clock_ms());
    if (transmitting || !c3_config_holds_can())
        stop_bus();
    last_start = clock_ms() - 250;
    uart_flush_input(TRAFFIC);
    xQueueReset(uart_events);
    if (uart_payload) {
        uart_ll_txfifo_rst(UART_LL_GET_HW(TRAFFIC));
        uart_payload = false;
    }
    if (usb_payload && usb_serial_jtag_wait_tx_done(0) != ESP_OK) {
        // No USB TX-discard API. Recreate the software rings, keeping the USB peripheral attached.
        ESP_ERROR_CHECK(usb_serial_jtag_driver_uninstall());
        ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb_config));
    } else {
        uint8_t sink[128];
        for (unsigned i = 0; i < 65 && usb_serial_jtag_read_bytes(sink, sizeof sink, 0) > 0; ++i) {}
    }
    usb_payload = false;
}

/**
 * @brief 轮询 USB 连接、UART 事件和三类有线输入。
 *
 * USB 断开持续 40 ms 才通知核心，避免枚举抖动误退出配置。UART 事件中
 * FIFO 溢出计为丢弃，任何非 UART_DATA 事件（溢出、校验/帧错误、break 等）
 * 都计为错误并一次性上报。随后最多进行 4 轮、每轮最多 1024 字节的 UART
 * 和 USB 读取，按端口送入 c3_input()，最后维护 CAN 并取出接收帧。
 */
void wired_poll(void)
{
    static bool attached;
    static uint32_t last_usb;
    uint32_t now = clock_ms();
    if (usb_serial_jtag_is_connected()) {
        last_usb = now;
        attached = true;
    } else if (attached && now - last_usb >= 40) {
        attached = false;
        c3_usb_lost(now);
    }
    uart_event_t event;
    unsigned drops = 0, errors = 0;
    while (xQueueReceive(uart_events, &event, 0) == pdTRUE) {
        if (event.type == UART_FIFO_OVF) {
            ++drops;
        }
        if (event.type != UART_DATA) {
            ++errors;
        }
    }
    if (errors) {
        c3_fault(drops, errors, now);
    }
    uint8_t bytes[1024];
    for (int i = 0; i < 4; ++i) {
        int n = uart_read_bytes(TRAFFIC, bytes, sizeof bytes, 0);
        if (n > 0) {
            c3_input(C3_UART, bytes, n, clock_ms());
        }
        int u = usb_serial_jtag_read_bytes(bytes, sizeof bytes, 0);
        if (u > 0) {
            c3_input(C3_USB, bytes, u, clock_ms());
        }
        if (n <= 0 && u <= 0) {
            break;
        }
    }
    poll_bus(clock_ms());
}
