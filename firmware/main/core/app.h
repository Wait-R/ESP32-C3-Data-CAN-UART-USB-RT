/*
 * app.h - 整机编排（仍然零 ESP-IDF 依赖，可在 PC 上跑）
 *
 * 把 cfg / stats / link / rb / seg / at 组装成一台"设备"：
 *   物理端口收字节 -> 切帧 -> 本地回环 + 入链路
 *   链路交付      -> 路由 -> 出缓冲 -> 物理端口发字节
 * 平台层（ESP-IDF 或 PC 仿真）只提供 app_env_t 里的回调。
 */
#ifndef APP_H
#define APP_H

#include "app_core.h"

/* 环缓冲容量（§2.3） */
#define APP_RB_IN_BYTES    16384u
#define APP_RB_OUT_BYTES    8192u
#define APP_RB_MAX_PAYLOAD  SEG_MAX_PKT

/* 内部搬运缓冲：最长一条记录 + 余量 */
#define APP_TMP_BYTES      (SEG_MAX_PKT + 16u)

/* CAN 环缓冲的单条记录长度 = sizeof(can_frame_t) */
#define APP_CAN_REC_LEN 16u

/* 配置模式下三个口各有一条命令拼装线 */
#define APP_CFGLINE_MAX 200

/* 按键事件 */
#define APP_KEY_SHORT 1   /* <1s：短按 = 配对 */
#define APP_KEY_LONG  2   /* ≥5s：长按 = 清除对端 */

/* 速率统计窗口：10 × 100 ms = 1 s */
#define APP_RATE_SLOTS 10

typedef struct {
    char   buf[APP_CFGLINE_MAX];
    size_t len;
    bool   overflow;
    /* 未进入配置模式时，用于试探输入是不是"进入帧"：
     * 0..CFG_MAGIC_LEN  = 已匹配的魔数字节数
     * CFG_MAGIC_LEN+1.. = 魔数已完整匹配、正在比对密钥（值为已收密钥字节数）
     * 一旦全部匹配就进配置模式，否则把暂存字节当普通数据吐回去。 */
    uint8_t  pre;
    uint32_t pre_ms;   /* 暂存首个字节的时间戳，用于超时后把暂存字节当数据吐出 */
} app_cfgline_t;

/* ESP-NOW 回调现场（平台层把回调内容搬到队列，再由任务喂进来） */
typedef struct {
    uint8_t mac[6];
    int     len;
    int8_t  rssi;
    uint8_t data[LINK_MAX_FRAME];
} app_radio_rx_t;

typedef struct app app_t;

typedef struct {
    /* 写本地物理端口，返回实际写出的字节数（<0 表示错误） */
    int  (*uart_write)(const uint8_t *data, size_t len, void *ud);
    int  (*usb_write)(const uint8_t *data, size_t len, void *ud);
    int  (*can_write)(const can_frame_t *f, void *ud);

    /* ESP-NOW 发送一帧。bcast=true 用广播地址。
     * 返回 0 = 已交给底层（稍后必须回调 app_radio_send_cb）；负值 = 立即失败 */
    int  (*radio_send)(const uint8_t *frame, size_t len, bool bcast, void *ud);
    /* 维护 ESP-NOW peer 表 */
    void (*radio_peer_set)(const uint8_t mac[6], const uint8_t lmk[16],
                           bool enc, void *ud);
    void (*radio_peer_clear)(void *ud);

    /* 彩灯输出（已限幅） */
    void (*led_write)(const uint8_t rgb[3], void *ud);
    /* 配置落盘 */
    void (*save_cfg)(const cfg_t *cfg, void *ud);
    /* 重启 */
    void (*reboot)(void *ud);
    /* 物理端口重配置 */
    void (*reconf_uart)(uint32_t baud, void *ud);
    void (*reconf_can)(uint32_t bps, void *ud);
    /* 射频参数变更（信道 / LR 模式）。peer 表由 radio_peer_set 负责。 */
    void (*apply_radio)(uint8_t channel, bool lr, void *ud);
    /* 随机数 */
    void (*rng)(uint8_t *out, size_t n, void *ud);
    void *ud;
} app_env_t;

struct app {
    app_env_t    env;
    link_env_t   lenv;

    cfg_t        cfg;
    stats_t      stats;
    at_status_t  st;

    link_t       link;
    at_ctx_t     at;

    rb_t         rb_in[PORT_COUNT];
    rb_t         rb_out[PORT_COUNT];
    uint8_t     *rb_in_buf[PORT_COUNT];    /* 由平台层提供 */
    uint8_t     *rb_out_buf[PORT_COUNT];

    seg_t        seg_uart;
    seg_t        seg_usb;

    /* 配置行拼装器：只有 UART1 与 USB 参与配置交互，CAN 只做业务透传。 */
    app_cfgline_t cl_uart;
    app_cfgline_t cl_usb;

    uint8_t      local_mac[6];
    bool         started;
    bool         have_role;

