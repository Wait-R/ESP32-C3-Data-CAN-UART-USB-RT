/*
 * at.c - 配置模式 AT 命令引擎（纯 ASCII 行协议，不含任何平台依赖）
 * 《需求规格说明书》§7
 *
 * 约定：
 *   - 输入行不含 '\r' / '\n'，长度 < AT_LINE_MAX
 *   - 输出以 '\n' 结尾，调用方负责搬运到目标端口
 *   - 命令一律大写；参数大小写不敏感
 */
#include "app_core.h"
#include <string.h>
#include <math.h>

/* ------------------------------------------------------------------ */
/* 字符串小工具                                                        */
/* ------------------------------------------------------------------ */
typedef struct {
    char  *p;
    size_t cap;
    size_t n;
} wb_t;

static void wb_init(wb_t *w, char *out, size_t cap)
{
    w->p = out;
    w->cap = cap;
    w->n = 0;
    if (cap) {
        out[0] = '\0';
    }
}

static void wb_ch(wb_t *w, char c)
{
    if (w->n + 1 >= w->cap) {
        return;
    }
    w->p[w->n++] = c;
    w->p[w->n] = '\0';
}

static void wb_str(wb_t *w, const char *s)
{
    while (s && *s) {
        wb_ch(w, *s++);
    }
}

