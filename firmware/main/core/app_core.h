/*
 * app_core.h - ESP32-C3 数据收发器：与平台无关的核心逻辑
 *
 * 本层不引用任何 ESP-IDF 头文件，可在 PC 上直接编译并跑单元/仿真测试。
 * 对应《需求规格说明书 V1.0》的 §2（端口模型）、§3（端口适配）、§4（链路层）、
 * §5（路由）、§6（人机交互）、§7（配置模式）。
 */
#ifndef APP_CORE_H
#define APP_CORE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* ------------------------------------------------------------------ */
/* 版本                                                                */
/* ------------------------------------------------------------------ */
#define APP_FW_VER "1.0"

/* ------------------------------------------------------------------ */
/* §2.1 端口编号与位掩码                                               */
/* ------------------------------------------------------------------ */
#define PORT_NONE 0
#define PORT_CAN  1     /* 位 0 */
#define PORT_UART 2     /* 位 1 */
#define PORT_USB  3     /* 位 2 */
#define PORT_COUNT 4

/* 端口号 1..3 映射到位 0..2；PORT_NONE 无位 */
#define PORT_BIT(p)   ((uint32_t)((p) ? (1u << ((p) - 1)) : 0u))
#define PORT_BIT_CAN  PORT_BIT(PORT_CAN)    /* 0x01 */
#define PORT_BIT_UART PORT_BIT(PORT_UART)   /* 0x02 */
#define PORT_BIT_USB  PORT_BIT(PORT_USB)    /* 0x04 */

/* 每块板实际存在的端口掩码（§5.2 第②步） */
#define PORT_MASK_TX (PORT_BIT_CAN | PORT_BIT_UART)                /* 0x03 */
#define PORT_MASK_RX (PORT_BIT_CAN | PORT_BIT_UART | PORT_BIT_USB)  /* 0x07 */

/* 角色 */
#define ROLE_UNSET 0
#define ROLE_TX    1
#define ROLE_RX    2

/* 路由策略 */
#define ROUTE_SRC 0   /* 按来源路由，TX 默认 */
#define ROUTE_CFG 1   /* 按配置路由，RX 默认 */

/* ------------------------------------------------------------------ */
/* 时间工具：uint32 毫秒，回绕安全                                      */
/* ------------------------------------------------------------------ */
static inline bool ts_reached(uint32_t now, uint32_t deadline)
{
    return (int32_t)(now - deadline) >= 0;
}
static inline uint32_t ts_elapsed(uint32_t now, uint32_t since)
{
    return now - since;
}
static inline uint16_t msg_id_newer(uint16_t a, uint16_t b)
{
    return (uint16_t)((int16_t)(a - b) > 0);
}

/* ------------------------------------------------------------------ */
/* §7.4 配置                                                           */
/* ------------------------------------------------------------------ */
/* 进入配置模式的密钥（二进制，16 字节 = 128 位）。
 *
 * 为什么不用可打印密码：
 *   - 可打印密码要经过"键盘输入 → 行协议解析"两跳，既在常见词库里
 *     （可猜），又在串口抓包里是明文（可读）。
 *   - 二进制密钥只能由上位机按字节发出，而且设备在密钥不匹配时
 *     **不回应任何东西**，攻击者连"猜错了几次"都看不到。 */
#define CFG_KEY_LEN 16

/* 进入帧的魔数（6 字节）。
 *
 * 进入帧 = MAGIC(6) + KEY(16) = 22 字节，必须整帧顺序正确才会进配置模式。
 * 两段都要对：魔数负责"这句是给我们的话"，密钥负责"说这话的人有权进门"。
 *
 * 为什么魔数要 6 字节而不是 1~2 字节：设备在**非配置模式下完全不解析
 * AT 命令**，唯一的输入解析就是这个魔数匹配。魔数太短会被正常的业务
 * 数据流误命中（然后吃掉后面 16 字节去当密钥，破坏透传）。6 字节
 * 随机值在字节流里自然出现的概率是 2^-48，可以忽略。
 *
 * 这串值没有任何语义，选它的唯一标准是"不像任何常见协议头"。 */
#define CFG_MAGIC_LEN 6
extern const uint8_t CFG_MAGIC[CFG_MAGIC_LEN];

/* 出厂默认进入密钥。首次进配置模式之后应当立刻用 C3+KEY= 改掉。 */
extern const uint8_t CFG_DEF_KEY[CFG_KEY_LEN];

/* 魔数/密钥收了一半就断流时，最多等这么久就把它当普通数据吐出去，
 * 避免透传被卡住。正常上位机是一口气写完整帧，不会触发。 */
#define CFG_GATE_HOLD_MS 50u

