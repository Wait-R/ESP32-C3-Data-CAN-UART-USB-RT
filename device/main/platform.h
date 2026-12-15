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
 * @brief 初始化 Wi-Fi STA、ESP-NOW、随机 PMK 和广播发现对端。
 * @param mac 输出本机 6 字节站点 MAC。
 */
void radio_init(uint8_t mac[6]);
/** @brief 在主任务中取出无线发送结果、溢出计数和接收队列并送入核心。 */
void radio_poll(void);
/**
 * @brief 配置唯一单播对端及速率；peer 为 NULL 时删除单播对端。
 * @param peer 对端 MAC；NULL 表示解除绑定。
 * @param lmk 16 字节 ESP-NOW 密钥；enc=false 时可忽略。
 * @param enc 是否启用单播加密。
 * @param rate 速率档位 1=高速，2=均衡，3=远距离。
 * @return 配置成功返回 true。
 */
bool radio_configure(const uint8_t *peer, const uint8_t *lmk, bool enc, unsigned rate);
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
 * @brief 应用 UART1 参数并按需启停 CAN 节点。
 * @return 配置成功或当前无须启动 CAN 时返回 true。
 */
bool wired_apply(const C3Config *cfg);
/**
 * @brief 向 UART1 或 USB 非阻塞写出数据。
 * @return 实际接受的字节数；0 表示设备忙/未连接或无空间。
 */
size_t wired_write(unsigned port, const uint8_t *data, size_t len);
/** @brief 提交一帧 CAN 报文（驱动借用缓冲区直到发送完成中断）。 */
bool wired_can(const C3Can *frame);
/** @brief 停止 CAN 节点并清空 UART/USB 的待发和接收数据。 */
void wired_flush(void);
