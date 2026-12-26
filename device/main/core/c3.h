/**
 * @file c3.h
 * @brief ESP32-C3 数据收发器核心逻辑的公开接口。
 *
 * 核心层不依赖 ESP-IDF，存储、串口/CAN、无线、加密与系统操作全部通过
 * C3Hal 回调注入。所有 c3_* 接口都在同一个消费任务中串行调用；硬件回调
 * 只能缓存数据并通知该任务，不能直接进入核心状态机。
 */
#pragma once
#include <stdint.h>
#include "journal.h"
#include <stddef.h>
#include <stdbool.h>

/** @brief 单帧 ESP-NOW 报文的最大长度（字节），包含 20 字节无线头和负载。 */
#define C3_MTU 1000
/** @brief 端口编号：UART1 透明业务口（也是 7 位管理帧的编解码口）。 */
#define C3_UART 1
/** @brief 端口编号：USB Serial/JTAG 业务口。 */
#define C3_USB 2
/** @brief 端口编号：经典 CAN 总线（仅作为业务端点使用）。 */
#define C3_CAN 3
/** @brief 板载 NTC 采样周期，核心据此识别冷却期间的采样中断。 */
#define C3_NTC_SAMPLE_MS 250U
/** @brief 保留原有三个持久化块的编号，过温锁存独立于统计和用户配置。 */
enum { C3_STORAGE_THERMAL = 3, C3_STORAGE_COUNT };

/**
 * @brief 持久化的用户配置，对应有线协议中 52 字节的配置结构。
 *
 * 名称、模式和各选项共同决定业务路径与有线/无线参数；非法组合由
 * control.c 的 decode() 和两端配置检查拒绝。阈值与亮度以整数保存。
 */
typedef struct {
    char name[25]; /**< UTF-8 设备名，最多 24 字节并保留结尾 NUL。 */
    uint8_t mode;  /**< 业务路径 M01～M07（值 1～7）。 */
    uint8_t usb_end; /**< M03/M04 的 USB 端标志：1=本端为 USB 端点，0=本端为 UART/CAN 端点。 */
    uint8_t bits;  /**< UART1 数据位：7 或 8。 */
    uint8_t stop;  /**< UART1 停止位：1 或 2。 */
    uint8_t parity; /**< UART1 校验：0=无，1=奇，2=偶。 */
    uint8_t listen; /**< CAN 只监听（禁止向总线发送）。 */
    uint8_t packet; /**< USB 协议封装模式；CAN 路径下无论此值如何都强制协议封装。 */
    uint8_t radio; /**< 无线档位：0=自动，1=高速，2=均衡，3=远距离。 */
    uint8_t reliable; /**< 1=可靠模式（ACK/重传），0=实时模式（约 100 ms 过期）。 */
    uint8_t enc; /**< 1=ESP-NOW 单播链路启用加密。 */
    uint8_t led; /**< 状态灯亮度百分比，0～100。 */
    uint32_t baud; /**< UART1 波特率，范围 9600～921600。 */
    uint32_t can; /**< CAN 比特率（bit/s），取值见控制协议支持的速率表。 */
    uint32_t resistor; /**< NTC 分压上拉电阻（Ω），与 10 kΩ/B=3380 K 的 NTC 组成分压。 */
    uint8_t warn; /**< 温度告警阈值（℃），迟滞 2 ℃。 */
    uint8_t protect; /**< 温度保护阈值（℃），达到后停止业务。 */
    uint8_t resume; /**< 温度恢复阈值（℃），稳定 5 秒后恢复业务。 */
} C3Config;

/** @brief 一帧经典 CAN 2.0B 报文。 */
typedef struct {
    uint32_t id; /**< 11 位标准 ID 或 29 位扩展 ID。 */
    uint8_t ext; /**< 1=扩展帧（29 位 ID），0=标准帧（11 位 ID）。 */
    uint8_t rtr; /**< 1=远程帧（不含数据字节），0=数据帧。 */
    uint8_t dlc; /**< 数据长度码，0～8。 */
    uint8_t data[8]; /**< 数据帧有效数据字节。 */
} C3Can;