typedef struct {
    uint8_t  role;            /* ROLE_* */
    uint8_t  dst_mask;        /* 目标端口位掩码 */
    uint8_t  route_mode;      /* ROUTE_* */
    uint8_t  loop;            /* 本地回环 */
    uint32_t baud;            /* UART1 波特率 */
    uint32_t can_bitrate;     /* CAN 速率 bps */
    uint8_t  channel;         /* Wi-Fi 信道 */
    uint8_t  lr;              /* 长距模式 */
    uint8_t  enc;             /* 加密 */
    uint8_t  ack;             /* ACK + 重传 */
    uint8_t  pair_mode;       /* 1 / 2 */
    uint8_t  peer_mac[6];     /* 对端 MAC，全 0 表示未配对 */
    uint8_t  lmk[16];
    uint8_t  pmk[16];
    uint8_t  cfg_key[CFG_KEY_LEN];   /* 进配置模式的二进制密钥 */
    int16_t  temp_off_x10;    /* 温度校准偏置，0.1 °C 单位 */
    /* NTC 分压上臂电阻的实际阻值（欧姆）。
     *
     * 为什么做成可配置而不是编译期常量：这块板的设计值是 10 kΩ，但
     * 手焊时经常只有别的阻值（4.7k / 15k / 22k …）。换算公式
     *   R_ntc = R_fixed * mV / (VREF - mV)
     * 里 R_fixed 直接决定了算出来的温度——填错就整体偏移十几度，
     * 而且表现为"温度看着合理但就是不对"，极难排查。
     *
     * 合法范围见 AT_NTC_R_MIN/MAX：太小会让 -10 °C 直接顶到 ADC 满量程，
     * 太大则常温以下就分辨不出来。 */
    uint32_t ntc_r_fixed;     /* 欧姆，出厂 10000 */
    uint8_t  led_max;         /* 彩灯亮度上限 0~255 */
    uint16_t can_tx_id;       /* 非 CAN 来源的数据出 CAN 时用的标准帧 ID */
} cfg_t;

/* 默认参数（§9 参数默认值总表） */
#define CFG_DEF_DST_MASK       (PORT_BIT_UART | PORT_BIT_USB)  /* 0x06 */
#define CFG_DEF_BAUD           115200u
#define CFG_DEF_CAN_BITRATE    500000u
#define CFG_DEF_CHANNEL        6
#define CFG_DEF_LED_MAX        40
/* 非 CAN 来源（UART1 / USB）的数据要出到 CAN 时的封装 ID。
 * 只用于业务透传：CAN 不参与配置交互，所以这里没有"配置命令 ID"。 */
#define CFG_DEF_CAN_TX_ID      0x7E1
/* 出厂密钥的十六进制形式，仅供文档与测试引用。真正的默认值在 cfg.c 里，
 * 定义成二进制数组（见 CFG_DEF_KEY 的说明）。 */
#define CFG_DEF_KEY_HEX  "7f3a91c4e28b56d0a417cf93b6e05d82"

void cfg_defaults(cfg_t *c);
bool cfg_role_configured(const cfg_t *c);
/* 该板实际存在的端口掩码 */
uint8_t cfg_port_mask(const cfg_t *c);
/* 是否已配对（peer_mac 非全 0） */
bool cfg_has_peer(const cfg_t *c);

/* ------------------------------------------------------------------ */
/* 计数器                                                              */
/* ------------------------------------------------------------------ */
typedef struct {
    uint32_t rx_ok;        /* 收到的完整消息数 */
    uint32_t tx_ok;        /* 成功发出的消息数（分片计） */
    uint32_t tx_fail;      /* 重传耗尽丢弃的分片数 */
    uint32_t frame_err;    /* 帧头非法 / 长度非法 */
    uint32_t dst_missing;  /* 无可用目标端口而丢弃 */
    uint32_t auth_fail;    /* 配置密码错误次数 */
    uint32_t rx_bytes;
    uint32_t tx_bytes;
    uint32_t drop_oldest[PORT_COUNT];
    uint32_t can_err;
    uint8_t  can_state;    /* 0=running 1=bus-off 2=error-passive 3=stopped */
    uint32_t uart_out_err;
    uint32_t usb_out_err;
    uint32_t can_out_err;
} stats_t;

void stats_reset(stats_t *s);

/* ------------------------------------------------------------------ */
/* §2.3 环形缓冲区（单生产者/单消费者，条目式，满载丢最旧）              */
/* 记录格式：len(u16, 含本头) | payload                                 */
/* ------------------------------------------------------------------ */
typedef struct {
    uint8_t *buf;
    uint32_t cap;        /* 总容量（字节） */
    uint32_t max_payload;/* 单条最大净荷（不含 2 字节长度头） */
    uint32_t head;       /* 读下标 */
    uint32_t used;       /* 已用字节 */
    uint32_t cnt;        /* 记录条数 */
    uint32_t drops;      /* 因满载丢弃的记录数（累计） */
    uint32_t drops_reported;
} rb_t;

void     rb_init(rb_t *r, uint8_t *buf, uint32_t cap, uint32_t max_payload);
void     rb_clear(rb_t *r);
bool     rb_put(rb_t *r, const void *data, uint32_t len);
uint32_t rb_get(rb_t *r, void *dst, uint32_t cap);
uint32_t rb_peek(const rb_t *r, void *dst, uint32_t cap);
void     rb_drop_oldest(rb_t *r);
uint32_t rb_count(const rb_t *r);
bool     rb_empty(const rb_t *r);
uint32_t rb_free_bytes(const rb_t *r);
/* 取出新增的丢弃计数（供统计层累加） */
uint32_t rb_take_drops(rb_t *r);

/* ------------------------------------------------------------------ */
/* §3.2 CAN 帧                                                         */
/* 序列化格式：flags(1) | dlc(1) | id(4, 小端) | data[dlc]，最长 14 字节  */
/* ------------------------------------------------------------------ */
#define CAN_FLAG_EXT 0x01   /* 29 位扩展帧 */
#define CAN_FLAG_RTR 0x02   /* 远程帧 */

