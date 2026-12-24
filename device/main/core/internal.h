/**
 * @file internal.h
 * @brief 核心模块共享的协议常量、运行时状态和内部函数声明。
 *
 * 所有状态都集中在全局单例 Node g 中，由消费任务串行访问。这里定义的
 * 枚举同时用于有线管理协议和 ESP-NOW 无线帧；改动枚举值会直接改变
 * 线上协议，必须与桌面端 codec.ts 及协议说明保持同步。
 */
#pragma once
#include "c3.h"
#include "history.h"
#include <string.h>

/** @brief 有线管理命令码与业务块类型；应答帧的命令码为请求值 | 0x80。 */
enum {
    ENTER = 1, /**< 进入配置：16 字节识别码 + 可选 0～32 字节密码。 */
    READ,      /**< 读取本端配置快照；绑定时合并对端快照。 */
    APPLY,     /**< 应用本端 52 字节配置，或本端+对端各 52 字节配置。 */
    LEAVE,     /**< 退出配置并恢复业务。 */
    PAIR,      /**< 发起无线配对。 */
    UNPAIR,    /**< 解除本端绑定。 */
    PASSWORD,  /**< 设置或清除配置口令（空负载清除）。 */
    CLEAR,     /**< 清除统计与温度峰值。 */
    RESET,     /**< 1 字节参数：0=重启，非 0=恢复出厂。 */
    LED,       /**< 3 字节 RGB 灯光试色。 */
    START,     /**< 1 字节测试类型：1=测距，2=吞吐。 */
    STOP,      /**< 停止链路测试。 */
    PING,      /**< 保活。 */
    TEST,      /**< 读取 44 字节测试报告。 */
    RADIO_STATUS, /**< 15，实际单播档、目标档、射频状态及已保存预设。 */
    HISTORY, /**< 16，配置会话只读本端或对端诊断页。 */
    BYTES = 32, /**< 业务块：UART1/USB 原始字节流。 */
    CAN_FRAME,  /**< 33，经典 CAN 报文，USB 非零序号请求发送回执。 */
    CAN_RESULT, /**< 34，控制器结果。 */
    CAN_STATS,  /**< 35，CAN 端运行计数。 */
    CAN_TRACK   /**< 36，M04 无线侧带 USB 序号的 CAN 报文。 */
};
/** @brief ESP-NOW 消息类型。128 及以上为配对广播和变更确认。 */
enum {
    HEART = 1,  /**< 心跳，携带本端代号和已见对端代号。 */
    DATA,       /**< 业务负载：首字节为块类型，其后为数据。 */
    ACK,        /**< 确认收到指定序号的数据块。 */
    REQUEST,    /**< 远端配置请求，首字节为 READ、APPLY、RADIO_STATUS 或 HISTORY。 */
    RESPONSE,   /**< 远端配置应答：操作码、结果码及可选数据。 */
    PROBE,      /**< 链路测试探测（32 或 900 字节零填充）。 */
    PONG,       /**< 测试应答，回显探测序号。 */
    TRIAL,      /**< 配对试连帧（单播，使用临时密钥）。 */
    TRIAL_OK,   /**< 配对试连应答（单播）。 */
    EPOCH_PROBE, /**< 10，使用随机序号向已绑定对端确认当前链路代次。 */
    EPOCH_ECHO,  /**< 11，回显对端本次探测序号。 */
    DISCOVER = 128, /**< 广播：发现，负载为本端随机挑战。 */
    OFFER,      /**< 广播：候选应答，携带发现者挑战和是否主动寻找。 */
    INVITE,     /**< 广播：邀请，携带发起方公钥。 */
    PROOF,      /**< 广播：公钥确认，携带证明哈希前 10 字节。 */
    COMMIT,     /**< 广播：提交，携带证明哈希第 10～19 字节。 */
    ACCEPT,     /**< 广播：接受，携带证明哈希第 20～29 字节。 */
    CHANGE      /**< 绑定或双端配置变更的认证确认，独立于单播密钥切换。 */
};
/** @brief 事件码；按 5 字节记录写入 Stats.history（事件码 + 开机秒数）。 */
enum {
    DISCONNECTED = 1, /**< 绑定链路超过约 1.8 秒未收到对端帧。 */
    RECOVERED,        /**< 断线后重新收到对端帧。 */
    OVERFLOW,         /**< 队列或驱动丢弃数据。 */
    IO_ERROR,         /**< 有线接口、CAN、无线或配置应用出错。 */
    BAD_PASS,         /**< 配置口令校验失败。 */
    WARNING,          /**< 温度达到告警阈值。 */
    HOT,              /**< 温度达到保护阈值，暂停业务。 */
    COOL,             /**< 过温恢复，重新开始业务。 */
    OPEN_NTC,         /**< NTC 开路（采样电压过高）。 */
    SHORT_NTC,        /**< NTC 短路（采样电压过低）。 */
    BOUND,            /**< 配对绑定提交成功。 */
    UNBOUND,          /**< 本地解除绑定成功。 */
    SAVED,            /**< 配置保存成功。 */
    PURGED,           /**< 业务队列被主动清理。 */
    EXPIRED,          /**< 本端配置会话超时。 */
    RETRY,            /**< 数据块重传。 */
    STORAGE,          /**< NVS 读取/写入失败。 */
    PAIR_TIMEOUT      /**< 配对或试连提交超时，已回滚。 */
};
/**
 * @brief 协议与队列尺寸常量。
 *
 * PAYLOAD 是单个业务块的有效负载上限；CFG/SNAP 分别是有线配置和快照的
 * 序列化长度；HEAD 是无线帧头长度；UP/DOWN 是待发与待输出环形队列槽数。
 */