/**
 * @brief 核心层与平台层之间的硬件抽象回调表。
 *
 * 返回布尔值的回调通常以 true 表示成功；失败处理由调用方决定：配置/统计
 * 存储失败记录 STORAGE，硬件或无线操作失败记录 IO_ERROR，密钥/摘要失败
 * 则中止对应的配置、配对或启动流程。
 */
typedef struct {
    /** @brief 读取持久化块；key 0=Settings，1=Stats，2=ChangeRecord，3=过温锁存。
     *  仅锁存键不存在时返回成功及单字节 0，读取失败仍返回 false。 */
    bool (*load)(unsigned key, void *buf, size_t size);
    /** @brief 写入并提交持久化块；key 与读取相同。 */
    bool (*save)(unsigned key, const void *buf, size_t size);
    /** @brief 应用 UART1 参数，并同步控制器以匹配配置及暂停状态。 */
    bool (*apply)(const C3Config *cfg);
    /** @brief 重新配置 ESP-NOW 对端；peer 为 NULL 时解除单播对端。 */
    bool (*radio)(const uint8_t *peer, const uint8_t *lmk, bool enc, unsigned rate);
    /** @brief 提交一帧 ESP-NOW 报文；返回前必须已复制 data，结果由 c3_sent() 异步通知。 */
    bool (*send)(const uint8_t *data, size_t size, bool broadcast);
    /** @brief 向 port（C3_UART/C3_USB）写入数据，返回实际接受的字节数，可短写。 */
    size_t (*write)(unsigned port, const uint8_t *data, size_t size);
    /** @brief 提交一帧 CAN 报文到发送器，返回是否已提交。 */
    bool (*can)(const C3Can *frame);
    /** @brief 丢弃有线接口中尚未处理的业务收发数据并复位传输状态。 */
    void (*flush)(void);
    /** @brief 设置状态灯 RGB（已按配置亮度缩放，每通道 0～255）。 */
    void (*led)(uint8_t r, uint8_t g, uint8_t b);
    /** @brief 返回一个 32 位随机数，用于会话随机数、RPC 编号和认证盐。 */
    uint32_t (*random)(void);
    /** @brief 请求系统重启；正常情况下不返回。 */
    void (*reboot)(void);
    /** @brief 计算 SHA-256 摘要（32 字节）；计算失败必须致命退出，不能返回伪摘要。 */
    void (*digest)(const uint8_t *data, size_t len, uint8_t out[32]);
    /** @brief 导出本机 P-256 公钥（65 字节，非压缩 SEC1 格式 0x04||X||Y）。 */
    bool (*pubkey)(uint8_t pub[65]);
    /** @brief 与对端 65 字节公钥做 ECDH，输出 32 字节共享秘密。 */
    bool (*shared)(const uint8_t pub[65], uint8_t secret[32]);
    /** @brief 启停 Wi-Fi 和 ESP-NOW。重新启动后需要重新安装绑定对端。 */
    bool (*radio_power)(bool enabled);
    /** 已由驱动接受的单播档位，未安装对端时返回 0。 */
    unsigned (*actual_rate)(void);
    /** 原始循环日志。旧分区表没有两个对应分区时仅保留本次运行的寿命计数。 */
    const JournalIO *diag, *trend;
    /** 仅在保存已确认后比对运行参数，释放时同步接收许可，不切换 UART。 */
    void (*sync_can)(const C3Config *target);
    /** 返回正在工作的控制器配置，未启动时返回 NULL。仅限核心任务使用。 */
    const C3Config *(*can_runtime)(void);
    /** 会话标志切换前划分中断批次，用旧状态结算已发生的 CAN 事件。只在主任务执行。 */
    void (*can_boundary)(void);
} C3Hal;

/**
 * @defgroup c3_api 核心入口
 * @{
 */

/**
 * @brief 初始化核心全局状态。
 *
 * 读取持久化配置和统计，版本或 CRC 不符时回退默认值；随后应用硬件配置并
 * 初始化无线链路。
 * @param hal 平台回调表，整个运行期必须保持有效。
 * @param mac 本机 6 字节站点 MAC。
 * @param now 单调毫秒时间戳。
 */
void c3_init(const C3Hal *hal, const uint8_t mac[6], uint32_t now);
/**
 * @brief 推进所有时钟驱动逻辑：配置超时、有线超时、无线心跳与重传、LED 和统计落盘。
 * @param now 当前单调毫秒时间戳。
 */
