/**
 * @file platform.h
 * @brief 板级外设、ESP-NOW 和有线驱动的平台层接口。
 *
 * 这些实现位于 board.c、radio.c、wired.c，把 ESP-IDF 驱动适配为 c3.h 中的
 * C3Hal 回调，并负责把中断/驱动回调收到的数据交给主任务消费。
 */
#pragma once
#include "c3.h"
#include "esp_timer.h"
#include "radio_peer.h"

/**
 * @brief 读取系统单调毫秒时钟。
 * @return 自启动以来的毫秒数；32 位截断后约 49.7 天回绕，核心使用回绕安全差值。
 */
static inline uint32_t clock_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/** @brief 初始化 RMT 状态灯、按键 GPIO 和 NTC ADC。 */
void board_init(void);
/** @brief 周期采样 NTC（250 ms）和按键（5 ms 采样、25 ms 稳定去抖），并上报核心。 */
void board_poll(uint32_t now);
/** @brief 以 RGB 值设置板上单颗可寻址状态灯（每通道 0～255）。 */
void board_led(uint8_t r, uint8_t g, uint8_t b);

/**
 * @brief 初始化 Wi-Fi 驱动，先不开启射频。
 * @param mac 输出本机 6 字节站点 MAC。
 */
void radio_init(uint8_t mac[6]);
/** @brief 启停 STA 与 ESP-NOW，不改变持久化的绑定。 */
bool radio_power(bool enabled);
/** @brief 在主任务中取出无线发送结果、溢出计数和接收队列并送入核心。 */
void radio_poll(void);
/**
 * @brief 提交一帧 ESP-NOW 报文；需满足广播类型与长度约束。
 * @return esp_now_send 成功入队返回 true，实际结果由发送回调异步通知。
 */
bool radio_send(const uint8_t *data, size_t len, bool broadcast);

/** @brief 初始化 TWAI、USB Serial/JTAG 和 UART1 驱动及接收队列。 */
void wired_init(void);
/** @brief 轮询 USB 连接状态、UART 事件、UART/USB 输入和 CAN 接收队列。 */
void wired_poll(void);
/**
 * @brief 应用 UART1 参数并同步 CAN 节点是否保留，必要时启动新节点。
 * @return UART 配置成功时返回 true，不表示 CAN 已启动；启动失败由轮询重试。
 */
bool wired_apply(const C3Config *cfg);
/**
 * @brief 向 UART1 或 USB 非阻塞写出数据。
 * @return 实际接受的字节数；0 表示设备忙/未连接或无空间。
 */
size_t wired_write(unsigned port, const uint8_t *data, size_t len);
/** @brief 提交一帧 CAN 报文（驱动借用缓冲区直到发送完成中断）。 */
bool wired_can(const C3Can *frame);
/** @brief 关闭 CAN 接收许可并清空 UART/USB 业务；仅普通本机配置且无在途发送时保留空闲节点。 */
void wired_flush(void);
/** @brief 按目标配置保留或停止已有 CAN 节点；参数相同时尝试恢复接收许可。 */
void wired_sync_can(const C3Config *target);
/** @brief 返回控制器当前运行配置；节点未启动时返回 NULL。 */
const C3Config *wired_can_runtime(void);
void wired_can_boundary(void);