#define CAN_REC_MAX      14   /* 单帧序列化后的最大字节数 */
#define CAN_MAX_FRAMES_PER_PKT 17   /* 241 / 14 = 17 */

typedef struct {
    uint8_t  flags;
    uint8_t  dlc;
    uint32_t id;
    uint8_t  data[8];
} can_frame_t;

/* 编码 n 帧，返回写入字节数；0 表示放不下 */
size_t canpack_encode(const can_frame_t *f, size_t n, uint8_t *out, size_t cap);
/* 解码。返回帧数；-1 表示整包非法（调用方丢弃并计数） */
int    canpack_decode(const uint8_t *in, size_t len, can_frame_t *out, size_t max);

/* ------------------------------------------------------------------ */
/* §3.1/§3.3 字节流切帧：空闲间隔 或 累积上限，先到者封包               */
/* ------------------------------------------------------------------ */
#define SEG_MAX_PKT 200

typedef struct {
    uint8_t  buf[SEG_MAX_PKT];
    uint32_t len;
    uint32_t last_ms;
    uint32_t gap_ms;     /* 空闲判定间隔（ms） */
} seg_t;

typedef void (*seg_emit_fn)(const uint8_t *pkt, uint32_t len, void *ud);

void   seg_init(seg_t *s, uint32_t gap_ms);
void   seg_reset(seg_t *s);
/* 喂入新收到的字节，可能吐出 0~N 个包 */
void   seg_feed(seg_t *s, const uint8_t *d, uint32_t n, uint32_t now_ms,
                seg_emit_fn fn, void *ud);
/* 周期性调用：处理"空闲超时"这一半的封包条件 */
void   seg_poll(seg_t *s, uint32_t now_ms, seg_emit_fn fn, void *ud);
/* 计算某个波特率下 3.5 字符对应的毫秒数（向上取整，最小 1） */
uint32_t seg_gap_ms_for_baud(uint32_t baud);

/* ------------------------------------------------------------------ */
/* §5 路由                                                             */
/* ------------------------------------------------------------------ */
/* 一条来自本地端口 src 的数据应该同时写回哪些本地端口（本地回环） */
uint8_t route_local(const cfg_t *c, uint8_t src);
/* 来自链路的一条消息（原始来源端口 src）应该写回哪些本地端口 */
uint8_t route_from_link(const cfg_t *c, uint8_t src, bool *missing);

/* ------------------------------------------------------------------ */
/* §6.2 NTC 温度                                                       */
/* ------------------------------------------------------------------ */
/* 分压上臂 R_fixed 的**出厂默认值**。
 *
 * 原理图上是 10 kΩ，但本机实际焊的是 15 kΩ（用户 2026-11-24 确认）——
 * 手头没有 10 kΩ 的现货。这个常量决定出厂默认，用户还可以用
 * C3+NTCR=<欧姆> 随时改，改完记得 C3+SAVE。
 *
 * 15 kΩ 的取舍：25 °C 节点电压 1320 mV，可测 -10.7 ~ 135 °C，
 * 85 °C 时约 11.6 LSB/°C。对"测板子自身温度"这个用途完全够用，
 * 而且低温端比 10 kΩ 更好（-10 °C 才顶到 12 dB 档量程）。
 *
 * 填错的后果：温度整体偏移且看起来仍然"合理"（22 kΩ 当 10 kΩ 用，
 * 室温会显示成约 47 °C），是最难发现的一类错误。 */
#define NTC_R_FIXED   15000.0f
#define NTC_R0        10000.0f
#define NTC_BETA      3380.0f
#define NTC_VREF_MV   3300.0f

/* C3+NTCR= 允许的阻值范围（欧姆）。
 *
 * 下限 3300：再小的话 25 °C 节点电压就 >2480 mV，已经贴着 12 dB 档的
 *   2500 mV 上限，-10 °C 直接超出量程读成 NaN。
 * 上限 100000：再大的话 25 °C 节点电压只有 300 mV，ADC 噪声完全淹没
 *   0.6 mV 的刻度，而且常温以下 NTC 阻值更大、电压更低，等于没有低温段。
 *
 * 这两个数与手册里的推荐表一致：8.2k~33k 好用，10k~27k 最好。 */
#define AT_NTC_R_MIN  3300u
#define AT_NTC_R_MAX  100000u

/* NTC 分压电压（mV）→ 摄氏温度。r_fixed 是分压上臂电阻的实际阻值（欧姆）。
 *
 * 做成显式参数而不是读全局：这个函数的正确性完全依赖 r_fixed，
 * 而 r_fixed 现在是用户可配的（C3+NTCR=）。把参数摆在签名里，
 * 调用方就不可能"忘了填"或者填成编译期默认值。 */
float ntc_mv_to_c(float mv, float r_fixed);
float ntc_median(const uint16_t *samples, size_t n);
float ntc_lowpass(float prev, float now, float alpha);
/* 简单排序后取中位数（uint16） */
uint16_t median_u16(uint16_t *v, size_t n);

/* ------------------------------------------------------------------ */
/* §6.3 彩灯                                                           */
/* ------------------------------------------------------------------ */
typedef enum {
    LED_S_CFG = 0,   /* 配置模式：黄绿蓝交替 */
    LED_S_PAIR,      /* 配对窗口：蓝色慢呼吸 */
    LED_S_DISCONN,   /* 未连接：红色闪烁 */
    LED_S_IDLE,      /* 已连接无数据：绿色常亮 */
    LED_S_SLOW,      /* 低速：色盘 4 s/圈 */
    LED_S_FAST       /* 高速：色盘 0.8 s/圈 */
} led_state_t;