enum { PAYLOAD = 900, CFG = 52, SNAP = 140, HEAD = 20, UP = 32, DOWN = 14 };
/**
 * @brief 待发送或待输出的业务块。
 *
 * 上行块只保存负载；下行 USB 协议帧会在 data 前预留 14 字节头空间，并在
 * 发送前封装成完整帧（n 变为含 18 字节帧开销的总长度）。
 */
typedef struct {
    uint8_t data[PAYLOAD + 18]; /**< 业务负载；下行协议帧含 14 字节头空间和 4 字节 CRC。 */
    uint32_t seq;   /**< 上行块无线序号（DATA 帧使用）。 */
    uint32_t stamp; /**< 入队时间（毫秒）。 */
    uint32_t sent;  /**< 最近一次提交无线发送的时间（毫秒）。 */
    uint16_t n;     /**< 有效负载字节数；下行协议帧封装后包含帧头与 CRC。 */
    uint16_t off;   /**< 下行块已经写出的字节数。 */
    uint8_t port;   /**< 下行目标端口 C3_UART/C3_USB/C3_CAN。 */
    uint8_t kind;   /**< 块类型 BYTES 或 CAN_FRAME。 */
    bool started;   /**< 上行：已发送过；下行：协议帧已封装并开始写出。 */
} Block;
typedef struct {
    unsigned out, used;
} OutputCursor;

