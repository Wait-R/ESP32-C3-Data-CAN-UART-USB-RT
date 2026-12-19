#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { CHANNEL = 6 };

/** 返回已注册的单播 MAC，未绑定时返回 NULL。 */
const uint8_t *radio_peer_address(void);
/** ESP-NOW 反初始化已移除所有 peer，同步清理本地驱动缓存。 */
void radio_peer_reset(void);
unsigned radio_actual_rate(void);
bool radio_set_rate(const uint8_t *mac, unsigned rate);
/** peer 为 NULL 时解除绑定。加密单播的主密钥和对端密钥均来自同一份协商结果。 */
bool radio_configure(const uint8_t *peer, const uint8_t *lmk, bool enc, unsigned rate);