/* 速率判据（用于彩灯状态选择，不参与任何流控）。
 *
 * 四个阈值成对使用，构成**迟滞**（hysteresis）：抬高门槛进入某一档，
 * 用低门槛才允许退出。单一门槛的问题是——链路速率正好压在门槛附近时，
 * 彩灯会在两种颜色之间反复横跳，现场看起来像设备故障而不是"有数据"。
 *
 * 取值依据（速率是 APP_RATE_SLOTS 个 100 ms 槽的滑动平均，即 1 秒窗口）：
 *   - 一帧满长业务包 = 200 字节净荷 + 9 字节分片头 = 209 字节。这么一帧
 *     孤零零落进 1 秒窗口，就会被平均成约 209 B/s。早期用的是 50 B/s
 *     死区，远低于它，于是链路上偶尔飘过一帧（对端刚上电、路由表抖动、
 *     CAN 总线上单个心跳帧）就能把灯从"绿常亮"踢成"彩色转盘"并持续一秒。
 *     这正是用户反馈的"没有数据的时候 LED 切换颜色"。
 *   - **进入低速档 256 B/s**：单帧最大 209 B/s 够不着它。要一秒内出现
 *     两帧满长数据才承认"确实有人在传"。于是完全安静的链路永远绿常亮，
 *     不会被零星的单帧打扰。
 *   - **退出低速档 128 B/s**：留出一半的迟滞带，在 256 附近抖动时不至于
 *     来回变色。
 *   - **进入高速档 15 KB/s**：用户指定值。LR 250 kbps 的链路能力约
 *     31 KB/s，15 KB/s 是它的一半，真机跑起来能稳定点亮高速档。
 *   - **退出高速档 12 KB/s**：80% 的迟滞带，避免高速流在 15 KB/s 上下
 *     轻微波动时灯色反复。 */
#define RATE_SLOW_ENTER_BPS   256.0f   /* 进入"低速交互"：≥ 此值 */
#define RATE_SLOW_EXIT_BPS    128.0f   /* 退出"低速交互"：< 此值 */
#define RATE_FAST_ENTER_BPS 15360.0f   /* 进入"高速流"：≥ 此值（15 KB/s） */
#define RATE_FAST_EXIT_BPS  12288.0f   /* 退出"高速流"：< 此值（12 KB/s） */
#define LED_REFRESH_MS         25u     /* 40 Hz 刷新 */

/* 速率档位。和 led_state_t 分开是因为它只描述"流量有多密"，
 * 不掺杂配置模式、配对、未连接这些更高优先级的显示状态。 */
typedef enum {
    LED_RATE_IDLE = 0,   /* 安静：没有值得显示的交互 */
    LED_RATE_SLOW = 1,   /* 有数据，但稀疏 */
    LED_RATE_FAST = 2    /* 数据流很密 */
} led_rate_t;

typedef struct {
    bool  cfg_mode;
    bool  pairing;
    bool  linked;
    float rate_Bps;
    /* 上一拍认定的档位，由调用方保存（见 app.c 的 led_update）。
     * led_classify() 拿它做迟滞判断：已经处于 LOW/FAST 档时，
     * 只要速率还高于对应的退出阈值就继续留在该档，不必重新越过高门槛。
     * 传 0（LED_RATE_IDLE）即等价于"没有历史，纯按阈值判"。 */
    uint8_t rate_tier;
} led_input_t;

/* 纯函数：按速率与上一档位算出当前档位。单独暴露出来，
 * 是为了让调用方能把结果持久化，下一拍再喂回来做迟滞。 */
led_rate_t led_rate_classify(float rate_Bps, uint8_t prev_tier);

led_state_t led_classify(const led_input_t *in);
void        led_render(const led_input_t *in, uint32_t now_ms, uint8_t led_max,
                       uint8_t rgb[3]);
void        hsv_to_rgb(float h, float s, float v, uint8_t rgb[3]);

/* ------------------------------------------------------------------ */
/* §4 ESP-NOW 链路层                                                   */
/* ------------------------------------------------------------------ */
#define LINK_VER           0x01
#define LINK_HDR_LEN       9
#define LINK_MAX_PAYLOAD   241
#define LINK_MAX_FRAME     (LINK_HDR_LEN + LINK_MAX_PAYLOAD)   /* 250 */

/* 帧类型 */
#define LINK_T_DATA     0
#define LINK_T_ACK      1
#define LINK_T_STATUS   2
#define LINK_T_PAIR     3
#define LINK_T_PAIR_RSP 4
/* 远程配置帧：一端进门后，用它把"我要接管你"和"把这条命令也执行一下"
 * 传给对端。走控制帧队列，和心跳/ACK 同一条通道。
 *
 * 为什么需要它：配置口只有 UART1 和 USB，都是本地物理口。想让"接在
 * 接收机上也能改发射机的参数"，就必须让配置意图能过无线。 */
#define LINK_T_CFG      5

/* LINK_T_CFG 的载荷：op(1) seq(1) len(1) text[len] */
#define LINK_CFG_HDR_LEN   3
#define LINK_CFG_TEXT_MAX  (LINK_MAX_PAYLOAD - LINK_CFG_HDR_LEN)   /* 238 */