// CAN and byte-stream modes are mutually exclusive. Each direction can hold
// the maximum 4 KiB USB read burst (171 minimum-size frames including a prefix).
enum { CAN_DEPTH = 192 };
typedef struct {
    uint32_t stamp;
    uint16_t ticket;
    uint8_t n, data[14];
} CanEntry;
typedef struct {
    uint16_t ticket;
    uint8_t result;
} CanResult;
enum {
    CAN_SUBMITTED, CAN_OK, CAN_FAILED, CAN_RECEIVED, CAN_RX_LOST, CAN_TX_LOST,
    CAN_ACK_ERR, CAN_BIT_ERR, CAN_FORMAT_ERR, CAN_BUS_OFF, CAN_ARB, CAN_START_ERR,
    CAN_OTHER_ERR, CAN_RECOVERED, CAN_INVALID, CAN_ABORTED, CAN_COUNTERS
};
enum { TX_OK, TX_FAILED, TX_LISTEN, TX_FULL, TX_EXPIRED, TX_ABORTED };
enum { CAN_STATS_DEPTH = 32 };
typedef struct {
    uint16_t ticket;
    uint8_t data[4 * CAN_COUNTERS];
} CanSnapshot;
typedef struct {
    CanEntry tx[CAN_DEPTH], rx[CAN_DEPTH];
    CanSnapshot snapshots[CAN_STATS_DEPTH];
    CanResult results[CAN_DEPTH];
} CanStorage;
_Static_assert(sizeof(CanStorage) <= sizeof(Block) * DOWN, "CAN storage exceeds shared RAM");
typedef struct {
    OutputCursor tx, rx, results, stats;
    uint16_t active;
    uint8_t wire[18 + 4 * CAN_COUNTERS], n, off;
    bool prefer_rx, defer_stats;
} CanQueues;
/**
 * @brief 单个输入端口（UART1/USB）的管理帧/透明流共用解析缓存。
 *
 * n 是当前候选帧的物理字节数。parse() 用 160 字节临时缓冲解码七位数据，
 * 要求帧长不超过 1024 字节、七位解码后的整帧不超过 160 字节；stamp 为最后
 * 一个字节的时间，用于 90 ms 超时回退。七位 UART 模式下缓存的是二次编码
 * 后的字节，失败时回退单位仍是一个物理字节。
 */
typedef struct {
    uint8_t data[1042];
    uint16_t n;
    uint32_t stamp;
} Parser;
/**
 * @brief 持久化到 NVS 的配置与绑定记录。
 *
 * version 固定为 0x324c3343（小端字节 "C3L2"）；crc 覆盖结构体此前所有
 * 字节。bound 为 true 时 peer/lmk 有效；locked 为 true 时 hash 为
 * SHA-256(salt || 口令) 的摘要。配对试连或双端配置变更期间，候选 Settings
 * 会先由 change.c 的 ChangeRecord 保护并写入 NVS；确认后才激活，失败或
 * 中止时依据其中的 before 快照回滚。
 */
typedef struct {
    uint32_t version;
    C3Config cfg;
    uint8_t peer[6], lmk[16], salt[16], hash[32];
    bool bound, locked;
    uint32_t crc;
} Settings;

enum { CHANGE_PAIR = 1, CHANGE_CONFIG = 2 };
enum { PREPARED = 1, DECIDED, ACCEPTED, COMMITTED, ABORTED, STANDBY };
typedef struct {
    Settings before, next;
    uint32_t id;
    uint8_t kind, phase, leader, receipt_due; /**< 复用旧保留字节，本地模式切换待确认。 */
    uint32_t crc;
} ChangeRecord;
/**
 * @brief 持久化运行统计。
 *
 * drops 同时累计被清理的缓冲字节数和驱动报告的丢弃次数，不能直接当作
 * 丢包率。history 为 8 条由新到旧的 5 字节事件记录：1 字节事件码 +
 * 4 字节小端开机秒数；全 0 表示空记录。
 */
typedef struct {
    int16_t peak;
    uint32_t drops, errors, disconnects, retries;
    uint8_t history[40];
    uint32_t crc;
} Stats;
/**
 * @brief 配对发现、认证、试连和提交的临时状态。
 *
 * 握手使用 P-256 ECDH，并把双方地址、随机挑战按发起方/响应方固定顺序
 * 摘要：输入后追加 1 得到 16 字节 LMK，追加 2 得到 32 字节证明哈希。
 * 广播阶段收集最多 4 个候选；进入试连后先配置临时单播密钥，正常业务
 * 代次双向同步成功后，才由 change_stage() 发起可回滚的绑定提交，候选
 * 写入、确认和回滚由 change.c 管理。stage 取 0 或 INVITE～TRIAL_OK。
 */
