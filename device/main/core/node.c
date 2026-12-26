/**
 * @file node.c
 * @brief 核心全局状态、配置持久化、温度保护、按键动作和状态灯逻辑。
 *
 * 本文件是纯逻辑核心的一部分，不直接调用 ESP-IDF；时间、存储、重启和
 * LED 都通过 C3Hal 完成。Node g 由单一消费任务串行访问，所有时间判断
 * 使用 32 位毫秒差值和有符号到期比较，允许时间戳回绕。
 */
#include "internal.h"
#include <math.h>

/** @brief 核心全局状态单例。 */
Node g;
/**
 * @brief 出厂默认设置。
 *
 * version=0x324c3343（NVS 记录版本）；配置为 M01、8N1、115200 bps、
 * 500 kbit/s CAN、15 kΩ NTC 上拉，告警/保护/恢复 75/85/65 ℃，亮度 20%，
 * 启用加密和可靠传输；默认未绑定、未设置口令。
 */
static const Settings defaults = {.version = 0x324c3343,
                                  .cfg = {.name = "C3Link",
                                          .mode = 1,
                                          .usb_end = 1,
                                          .bits = 8,
                                          .stop = 1,
                                          .baud = 115200,
                                          .can = 500000,
                                          .resistor = 15000,
                                          .warn = 75,
                                          .protect = 85,
                                          .resume = 65,
                                          .led = 20,
                                          .enc = 1,
                                          .reliable = 1}};

/**
 * @brief CRC-32/ISO-HDLC 校验。
 * @param buf 输入数据。
 * @param n 字节数。
 * @return 反射多项式 0xEDB88320、初值与结果均取反的 CRC-32。
 */