/* op 取值 */
#define LINK_CFG_OP_PING   0   /* 主机→从机：我还在，你别自己退出 */
#define LINK_CFG_OP_ENTER  1   /* 主机→从机：进配置态，停透传 */
#define LINK_CFG_OP_EXIT   2   /* 主机→从机：退出配置态，恢复透传 */
#define LINK_CFG_OP_CMD    3   /* 主机→从机：执行这一行配置命令 */
#define LINK_CFG_OP_ACK    4   /* 从机→主机：收到了，执行成功 */
#define LINK_CFG_OP_NAK    5   /* 从机→主机：收到了，但拒绝执行 */

/* 远程配置时序。
 *
 * PING 5 s：从机靠它判断主机还活着；主机掉线后从机最多 30 s 恢复透传，
 * 所以这个周期必须明显小于 30 s，5 s 留出 6 次重试余量。
 *
 * 射频参数（信道 / LR / 加密 / ACK）不能两端同时切——一旦切歪，
 * 两端就再也收不到对方了。所以：先约定一个延迟，两端各自等到
 * 1500 ms 之后才真正切，给"命令本身"留出传播时间。 */
#define LINK_CFG_PING_MS        5000u
#define LINK_CFG_PEER_TO_MS    30000u   /* 从机：30 s 无 CFG 帧自动退出 */
#define LINK_CFG_RADIO_DELAY_MS 1500u   /* 射频参数延迟切换 */
#define LINK_CFG_ROLLBACK_MS   60000u   /* 切完 60 s 没有任何流量就回滚 */
#define LINK_CFG_ACK_TO_MS       600u   /* 单条远程命令的 ACK 等待上限 */

/* flags */
#define LINK_F_FIRST   0x01
#define LINK_F_LAST    0x02
#define LINK_F_ENC     0x04
#define LINK_F_ACKREQ  0x08

/* 发送槽与窗口 */
#define LINK_SLOTS        8
#define LINK_WIN          4
#define LINK_RETRIES      3
#define LINK_ACK_TO_MS    20

/* 重组 */
#define LINK_MAX_FRAG     8
#define LINK_MAX_MSG      (LINK_MAX_FRAG * LINK_MAX_PAYLOAD)   /* 1928 */
#define LINK_MAX_RXMSG    4
#define LINK_DONE_CACHE   16
#define LINK_REASM_TO_MS  2000

/* 控制帧队列。
 *
 * 6 → 8 的原因：远程配置期间，队列里同时会有心跳（1/s）、PING（1/5s）、
 * 以及一条 CMD 加上它对应的 ACK。6 槽偶尔会把 ACK 挤掉——ACK 丢了主机
 * 就要等 600 ms 超时、还可能判成 PEER TIMEOUT，明明对端好好的。 */
#define LINK_CTRLQ        8

/* 心跳 */
#define LINK_HB_PERIOD_MS 1000
#define LINK_OFFLINE_MS   3000

/* 配对 */
#define LINK_PAIR_WIN_MS    60000
#define LINK_PAIR_BCAST_MS  500
#define LINK_MAGIC_PAIR     0x4333
#define LINK_MAGIC_PAIR_RSP 0x4334

/* STATUS 载荷（心跳）。
 *
 * 22 → 35 的原因：远程配置要"在一端看到另一端的配置"，其中最重要的是
 * 角色（发射机 / 接收机）和几个关键参数。原来的 22 字节里只有温度、
 * 运行时长、收发字节、丢包与错误计数，压根没有 role，也没有 baud /
 * can_bitrate / dst_mask / route_mode / loop / pair_mode——不扩就根本
 * 显示不出来。
 *
 * 布局（小端）：
 *   @0  temp_x10     i16   温度 ×10
 *   @2  uptime_s     u32   运行秒数
 *   @6  rx_bytes     u32   收到的业务字节
 *   @10 tx_bytes     u32   发出的业务字节
 *   @14 drop_oldest  u16   环缓冲丢最旧计数
 *   @16 tx_fail      u16   发送失败计数
 *   @18 can_err      u16   CAN 错误计数
 *   @20 flags        u16   见 LINK_ST_* 位
 *   @22 role         u8    ROLE_UNSET / TX / RX
 *   @23 baud         u32   UART1 波特率
 *   @27 can_bitrate  u32   CAN 速率
 *   @31 dst_mask     u8    输出目标掩码
 *   @32 route_mode   u8    ROUTE_SRC / ROUTE_CFG
 *   @33 loop         u8    本地回环开关
 *   @34 pair_mode    u8    配对方式 1/2
 *
 * 兼容性：接收侧按 min(plen, LINK_STATUS_LEN) 截断拷贝，所以旧版 22 字节
 * 的心跳在新固件里也能收（后 13 字节保持上一次的残留值），反之亦然。 */
#define LINK_STATUS_LEN 35

/* 心跳 flags 位定义 */
#define LINK_ST_CFG_MODE   0x0001u   /* 自己正处于配置模式 */
#define LINK_ST_BUS_OFF    0x0002u   /* CAN bus-off */
#define LINK_ST_RB_OVER    0x0004u   /* 环缓冲发生过溢出 */
#define LINK_ST_LR         0x0008u   /* 长距模式开启 */
#define LINK_ST_ENC        0x0010u   /* 加密开启 */
#define LINK_ST_HOST       0x0020u   /* 自己是"主机"（正在远程配置对端） */