typedef struct {
    uint32_t since;      /**< 本次配对开始时间（毫秒）。 */
    uint32_t last;       /**< 最近一次发送配对帧的时间（毫秒）。 */
    uint32_t nonce;      /**< 本端随机挑战（随机数 | 1）。 */
    uint32_t other;      /**< 对端随机挑战。 */
    uint32_t until;      /**< 试连提交/回滚期限（毫秒）。 */
    uint32_t challenge[4]; /**< OFFER 候选中各对端的挑战。 */
    uint8_t peer[6];     /**< 当前握手对端 MAC。 */
    uint8_t mac[4][6];   /**< OFFER 候选 MAC 列表。 */
    uint8_t active[4];   /**< 候选是否主动寻找绑定（OFFER 中的 seeking 位）。 */
    uint8_t count;       /**< 候选数量 0～4。 */
    uint8_t stage;       /**< 当前阶段：0 或 INVITE/PROOF/COMMIT/ACCEPT/TRIAL/TRIAL_OK。 */
    uint8_t proof[32];   /**< 双方摘要确认值，前 30 字节分三段随握手帧发送。 */
    uint8_t lmk[16];     /**< 由 ECDH 秘密派生的 ESP-NOW 单播密钥。 */
    uint8_t pub[65];     /**< 本端公钥缓存；作为响应方收到 INVITE 时导出。 */
    Settings previous;   /**< 试连前的持久化设置，用于回滚。 */
    bool seeking;        /**< 本端主动广播发现（按键或 PAIR 发起）。 */
    bool initiator;      /**< 本端是握手发起方（影响摘要顺序和试连应答角色）。 */
    bool trial;          /**< 已用临时密钥配置单播对端，尚未完成绑定。 */
    bool provisional;    /**< 试连尚未完成，落盘与回滚由 ChangeRecord 跟踪。 */
} Pairing;
/**
 * @brief 链路测试（测距/吞吐）统计状态。
 *
 * kind=1 使用 32 字节探测包并限制约 100 ms 间隔；kind=2 使用 900 字节包。
 * seq 为当前探测序号，tx/rx 为发送/应答数，lost 为超时且已重试一次仍失败
 * 的探测数，retries 为同序号重发数，total/max 为往返毫秒累计/最大值。
 * waiting 表示正在等待 PONG；bytes 记录该探测是否已重发过一次。
 */
typedef struct {
    uint32_t since, last, seq, tx, rx, lost, retries, disconnects, total, max, reconnect, bytes;
    uint8_t kind;
    bool waiting;
} TestState;
/**
 * @brief 核心层全部运行时状态。
 *
 * 队列约定：up 环形队列从 first 开始共 count 项，保存等待无线确认的业务；
 * output 管理普通输出队列，M05 的 UART 输出单独使用 local_uart。
 * 所有时间均为 32 位毫秒时间戳，使用 age()/due() 处理回绕。
 */