uint32_t checksum(const void *buf, size_t n)
{
    const uint8_t *p = buf;
    uint32_t crc = ~0U;
    while (n--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

/**
 * @brief 写入一条事件历史。
 *
 * 历史区由 8 条 5 字节记录组成：事件码 + 小端开机秒数，新记录放在最前，
 * 同一次启动的同一秒按事件码去重，交错出现的其他事件不影响去重。
 * 丢弃与错误计数始终独立累加。
 */
static void counted_event(unsigned ev, unsigned code, unsigned count)
{
    // CAN 分类次数在 can_count() 记录，此处仅保留原短快照。
    if (ev <= PAIR_TIMEOUT)
        history_event(code, count);
    uint8_t *a = g.stats.history;
    uint32_t seconds = history_seconds();
    if (seconds != g.event_second) {
        g.event_second = seconds;
        g.event_mask = 0;
    }
    uint32_t bit = ev < 32 ? UINT32_C(1) << ev : 0;
    g.dirty = true;
    if (g.event_mask & bit)
        return;
    g.event_mask |= bit;
    memmove(a + 5, a, 35);
    a[0] = ev;
    wr32(a + 1, seconds);
}

void event(unsigned ev)
{
    counted_event(ev, ev, 1);
}

/**
 * @brief 记录一次业务数据丢弃。
 *
 * 丢弃字节/项数累加到 stats.drops，并写入指定事件；除常规队列清理
 * （PURGED）外都会触发 LED 闪烁提示。n 为 0 时不做任何事。
 */
void lost(unsigned n, unsigned ev)
{
    if (!n)
        return;
    g.stats.drops += n;
    event(ev);
    if (ev != PURGED)
        g.blink = g.now;
}

/**
 * @brief 平台层错误与丢弃上报入口。
 *
 * errors 累加到接口错误计数并写 IO_ERROR 事件；drops 走 OVERFLOW 事件。
 * 任一非零计数都会触发闪烁，errors 还会额外写 IO_ERROR。
 */
void c3_fault(unsigned drops, unsigned errors, uint32_t now)
{
    g.now = now;
    g.stats.errors += errors;
    lost(drops, OVERFLOW);
    if (errors) {
        counted_event(IO_ERROR, IO_ERROR, errors);
        g.blink = now;
    }
}

void c3_can_fault(C3CanFault kind, unsigned count, uint32_t now)
{
    if (!count)
        return;
    g.now = g.blink = now;
    static const uint8_t counter[] = {CAN_ACK_ERR, CAN_BIT_ERR, CAN_FORMAT_ERR, CAN_BUS_OFF,
                                      CAN_ARB, CAN_START_ERR, CAN_FAILED, CAN_OTHER_ERR};
    if ((unsigned)kind < sizeof counter)
        can_count(counter[kind], count);
    if (kind == C3_CAN_TX_ERROR)
        g.stats.drops += count;
    else
        g.stats.errors += count;
    if (kind < C3_CAN_OTHER)
        event(PAIR_TIMEOUT + 1 + kind);
    else
        counted_event(IO_ERROR, IO_ERROR, count);
    g.dirty = true;
}

/**
 * @brief 计算统计 CRC、尝试写入 NVS 并维护保存时间。
 *
 * 写入失败时保持 dirty=true 并追加 STORAGE 事件；成功则清除 dirty。
 */
static void save_stats(void)
{
    g.stats.crc = checksum(&g.stats, offsetof(Stats, crc));
    g.saved = g.now;
    g.dirty = !g.h->save(1, &g.stats, sizeof g.stats);
    if (g.dirty)
        event(STORAGE);
}

/** 保护独立于可清空的统计。写入停机标记失败时保持停机并定时重试。 */
static bool save_thermal(bool hot)
{
    uint8_t value = hot;
    if (g.h->save(C3_STORAGE_THERMAL, &value, sizeof value)) {
        g.thermal_pending = false;
        return true;
    }
    event(STORAGE);
    if (hot) {
        g.thermal_pending = true;
        g.thermal_retry_at = g.now + 1000;
    }
    return false;
}

/**
 * @brief 清空统计、温度峰值和收发字节计数并立即保存。
 *
 * 峰值重置为当前温度（采样无效时保持 INT16_MIN）；rx/tx 只统计本次启动
 * 或上次清空后的业务载荷字节。
 */
void clear_stats(void)
{
    history_clear();
    g.event_mask = 0;
    memset(g.can_counts, 0, sizeof g.can_counts);
    memset(&g.stats, 0, sizeof g.stats);
    g.stats.peak = g.temp;
    g.rx = g.tx = 0;
    save_stats();
}

/**
 * @brief 计算 CRC 并持久化完整 Settings 记录。
 *
 * 只有写入成功才更新内存中的 g.nv；失败记录 STORAGE 事件并保留旧状态。
 * 配置合法性、绑定字段一致性由调用者负责检查。
 */
bool persist(const Settings *s)
{
    Settings next = *s;
    next.crc = checksum(&next, offsetof(Settings, crc));
    if (!g.h->save(0, &next, sizeof next)) {
        event(STORAGE);
        return false;
    }
    g.nv = next;
    return true;
}

/**
 * @brief 保存用户配置。
 *
 * 配置完全未变化时不写 NVS、不产生 SAVED 事件，直接返回成功。变化时
 * 复制整个 nv 记录、替换 cfg 并调用 persist()；成功后才同步当前 CAN
 * 运行参数并追加 SAVED，写入失败则保留旧记录。
 */
bool save_config(const C3Config *c)
{
    if (!memcmp(&cfg_now, c, sizeof *c))
        return true;
    Settings next = g.nv;
    next.cfg = *c;
    if (!persist(&next))
        return false;
    // A dual transaction also calls persist() for provisional storage.
    // Only a successful single APPLY or change.c activation changes hardware.
    if (g.h->sync_can)
        g.h->sync_can(&cfg_now);
    event(SAVED);
    return true;
}

/**
 * @brief 清空业务队列和协议状态，并丢弃硬件中尚未处理的数据。
 *
 * can_purge() 结算 CAN 队列并作废发送票据，随后调用 HAL.flush()。
 * 将上行队列和两个输出队列的剩余业务计为 PURGED，清空队列、输入解析
 * 缓存和待确认标志，重置当前流量和速度。rotate=true 时递增本端代次
 * （跳过 0），清除同步标志并设置 fence，让对端获知新代次后清理旧业务。
 * rotate=false 时保留代次，仅在本地清理。
 */
void purge(bool rotate)
{
    can_purge();
    // Retire the driver's TX slot immediately after invalidating its ticket.
    g.h->flush();
    for (unsigned i = 0; i < g.count; i++)
        lost(g.up[(g.first + i) % UP].kind == BYTES ? g.up[(g.first + i) % UP].n : 1, PURGED);
    for (unsigned i = 0; i < g.local_uart.used; i++) {
        Block *d = &g.up[(g.local_uart.out + i) % UP];
        lost(output_remaining(d), PURGED);
    }
    for (unsigned i = 0; i < g.output.used; i++) {
        Block *d = &g.down[(g.output.out + i) % DOWN];
        lost(output_remaining(d), PURGED);
    }
    g.count = g.first = 0;
    g.output = g.local_uart = (OutputCursor){0};
    g.parser[0].n = g.parser[1].n = 0;
    g.got_seq = g.ack = false;
    g.traffic = g.speed = 0;
    g.last_data = g.now - 500;
    if (rotate) {
        g.epoch_probe = g.epoch_echo = 0;
        if (!++g.epoch)
            ++g.epoch;
        g.synced = false;
        g.fence = true;
    }
    g.last_heart = g.now - 1000;
}

// Multiple pauses can overlap. Only the local host and its release window
// may leave an idle controller on the bus. A guest release cannot grant that.
enum {
    PAUSE_LOCAL = 1U, PAUSE_GUEST = 2U, PAUSE_HOT = 4U, PAUSE_SWITCH = 8U,
    PAUSE_REBOOT = 16U, PAUSE_FAULT = 32U, PAUSE_CHANGE = 64U, PAUSE_RADIO = 128U,
    PAUSE_REMOTE_HOT = 256U, PAUSE_TRIAL = 512U
};

static unsigned pause_reasons(void)
{
    unsigned reasons = g.host ? PAUSE_LOCAL : 0;
    if (g.delayed)
        reasons |= g.local_release ? PAUSE_LOCAL : PAUSE_SWITCH;
    if (g.guest)
        reasons |= PAUSE_GUEST;
    if (g.hot)
        reasons |= PAUSE_HOT;
    if (g.reboot)
        reasons |= PAUSE_REBOOT;
    if (g.fault)
        reasons |= PAUSE_FAULT;
    if (change_pending())
        reasons |= PAUSE_CHANGE;
    if (!g.standalone && g.radio_fault)
        reasons |= PAUSE_RADIO;
    if (!local() && g.remote_hot)
        reasons |= PAUSE_REMOTE_HOT;
    if (!local() && g.pair.trial)
        reasons |= PAUSE_TRIAL;
    return reasons;
}

bool c3_paused(void)
{
    return pause_reasons() != 0;
}

bool c3_config_holds_can(void)
{
    return pause_reasons() == PAUSE_LOCAL;
}

bool wake_radio(void)
{
    if (g.radio_on)
        return true;
    if (!g.h->radio_power(true)) {
        c3_fault(0, 1, g.now);
        return false;
    }
    g.radio_on = true;
    g.last_heart = g.now - 1000;
    return true;
}

/**
 * @brief 按当前绑定、密钥、加密和档位配置 ESP-NOW。
 *
 * peer 只在已绑定时传入，否则解除单播对端；加密使用 running_enc（试连
 * 期间可能与配置中的 enc 不同）。无线故障独立于有线故障。
 */
void configure_radio(void)
{
    // In M05/M06 only the pairing handshake installs a temporary unicast peer.
    if (g.standalone || !g.radio_on)
        return;
    if (!g.h->radio(g.nv.bound ? g.nv.peer : NULL, g.nv.lmk, g.running_enc, g.rate)) {
        g.radio_fault = true;
        g.active_rate = 0;
        g.radio_retry = g.now + 500;
        event(IO_ERROR);
    } else {
        g.radio_fault = false;
        g.active_rate = !g.nv.bound ? 0 : g.h->actual_rate ? g.h->actual_rate() : g.rate;
    }
}

/**
 * @brief 将有线配置和无线参数应用到平台层。
 *
 * 调用 HAL.apply() 配置 UART1/CAN，并记录 UART 是否七位模式、无线档位
 * （自动档默认均衡=2）、当前加密状态，然后重配无线。apply 失败会把
 * fault 置为 true，但仍继续尝试配置无线。
 */
void apply_hw(void)
{
    g.fault = !g.h->apply(&cfg_now);
    g.uart7 = cfg_now.bits == 7;
    g.rate = cfg_now.radio ? cfg_now.radio : 2;
    g.running_enc = cfg_now.enc;
    bool was_standalone = g.standalone;
    g.standalone = cfg_now.mode == 5 || cfg_now.mode == 6;
    if (g.standalone) {
        g.link_timed_out = false;
        g.radio_fault = false;
        if (!was_standalone) {
            // Allow several host=0 heartbeats to release a previously managed peer.
            g.radio_sleep_at = g.now + (g.linked ? 450 : 0);
            if (!g.pair.stage && !g.pair.seeking)
                memset(&g.pair, 0, sizeof g.pair);
        }
    } else if (!wake_radio()) {
        g.radio_fault = true;
        g.radio_retry = g.now + 500;
    } else if (!g.pair.trial && !g.pair.provisional) {
        configure_radio();
    }
}

/**
 * @brief 恢复出厂设置。
 *
 * 先持久化默认设置；若失败则不做任何不可逆操作并返回。成功后清空统计、
 * 清空队列并更新代次，最后安排在 150 ms 后重启，使配置应答有机会发出。
 */
void factory(void)
{
    if (!change_reset() || !persist(&defaults))
        return;
    history_event(HIST_FACTORY, 1);
    clear_stats();
    purge(true);
    g.reboot = true;
    g.deadline = g.now + 150;
}

/**
 * @brief 初始化核心状态。
 *
 * 初始化时钟、代次和本机 MAC。配置读取失败、版本或 CRC 不符时使用
 * defaults。统计读取失败或 CRC 不符时清零统计，峰值设为 INT16_MIN。
 * 初始化历史后恢复独立的过温锁存。读取失败或值非法时按过温处理，
 * 记录 STORAGE 并尝试保存锁存状态。旧版缺键由平台按未锁存处理。
 * 最后记录启动事件，恢复变更记录并应用硬件和无线配置。
 * @param hal 平台回调表。
 * @param mac 本机 MAC。
 * @param now 当前毫秒时间戳。
 */
void c3_init(const C3Hal *hal, const uint8_t mac[6], uint32_t now)
{
    memset(&g, 0, sizeof g);
    g.h = hal;
    g.boot = g.now = g.saved = g.light_at = now;
    g.epoch = hal->random() | 1;
    g.binding = (uint16_t)(g.epoch >> 16);
    g.rpc = hal->random();
    g.temp = INT16_MIN;
    memcpy(g.mac, mac, 6);
    if (!hal->load(0, &g.nv, sizeof g.nv) || g.nv.version != defaults.version ||
        g.nv.crc != checksum(&g.nv, offsetof(Settings, crc)))
        g.nv = defaults;
    if (!hal->load(1, &g.stats, sizeof g.stats) ||
        g.stats.crc != checksum(&g.stats, offsetof(Stats, crc))) {
        memset(&g.stats, 0, sizeof g.stats);
        g.stats.peak = INT16_MIN;
    }
    history_init();
    // 在 apply_hw 可能启动 CAN 前恢复停机状态。旧版缺键由 HAL 映射为 0。
    uint8_t thermal;
    if (!hal->load(C3_STORAGE_THERMAL, &thermal, sizeof thermal) || thermal > 1) {
        g.hot = true;
        event(STORAGE);
        save_thermal(true);
    } else {
        g.hot = thermal != 0;
    }
    g.last_heart = g.blink = g.last_data = now - 2000;
    history_event(HIST_BOOT, 1);
    change_restore();
    apply_hw();
}

static void invalidate_temperature(unsigned failure)
{
    if (!g.sensor)
        history_ntc_fault();
    g.sensor = failure;
    g.temp = INT16_MIN;
    g.cooling = false;
}

void c3_temperature_fault(uint32_t now)
{
    invalidate_temperature(IO_ERROR);
    g.now = g.blink = now;
    ++g.stats.errors;
    counted_event(IO_ERROR, HIST_ADC, 1);
}

/**
 * @brief 处理 NTC 温度采样并执行告警/过温保护逻辑。
 *
 * mv≤10 判为短路，mv≥3280 判为开路；仅在故障类型变化时记录事件，此时
 * 温度置为无效值 INT16_MIN 并清除冷却计时。正常时按 10 kΩ/B=3380 K 的
 * NTC 与配置上拉电阻换算温度（保存为 0.1 ℃，四舍五入）：R=resistor×mv/
 * (3300−mv)，1/T=1/298.15+ln(R/10000)/3380。
 *
 * 温度达到 warn 置告警，低于 warn−2 ℃ 才解除（2 ℃ 回差）；达到 protect
 * 进入过温保护、清队列并立即保存锁存及统计。低于或等于 resume 持续 5 秒
 * 后，成功保存解除状态才恢复业务。采样中断、失效或回温均重新计时。
 */
void c3_temperature(int mv, uint32_t now)
{
    g.now = now;
    unsigned failure = mv <= 10 ? SHORT_NTC : mv >= 3280 ? OPEN_NTC : 0;
    if (failure) {
        bool changed = g.sensor != failure;
        invalidate_temperature(failure);
        if (changed)
            event(failure);
        return;
    }
    float resistance = (float)cfg_now.resistor * mv / (3300 - mv);
    float t = 1.f / (1.f / 298.15f + logf(resistance / 10000.f) / 3380.f) - 273.15f;
    g.temp = (int16_t)lroundf(t * 10);
    g.sensor = 0;
    history_temperature();
    if (g.temp > g.stats.peak) {
        g.stats.peak = g.temp;
        g.dirty = true;
    }
    if (!g.alarm && g.temp >= cfg_now.warn * 10) {
        g.alarm = true;
        event(WARNING);
    }
    if (g.temp < (cfg_now.warn - 2) * 10)
        g.alarm = false;
    if (!g.hot && g.temp >= cfg_now.protect * 10) {
        g.hot = true;
        purge(true);
        event(HOT);
        save_thermal(true);
        save_stats();
    }
    if (g.hot && g.temp <= cfg_now.resume * 10) {
        if (!g.cooling || age(g.cool_sample) >= 2 * C3_NTC_SAMPLE_MS) {
            g.cooling = true;
            g.cool_at = now;
        }
        g.cool_sample = now;
        if (age(g.cool_at) >= 5000) {
            g.cooling = false;
            // 写入失败则保持保护，下一段连续有效低温满 5 秒后再尝试。
            if (!save_thermal(false))
                return;
            g.hot = false;
            purge(true);
            event(COOL);
            save_stats();
        }
    } else
        g.cooling = false;
}

/**
 * @brief 接收按键状态并执行松开动作。
 *
 * 按下期间只记录持续时长供 LED 使用；松开后小于 30 ms 视为抖动忽略。
 * 松开时长决定动作：达到 10 秒恢复出厂，满 5 秒但不足 10 秒解除绑定；
 * 不足 5 秒时，仅在未被对端配置且没有本端配置会话或尚未绑定时启动配对。
 * 动作只在松开时触发一次，长按期间不会重复执行。
 */
void c3_key(bool down, uint32_t held, uint32_t now)
{
    g.now = now;
    g.key = down ? held : 0;
    if (down || held < 30)
        return;
    if (held >= 10000)
        factory();
    else if (held >= 5000)
        disconnect_peer();
    else if (!g.guest && (!g.host || !g.nv.bound))
        pair_start();
}

/**
 * @brief 记录业务收发活动并更新 LED 彩虹动画依据。
 * @param n 本次收发的业务载荷字节数。
 */
void activity(unsigned n)
{
    g.traffic += n;
    g.last_data = g.now;
}

/**
 * @brief 按状态优先级刷新 RGB 状态灯。
 *
 * 每 20 ms 最多执行一次；每 100 ms 用
 * speed=(speed×2+traffic×10)/3 更新平滑流量并清零 traffic。
 * pulse 为周期 1920 ms、范围 15～255 的三角呼吸值；flash 每 120 ms
 * 在 0/255 间切换。颜色优先级从高到低为：
 * 1. 硬件/无线故障或长按将恢复出厂：红色常亮并叠加绿/蓝闪烁（红白交替）；
 * 2. 长按将解除绑定或过温：红色闪烁；
 * 3. NTC 故障或温度告警：红色常亮、绿色约 1/3 闪烁；
 * 4. 按键、配对寻找或握手阶段：蓝色闪烁；
 * 5. LED 试色（2 秒内）：直接显示指定颜色，亮度强制 100%；
 * 6. 本端配置或被对端配置：黄色呼吸；
 * 7. 上电 250 ms 内：白色；
 * 8. 事件闪烁 600 ms 内：橙红色闪烁；
 * 9. 非本地直通、已连接且同步但路由不一致：紫色呼吸；
 * 10. 最近 300 ms 有业务：色相每帧至少推进 3/1536 圈并随 √speed 加速的彩虹色；
 * 11. 本地直通模式：暗白色常亮；
 * 12. 未绑定：红色慢闪（约 1.4 秒周期）；
 * 13. 未连接、未同步、对端不兼容或业务暂停：红色呼吸；
 * 14. 正常运行且链路同步：绿色常亮。
 * 最终各通道按配置的 led 亮度百分比缩放后交给 HAL.led()。
 */
static void light(void)
{
    if (age(g.light_at) < 20)
        return;
    g.light_at = g.now;
    if (age(g.changed) >= 100) {
        g.speed = (g.speed * 2 + g.traffic * 10) / 3;
        g.traffic = 0;
        g.changed = g.now;
    }
    unsigned x = (g.now / 4) % 480, pulse = 15 + (x < 240 ? x : 480 - x);
    unsigned flash = (g.now / 120) % 2 ? 255 : 0;
    unsigned r = 0, b = 0, v = 0, l = cfg_now.led;
    if (g.fault || g.radio_fault || g.key >= 10000) {
        r = 255;
        v = b = flash;
    } else if (g.key >= 5000 || g.hot) {
        r = flash;
    } else if (g.sensor || g.alarm) {
        r = 255;
        v = flash / 3;
    } else if (g.key || g.pair.seeking || g.pair.stage) {
        b = flash;
    } else if (g.active_led && age(g.test_led) < 2000) {
        r = g.rgb[0];
        v = g.rgb[1];
        b = g.rgb[2];
        l = 100;
    } else if (g.host || g.guest) {
        r = v = pulse;
    } else if (age(g.boot) < 250) {
        r = v = b = 255;
    } else if (age(g.blink) < 600) {
        r = flash;
        v = r / 3;
    } else if (!local() && g.linked && g.synced && g.route_mismatch) {
        r = b = pulse; // Purple breathing: connected, but incompatible endpoints.
    } else if (age(g.last_data) < 300) {
        g.hue = (g.hue + 3 + (unsigned)(sqrtf((float)g.speed) * 0.20f)) % 1536;
        unsigned a = g.hue & 255;
        switch (g.hue >> 8) {
        case 0:
            r = 255;
            v = a;
            break;
        case 1:
            r = 255 - a;
            v = 255;
            break;
        case 2:
            v = 255;
            b = a;
            break;
        case 3:
            v = 255 - a;
            b = 255;
            break;
        case 4:
            b = 255;
            r = a;
            break;
        default:
            r = 255;
            b = 255 - a;
            break;
        }
    } else if (local()) {
        r = v = b = 60;
    } else if (!g.nv.bound)
        r = (g.now / 700) % 2 ? 255 : 0;
    else if (!g.linked || !g.synced || !g.compatible || c3_paused())
        r = pulse;
    else
        v = 255;
    g.h->led(r * l / 100, v * l / 100, b * l / 100);
}

/**
 * @brief 核心周期任务入口。
 *
 * 记录时间，先重试到期的过温锁存写入；锁存写入不再待处理且重启到期时
 * 关闭历史并重启。若 110 ms 切换延迟已到期且没有待发管理应答，则丢弃
 * 解析器中可能来自旧参数的候选前缀、刷新硬件、重新应用配置并结束延迟，
 * 未暂停时再同步 CAN 接收许可。随后依次推进管理会话、有线输出/解析、
 * 无线链路、状态灯和历史。只有在统计 dirty 时，距上次保存超过 60 秒、
 * 或本端处于配置会话且超过 10 秒，才尝试落盘。
 * @param now 当前毫秒时间戳。
 */
void c3_tick(uint32_t now)
{
    g.now = now;
    if (g.thermal_pending && due(g.thermal_retry_at))
        save_thermal(true);
    if (g.reboot && due(g.deadline) && !g.thermal_pending) {
        history_shutdown();
        g.h->reboot();
        return;
    }
    if (g.delayed && due(g.deadline) && !g.answer_n) {
        // A partial magic prefix may have arrived during the switch. It
        // belongs to the pause, even if its timeout is after we resume.
        g.parser[0].n = g.parser[1].n = 0;
        g.h->flush();
        apply_hw();
        g.delayed = false;
        g.local_release = false;
        if (g.h->sync_can && !c3_paused())
            g.h->sync_can(&cfg_now);
    }
    control_tick();
    wire_tick();
    radio_tick();
    light();
    history_tick();
    if (g.dirty && (age(g.saved) > 60000 || (g.host && age(g.saved) > 10000)))
        save_stats();
}
