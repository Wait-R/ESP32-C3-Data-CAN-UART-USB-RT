/*
 * cfg.c - 配置默认值、角色掩码、统计清零
 *
 * 这里没有"按角色推导"的智能逻辑，全部是显式赋值：配置是设备唯一的
 * 权威状态源，读代码的人必须能一眼看出每个字段初值是什么、
 * 为什么是这个值（见《需求规格说明书》§9 参数默认值总表）。
 */
#include "app_core.h"
#include <string.h>

/* 进入帧的魔数：6 字节，无任何语义，只求"不像常见协议头"。
 * ASCII 形式近似 "!C3CFG"，但设备是按字节比对的，不做过任何字符串处理。 */
const uint8_t CFG_MAGIC[CFG_MAGIC_LEN] = {
    0x21, 0x5A, 0xC3, 0x9E, 0x4D, 0xB7
};

/* 出厂进入密钥：16 字节二进制（对应 CFG_DEF_KEY_HEX 字符串）。
 * 首次进配置模式后必须用 C3+KEY= 改掉——出厂值一旦公开就等于没有。 */
const uint8_t CFG_DEF_KEY[CFG_KEY_LEN] = {
    0x7f, 0x3a, 0x91, 0xc4, 0xe2, 0x8b, 0x56, 0xd0,
    0xa4, 0x17, 0xcf, 0x93, 0xb6, 0xe0, 0x5d, 0x82
};

void cfg_defaults(cfg_t *c)
{
    memset(c, 0, sizeof(*c));
    c->role        = ROLE_UNSET;         /* 首次上电未选角色 -> 自动进配置模式 */
    c->dst_mask    = CFG_DEF_DST_MASK;   /* 0x06 = UART + USB，不含 CAN（§5） */
    c->route_mode  = ROUTE_SRC;          /* 配置角色后会改成对应默认值 */
    c->loop        = 0;                  /* 本地回环默认关（§5.3） */
    c->baud        = CFG_DEF_BAUD;
    c->can_bitrate = CFG_DEF_CAN_BITRATE;
    c->channel     = CFG_DEF_CHANNEL;
    c->lr          = 1;                  /* 长距模式默认开：+4 dB 接收灵敏度，需求方明确要求 */
    c->enc         = 1;                  /* 加密默认开：需求方"能实现就默认开启" */
    c->ack         = 1;                  /* ACK + 重传默认开，否则丢一帧就永久少一帧 */
    c->pair_mode   = 1;                  /* 方式 1：双方都要按键，误配概率最低 */
    c->temp_off_x10 = 0;                 /* 温度单点标定偏移，出厂为 0 */
    /* 分压上臂电阻。原理图是 10 kΩ，但本机实际焊的是 15 kΩ
     * （用户 2026-11-24 确认）。换过电阻必须改这里（或 C3+NTCR=），
     * 否则算出来的温度会整体偏移，且看起来仍然"合理"。 */
    c->ntc_r_fixed = (uint32_t)NTC_R_FIXED;
    c->led_max     = CFG_DEF_LED_MAX;    /* 40/255：WS2812B 满亮度刺眼且发热 */
    c->can_tx_id   = CFG_DEF_CAN_TX_ID;  /* 0x7E1：UART1/USB 数据出 CAN 时的封装 ID */
    memset(c->peer_mac, 0, sizeof(c->peer_mac));
    memset(c->lmk, 0, sizeof(c->lmk));
    memset(c->pmk, 0, sizeof(c->pmk));
    memcpy(c->cfg_key, CFG_DEF_KEY, CFG_KEY_LEN);
}

bool cfg_role_configured(const cfg_t *c)
{
    return c->role == ROLE_TX || c->role == ROLE_RX;
}

uint8_t cfg_port_mask(const cfg_t *c)
{
    return (c->role == ROLE_TX) ? PORT_MASK_TX : PORT_MASK_RX;
}

bool cfg_has_peer(const cfg_t *c)
{
    for (size_t i = 0; i < sizeof(c->peer_mac); i++) {
        if (c->peer_mac[i] != 0) {
            return true;
        }
    }
    return false;
}

void stats_reset(stats_t *s)
{
    memset(s, 0, sizeof(*s));
    s->can_state = 0;
}