typedef struct {
    const C3Hal *h; /**< 平台回调表。 */
    Settings nv;    /**< 当前生效的配置、绑定和口令记录。 */
    History history;
    Stats stats;    /**< 运行统计与事件历史。 */
    uint32_t event_second, event_mask;
    ChangeRecord change;
    uint32_t change_start, change_at, radio_retry, receipt_at;
    uint32_t rollback_at;
    uint8_t rollback_phase;
    bool receipt_retry; /**< 仅在本地模式待收回执时允许有限的自动重试。 */
    bool change_send, change_ready, change_reply, remote_v6, radio_fault;
    uint8_t active_rate;
    /**
     * 时间与显示状态：当前时间、启动时间、统计保存时间、速率计算时间、
     * 事件闪烁起点、累计流量字节、上次 LED 刷新、最近业务活动、彩虹相位、
     * 平滑流量、按下毫秒数、试灯时间。
     */
    uint32_t now, boot, saved, changed, blink, traffic, light_at, last_data, hue, speed, key, test_led;
    uint8_t mac[6]; /**< 本机站点 MAC。 */
    uint8_t rgb[3]; /**< 最近一次 LED 试色 RGB。 */
    uint8_t sensor; /**< NTC 故障事件码：0、OPEN_NTC、SHORT_NTC 或 ADC 的 IO_ERROR。 */
    uint8_t port;   /**< 当前本端配置会话占用的端口；0 表示未配置。 */
    uint8_t rate;   /**< 当前无线档位 1/2/3（由 radio 配置或自动档选择）。 */
    /**
     * 业务计数与时间节点：本次启动/清统计后的收字节数、发字节数、
     * 断线时刻（测试重连用时）、最近有效对端帧、最近有效本端命令、
     * 受控会话截止、延迟应用/重启截止、最近心跳节点、自动速率评估、
     * 过温冷却起点。
     */
    uint32_t rx, tx, down_at, contact, last_host, guest_end, deadline, last_heart, last_rate, cool_at;
    uint32_t cool_sample, thermal_retry_at; /**< 最近有效低温采样、下次过温锁存写入重试时间。 */
    bool local_release; /**< 仅由本机配置退出触发的释放窗口。 */
    bool thermal_pending; /**< 过温停机已生效，等待写入独立的保护记录。 */
    int16_t temp; /**< 当前温度（0.1 ℃）；INT16_MIN 表示采样无效。 */
    int8_t rssi;  /**< 最近一帧对端无线信号强度（dBm）。 */
    /**
     * 状态标志：本端过温、温度告警、冷却计时、本端配置主机、被对端配置、
     * 对端过温、统计待保存、链路已连接、代次已同步、等待重启、切换延迟、
     * 硬件故障、试灯中。
     */
    bool hot, alarm, cooling, host, guest, remote_hot, dirty, linked, synced, reboot, delayed, fault,
        active_led;
    /**
     * 链路与协议标志：实际无线加密状态、无线发送在途、收到过业务序号、
     * 对端处于配置模式、待发 ACK、收到 PROBE 后待发 PONG、UART1 七位模式、
     * 代次切换围栏、对端配置兼容、非本地直通时与对端路由不一致。
     */
    bool running_enc, busy, got_seq, peer_host, ack, active_test, uart7, fence, compatible, route_mismatch;
    /**
     * standalone 为已应用的 M05/M06 仅本机管理，保存新配置时仍须按旧模式完成双端退出。
     * radio_on 表示射频已上电。
     */
    bool standalone, radio_on;
    bool link_timed_out; /**< 仅本次启动中确实断线后才报告恢复。 */
    uint32_t radio_sleep_at; /**< 本地模式下发送最后几帧退出或配对同步心跳的截止时间。 */
    /**
     * 链路代次与序号：本端代次、已见对端代次、下一个上行序号、最近交付
     * 的 DATA 序号、最近一次无线提交时间、最近提交帧的序号（发送失败时
     * 用于判断是否重发该 DATA）、最近收到 DATA 后待发送 ACK 的序号。
     */
    uint32_t epoch, seen, next_seq, last_seq, radio_at, sent_seq, ack_seq;
    uint32_t epoch_probe, epoch_echo, probe_at; /**< 代次验证挑战、待回显挑战、最近探测时间。 */
    uint8_t sent_kind; /**< 最近提交无线帧的类型，用于发送失败时判断是否 DATA。 */
    /** M05 不发送无线业务，复用 up 存储待写 UART 的块。切换模式时先清空全部队列。 */
    Block up[UP];
    union {
        Block down[DOWN];
        CanStorage can;
    };
    CanQueues cq;
    uint32_t can_counts[CAN_COUNTERS]; // volatile across reboots, outside persistent Stats
    unsigned first; /**< up 队首下标。 */
    unsigned count; /**< up 队列项数。 */
    OutputCursor output, local_uart;
    Parser parser[2]; /**< 输入解析缓存：0=UART1，1=USB。 */
    /**
     * 管理应答整帧缓冲及七位编码余量、待发远端配置请求
     * （操作码+52 字节配置+事务号）、待发远端配置应答（操作码+结果码+快照或诊断页）。
     */
    uint8_t answer[640], req[CFG + 5], reply[HISTORY_PAGE + 2];
    /** 应答总字节数、已写出字节数、待发应答长度、待发请求长度、待发请求的本地编号。 */
    uint16_t binding; /**< 本机绑定代次，用于校验针对当前绑定对端的管理事务。 */
    uint16_t answer_n, offset, reply_n, req_n, req_id;
    uint8_t answer_port; /**< 管理应答写回的有线端口。 */
    /** 远端请求最近提交时间、请求开始时间、本端 RPC 序号、对端请求编号、最近安排应答的时间（写超时起点）、待发 PONG 序号。 */
    uint32_t req_at, req_start, rpc, reply_id, last_cmd, pong;
    TestState test;   /**< 链路测试状态。 */
    Pairing pair;     /**< 配对状态。 */
} Node;
/** @brief 全局核心状态单例。 */
extern Node g;
/** @brief 当前生效配置的便捷访问宏。 */
#define cfg_now (g.nv.cfg)
/** @brief 读取小端 16 位整数。 */
static inline uint16_t rd16(const uint8_t *p)
{
    return p[0] | (uint16_t)p[1] << 8;
}
/** @brief 读取小端 32 位整数。 */
static inline uint32_t rd32(const uint8_t *p)
{
    return rd16(p) | (uint32_t)rd16(p + 2) << 16;
}
/** @brief 写入小端 16 位整数。 */
static inline void wr16(uint8_t *p, uint16_t n)
{
    p[0] = (uint8_t)n;
    p[1] = (uint8_t)(n >> 8);
}
/** @brief 写入小端 32 位整数。 */
static inline void wr32(uint8_t *p, uint32_t n)
{
    wr16(p, n);
    wr16(p + 2, n >> 16);
}
/** @brief 当前时间距离 then 的毫秒差，允许 32 位时间戳回绕。 */
static inline uint32_t age(uint32_t then)
{
    return g.now - then;
}
/** 检测新事件发生时，主循环可能还未结算这一秒。 */
static inline uint32_t history_seconds(void)
{
    return g.history.seconds + age(g.history.second_at) / 1000;
}
/** @brief 判断 32 位时间戳 time 是否已到期（有符号差值处理回绕）。 */
static inline bool due(uint32_t time)
{
    return (int32_t)(g.now - time) >= 0;
}
/** @brief 判断端口是否处于 7 位 UART 管理帧二次编码模式。 */
static inline bool seven(unsigned port)
{
    return port == C3_UART && g.uart7;
}
/** @brief 判断配置是否为本地直通模式 M05～M07（不经过无线链路）。 */
static inline bool local(void)
{
    return cfg_now.mode >= 5;
}
/** @brief 计算 CRC-32/ISO-HDLC（反射多项式 0xEDB88320，初值与结果取反）。 */
uint32_t checksum(const void *buf, size_t n);
/** @brief 追加一条事件历史（同事件同一秒内去重）并标记统计待保存。 */
void event(unsigned ev);
/** @brief 累计丢弃量、记录事件并触发闪烁（PURGED 事件不闪烁）。 */
void lost(unsigned n, unsigned ev);
/** @brief 更新最近一次发送或接收业务数据的时间和累计流量。 */
void activity(unsigned n);
/** @brief 清空上下行队列、解析器和协议时序；rotate 为 true 时更新本端代次。 */
void purge(bool rotate);
/** @brief 应用当前有线配置，并根据配置更新七位 UART、无线档位/加密并重配无线。 */
void apply_hw(void);
/** @brief 计算设置记录 CRC 并写入 NVS；失败记录 STORAGE 事件。 */
bool persist(const Settings *s);
/** @brief 若配置有变化则保存到 NVS 并记录 SAVED 事件。 */
bool save_config(const C3Config *c);
/** @brief 恢复默认配置、清统计和队列，并在 150 ms 后重启。 */
void factory(void);
/** @brief 清空统计和收发抖动量，更新最高温度并立即保存。 */
void clear_stats(void);
/** @brief 解除当前无线绑定、清空配对状态并重配无线。 */
void disconnect_peer(void);
/** @brief 使用当前绑定/密钥/加密/档位重新配置 ESP-NOW 对端。 */
void configure_radio(void);
bool change_pending(void);
bool change_stage(const Settings *before, const Settings *next, unsigned kind, bool leader, uint32_t id);
void change_restore(void);
bool change_tick(void);
void change_receive(const uint8_t *mac, const uint8_t *data, unsigned n);
bool change_reset(void);
void change_cancel(void);
void change_response(unsigned code);
void pair_finish(bool success);
/** @brief 启动射频和广播接收；返回 false 时本地业务仍可使用。 */
bool wake_radio(void);
/** @brief 开始一次新的配对发现或重新发现。 */
bool pair_start(void);
/** @brief 处理收到的配对/试连帧。 */
void pair_rx(const uint8_t *mac, unsigned k, const uint8_t *p, unsigned n);
/** @brief 推进配对状态机；返回 true 表示本 tick 已提交无线帧。 */
bool pair_tick(void);
/** @brief 组装并提交一帧带 20 字节无线头的 ESP-NOW 报文。 */
bool air(unsigned k, uint32_t seq, const uint8_t *body, unsigned n);
/** @brief 推进无线超时、队列、心跳、远端 RPC、测试和业务发送。 */
void radio_tick(void);
/** @brief 推进输入解析超时、管理应答写出和下行队列输出。 */
void wire_tick(void);
unsigned output_remaining(const Block *d);
bool valid_can(const uint8_t *body, unsigned n);
bool can_enqueue(unsigned port, const uint8_t *body, unsigned n, uint16_t ticket);
void can_usb(uint8_t kind, uint16_t ticket, const uint8_t *body, unsigned n);
bool can_remote(uint8_t kind, const uint8_t *body, unsigned n);
void enqueue_air(unsigned src, unsigned kind, const uint8_t *body, unsigned n);
void can_tick(void);
void can_purge(void);
/** @brief 处理配置会话超时和远端配置请求超时。 */
void control_tick(void);
/** @brief 退出本端配置会话并延迟恢复有线配置。 */
void leave_config(void);
/** 结束远程受管会话并安排硬件更新。清队列与代次更新由调用者负责。 */
void end_guest(void);
/** @brief 处理无线配置主机发来的 READ/APPLY 配置请求并生成应答。 */
void remote_req(uint32_t id, const uint8_t *data, unsigned n);
/** @brief 处理被配置对端返回的 RPC 应答并完成本端提交。 */
void remote_reply(uint32_t id, const uint8_t *data, unsigned n);
/** @brief 处理一条有线管理命令并准备应答。 */
void command(unsigned port, uint8_t k, uint16_t id, const uint8_t *data, unsigned n);
void guarded_command(unsigned port, uint8_t k, uint16_t id, const uint8_t *data, unsigned n);
bool enter_gate_matches(const uint8_t *data, unsigned n);
/** @brief 序列化管理帧（9 字节头 + 命令/序号/长度 + 负载 + CRC）。 */
unsigned frame(uint8_t *out, uint8_t k, uint16_t id, const uint8_t *b, unsigned n);
/** @brief 把业务负载放入目标端口输出队列（或本地直通回送）。 */
bool deliver(uint8_t k, const uint8_t *b, unsigned n, unsigned src);
/** @brief 移除 up 队首；drop 为 true 时把被丢弃的字节计入 OVERFLOW。 */
void dequeue(bool drop);