/* link_queue_data 返回值 */
#define LINK_Q_OK      1
#define LINK_Q_RETRY   0
#define LINK_Q_NOPEER (-1)
#define LINK_Q_INVAL  (-2)

typedef enum { LINK_SLOT_FREE = 0, LINK_SLOT_QUEUED, LINK_SLOT_SENT } link_slot_state_t;

typedef struct {
    uint8_t  state;
    uint8_t  retries;
    uint8_t  index;
    uint8_t  total;
    uint16_t msg_id;
    uint16_t len;
    uint32_t deadline;
    uint8_t  frame[LINK_MAX_FRAME];
} link_slot_t;

typedef struct {
    bool     used;
    uint8_t  src;
    uint8_t  total;
    uint8_t  mask;      /* 已收到的分片位图（total ≤ 8） */
    uint8_t  got;
    uint16_t msg_id;
    uint32_t len;
    uint32_t last_ms;
    uint8_t  buf[LINK_MAX_MSG];
} link_rxmsg_t;

struct link;

typedef struct link_env {
    /* 发送一帧原始数据。dst_bcast=true 时发广播。
     * 返回 0 = 已交给底层（稍后必须回调 link_on_send_cb）；负值 = 立即失败 */
    int  (*send)(struct link *l, const uint8_t *frame, size_t len,
                 bool dst_bcast, void *ud);
    /* 一条完整消息重组完成 */
    void (*deliver)(struct link *l, uint8_t src, const uint8_t *data,
                    size_t len, void *ud);
    /* 需要把对端写进 ESP-NOW peer 表 */
    void (*peer_set)(const uint8_t mac[6], const uint8_t lmk[16],
                     bool enc, void *ud);
    /* 清掉对端 */
    void (*peer_clear)(void *ud);
    /* 填 STATUS 载荷，返回实际字节数（<0 表示失败） */
    int  (*status_fill)(uint8_t *out, size_t cap, void *ud);
    /* 随机数 */
    void (*rng)(uint8_t *out, size_t n, void *ud);
    /* 配对成功后落地（写 NVS） */
    void (*pair_saved)(const uint8_t mac[6], const uint8_t lmk[16], void *ud);
    /* 收到一帧远程配置（LINK_T_CFG）。
     *
     * seq 已经过链路层去重——只有"新"的 seq 才会调到这里，重传帧不会。
     * ud 即本结构体的 ud。上层要负责发 ACK/NAK（用 link_send_cfg）。 */
    void (*cfg_msg)(struct link *l, uint8_t op, uint8_t seq,
                    const uint8_t *text, size_t text_len, void *ud);
    void *ud;
} link_env_t;

typedef struct link {
    const link_env_t *env;
    cfg_t           *cfg;
    stats_t         *stats;

    uint8_t          local_mac[6];
    uint32_t         now;

    /* 发送 */
    link_slot_t      slots[LINK_SLOTS];
    /* 在途帧的身份。ESP-NOW 一次只能有一帧在飞（上一帧的 send callback
     * 回来之前不能发下一帧），所以这里同时充当"忙"标志和"是哪一帧"的标签：
     *   -1           = 空闲
     *    0           = 控制帧在途（ACK / 心跳 / 配对）
     *    1..LINK_SLOTS = 数据槽在途，值 = 槽号 + 1
     * 有了这个标签，发送失败回调才能把**刚失败的那一槽**退回去重发；
     * 早先的实现在失败时遍历数组找第一个 SENT 槽，窗口里有 4 帧在途时
     * 会退错槽，表现为偶发的数据停滞。 */
    int8_t           tx_busy;
    /* 上面那一帧交给底层的时间戳，用于 tx_busy 的超时兜底。
     * 没有这个兜底的话，一旦 send callback 因为任何原因永远不来
     * （Wi-Fi 层异常、peer 被删、射频任务卡死），tx_busy 就永久停在
     * 某个 tag 上，链路彻底静默——不重传、不心跳、不报错，
     * 彩灯还停在"已连接"态，现场完全看不出问题在哪。 */
    uint32_t         tx_busy_at;
    uint16_t         next_msg_id;

    /* 控制帧队列 */
    uint8_t          ctrl[LINK_CTRLQ][LINK_MAX_FRAME];
    uint16_t         ctrl_len[LINK_CTRLQ];
    uint8_t          ctrl_bcast[LINK_CTRLQ];
    uint8_t          ctrl_head, ctrl_cnt;

    /* 接收 */
    link_rxmsg_t     rxmsg[LINK_MAX_RXMSG];
    uint16_t         done_ids[LINK_DONE_CACHE];
    uint8_t          done_head, done_cnt;

    /* 心跳 / 在线 */
    uint32_t         last_hb_ms;
    bool             hb_started;
    uint32_t         last_rx_ms;
    bool             linked;
    int8_t           peer_rssi;
    uint8_t          peer_status[LINK_STATUS_LEN];
    uint16_t         peer_status_len;

    /* 配对 */
    uint32_t         pair_until;
    uint32_t         last_pair_bcast;
    bool             pairing;
    /* 配对后延后生效加密，避免两端同时切密钥造成丢帧 */
    uint32_t         enc_apply_at;   /* 0 = 无待生效任务 */
    uint8_t          enc_applied;    /* 1 = 已按 cfg->enc 设置过 peer */

    /* 统计 */
    uint32_t         rx_frames;
    uint32_t         tx_frames;

    /* ---- 远程配置（LINK_T_CFG）----
     * 链路层只负责"把这两件事可靠地告诉对端"，不解释命令内容：
     *   - 收到的 CFG 载荷原样交给 env->cfg_msg 回调，由 app 层决定怎么执行
     *   - 要发出去的 CFG 载荷由 app 层填进 ctrl 队列
     * 这样 link.c 不需要知道 ROLE/TGT/白名单这些纯配置语义。 */
    uint32_t         last_cfg_rx_ms;   /* 最后一次收到任何 CFG 帧的时间 */
    bool             peer_cfg_active;  /* 对端正处于"主机"配置态 */
    uint8_t          last_cfg_seq;     /* 已执行过的最大 seq（回绕去重） */
    bool             last_cfg_seq_valid;
} link_t;