void c3_tick(uint32_t now);
/**
 * @brief 向核心送入 UART1 或 USB 收到的原始字节。
 * @param port C3_UART 或 C3_USB。
 * @param data 字节缓冲区。
 * @param len 字节数。
 * @param now 当前毫秒时间戳。
 */
void c3_input(unsigned port, const uint8_t *data, size_t len, uint32_t now);
/**
 * @brief 向核心送入一帧从 CAN 总线收到的报文。
 * @param frame CAN 报文。
 * @param now 当前毫秒时间戳。
 */
void c3_can(const C3Can *frame, uint32_t now);
/**
 * @brief 处理一帧收到的 ESP-NOW 报文（含配对、管理 RPC 和业务数据）。
 * @param mac 发送方 6 字节 MAC。
 * @param data 完整无线帧（20 字节头 + 负载）。
 * @param len 帧长度。
 * @param rssi 接收信号强度（dBm）。
 * @param now 当前毫秒时间戳。
 */
void c3_receive(const uint8_t mac[6], const uint8_t *data, size_t len, int rssi, uint32_t now);
/**
 * @brief 通知上一帧 ESP-NOW 报文是否发送成功。
 * @param ok true=底层确认成功，false=提交或发送失败。
 * @param now 当前毫秒时间戳。
 */
void c3_sent(bool ok, uint32_t now);
/**
 * @brief 更新按键状态并在松开时执行对应操作。
 * @param down 当前是否按下。
 * @param held_ms 按下持续时间（毫秒）。
 * @param now 当前毫秒时间戳。
 */
void c3_key(bool down, uint32_t held_ms, uint32_t now);
/**
 * @brief 送入 NTC 分压电压采样值（毫伏）。
 * @param mv 12 位校准后的电压，异常值由核心判定为开路或短路。
 * @param now 当前毫秒时间戳。
 */
void c3_temperature(int mv, uint32_t now);
/** @brief ADC 读取或校准失败。作废本次温度，记录接口错误并中断冷却计时。 */
void c3_temperature_fault(uint32_t now);
/**
 * @brief 上报硬件或驱动层的丢弃与错误计数。
 * @param drops 本次新增丢弃数。
 * @param errors 本次新增错误数。
 * @param now 当前毫秒时间戳。
 */
void c3_fault(unsigned drops, unsigned errors, uint32_t now);

/** CAN 驱动按类别汇总中断，交给主循环记录；前 7 类依次对应事件 19～25，OTHER 记 IO_ERROR。 */
typedef enum {
    C3_CAN_NO_ACK, C3_CAN_BIT_ERROR, C3_CAN_FRAME_ERROR, C3_CAN_BUS_OFF,
    C3_CAN_ARB_LOST, C3_CAN_START_ERROR, C3_CAN_TX_ERROR, C3_CAN_OTHER
} C3CanFault;
void c3_can_fault(C3CanFault kind, unsigned count, uint32_t now);
/** 主任务交付单个在途帧的最终状态。0 表示停机取消，无法确认。 */
void c3_can_complete(int outcome, uint32_t now);
void c3_can_rx_lost(unsigned count, uint32_t now);
void c3_can_recovered(uint32_t now);
/**
 * @brief 通知 USB 主机断开；若当前正通过 USB 进行配置则退出配置会话。
 * @param now 当前毫秒时间戳。
 */
void c3_usb_lost(uint32_t now);
/**
 * @brief 查询业务是否被暂停（配置、过温、硬件切换窗口、故障或配对试连）。
 * @return true 表示当前不得收发或转发业务数据。
 */
bool c3_paused(void);
/**
 * @brief 查询当前暂停是否来自配置会话（含退出后的 110 ms 切换窗口）。
 *
 * 仅本端配置主机及退出后的 110 ms 窗口可保留已启动的 CAN 节点。被对端
 * 配置、过温、故障、待重启、无线切换或配对试连等其他暂停原因不算可保留
 * 的配置会话。未变更 CAN 参数时保留节点，让它继续参与总线应答，避免对端
 * 因为本端停止 TWAI 而累计格式错误。
 */
bool c3_config_holds_can(void);

/** @} */
