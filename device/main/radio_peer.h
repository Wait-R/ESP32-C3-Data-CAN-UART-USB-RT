#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { CHANNEL = 6 };

/** 返回已注册的单播 MAC，未绑定时返回 NULL。 */
const uint8_t *radio_peer_address(void);
/** 清除本地缓存的单播对端与实际档位，不操作驱动；射频层在 ESP-NOW 反初始化成功后调用。 */
void radio_peer_reset(void);
/** 返回最近一次成功配置中驱动已接受的单播档位；未注册单播对端时返回 0。 */
unsigned radio_actual_rate(void);
bool radio_set_rate(const uint8_t *mac, unsigned rate);
/** peer 为 NULL 时解除绑定。加密单播的主密钥和对端密钥均来自同一份协商结果。 */
bool radio_configure(const uint8_t *peer, const uint8_t *lmk, bool enc, unsigned rate);