static void wb_u32(wb_t *w, uint32_t v)
{
    char tmp[11];
    int i = 0;
    if (v == 0) {
        wb_ch(w, '0');
        return;
    }
    while (v && i < (int)sizeof(tmp)) {
        tmp[i++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (i > 0) {
        wb_ch(w, tmp[--i]);
    }
}

static void wb_i32(wb_t *w, int32_t v)
{
    if (v < 0) {
        wb_ch(w, '-');
        wb_u32(w, (uint32_t)(-v));
    } else {
        wb_u32(w, (uint32_t)v);
    }
}

/* 十六进制，固定宽度 */
static void wb_hex(wb_t *w, uint32_t v, int digits)
{
    static const char hx[] = "0123456789ABCDEF";
    for (int i = digits - 1; i >= 0; i--) {
        wb_ch(w, hx[(v >> (i * 4)) & 0xF]);
    }
}

static char up(char c)
{
    if (c >= 'a' && c <= 'z') {
        return (char)(c - 'a' + 'A');
    }
    return c;
}

static bool str_ieq(const char *a, const char *b)
{
    while (*a && *b) {
        if (up(*a) != up(*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

/* 解析十进制或 0x 前缀十六进制；失败返回 false */
static bool parse_u32(const char *s, uint32_t *out)
{
    uint32_t v = 0;
    if (!s || !*s) {
        return false;
    }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        if (!*s) {
            return false;
        }
        while (*s) {
            char c = up(*s);
            uint32_t d;
            if (c >= '0' && c <= '9') {
                d = (uint32_t)(c - '0');
            } else if (c >= 'A' && c <= 'F') {
                d = (uint32_t)(c - 'A' + 10);
            } else {
                return false;
            }
            v = (v << 4) | d;
            s++;
        }
        *out = v;
        return true;
    }
    while (*s) {
        if (*s < '0' || *s > '9') {
            return false;
        }
        v = v * 10u + (uint32_t)(*s - '0');
        s++;
    }
    *out = v;
    return true;
}

/* CAN 速率助记符 <-> bps */
static bool can_rate_from_str(const char *s, uint32_t *bps)
{
    uint32_t v;
    if (str_ieq(s, "125K")) {
        *bps = 125000u;
        return true;
    }
    if (str_ieq(s, "250K")) {
        *bps = 250000u;
        return true;
    }
    if (str_ieq(s, "500K")) {
        *bps = 500000u;
        return true;
    }
    if (str_ieq(s, "800K")) {
        *bps = 800000u;
        return true;
    }
    if (str_ieq(s, "1M")) {
        *bps = 1000000u;
        return true;
    }
    if (parse_u32(s, &v) && (v == 125000u || v == 250000u || v == 500000u ||
                             v == 800000u || v == 1000000u)) {
        *bps = v;
        return true;
    }
    return false;
}

static const char *can_rate_str(uint32_t bps)
{
    switch (bps) {
    case 125000u:  return "125K";
    case 250000u:  return "250K";
    case 500000u:  return "500K";
    case 800000u:  return "800K";
    case 1000000u: return "1M";
    default:       return "?";
    }
}

static const char *can_state_str(uint8_t s)
{
    switch (s) {
    case 0:  return "running";
    case 1:  return "bus-off";
    case 2:  return "err-passive";
    default: return "stopped";
    }
}

/* ------------------------------------------------------------------ */
/* 数字格式化（不依赖 printf 的浮点支持）                              */
/* ------------------------------------------------------------------ */
/* 把 float 格式化成一位小数，例如 31.5、-14.3。
 *
 * 为什么不直接 sprintf("%.1f")：newlib 的浮点格式化会把 ~8 KB 的
 * libc 浮点代码链进固件，而整个工程只需要输出温度和速率这两个地方。
 * NaN 与超范围直接输出 "nan"，调用方（JSON/STATUS）据此判断字段无效。 */
size_t fmt_f1(char *out, size_t cap, float v)
{
    if (cap < 8) {
        if (cap) {
            out[0] = '\0';
        }
        return 0;
    }
    bool nan = (v != v);
    bool neg = false;
    long scaled;
    if (nan || v > 1e9f || v < -1e9f) {
        const char *s = "nan";
        size_t n = 3;
        if (cap > n) {
            memcpy(out, s, n);
            out[n] = '\0';
            return n;
        }
        out[0] = '\0';
        return 0;
    }
    if (v < 0.0f) {
        neg = true;
        v = -v;
    }
    scaled = (long)(v * 10.0f + 0.5f);
    long ip = scaled / 10;
    long fp = scaled % 10;

    char tmp[24];
    int i = 0;
    if (ip == 0) {
        tmp[i++] = '0';
    } else {
        while (ip > 0 && i < (int)sizeof(tmp) - 1) {
            tmp[i++] = (char)('0' + (int)(ip % 10));
            ip /= 10;
        }
    }
    size_t n = 0;
    if (neg && n + 1 < cap) {
        out[n++] = '-';
    }
    while (i > 0 && n + 1 < cap) {
        out[n++] = tmp[--i];
    }
    if (n + 1 < cap) {
        out[n++] = '.';
    }
    if (n + 1 < cap) {
        out[n++] = (char)('0' + (int)fp);
    }
    out[n] = '\0';
    return n;
}

/* JSON 字符串转义（不含外层引号）；返回写入长度。
 *
 * 只转义两件必须做的事：引号/反斜杠（否则 JSON 语法坏掉）和控制字符
 * （否则某些解析器会提前结束字符串）。非 ASCII 字节原样保留——配置项里
 * 可能出现中文 SSID 之类的值，UTF-8 直接放进 JSON 是合法的。 */
size_t fmt_json_escape(char *out, size_t cap, const char *s)
{
    size_t n = 0;
    if (!cap) {
        return 0;
    }
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            if (n + 2 >= cap) {
                break;
            }
            out[n++] = '\\';
            out[n++] = (char)c;
        } else if (c < 0x20) {
            if (n + 6 >= cap) {
                break;
            }
            out[n++] = '\\';
            out[n++] = 'u';
            out[n++] = '0';
            out[n++] = '0';
            out[n++] = "0123456789abcdef"[(c >> 4) & 0xF];
            out[n++] = "0123456789abcdef"[c & 0xF];
        } else {
            if (n + 1 >= cap) {
                break;
            }
            out[n++] = (char)c;
        }
    }
    out[n] = '\0';
    return n;
}

/* 单个十六进制字符转数值，非法返回 -1。
 * 不用 strtol：那个函数接受前缀、符号和空白，还得依赖 errno，
 * 对"32 个字符必须全是十六进制"这种严格校验反而更难写对。 */
static int hex_val(char ch)
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return ch - 'a' + 10;
    }
    if (ch >= 'A' && ch <= 'F') {
        return ch - 'A' + 10;
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* 初始化                                                              */
/* ------------------------------------------------------------------ */
void at_ctx_init(at_ctx_t *c, cfg_t *cfg, stats_t *stats, link_t *link,
                 at_status_t *st){
    memset(c, 0, sizeof(*c));
    c->cfg = cfg;
    c->stats = stats;
    c->link = link;
    c->st = st;
}

/* ------------------------------------------------------------------ */
/* 命令识别：任何以 AT_CMD_PREFIX 开头的行都视为配置命令                  */
/* ------------------------------------------------------------------ */
bool at_is_cmd_line(const char *line, size_t len)
{
    if (!line || len < AT_CMD_PREFIX_LEN) {
        return false;
    }
    for (size_t i = 0; i < AT_CMD_PREFIX_LEN; i++) {
        if (up(line[i]) != AT_CMD_PREFIX[i]) {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* 输出辅助                                                            */
/* ------------------------------------------------------------------ */
static size_t finish(wb_t *w)
{
    wb_ch(w, '\n');
    return w->n;
}

static size_t reply_ok(char *out, size_t cap)
{
    wb_t w;
    wb_init(&w, out, cap);
    wb_str(&w, "+OK");
    return finish(&w);
}

static size_t reply_err(char *out, size_t cap, const char *what)
{
    wb_t w;
    wb_init(&w, out, cap);
    wb_str(&w, "+ERR ");
    wb_str(&w, what ? what : "BADARG");
    return finish(&w);
}

static size_t reply_val_u32(char *out, size_t cap, const char *key, uint32_t v)
{
    wb_t w;
    wb_init(&w, out, cap);
    wb_str(&w, "+");
    wb_str(&w, key);
    wb_ch(&w, '=');
    wb_u32(&w, v);
    return finish(&w);
}

static size_t reply_val_str(char *out, size_t cap, const char *key,
                            const char *v)
{
    wb_t w;
    wb_init(&w, out, cap);
    wb_str(&w, "+");
    wb_str(&w, key);
    wb_ch(&w, '=');
    wb_str(&w, v);
    return finish(&w);
}

/* ------------------------------------------------------------------ */
/* 参数校验                                                            */
/* ------------------------------------------------------------------ */
static bool baud_valid(uint32_t b)
{
    static const uint32_t ok[] = { 1200, 2400, 4800, 9600, 19200, 38400, 57600,
                                   115200, 230400, 460800, 921600 };
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        if (ok[i] == b) {
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* C3+JSON?                                                            */
/* ------------------------------------------------------------------ */
/* C3+JSON? — 单行 JSON，供网页版上位机解析。
 *
 * 这是唯一一个"给机器读"的命令，其余命令都是给人读的文本。
 * 两条硬性约定：① 整个输出必须在一行内（含末尾 '\n'），因为上位机按行切；
 * ② 字段只增不改——上位机是按 key 取值，加字段不会破坏旧版页面，
 *    但改字段名或类型会让旧页面静默拿到 undefined。 */
static size_t build_json(at_ctx_t *c, char *out, size_t cap)
{
    wb_t w;
    wb_init(&w, out, cap);
    cfg_t *cfg = c->cfg;
    stats_t *s = c->stats;
    at_status_t *st = c->st;

    char mac[18];
    if (cfg_has_peer(cfg)) {
        char hex[2 + 1];
        size_t n = 0;
        for (int i = 0; i < 6; i++) {
            hex[0] = "0123456789abcdef"[cfg->peer_mac[i] >> 4];
            hex[1] = "0123456789abcdef"[cfg->peer_mac[i] & 0xF];
            hex[2] = '\0';
            mac[n++] = hex[0];
            mac[n++] = hex[1];
            if (i != 5) {
                mac[n++] = ':';
            }
        }
        mac[n] = '\0';
    } else {
        memcpy(mac, "", 1);
    }

    char f1[24];

    wb_str(&w, "{\"ver\":\"");
    wb_str(&w, APP_FW_VER);
    wb_str(&w, "\",\"role\":\"");
    wb_str(&w, cfg->role == ROLE_TX ? "TX" :
               (cfg->role == ROLE_RX ? "RX" : "UNSET"));
    wb_str(&w, "\",\"route\":\"");
    wb_str(&w, cfg->route_mode == ROUTE_CFG ? "CFG" : "SRC");
    wb_str(&w, "\",\"dst\":");
    wb_u32(&w, cfg->dst_mask);
    wb_str(&w, ",\"loop\":");
    wb_u32(&w, cfg->loop ? 1u : 0u);
    wb_str(&w, ",\"linked\":");
    wb_str(&w, (st && st->linked) ? "true" : "false");
    wb_str(&w, ",\"pairing\":");
    wb_str(&w, (st && st->pairing) ? "true" : "false");
    wb_str(&w, ",\"cfg\":");
    /* cfg 的语义是"这台设备此刻在不在配置态"，不是"本端串口有没有进门"。
     * 两者在从机上会分叉：从机是被对端拉进配置态的（rc.guest），
     * 它自己的 at.in_cfg_mode 一直是假，可它的数据通路确实停了。
     * 早先这里直接用 c->in_cfg_mode，于是从机显示 cfg=false 但什么都不转发，
     * 现场看起来就像"设备坏了"。现在统一以 st->cfg_mode 为准
     * （app.c 里 = in_cfg_mode || rc.guest）。 */
    wb_str(&w, (st && st->cfg_mode) ? "true" : "false");
    /* 远程配置状态：peercfg=1 表示对端也处在配置态（被本端接管或自己进门了），
     * host=1 表示本端正在远程接管对端。 */
    wb_str(&w, ",\"peercfg\":");
    wb_str(&w, (st && st->peer_cfg_active) ? "1" : "0");
    wb_str(&w, ",\"host\":");
    /* host 必须再带上 in_cfg_mode：只有"本端串口进门"的人才是主机，
     * 被接管的从机即使 peercfg 为真也不是它在发号施令。 */
    wb_str(&w, (st && st->peer_cfg_active && c->in_cfg_mode) ? "1" : "0");
    wb_str(&w, ",\"tgt\":\"");
    wb_str(&w, c->tgt == TGT_LOCAL ? "L" : (c->tgt == TGT_REMOTE ? "R" : "B"));
    wb_str(&w, "\",\"peer\":\"");
    wb_str(&w, mac);
    wb_str(&w, "\",\"rssi\":");
    wb_i32(&w, st ? (int32_t)st->rssi : 0);

    wb_str(&w, ",\"rate\":");
    fmt_f1(f1, sizeof(f1), st ? st->rate_Bps : 0.0f);
    wb_str(&w, f1);

    wb_str(&w, ",\"temp\":");
    fmt_f1(f1, sizeof(f1), st ? st->temp_C : 0.0f);
    wb_str(&w, f1);

    wb_str(&w, ",\"temp_off\":");
    fmt_f1(f1, sizeof(f1), (float)cfg->temp_off_x10 / 10.0f);
    wb_str(&w, f1);

    wb_str(&w, ",\"lr\":");
    wb_u32(&w, cfg->lr ? 1u : 0u);
    wb_str(&w, ",\"enc\":");
    wb_u32(&w, cfg->enc ? 1u : 0u);
    wb_str(&w, ",\"ack\":");
    wb_u32(&w, cfg->ack ? 1u : 0u);
    wb_str(&w, ",\"ch\":");
    wb_u32(&w, cfg->channel);
    wb_str(&w, ",\"baud\":");
    wb_u32(&w, cfg->baud);
    wb_str(&w, ",\"canspd\":\"");
    wb_str(&w, can_rate_str(cfg->can_bitrate));
    wb_str(&w, "\",\"uptime\":");
    wb_u32(&w, st ? st->uptime_s : 0u);

    wb_str(&w, ",\"cnt\":{\"drop\":");
    {
        uint32_t d = 0;
        for (int i = 0; i < PORT_COUNT; i++) {
            d += s->drop_oldest[i];
        }
        wb_u32(&w, d);
    }
    wb_str(&w, ",\"txfail\":");
    wb_u32(&w, s->tx_fail);
    wb_str(&w, ",\"rx\":");
    wb_u32(&w, s->rx_ok);
    wb_str(&w, ",\"rxfrm\":");
    wb_u32(&w, s->frame_err);
    wb_str(&w, ",\"nods\":");
    wb_u32(&w, s->dst_missing);
    wb_str(&w, ",\"tx\":");
    wb_u32(&w, s->tx_ok);
    wb_str(&w, ",\"txb\":");
    wb_u32(&w, s->tx_bytes);
    wb_str(&w, ",\"rxb\":");
    wb_u32(&w, s->rx_bytes);
    wb_str(&w, ",\"canerr\":");
    wb_u32(&w, s->can_err);
    wb_str(&w, "},\"canst\":\"");
    wb_str(&w, can_state_str(s->can_state));
    wb_str(&w, "\"");
    /* ---- 对端（从心跳解出来的）----
     * 这一组是远程配置的核心价值：在一端就能看到另一端的角色和参数，
     * 不用两头各插一次串口。字段名统一加 "p" 前缀，和本端字段区分开。
     *
     * 只增不改的字段契约同样适用：旧版上位机不认识 p* 字段就直接忽略。 */
    wb_str(&w, ",\"peerok\":");
    wb_str(&w, (st && st->peer_valid) ? "true" : "false");
    if (st && st->peer_valid) {
        wb_str(&w, ",\"prole\":\"");
        wb_str(&w, st->peer_role == ROLE_TX ? "TX" :
                   (st->peer_role == ROLE_RX ? "RX" : "UNSET"));
        wb_str(&w, "\",\"prx_b\":");
        wb_u32(&w, st->peer_rx_bytes);
        wb_str(&w, ",\"ptx_b\":");
        wb_u32(&w, st->peer_tx_bytes);
        wb_str(&w, ",\"ptemp\":");
        fmt_f1(f1, sizeof(f1), st->peer_temp_C);
        wb_str(&w, f1);
        wb_str(&w, ",\"puptime\":");
        wb_u32(&w, st->peer_uptime_s);
        wb_str(&w, ",\"pdrop\":");
        wb_u32(&w, st->peer_drop);
        wb_str(&w, ",\"ptxfail\":");
        wb_u32(&w, st->peer_tx_fail);
        wb_str(&w, ",\"pcanerr\":");
        wb_u32(&w, st->peer_can_err);
        wb_str(&w, ",\"pcfg\":");
        wb_str(&w, st->peer_cfg ? "true" : "false");
        /* route_mode 为 0xFF 表示"对端是旧固件、心跳里没有这几项"，
         * 这时干脆不输出，而不是显示成 0 让人误读。 */
        if (st->peer_route_mode != 0xFFu) {
            wb_str(&w, ",\"proute\":\"");
            wb_str(&w, st->peer_route_mode == ROUTE_CFG ? "CFG" : "SRC");
            wb_str(&w, "\",\"pdst\":");
            wb_u32(&w, st->peer_dst_mask);
            wb_str(&w, ",\"ploop\":");
            wb_u32(&w, st->peer_loop);
            wb_str(&w, ",\"pbaud\":");
            wb_u32(&w, st->peer_baud);
            wb_str(&w, ",\"pcan\":\"");
            wb_str(&w, can_rate_str(st->peer_can_bitrate));
            wb_str(&w, "\",\"ppairmode\":");
            wb_u32(&w, st->peer_pair_mode);
            wb_str(&w, ",\"plr\":");
            wb_u32(&w, (st->peer_flags & LINK_ST_LR) ? 1u : 0u);
            wb_str(&w, ",\"penc\":");
            wb_u32(&w, (st->peer_flags & LINK_ST_ENC) ? 1u : 0u);
        }
    }
    wb_str(&w, "}");
    return finish(&w);
}

/* ------------------------------------------------------------------ */
/* C3+STATUS?                                                          */
/* ------------------------------------------------------------------ */
/* C3+STATUS? — 单行 key=value 文本，给人看的概览。
 *
 * 和 C3+JSON? 的区别：这里追求"人眼扫一眼就懂"，所以有 canst=running 这种
 * 枚举字符串；而且字段顺序稳定，方便用 awk/串口助手做列切分。
 * 机器解析请用 C3+JSON?。 */
static size_t build_status(at_ctx_t *c, char *out, size_t cap)
{
    wb_t w;
    wb_init(&w, out, cap);
    cfg_t *cfg = c->cfg;
    stats_t *s = c->stats;
    at_status_t *st = c->st;
    char f1[24];

    wb_str(&w, "+STATUS ver=");
    wb_str(&w, APP_FW_VER);
    wb_str(&w, " role=");
    wb_str(&w, cfg->role == ROLE_TX ? "TX" : (cfg->role == ROLE_RX ? "RX" : "UNSET"));
    wb_str(&w, " cfg=");
    /* cfg= 的语义是"这台设备此刻在不在配置态"，不是"本端串口有没有进门"。
     * 从机被对端拉进配置态时它自己的 c->in_cfg_mode 一直是假，可数据通路
     * 确实停了。用 st->cfg_mode（app.c 里 = in_cfg_mode || rc.guest）才对，
     * 与 build_json() 的 "cfg" 字段保持同一口径。 */
    wb_u32(&w, (st && st->cfg_mode) ? 1u : 0u);
    wb_str(&w, " linked=");
    wb_u32(&w, (st && st->linked) ? 1u : 0u);
    wb_str(&w, " pairing=");
    wb_u32(&w, (st && st->pairing) ? 1u : 0u);
    wb_str(&w, " rssi=");
    wb_i32(&w, st ? (int32_t)st->rssi : 0);
    wb_str(&w, " rate=");
    fmt_f1(f1, sizeof(f1), st ? st->rate_Bps : 0.0f);
    wb_str(&w, f1);
    wb_str(&w, " temp=");
    fmt_f1(f1, sizeof(f1), st ? st->temp_C : 0.0f);
    wb_str(&w, f1);
    wb_str(&w, " lr=");
    wb_u32(&w, cfg->lr ? 1u : 0u);
    wb_str(&w, " enc=");
    wb_u32(&w, cfg->enc ? 1u : 0u);
    wb_str(&w, " ch=");
    wb_u32(&w, cfg->channel);
    wb_str(&w, " baud=");
    wb_u32(&w, cfg->baud);
    wb_str(&w, " can=");
    wb_str(&w, can_rate_str(cfg->can_bitrate));
    wb_str(&w, " canst=");
    wb_str(&w, can_state_str(s->can_state));
    wb_str(&w, " rx=");
    wb_u32(&w, s->rx_ok);
    wb_str(&w, " tx=");
    wb_u32(&w, s->tx_ok);
    wb_str(&w, " txfail=");
    wb_u32(&w, s->tx_fail);
    wb_str(&w, " up=");
    wb_u32(&w, st ? st->uptime_s : 0u);

    /* ---- 远程配置可见性 ---- */
    wb_str(&w, " tgt=");
    wb_str(&w, c->tgt == TGT_LOCAL ? "L" : (c->tgt == TGT_REMOTE ? "R" : "B"));
    wb_str(&w, " peercfg=");
    wb_u32(&w, (st && st->peer_cfg_active) ? 1u : 0u);

    /* ---- 对端概览（一行看完另一台）---- */
    if (st && st->peer_valid) {
        wb_str(&w, " | peer role=");
        wb_str(&w, st->peer_role == ROLE_TX ? "TX" :
                   (st->peer_role == ROLE_RX ? "RX" : "UNSET"));
        wb_str(&w, " ok=");
        wb_u32(&w, st->peer_linked ? 1u : 0u);
        wb_str(&w, " cfg=");
        wb_u32(&w, st->peer_cfg ? 1u : 0u);
        wb_str(&w, " temp=");
        fmt_f1(f1, sizeof(f1), st->peer_temp_C);
        wb_str(&w, f1);
        wb_str(&w, " up=");
        wb_u32(&w, st->peer_uptime_s);
        wb_str(&w, " rx=");
        wb_u32(&w, st->peer_rx_bytes);
        wb_str(&w, " tx=");
        wb_u32(&w, st->peer_tx_bytes);
        wb_str(&w, " txfail=");
        wb_u32(&w, st->peer_tx_fail);
        wb_str(&w, " drop=");
        wb_u32(&w, st->peer_drop);
        if (st->peer_route_mode != 0xFFu) {
            /* 有配置摘要才报，否则说明对端是旧固件 */
            wb_str(&w, " route=");
            wb_str(&w, st->peer_route_mode == ROUTE_CFG ? "CFG" : "SRC");
            wb_str(&w, " dst=");
            wb_u32(&w, st->peer_dst_mask);
            wb_str(&w, " loop=");
            wb_u32(&w, st->peer_loop);
            wb_str(&w, " baud=");
            wb_u32(&w, st->peer_baud);
            wb_str(&w, " can=");
            wb_str(&w, can_rate_str(st->peer_can_bitrate));
            wb_str(&w, " lr=");
            wb_u32(&w, (st->peer_flags & LINK_ST_LR) ? 1u : 0u);
            wb_str(&w, " enc=");
            wb_u32(&w, (st->peer_flags & LINK_ST_ENC) ? 1u : 0u);
        }
    } else {
        wb_str(&w, " | peer -");
    }
    return finish(&w);
}

/* ------------------------------------------------------------------ */
/* 主入口                                                              */
/* ------------------------------------------------------------------ */
/* 执行一行命令，把应答写进 out 并返回字节数（0 = 无应答）。
 *
 * 调用契约：
 *   - line 是**已经去掉 '\r' '\n'** 的纯文本行，长度 < AT_LINE_MAX；
 *   - out 至少 8 字节，建议 ≥512（C3+JSON? 最长时约 400 字节）；
 *   - 返回值只表示"写了多少字节"，不表示成败，成败在应答文本里。
 *
 * 权限：**未进入配置模式时不执行也不回应任何命令**（返回 0，调用方
 * 什么都不写出去）。进门由 app.c 的二进制门禁帧负责，不走这条路径。
 * 这条规则在下面统一拦截，而不是靠每个命令分支自己判断——漏一个就是权限洞。
 *
 * 副作用：设置类命令只改 cfg 并把 dirty / *_reconf / *_changed 置位，
 * 真正的落盘、重配外设由 app.c 的 cfg_handle_line() 统一执行。
 * 这样 at.c 保持纯粹（不碰硬件、不写 NVS），也便于在 PC 上跑测试。 */
static size_t at_exec_local(at_ctx_t *c, const char *line, char *out,
                            size_t cap);

/* 命令的远程可转发等级。
 *
 * 为什么要把命令分成三类，而不是"全部都能转发"：
 *
 *  ASYM（非对称）—— ROUTE / DEST / LOOP。这三个天然是两端不同的：
 *     发射机默认"按来源路由"（它的串口数据要上无线），接收机默认
 *     "按配置表路由"（要往指定口吐）。如果把 C3+ROUTE=CFG 同时打到两端，
 *     发射机会从"按来源"变成"按配置"，它自己的 UART 数据立刻不再上无线，
 *     整条链路当场失效。LOOP 两端同时开还会互相回送、产生重复数据。
 *     所以 TGT=B 时这三条只作用本端，并额外回一行 +WARN ASYM:LOCAL
 *     告诉使用者"它没有同时改到对端"。
 *
 *  LOCAL（仅本端）—— 密钥、配对、复位、落盘、退出、角色、TGT 自己。
 *     这些一旦远程执行就会把使用者锁在门外：
 *       KEY     改完密钥，对端的旧密钥立刻失效，之后所有 CFG 帧都进不去
 *       FACTORY 清空对端配置并重启，包括配对信息，链路直接断
 *       UNPAIR  解除配对，之后连心跳都没有
 *       RESET   重启，配置会话中断
 *       EXIT/SAVE 会让对端退出配置态，主机还在配置就再也叫不动它
 *       ROLE    需求方明确要求"角色只允许改本端，对端只读显示"
 *     所以 TGT=R 时这些命令直接回 +ERR LOCALONLY，拒绝执行。
 *
 *  SYM（对称）—— 其余全部，两端同改。 */
#define FWD_SYM    0
#define FWD_ASYM   1
#define FWD_LOCAL  2
#define FWD_QUERY  3

static int fwd_class(const char *name)
{
    if (str_ieq(name, "ROUTE") || str_ieq(name, "DEST") ||
        str_ieq(name, "LOOP")) {
        return FWD_ASYM;
    }
    if (str_ieq(name, "KEY") || str_ieq(name, "FACTORY") ||
        str_ieq(name, "UNPAIR") || str_ieq(name, "PAIR") ||
        str_ieq(name, "EXIT") || str_ieq(name, "SAVE") ||
        str_ieq(name, "RESET") || str_ieq(name, "ROLE") ||
        str_ieq(name, "TGT")) {
        return FWD_LOCAL;
    }
    /* 查询类不转发：对端的状态每 1 s 就随着心跳过来一次（LINK_T_STATUS），
     * 直接读心跳里的缓存比现问一遍快得多，也不用担心对端不在线。 */
    if (str_ieq(name, "VER") || str_ieq(name, "TEMP") ||
        str_ieq(name, "STATUS") || str_ieq(name, "JSON") ||
        str_ieq(name, "HELP")) {
        return FWD_QUERY;
    }
    return FWD_SYM;
}

/* 从命令行里取出命令名（大写化），跳过命令前缀。
 * 返回命令名长度；line 非法时返回 0。 */
static size_t cmd_name_of(const char *line, char *name, size_t cap)
{
    if (!at_is_cmd_line(line, strlen(line))) {
        return 0;
    }
    const char *p = line + AT_CMD_PREFIX_LEN;
    size_t n = 0;
    while (*p && *p != '=' && *p != '?' && n + 1 < cap) {
        name[n++] = up(*p++);
    }
    name[n] = '\0';
    return n;
}

/* 是否是一条"改参数"的命令（带 '='）。查询与纯动作命令不算。 */
static bool cmd_is_setter(const char *line)
{
    if (!at_is_cmd_line(line, strlen(line))) {
        return false;
    }
    const char *p = line + AT_CMD_PREFIX_LEN;
    while (*p && *p != '=' && *p != '?') {
        p++;
    }
    return *p == '=';
}

size_t at_exec(at_ctx_t *c, const char *line, char *out, size_t cap)
{
    if (!c || !line || !out || cap < 8) {
        return 0;
    }
    /* 未进配置模式：什么都不执行、什么都不回。
     * 进门是 app.c 那段二进制门禁帧的职责，不走这里。
     *
     * 唯一的例外是 remote_exec：这条命令来自已配对的对端。
     * 密钥在配对时（PAIR/PAIR_RSP + LMK、可选的 CCMP 加密）已经验过，
     * 而二进制门禁帧只能在串口/USB 上收，不可能从空中过来——
     * 所以远程命令必须绕开这一层，否则"一端改两端"根本落不了地。 */
    if (!c->in_cfg_mode && !c->remote_exec) {
        return 0;
    }

    char name[24];
    size_t nl = cmd_name_of(line, name, sizeof(name));
    if (!nl) {
        return reply_err(out, cap, "CMD");
    }

    /* ---- C3+TGT=L|R|B ---- */
    if (str_ieq(name, "TGT")) {
        const char *p = line + AT_CMD_PREFIX_LEN + nl;
        if (*p != '=') {
            const char *s = (c->tgt == TGT_LOCAL) ? "L"
                            : (c->tgt == TGT_REMOTE) ? "R" : "B";
            return reply_val_str(out, cap, "TGT", s);
        }
        char v = up(p[1]);
        if (v == 'L') {
            c->tgt = TGT_LOCAL;
        } else if (v == 'R') {
            c->tgt = TGT_REMOTE;
        } else if (v == 'B') {
            c->tgt = TGT_BOTH;
        } else {
            return reply_err(out, cap, "BADARG");
        }
        return reply_ok(out, cap);
    }

    int cls = fwd_class(name);

    /* TGT=R 且命令只能本地执行：拒绝。
     * 注意这里必须**在**改任何 cfg 之前拦住。 */
    if (c->tgt == TGT_REMOTE && cls == FWD_LOCAL) {
        return reply_err(out, cap, "LOCALONLY");
    }

    /* TGT=R 且是改参数的对称/非对称命令：只改对端，本端保持原样。
     *
     * 实现上先存一份 cfg 快照，执行完再还原——这样不用在每个命令分支里
     * 各写一遍"要不要真的改本端"，漏一个就是 bug。查询类与动作类
     * （PAIR/UNPAIR 等）不在这个范围内，它们本来就只作用于本端。 */
    bool remote_only = (c->tgt == TGT_REMOTE) && cmd_is_setter(line) &&
                       (cls == FWD_SYM || cls == FWD_ASYM);
    cfg_t snap;
    if (remote_only) {
        snap = *c->cfg;
    }

    size_t n = at_exec_local(c, line, out, cap);
    if (!n) {
        return 0;
    }

    if (remote_only) {
        /* 还原本端配置，但要保留 at_ctx 里的"副作用标志"吗？
         * 不要：那些标志（dirty/uart_reconf/...）的语义是"本端需要做的
         * 善后动作"，而本端根本不该改，所以一并还原成未触发状态。
         * 唯一例外是 exit_requested / reboot_pending —— 它们来自
         * EXIT/SAVE/RESET，而这三条属于 FWD_LOCAL，走不到这里。 */
        *c->cfg = snap;
        c->dirty = false;
        c->uart_reconf = false;
        c->can_reconf = false;
        c->radio_changed = false;
        c->peer_changed = false;
    }

    /* ---- 是否需要转发给对端 ---- */
    bool want = cmd_is_setter(line);
    if (want) {
        switch (cls) {
        case FWD_SYM:
            want = (c->tgt == TGT_BOTH || c->tgt == TGT_REMOTE);
            break;
        case FWD_ASYM:
            /* 非对称参数：TGT=B 时**只改本端**并告警。
             * TGT=R 时确实只改对端（使用者明确指定了）。 */
            if (c->tgt == TGT_BOTH) {
                want = false;
                c->asym_warn = true;
            } else {
                want = (c->tgt == TGT_REMOTE);
            }
            break;
        default:
            want = false;
            break;
        }
    }
    if (want) {
        /* 本端都没执行成功，转发过去只会得到一个必然的 NAK。
         *
         * 典型例子：C3+BAUD=abc —— 本端回 +ERR BADARG，对端收到的也是同一条
         * 非法命令，同样回 BADARG，于是用户先看到 +ERR BADARG、半秒后又看到
         * 一行 +WARN PEER NAK，像是两个独立的故障。参数错误本来就只有一处
         * 原因，重复报两次反而让人怀疑是不是对端也有问题。
         *
         * +WARN 开头的算成功（例如 ROUTE 在 TX 上的 NOT_RECOMMENDED），
         * 那种情况本端已经生效，对端该改的还是要改。 */
        bool local_ok = (n >= 2u && out[0] == '+' &&
                         (out[1] == 'O' || out[1] == 'W'));
        if (!local_ok) {
            want = false;
        }
    }
    if (want) {
        c->fwd_pending = true;
        size_t k = strlen(line);
        if (k >= sizeof(c->fwd_cmd)) {
            k = sizeof(c->fwd_cmd) - 1u;
        }
        memcpy(c->fwd_cmd, line, k);
        c->fwd_cmd[k] = '\0';
    } else {
        c->fwd_pending = false;
    }
    return n;
}

/* 真正执行命令的地方（不含 TGT / 转发 / LOCALONLY 这些横切逻辑）。 */
static size_t at_exec_local(at_ctx_t *c, const char *line, char *out, size_t cap)
{
    if (!c || !line || !out || cap < 8) {
        return 0;
    }
    wb_t w;

    if (!at_is_cmd_line(line, strlen(line))) {
        return reply_err(out, cap, "CMD");
    }

    const char *p = line + AT_CMD_PREFIX_LEN;   /* 跳过命令前缀 */

    /* ---- 命令名 ---- */
    char name[24];
    size_t ni = 0;
    while (*p && *p != '=' && *p != '?' && ni + 1 < sizeof(name)) {
        name[ni++] = up(*p++);
    }
    name[ni] = '\0';

    bool is_query = (*p == '?');
    const char *arg = NULL;
    if (*p == '=') {
        arg = p + 1;
    }

    cfg_t *cfg = c->cfg;

    /* 这里**没有** "口令式开门"这样的命令（比如早期的 C3+CFG=<口令> 写法）。
     *
     * 进门是 app.c 里那段 22 字节二进制门禁帧（魔数 + 128 位密钥）的
     * 职责：它工作在字节层，不经过行协议，也不经过这里的字符串比较。
     * 换句话说，等一行文本走到 at_exec() 时，设备要么已经在配置模式里，
     * 要么这行命令根本不该被执行。
     *
     * 这样设计的原因见 app_core.h 里 CFG_GATE_LEN 的说明：口令式进门
     * 在串口抓包里是明文，且常见词库里的密码挡不住。 */

    /* 未进入配置模式时不响应任何命令，也不回错误。
     *
     * 为什么不回 +ERR NOCFG：回错误等于告诉外面"这里有个能配命令的
     * 设备，而且你现在还没进门"，等于把攻击面主动暴露出去。
     * 现在非配置模式下的行为是：这段输入如果没有匹配上门禁帧，
     * 会被当成业务数据原样透传——从外部看完全看不出设备认得命令。
     *
     * 例外同外层：remote_exec 为真表示这是已配对对端发来的命令。 */
    if (!c->in_cfg_mode && !c->remote_exec) {
        return 0;
    }

    /* 动作类命令不接受 '?'。
     *
     * 这一条集中在这里判，而不是在每个动作分支里各写一遍：动作命令
     * （EXIT / SAVE / RESET / FACTORY / PAIR / UNPAIR）没有可查询的状态，
     * 用户写 C3+EXIT? 时几乎总是笔误或复制粘贴带上的问号。如果不拦，
     * 结果就是"以为在查询，实际上把配置模式退掉了 / 保存了 / 重启了"——
     * 这类误操作在产线上代价很高。
     *
     * 有状态的命令（BAUD / CH / LR / …）不在此列：它们本来就支持
     * 裸形式返回当前值，带 '?' 也一样接受，两种写法语义相同。 */
    if (is_query && (str_ieq(name, "EXIT") || str_ieq(name, "SAVE") ||
                     str_ieq(name, "RESET") || str_ieq(name, "FACTORY") ||
                     str_ieq(name, "PAIR") || str_ieq(name, "UNPAIR"))) {
        return reply_err(out, cap, "BADARG");
    }

    /* ---- C3+EXIT ---- */
    if (str_ieq(name, "EXIT")) {
        c->in_cfg_mode = false;
        c->exit_requested = true;
        return reply_ok(out, cap);
    }

    /* ---- C3+SAVE ---- */
    if (str_ieq(name, "SAVE")) {
        /* 关键：这里必须把 dirty 置为 true，而不是清零。
         * app.c 的 cfg_handle_line() 只有在看到 dirty 为真时才会调
         * env.save_cfg() 真正落盘；如果这里先把 dirty 清掉，
         * 保存动作永远不会发生（v0.1 就是这个 bug，配置改完断电全丢）。
         * 无改动时也照样落一次盘，代价只是几毫秒的 NVS 写入，
         * 换来"C3+SAVE 一定保存"这个可预期的语义。 */
        c->dirty = true;
        c->reboot_pending = false;   /* 保存不等于重启 */
        c->in_cfg_mode = false;
        c->exit_requested = true;
        return reply_ok(out, cap);
    }

    /* ---- C3+RESET ---- */
    if (str_ieq(name, "RESET")) {
        c->reboot_pending = true;
        wb_init(&w, out, cap);
        wb_str(&w, "+OK REBOOT");
        return finish(&w);
    }

    /* ---- C3+FACTORY ---- */
    if (str_ieq(name, "FACTORY")) {
        c->factory_pending = true;
        c->dirty = true;
        wb_init(&w, out, cap);
        wb_str(&w, "+OK REBOOT");
        return finish(&w);
    }

    /* ---- C3+VER? ---- */
    if (str_ieq(name, "VER") && is_query) {
        return reply_val_str(out, cap, "VER", APP_FW_VER);
    }

    /* ---- C3+ROLE[?| =TX|RX] ---- */
    if (str_ieq(name, "ROLE")) {
        if (!arg) {
            return reply_val_str(out, cap, "ROLE",
                                 cfg->role == ROLE_TX ? "TX" :
                                 (cfg->role == ROLE_RX ? "RX" : "UNSET"));
        }
        uint8_t nr;
        if (str_ieq(arg, "TX")) {
            nr = ROLE_TX;
        } else if (str_ieq(arg, "RX")) {
            nr = ROLE_RX;
        } else {
            return reply_err(out, cap, "BADARG");
        }
        if (nr != cfg->role) {
            cfg->role = nr;
            c->dirty = true;
            /* 角色变了，端口掩码和默认路由策略跟着变：
             * 发射机默认按来源路由，接收机默认按配置路由（需求 §5）。 */
            cfg->dst_mask = (uint8_t)(cfg->dst_mask & cfg_port_mask(cfg));
            cfg->route_mode = (nr == ROLE_TX) ? ROUTE_SRC : ROUTE_CFG;
            c->reboot_pending = true;
        }
        return reply_ok(out, cap);
    }

    /* ---- C3+DEST[?|=0x06] ---- */
    if (str_ieq(name, "DEST")) {
        if (!arg) {
            wb_init(&w, out, cap);
            wb_str(&w, "+DEST=0x");
            wb_hex(&w, cfg->dst_mask, 2);
            return finish(&w);
        }
        uint32_t v;
        if (!parse_u32(arg, &v)) {
            return reply_err(out, cap, "BADARG");
        }
        uint8_t m = (uint8_t)(v & cfg_port_mask(cfg));
        if (cfg->role == ROLE_RX && m == 0) {
            return reply_err(out, cap, "NODEST");
        }
        cfg->dst_mask = m;
        c->dirty = true;
        return reply_ok(out, cap);
    }

    /* ---- C3+ROUTE[?|=SRC|CFG] ---- */
    if (str_ieq(name, "ROUTE")) {
        if (!arg) {
            return reply_val_str(out, cap, "ROUTE",
                                 cfg->route_mode == ROUTE_CFG ? "CFG" : "SRC");
        }
        uint8_t nm;
        if (str_ieq(arg, "SRC")) {
            nm = ROUTE_SRC;
        } else if (str_ieq(arg, "CFG")) {
            nm = ROUTE_CFG;
        } else {
            return reply_err(out, cap, "BADARG");
        }
        cfg->route_mode = nm;
        c->dirty = true;
        if (nm == ROUTE_CFG && cfg->role == ROLE_TX) {
            wb_init(&w, out, cap);
            wb_str(&w, "+WARN NOT_RECOMMENDED");
            return finish(&w);
        }
        return reply_ok(out, cap);
    }

    /* ---- C3+LOOP[?|=0|1] ---- */
    if (str_ieq(name, "LOOP")) {
        if (!arg) {
            return reply_val_u32(out, cap, "LOOP", cfg->loop ? 1u : 0u);
        }
        uint32_t v;
        if (!parse_u32(arg, &v) || v > 1u) {
            return reply_err(out, cap, "BADARG");
        }
        cfg->loop = (uint8_t)v;
        c->dirty = true;
        return reply_ok(out, cap);
    }

    /* ---- C3+BAUD[?|=115200] ---- */
    if (str_ieq(name, "BAUD")) {
        if (!arg) {
            return reply_val_u32(out, cap, "BAUD", cfg->baud);
        }
        uint32_t v;
        if (!parse_u32(arg, &v) || !baud_valid(v)) {
            return reply_err(out, cap, "BADARG");
        }
        cfg->baud = v;
        c->dirty = true;
        c->uart_reconf = true;
        return reply_ok(out, cap);
    }

    /* ---- C3+CAN[?|=500K] ---- */
    if (str_ieq(name, "CAN")) {
        if (!arg) {
            return reply_val_str(out, cap, "CAN", can_rate_str(cfg->can_bitrate));
        }
        uint32_t v;
        if (!can_rate_from_str(arg, &v)) {
            return reply_err(out, cap, "BADARG");
        }
        cfg->can_bitrate = v;
        c->dirty = true;
        c->can_reconf = true;
        return reply_ok(out, cap);
    }

    /* ---- C3+CH[?|=6] ---- */
    if (str_ieq(name, "CH")) {
        if (!arg) {
            return reply_val_u32(out, cap, "CH", cfg->channel);
        }
        uint32_t v;
        if (!parse_u32(arg, &v) || v < 1u || v > 13u) {
            return reply_err(out, cap, "BADARG");
        }
        if ((uint8_t)v != cfg->channel) {
            cfg->channel = (uint8_t)v;
            c->dirty = true;
            c->radio_changed = true;
            c->peer_changed = true;   /* 换信道要重设 peer */
        }
        return reply_ok(out, cap);
    }

    /* ---- C3+LR[?|=0|1] ---- */
    if (str_ieq(name, "LR")) {
        if (!arg) {
            return reply_val_u32(out, cap, "LR", cfg->lr ? 1u : 0u);
        }
        uint32_t v;
        if (!parse_u32(arg, &v) || v > 1u) {
            return reply_err(out, cap, "BADARG");
        }
        if ((uint8_t)v != cfg->lr) {
            cfg->lr = (uint8_t)v;
            c->dirty = true;
            c->radio_changed = true;
            c->peer_changed = true;
        }
        return reply_ok(out, cap);
    }

    /* ---- C3+ENC[?|=0|1] ---- */
    if (str_ieq(name, "ENC")) {
        if (!arg) {
            return reply_val_u32(out, cap, "ENC", cfg->enc ? 1u : 0u);
        }
        uint32_t v;
        if (!parse_u32(arg, &v) || v > 1u) {
            return reply_err(out, cap, "BADARG");
        }
        if ((uint8_t)v != cfg->enc) {
            cfg->enc = (uint8_t)v;
            c->dirty = true;
            c->peer_changed = true;
        }
        return reply_ok(out, cap);
    }

    /* ---- C3+ACK[?|=0|1] ---- */
    if (str_ieq(name, "ACK")) {
        if (!arg) {
            return reply_val_u32(out, cap, "ACK", cfg->ack ? 1u : 0u);
        }
        uint32_t v;
        if (!parse_u32(arg, &v) || v > 1u) {
            return reply_err(out, cap, "BADARG");
        }
        cfg->ack = (uint8_t)v;
        c->dirty = true;
        return reply_ok(out, cap);
    }

    /* ---- C3+PAIRMODE[?|=1|2] ---- */
    if (str_ieq(name, "PAIRMODE")) {
        if (!arg) {
            return reply_val_u32(out, cap, "PAIRMODE", cfg->pair_mode);
        }
        uint32_t v;
        if (!parse_u32(arg, &v) || v < 1u || v > 2u) {
            return reply_err(out, cap, "BADARG");
        }
        cfg->pair_mode = (uint8_t)v;
        c->dirty = true;
        return reply_ok(out, cap);
    }

    /* ---- C3+PAIR ---- */
    if (str_ieq(name, "PAIR")) {
        if (!c->link) {
            return reply_err(out, cap, "NOLINK");
        }
        link_start_pairing(c->link, c->link->now);
        c->peer_changed = true;
        return reply_ok(out, cap);
    }

    /* ---- C3+UNPAIR ---- */
    if (str_ieq(name, "UNPAIR")) {
        if (!c->link) {
            return reply_err(out, cap, "NOLINK");
        }
        link_unpair(c->link);
        c->dirty = true;
        c->peer_changed = true;
        return reply_ok(out, cap);
    }

    /* ---- C3+TEMP? ---- */
    if (str_ieq(name, "TEMP") && is_query) {
        wb_init(&w, out, cap);
        wb_str(&w, "+TEMP=");
        char f1[24];
        fmt_f1(f1, sizeof(f1), c->st ? c->st->temp_C : 0.0f);
        wb_str(&w, f1);
        return finish(&w);
    }

    /* ---- C3+STATUS? ---- */
    if (str_ieq(name, "STATUS") && is_query) {
        return build_status(c, out, cap);
    }

    /* ---- C3+JSON? ---- */
    if (str_ieq(name, "JSON") && is_query) {
        return build_json(c, out, cap);
    }

    /* ---- C3+KEY[?| =32位十六进制] ----
     *
     * 这是门禁密钥本身，不是口令。查询永远不回显密钥（只回长度），
     * 设置要求正好 32 个十六进制字符 = 16 字节。
     *
     * 改完密钥后**必须**重新保存并记住新密钥，因为下一次进门要用的
     * 就是新密钥；旧密钥在断电重启后立即失效。 */
    if (str_ieq(name, "KEY")) {
        if (!arg) {
            /* 只回长度，不回显密钥——哪怕在配置模式里也没必要让密钥
             * 出现在串口日志、截图或终端回滚里。 */
            wb_init(&w, out, cap);
            wb_str(&w, "+KEY=len:");
            wb_u32(&w, CFG_KEY_LEN);
            return finish(&w);
        }
        size_t n = strlen(arg);
        if (n != CFG_KEY_LEN * 2u) {
            return reply_err(out, cap, "BADARG");
        }
        uint8_t key[CFG_KEY_LEN];
        for (size_t i = 0; i < CFG_KEY_LEN; i++) {
            int hi = hex_val(arg[i * 2]);
            int lo = hex_val(arg[i * 2 + 1]);
            if (hi < 0 || lo < 0) {
                return reply_err(out, cap, "BADARG");
            }
            key[i] = (uint8_t)((hi << 4) | lo);
        }
        memcpy(cfg->cfg_key, key, CFG_KEY_LEN);
        memset(key, 0, sizeof(key));
        c->dirty = true;
        return reply_ok(out, cap);
    }

    /* ---- C3+TEMPOFF[?|=x.x] ---- */
    if (str_ieq(name, "TEMPOFF")) {
        if (!arg) {
            wb_init(&w, out, cap);
            wb_str(&w, "+TEMPOFF=");
            char f1[24];
            fmt_f1(f1, sizeof(f1), (float)cfg->temp_off_x10 / 10.0f);
            wb_str(&w, f1);
            return finish(&w);
        }
        /* 支持 "-1.5" / "1.5" / "0" */
        bool neg = false;
        const char *q = arg;
        if (*q == '-') {
            neg = true;
            q++;
        } else if (*q == '+') {
            q++;
        }
        uint32_t ip = 0;
        bool any = false;
        while (*q >= '0' && *q <= '9') {
            ip = ip * 10u + (uint32_t)(*q - '0');
            any = true;
            q++;
        }
        if (!any || ip > 10u) {
            return reply_err(out, cap, "BADARG");
        }
        uint32_t fp = 0;
        if (*q == '.') {
            q++;
            if (*q >= '0' && *q <= '9') {
                fp = (uint32_t)(*q - '0');
                q++;
            }
        }
        if (*q) {
            return reply_err(out, cap, "BADARG");
        }
        int32_t tenths = (int32_t)(ip * 10u + fp);
        if (neg) {
            tenths = -tenths;
        }
        if (tenths < -100 || tenths > 100) {
            return reply_err(out, cap, "BADARG");
        }
        cfg->temp_off_x10 = (int16_t)tenths;
        c->dirty = true;
        return reply_ok(out, cap);
    }

    /* ---- C3+LED[?|=40] ---- */
    if (str_ieq(name, "LED")) {
        if (!arg) {
            return reply_val_u32(out, cap, "LED", cfg->led_max);
        }
        uint32_t v;
        if (!parse_u32(arg, &v) || v > 255u) {
            return reply_err(out, cap, "BADARG");
        }
        cfg->led_max = (uint8_t)v;
        c->dirty = true;
        return reply_ok(out, cap);
    }

    /* ---- C3+NTCR[?|=10000] ---- NTC 分压上臂电阻（欧姆） */
    if (str_ieq(name, "NTCR")) {
        if (!arg) {
            return reply_val_u32(out, cap, "NTCR", cfg->ntc_r_fixed);
        }
        uint32_t v;
        if (!parse_u32(arg, &v) || v < AT_NTC_R_MIN || v > AT_NTC_R_MAX) {
            return reply_err(out, cap, "BADARG");
        }
        cfg->ntc_r_fixed = v;
        c->dirty = true;
        return reply_ok(out, cap);
    }

    /* ---- C3+HELP? ---- */
    if (str_ieq(name, "HELP") && is_query) {
        wb_init(&w, out, cap);
        /* TGT 一定要在这张表里：它是两端联动的唯一开关，用户看到
         * C3+HELP? 却找不到它，就只能靠翻手册才知道有这回事。
         * 这张表是"用户唯一能自助发现的命令全集"，漏一条等于藏一条。 */
        wb_str(&w, "+HELP VER ROLE DEST ROUTE LOOP BAUD CAN CH LR ENC ACK "
                   "PAIRMODE PAIR UNPAIR TEMP STATUS JSON KEY TEMPOFF LED "
                   "NTCR TGT SAVE EXIT RESET FACTORY");
        return finish(&w);
    }

    return reply_err(out, cap, "UNKNOWN");
}