    /* 速率统计 */
    uint32_t     rate_slot_ms;
    uint32_t     rate_acc;
    uint32_t     rate_slot[APP_RATE_SLOTS];
    uint8_t      rate_idx;
    uint32_t     rate_last_rx;
    uint32_t     rate_last_tx;
    float        rate_Bps;

    /* 彩灯 */
    uint32_t     led_last_ms;
    /* 上一帧认定的速率档位（LED_RATE_IDLE / SLOW / FAST）。
     * 存下来是为了做迟滞：档位之间用不同的进入/退出阈值，
     * 否则速率在阈值附近抖动时灯会来回跳色。详见 app_core.h 的
     * RATE_*_ENTER_BPS / RATE_*_EXIT_BPS 说明。 */
    uint8_t      led_rate_tier;

    /* 计时 */
    uint32_t     boot_ms;
    uint32_t     now_ms;
    /* 最近一次真正执行了 AT 命令的时刻，用于配置模式空闲自动退出。
     * 只有命令行才刷新它——配置模式下的透传数据是被丢弃的，
     * 不该被当成"有人在操作"（见 AT_CFG_IDLE_MS 的说明）。 */
    uint32_t     cfg_last_ms;

    /* 本端是从哪个口进配置模式的（PORT_UART / PORT_USB）。
     *
     * 存在的唯一原因：有些提示不是在"执行命令的那一刻"产生的，而是几十秒后
     * 由定时器触发（典型的是 60 s 射频回滚），那时手上没有 port 上下文。
     * 没有这个字段就只能猜，而猜错的代价是把 "+WARN ROLLBACK" 打到用户的
     * 业务数据流里，或者打到另一个没人看的口上。
     * 每条命令执行时都会刷新成"这条命令是从哪来的"，所以它总是指向最近
     * 一次真正与人交互的那个口。 */
    uint8_t      cfg_port;

    /* 连续输错密钥的次数。超过阈值就"惩罚性静默"一段时间：
     * 一旦有人对着口子暴力扫魔数，设备既不回应也不报错，
     * 只是把门关得更久。 */
    uint8_t      cfg_key_fail;
    uint32_t     cfg_lock_until;

    /* 待办标志（由 AT 设定，平台层执行） */
    bool         need_reboot;
    bool         need_factory;

    /* ---- 远程配置（一端进门改两端） ----
     * 术语：
     *   hosting  = 本端是"主机"，正在远程接管对端
     *   guest    = 本端是"从机"，被对端远程接管中 */
    struct {
        bool     hosting;          /* 本端在远程配置对端 */
        bool     guest;            /* 本端被对端远程接管 */
        uint8_t  seq;              /* 下一条 CFG 命令的序号（0..255 回绕） */
        uint32_t last_ping_ms;     /* 上次发 PING 的时刻 */
        uint32_t last_rx_ms;       /* 上次收到对端 CFG 帧的时刻（guest 用） */
        /* 等待 ACK 的单条命令 */
        bool     ack_wait;
        uint8_t  ack_seq;
        uint32_t ack_deadline;
        bool     ack_ok;           /* 收到 ACK 时为 true，NAK 时为 false */
        /* 最近一次远程命令的结果，供 C3+STATUS? 回显 */
        bool     last_result_valid;
        bool     last_result_ok;
        /* 失败原因是"对端没回"还是"对端拒绝了"。
         *
         * 这两件事在串口上必须分得开，否则用户排查方向完全相反：
         *   timeout → 对端没上电 / 没配对 / 失联，去查电和配对；
         *   NAK     → 对端收到了但执行失败（角色不对、参数非法），去查那条命令。
         * 只有 last_result_ok 一个布尔时，两种情况都输出 +WARN PEER NAK，
         * 明明对端离线却告诉用户"对端拒绝执行"，这是在误导人。 */
        bool     last_result_timeout;
        uint8_t  last_result_seq;
        /* 待上报的失败结果（一次性）。
         *
         * last_result_* 是"最近一次结果"的 latch，只给 STATUS 回显；
         * 这一对是"还没告诉用户"的队列位，由 app_tick 消费后清掉。
         *
         * 为什么要分开：结果不是同步产生的。发一条转发命令时 ack_wait
         * 立刻置真，600 ms 后才超时——那一拍手上没有 port 上下文，
         * 也没有哪条命令正在执行。上一版把告警挂在"下一条命令的响应后面"，
         * 结果只有再敲一条不转发的命令才会冒出来，而且看起来像是那条
         * 命令失败了。分开之后告警在超时那一刻自己发出去。 */
        bool     report_pending;
        bool     report_timeout;
    } rc;