void link_init(link_t *l, const link_env_t *env, cfg_t *cfg, stats_t *stats);
void link_set_local_mac(link_t *l, const uint8_t mac[6]);

int  link_queue_data(link_t *l, uint8_t src, const uint8_t *data, size_t len);
int  link_pump(link_t *l, uint32_t now_ms);
void link_on_send_cb(link_t *l, bool ok, uint32_t now_ms);
void link_on_recv(link_t *l, const uint8_t mac[6], const uint8_t *data, int len,
                  int8_t rssi, uint32_t now_ms);
void link_tick(link_t *l, uint32_t now_ms);

bool     link_is_linked(const link_t *l);
bool     link_is_pairing(const link_t *l);
bool     link_has_peer(const link_t *l);
void     link_start_pairing(link_t *l, uint32_t now_ms);
void     link_unpair(link_t *l);
/* 可发送槽位数（用于平台层判断是否还有余量） */
uint32_t link_free_slots(const link_t *l);

/* 投递一帧远程配置。text 为 NULL 或 len=0 表示无载荷（PING/ACK 等）。
 * 返回 0 = 已入队，负值 = 失败（队列满或没有 peer）。 */
int link_send_cfg(link_t *l, uint8_t op, uint8_t seq,
                  const uint8_t *text, size_t len);

/* 把 seq 记为"已执行"，避免重传帧被重复执行。
 * 上层执行完一条 CMD 后必须调用；返回 true 表示这个 seq 是新的。 */
bool link_cfg_seq_is_new(link_t *l, uint8_t seq);
void link_cfg_seq_mark(link_t *l, uint8_t seq);

/* 对端是否处于"主机"配置态（由 ENTER / EXIT 维护） */
bool link_peer_cfg_active(const link_t *l);

/* 配置模式入口：一帧 22 字节的二进制"进门帧" = 魔数(6) + 密钥(16)。
 *
 * 为什么用二进制帧而不是一行口令：
 *   "AT+CFG=xxx" 这种形式，口令在串口抓包里是明文，而且会经过
 *   "键盘输入 → 行协议解析 → 字符串比较" 两跳，常见词库里的密码
 *   根本挡不住；而二进制帧可以直接是 128 位随机密钥。
 *
 * 为什么魔数要 6 字节：非配置模式下设备**完全不解析命令**，唯一的
 * 输入解析就是这 6 字节魔数匹配。魔数太短（比如 1~2 字节）会被业务
 * 数据流频繁误命中，一命中就要吃掉后面 16 字节当"密钥"再吐回来，
 * 白白污染透传。6 字节随机值在业务数据里自然出现的概率约 2^-48。
 *
 * 密钥不匹配时设备**零响应**：不回报错、不回 NACK。攻击者连
 * "我猜错了几次"都看不到，只能看到数据照常透传。 */
#define CFG_KEY_LEN        16
#define CFG_MAGIC_LEN       6
#define CFG_GATE_LEN      (CFG_MAGIC_LEN + CFG_KEY_LEN)

extern const uint8_t CFG_MAGIC[CFG_MAGIC_LEN];
extern const uint8_t CFG_DEF_KEY[CFG_KEY_LEN];

/* 进门帧收到一半就断流：超过这个时间还没继续，就把已收的字节当普通
 * 数据吐回数据通路，不能让业务数据卡在门禁里。 */
#define CFG_GATE_HOLD_MS 50u

/* 连续输错密钥这么多次，就把门关一段时间（惩罚性静默）。
 * 正常使用者永远碰不到——他们要么一次输对，要么根本不知道有这个门。 */
#define CFG_KEY_FAIL_MAX   3
#define CFG_KEY_LOCK_MS  30000u

/* ------------------------------------------------------------------ */
/* §7 配置模式 AT 引擎                                                 */
/* ------------------------------------------------------------------ */
#define AT_LINE_MAX 128

/* 配置模式的命令行前缀。
 *
 * 为什么不是 "AT+"：AT+ 是所有模块的通用前缀，任何误接的串口工具、
 * 任何一条残留的旧脚本都可能往里灌 "AT+..."。更关键的是它太短太常见，
 * 在业务数据里自然出现的概率不低，会污染透传。
 *
 * 注意：**前缀本身不构成任何安全边界**。真正的门是上面那段二进制
 * 进入帧（魔数 + 密钥）；前缀只是"进了门之后怎么说话"的格式约定。 */
#define AT_CMD_PREFIX      "C3+"
#define AT_CMD_PREFIX_LEN  3

/* 配置模式空闲自动退出（《需求规格说明书》§7「5 分钟无命令自动退出」）。
 *
 * 为什么要这个：配置模式会**暂停全部透传**，如果工程师调试完忘了发
 * C3+EXIT，设备就永久停摆了——现场表现为"设备断电重启后又不通了"，
 * 极难排查。超时退出让设备总能自己恢复到工作状态。
 *
 * 注意这是"无命令"计时，不是"无数据"：透传数据在配置模式下本来就被
 * 丢弃/暂停，只有真正的 AT 命令行才会刷新这个计时。 */
#define AT_CFG_IDLE_MS 300000u   /* 5 min */

typedef struct {
    bool     linked;
    bool     pairing;
    bool     cfg_mode;
    int8_t   rssi;
    float    rate_Bps;
    float    temp_C;
    uint32_t uptime_s;

    /* ---- 对端（从心跳里解出来的）----
     * 这一组存在的意义：远程配置时"在一端看到另一端的配置"。没有它们，
     * C3+STATUS? 只能看到自己的参数，用户就得两头插线。 */
    bool     peer_valid;      /* 收到过至少一帧心跳 */
    bool     peer_linked;     /* 对端在线（LINK_OFFLINE_MS 内） */
    bool     peer_cfg;        /* 对端自己也处在配置模式 */
    bool     peer_cfg_active; /* 对端正被本端远程接管中 */
    uint8_t  peer_role;
    uint8_t  peer_dst_mask;
    uint8_t  peer_route_mode;
    uint8_t  peer_loop;
    uint8_t  peer_pair_mode;
    uint32_t peer_baud;
    uint32_t peer_can_bitrate;
    uint32_t peer_uptime_s;
    uint32_t peer_rx_bytes;
    uint32_t peer_tx_bytes;
    float    peer_temp_C;
    uint16_t peer_drop;
    uint16_t peer_tx_fail;
    uint16_t peer_can_err;
    uint16_t peer_flags;
} at_status_t;

/* 远程配置目标（C3+TGT=L|R|B） */
#define TGT_LOCAL  0   /* L：只改本端 */
#define TGT_REMOTE 1   /* R：只改对端 */
#define TGT_BOTH   2   /* B：两端同时改（默认） */

/* at_exec() 响应缓冲的建议长度。
 *
 * 这个数字是被 C3+JSON? 逼出来的：不带对端字段时约 400 字节，带上整组
 * p* 字段（对端角色/波特率/CAN 速率/路由/温度/计数……）会超过 600 字节。
 * 512 字节的缓冲会把 JSON 从中间截断，上位机拿到的是语法残缺的 JSON，
 * 表现为整个页面读不出来——所以两边调用点都按这个值开缓冲。
 *
 * 代价是主任务栈上多 256 字节；两个调用点（cfg_handle_line 与
 * link_env_cfg_msg）不会嵌套，实际只占一份。 */
#define AT_OUT_MAX 768

typedef struct {
    cfg_t        *cfg;
    stats_t      *stats;
    link_t       *link;
    at_status_t  *st;
    bool          in_cfg_mode;
    bool          dirty;          /* 有未落盘的改动 */
    bool          reboot_pending;
    bool          factory_pending;
    bool          peer_changed;   /* 需要重设 ESP-NOW peer */
    bool          radio_changed;  /* 需要重设信道/协议 */
    bool          uart_reconf;
    bool          can_reconf;
    bool          exit_requested;

    /* ---- 远程配置 ---- */
    uint8_t       tgt;            /* TGT_LOCAL / TGT_REMOTE / TGT_BOTH */
    /* 本条命令来自已配对的对端（远程配置的从机侧）。
     *
     * 只影响"能不能执行"这一件事：at_exec 的权限检查是
     * `in_cfg_mode || remote_exec`。密钥在配对时已经验过了，
     * 远程命令不该再走一遍二进制门禁——那本来就只能在串口上做。
     *
     * 这个标志**由 app.c 在调用 at_exec 的前后把它夹起来**，
     * at.c 只读不写，避免它自己变成状态机的一部分。 */
    bool          remote_exec;
    /* 本条命令要不要同时发给对端。由 at_exec 按白名单与 tgt 决定，
     * cfg_handle_line 负责真正投递（at.c 不该直接碰链路层）。 */
    bool          fwd_pending;
    char          fwd_cmd[AT_LINE_MAX];
    /* 只发本端时是否需要追加警告（非对称参数 + TGT_BOTH 的情况） */
    bool          asym_warn;
} at_ctx_t;

void at_ctx_init(at_ctx_t *c, cfg_t *cfg, stats_t *stats, link_t *link,
                 at_status_t *st);

/* 执行一行命令（不含换行）。返回写入 out 的字节数（含结尾 '\n'） */
size_t at_exec(at_ctx_t *c, const char *line, char *out, size_t cap);

/* 判断一行是否是配置命令（用于切帧器分流） */
bool at_is_cmd_line(const char *line, size_t len);

/* 小数格式化（避免依赖 printf 浮点支持）。返回写入长度 */
size_t fmt_f1(char *out, size_t cap, float v);
size_t fmt_json_escape(char *out, size_t cap, const char *s);

#endif /* APP_CORE_H */