    /* 射频参数延迟切换 + 回滚。
     *
     * 为什么需要：信道 / LR / 加密 / ACK 这几项，如果两端不是同时切，
     * 就会永久失联（切信道是最典型的：一端换到 11 频道，另一端还在 6，
     * 之后双方的每一帧都发不出去，连"我切错了请回滚"都传不过去）。
     *
     * 做法：命令到达时先记下"目标参数"和"切换时刻 = now + 1500 ms"，
     * 1500 ms 内足够这条命令的 ACK 走完（实测 ACK 往返 < 100 ms）。
     * 切完之后启动 60 s 回滚计时器：只要收到对方任何一帧（心跳就够）
     * 就说明切换成功，取消计时器；60 s 一帧没有就切回旧值。
     *
     * **关键：回滚期内不写 NVS。**
     * 否则回滚之后 NVS 里留下的是那个错误的新参数，重启又变回去，
     * 现场表现是"改了一次参数，之后每次重启都不通"。 */
    struct {
        bool     armed;            /* 有一次待生效的切换 */
        uint32_t at_ms;            /* 生效时刻 */
        uint8_t  channel;          /* 目标参数 */
        bool     lr;
        bool     enc;
        bool     ack;
        /* 回滚用的旧值 */
        uint8_t  old_channel;
        bool     old_lr;
        bool     old_enc;
        bool     old_ack;
        /* 切换后的健康检查 */
        bool     rolling;          /* 正在回滚计时 */
        uint32_t roll_deadline;
        uint32_t roll_base_ms;     /* 切换完成的时刻；此后再收到对端的帧才算成功 */
        bool     roll_base_link;   /* 切换完成时的 linked 快照（用于识别"断线后重连"） */
    } radio_switch;

    /* 射频层"当前真正生效"的那一套参数。
     *
     * 为什么不能直接读 a->cfg：cfg 是"目标配置"，一旦 at_exec 执行
     * C3+CH=11，cfg.channel 立刻变成 11，而射频层还在 6 上——回滚时
     * 需要知道"切之前是哪一套"，只能单独存。 */
    struct {
        uint8_t  channel;
        bool     lr;
        bool     enc;
        bool     ack;
    } radio_now;

    /* 上一次发生了射频参数回滚（供 C3+STATUS? 提示） */
    bool         radio_rollback_warn;

    /* 内部搬运缓冲。只需容得下最长的一条记录（SEG_MAX_PKT = 200 字节），
     * 不必等于整个环缓冲容量——省下 15 KB 的 .bss。 */
    uint8_t      tmp[APP_TMP_BYTES];
};

/* 初始化。env 可为 NULL（纯逻辑测试）。
 * rb_in_buf / rb_out_buf 为 4 个指针，NULL 项表示该端口不存在；
 * 容量按 APP_RB_IN_BYTES / APP_RB_OUT_BYTES 分配。 */
void app_init(app_t *a, const app_env_t *env, const cfg_t *initial,
              const uint8_t mac[6], uint8_t *const rb_in_buf[PORT_COUNT],
              uint8_t *const rb_out_buf[PORT_COUNT], uint32_t now_ms);

/* 物理端口收到数据
 * UART1 / USB：raw 字节流
 * CAN：f 非空时按帧送入（data/len 忽略）；f 为 NULL 时 data/len 是原始字节，
 *      用于无法给出帧结构的场合（不会发生在真实路径上） */
void app_uart_input(app_t *a, const uint8_t *data, size_t len,
                    uint32_t now_ms);
void app_usb_input(app_t *a, const uint8_t *data, size_t len, uint32_t now_ms);
void app_can_input(app_t *a, const can_frame_t *f, uint32_t now_ms);

/* 本机 MAC。真实硬件上 Wi-Fi 初始化完成后才拿得到，所以允许后设一次。 */
void app_set_local_mac(app_t *a, const uint8_t mac[6]);

/* 按键事件 */
void app_key(app_t *a, int event, uint32_t now_ms);

/* NTC 采样结果（原始 °C，内部会加上校准偏置） */
void app_temperature(app_t *a, float celsius);

/* ESP-NOW 收到一帧 */
void app_radio_rx(app_t *a, const app_radio_rx_t *rx, uint32_t now_ms);

/* ESP-NOW 发送完成回调 */
void app_radio_send_cb(app_t *a, bool ok, uint32_t now_ms);

/* 周期驱动：链路泵、超时、切帧、输出排空、彩灯、速率 */
void app_tick(app_t *a, uint32_t now_ms);

/* 供平台查询 */
bool    app_in_cfg_mode(const app_t *a);

/* 远程配置状态查询（供 AT 层拼 STATUS?/JSON?） */
bool    app_peer_cfg_active(const app_t *a);
bool    app_remote_hosting(const app_t *a);
/* 射频参数切换是否还在"未确认"窗口里（还没落盘） */
bool    app_radio_rollback_pending(const app_t *a);
/* 取走"发生过回滚"的一次性提示 */
bool    app_take_rollback_warn(app_t *a);
/* 消化一批字节，直到拼出一整行或字节用尽。
 * 返回 1 = line 里是一整行（不含 '\n'），0 = 还没凑够一行。
 * *consumed 写入本次实际吃掉的字节数，调用方必须靠它循环消费剩下的字节，
 * 否则一次投递里的多行命令（"A\nB\n"）会丢掉第二行。 */
uint8_t app_cfgline_feed(app_cfgline_t *cl, const uint8_t *d, size_t n,
                         char *line, size_t cap, size_t *consumed);

#endif /* APP_H */
