/* protocol.js — ESP32-C3 数据收发器 v1.0 真实协议
 *
 * 三件事：
 *   1. GATE  进门帧：22 字节 = 6 字节魔数 + 16 字节密钥（唯一入口）
 *   2. CMD   C3+ ASCII 行命令与应答（+OK / +ERR / +KEY=VALUE）
 *   3. LINK  ESP-NOW 链路帧：9 字节头 + ≤241 字节净荷（单帧 ≤250）
 *
 * 依据：《配置模式使用手册》与《需求规格说明书 V1.0》
 */
(function (global) {
  "use strict";

  const U = global.U;

  /* ============================== 进门帧 ============================== */

  const GATE_MAGIC = new Uint8Array([0x21, 0x5a, 0xc3, 0x9e, 0x4d, 0xb7]);
  const GATE_KEY_DEFAULT = new Uint8Array([
    0x7f, 0x3a, 0x91, 0xc4, 0xe2, 0x8b, 0x56, 0xd0,
    0xa4, 0x17, 0xcf, 0x93, 0xb6, 0xe0, 0x5d, 0x82
  ]);
  const GATE_LEN = 22;

  /* 拼进门帧：魔数 + 16 字节密钥 */
  function buildGate(key) {
    const k = key instanceof Uint8Array ? key : GATE_KEY_DEFAULT;
    if (k.length !== 16) throw new Error("进门密钥必须是 16 字节（" + k.length + " 字节）");
    const out = new Uint8Array(GATE_LEN);
    out.set(GATE_MAGIC, 0);
    out.set(k, 6);
    return out;
  }

  /* 32 位十六进制字符串 → 16 字节密钥 */
  function keyFromHex(text) {
    const s = String(text || "").replace(/0x/gi, "").replace(/[\s:_-]+/g, "");
    if (!/^[0-9a-fA-F]{32}$/.test(s)) throw new Error("密钥必须是正好 32 个十六进制字符（16 字节）");
    const out = new Uint8Array(16);
    for (let i = 0; i < 16; i++) out[i] = parseInt(s.slice(i * 2, i * 2 + 2), 16);
    return out;
  }

  function keyToHex(key) {
    return U.toHex(key instanceof Uint8Array ? key : GATE_KEY_DEFAULT, "");
  }

  /* 字节流里的进门帧检测器：处理魔数半截、密钥错、夹杂业务数据三种情况。
   * push(bytes) → { matched, failed, business: Uint8Array }
   *   matched  = 22 字节全对（设备应回 +OK）
   *   failed   = 魔数命中但密钥不对（设备零响应，且计一次失败）
   *   business = 判定为业务数据、需要透传的字节
   */
  class GateScanner {
    constructor() {
      this.buf = new Uint8Array(0);
    }

    reset() { this.buf = new Uint8Array(0); }

    _append(bytes) {
      if (!bytes.length) return;
      const next = new Uint8Array(this.buf.length + bytes.length);
      next.set(this.buf, 0);
      next.set(bytes, this.buf.length);
      this.buf = next;
    }

    _take(n) {
      const out = this.buf.slice(0, n);
      this.buf = this.buf.slice(n);
      return out;
    }

    push(bytes, key) {
      this._append(bytes);
      const expect = key instanceof Uint8Array && key.length === 16 ? key : GATE_KEY_DEFAULT;
      const business = [];
      let matched = false;
      let failed = false;

      for (;;) {
        const n = this.buf.length;
        if (!n) break;
        const head = Math.min(6, n);
        let isPrefix = true;
        for (let i = 0; i < head; i++) {
          if (this.buf[i] !== GATE_MAGIC[i]) { isPrefix = false; break; }
        }
        if (!isPrefix) {
          // 第一个字节不可能是魔数起点，当业务数据吐出去
          business.push(this.buf[0]);
          this.buf = this.buf.slice(1);
          continue;
        }
        if (n < 6) break;              // 魔数还没收全，等下一批
        if (n < GATE_LEN) break;       // 密钥还没收全，等下一批
        const frame = this._take(GATE_LEN);
        let ok = true;
        for (let i = 0; i < 16; i++) {
          if (frame[6 + i] !== expect[i]) { ok = false; break; }
        }
        if (ok) { matched = true; continue; }
        failed = true;                // 魔数对、密钥错：不回应
      }

      return {
        matched,
        failed,
        business: business.length ? new Uint8Array(business) : new Uint8Array(0)
      };
    }
  }

  /* ============================== 链路帧（ESP-NOW 应用层） ============================== */

  const LINK = {
    VER: 0x01,
    HEADER_LEN: 9,
    MAX_PAYLOAD: 241,
    MAX_FRAME: 250,
    TYPES: { DATA: 0, ACK: 1, STATUS: 2, PAIR: 3, PAIR_RSP: 4 },
    TYPE_NAMES: ["DATA", "ACK", "STATUS", "PAIR", "PAIR_RSP"],
    PORTS: { NONE: 0, CAN: 1, UART: 2, USB: 3 },
    PORT_NAMES: ["NONE", "CAN", "UART1", "USB"],
    /* 目标端口位掩码（来自 C3+DEST） */
    PORT_BITS: [
      { bit: 0x01, port: 1, key: "CAN", name: "CAN", desc: "TWAI，GPIO6/7" },
      { bit: 0x02, port: 2, key: "UART", name: "UART1", desc: "GPIO4/5，串 100Ω" },
      { bit: 0x04, port: 3, key: "USB", name: "USB", desc: "CDC-ACM，GPIO18/19" }
    ],
    FLAGS: { FIRST: 0x01, LAST: 0x02, ENC: 0x04 }
  };

  function linkTypeName(t) {
    return LINK.TYPE_NAMES[t] || ("TYPE" + t);
  }

  function linkPortName(p) {
    return LINK.PORT_NAMES[p] || ("PORT" + p);
  }

  function linkFlagsText(f) {
    const out = [];
    if (f & LINK.FLAGS.FIRST) out.push("FIRST");
    if (f & LINK.FLAGS.LAST) out.push("LAST");
    if (f & LINK.FLAGS.ENC) out.push("ENC");
    return out.length ? out.join("|") : "—";
  }

  /* 编码一帧链路帧；净荷超 241 字节必须分片 */
  function encodeLinkFrame(o) {
    const opt = o || {};
    const payload = U.newBytes(opt.payload || []);
    if (payload.length > LINK.MAX_PAYLOAD) {
      throw new Error("净荷 " + payload.length + " 字节超过 " + LINK.MAX_PAYLOAD + "，必须分片");
    }
    const type = opt.type == null ? LINK.TYPES.DATA : opt.type;
    const src = opt.src == null ? LINK.PORTS.UART : opt.src;
    const flags = opt.flags == null ? (LINK.FLAGS.FIRST | LINK.FLAGS.LAST) : opt.flags;
    const msgId = (opt.msgId == null ? 1 : opt.msgId) & 0xffff;
    const total = opt.total == null ? 1 : opt.total;
    const index = opt.index == null ? 0 : opt.index;

    const out = new Uint8Array(LINK.HEADER_LEN + payload.length);
    out[0] = LINK.VER;
    out[1] = type & 0xff;
    out[2] = src & 0xff;
    out[3] = flags & 0xff;
    out[4] = msgId & 0xff;              // msg_id 小端
    out[5] = (msgId >> 8) & 0xff;
    out[6] = total & 0xff;
    out[7] = index & 0xff;
    out[8] = payload.length & 0xff;
    out.set(payload, LINK.HEADER_LEN);
    return out;
  }

  /* 解码一帧（长度必须正好 = 9 + len） */
  function decodeLinkFrame(bytes) {
    const b = U.newBytes(bytes);
    if (b.length < LINK.HEADER_LEN) throw new Error("不足 9 字节头");
    if (b[0] !== LINK.VER) throw new Error("ver 应为 0x01，实际 0x" + b[0].toString(16).toUpperCase());
    const len = b[8];
    if (b.length < LINK.HEADER_LEN + len) {
      throw new Error("净荷声明 " + len + " 字节，实际只有 " + (b.length - LINK.HEADER_LEN) + " 字节");
    }
    const payload = b.slice(LINK.HEADER_LEN, LINK.HEADER_LEN + len);
    return {
      ver: b[0],
      type: b[1],
      typeName: linkTypeName(b[1]),
      src: b[2],
      srcName: linkPortName(b[2]),
      flags: b[3],
      msgId: b[4] | (b[5] << 8),
      total: b[6],
      index: b[7],
      len,
      payload,
      raw: b.slice(0, LINK.HEADER_LEN + len)
    };
  }

  /* 把一条消息切成 ≤241 字节的分片帧 */
  function fragmentLink(o) {
    const opt = o || {};
    const bytes = U.newBytes(opt.payload || []);
    const chunk = Math.max(1, Math.min(LINK.MAX_PAYLOAD, opt.chunk || LINK.MAX_PAYLOAD));
    const total = Math.max(1, Math.ceil(bytes.length / chunk));
    if (total > 255) throw new Error("分片数 " + total + " 超过 255");
    const out = [];
    for (let i = 0; i < total; i++) {
      let flags = 0;
      if (i === 0) flags |= LINK.FLAGS.FIRST;
      if (i === total - 1) flags |= LINK.FLAGS.LAST;
      if (opt.enc) flags |= LINK.FLAGS.ENC;
      out.push(encodeLinkFrame({
        type: opt.type == null ? LINK.TYPES.DATA : opt.type,
        src: opt.src == null ? LINK.PORTS.UART : opt.src,
        flags,
        msgId: opt.msgId,
        total,
        index: i,
        payload: bytes.subarray(i * chunk, Math.min(bytes.length, (i + 1) * chunk))
      }));
    }
    return out;
  }

  /* ============================== 状态帧载荷（type=2，心跳 1 Hz） ============================== */

  const STATUS = {
    LEN: 22,
    FLAGS: { CFG: 0x01, BUS_OFF: 0x02, OVERFLOW: 0x04, LR: 0x08, ENC: 0x10 },
    /* 0 temp_x10(i16) | 2 uptime_s(u32) | 6 rx_bytes(u32) | 10 tx_bytes(u32)
     * 14 drop(u16) | 16 tx_fail(u16) | 18 can_err(u16) | 20 flags(u16) */
    ROWS: [
      ["0", "2", "temp_x10", "i16 小端，板温 ×10（已含 TEMPOFF）"],
      ["2", "4", "uptime_s", "u32 小端，开机秒数"],
      ["6", "4", "rx_bytes", "u32 小端，累计接收字节（只算业务数据）"],
      ["10", "4", "tx_bytes", "u32 小端，累计发送字节（只算业务数据）"],
      ["14", "2", "drop_oldest", "u16 小端，环缓冲满载丢最旧的总数"],
      ["16", "2", "tx_fail", "u16 小端，重传 3 次仍无 ACK 的消息数"],
      ["18", "2", "can_err", "u16 小端，CAN 总线错误计数"],
      ["20", "2", "flags", "bit0 配置模式 · bit1 bus-off · bit2 溢出 · bit3 LR · bit4 加密"]
    ]
  };

  function encodeStatusPayload(o) {
    const p = o || {};
    const b = new Uint8Array(STATUS.LEN);
    const dv = new DataView(b.buffer);
    dv.setInt16(0, Math.round((p.tempC == null ? 25 : p.tempC) * 10), true);
    dv.setUint32(2, Math.max(0, Math.floor(p.uptimeS || 0)) >>> 0, true);
    dv.setUint32(6, Math.max(0, Math.floor(p.rxBytes || 0)) >>> 0, true);
    dv.setUint32(10, Math.max(0, Math.floor(p.txBytes || 0)) >>> 0, true);
    dv.setUint16(14, Math.min(65535, Math.max(0, p.dropOldest || 0)), true);
    dv.setUint16(16, Math.min(65535, Math.max(0, p.txFail || 0)), true);
    dv.setUint16(18, Math.min(65535, Math.max(0, p.canErr || 0)), true);
    let f = 0;
    if (p.cfgMode) f |= STATUS.FLAGS.CFG;
    if (p.busOff) f |= STATUS.FLAGS.BUS_OFF;
    if (p.overflow) f |= STATUS.FLAGS.OVERFLOW;
    if (p.lr) f |= STATUS.FLAGS.LR;
    if (p.enc) f |= STATUS.FLAGS.ENC;
    dv.setUint16(20, f, true);
    return b;
  }

  function decodeStatusPayload(bytes) {
    const b = U.newBytes(bytes);
    if (b.length < STATUS.LEN) throw new Error("状态载荷至少 " + STATUS.LEN + " 字节，实际 " + b.length);
    const dv = new DataView(b.buffer, b.byteOffset, b.byteLength);
    const flags = dv.getUint16(20, true);
    return {
      tempC: dv.getInt16(0, true) / 10,
      uptimeS: dv.getUint32(2, true),
      rxBytes: dv.getUint32(6, true),
      txBytes: dv.getUint32(10, true),
      dropOldest: dv.getUint16(14, true),
      txFail: dv.getUint16(16, true),
      canErr: dv.getUint16(18, true),
      flags,
      cfgMode: !!(flags & STATUS.FLAGS.CFG),
      busOff: !!(flags & STATUS.FLAGS.BUS_OFF),
      overflow: !!(flags & STATUS.FLAGS.OVERFLOW),
      lr: !!(flags & STATUS.FLAGS.LR),
      enc: !!(flags & STATUS.FLAGS.ENC)
    };
  }

  /* ============================== 命令集 ============================== */

  const BAUD_RATES = [1200, 2400, 4800, 9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600];
  const CAN_RATES = ["125K", "250K", "500K", "800K", "1M"];

  /* 双端联动：一条命令在 TGT=B 时会怎样作用到对端。
   * symmetric —— 两端一起改（BAUD/CAN/LED/PAIRMODE/TEMPOFF）
   * coop      —— 两端一起改，但延迟 1.5 秒生效 + 60 秒观察窗，失联自动回滚（CH/LR/ENC/ACK）
   * asym      —— 天然两端不同，TGT=B 时只改本端并回 +WARN ASYM:LOCAL（ROUTE/DEST/LOOP）
   * query     —— 只查本端，从不转发（对端数据从心跳来）
   * local     —— 只能改本端，TGT=R 时回 +ERR LOCALONLY
   */
  const SYNC_NAMES = {
    symmetric: "两端一起改",
    coop: "两端一起改，延迟 1.5 s 生效，60 s 收不到对端自动回滚",
    asym: "只改本端（回 +WARN ASYM:LOCAL），要改对端得先 C3+TGT=R",
    query: "只查本端，从不转发；对端数据从心跳里来",
    local: "只能改本端，TGT=R 时回 +ERR LOCALONLY"
  };

  /* kind: action 无参 | param 可查询可设置 | query 只能查（必须带 ?） | key 特殊 */
  const COMMANDS = [
    { name: "EXIT", kind: "action", sync: "local", desc: "退出配置模式，恢复透传", resp: "+OK" },
    { name: "SAVE", kind: "action", sync: "local", desc: "强制落盘并退出（无论有无改动都写一次）", resp: "+OK" },
    { name: "RESET", kind: "action", sync: "local", desc: "立即重启", resp: "+OK REBOOT", reboot: true },
    { name: "FACTORY", kind: "action", sync: "local", desc: "恢复出厂设置并重启（含清配对、重置密钥）", resp: "+OK REBOOT", reboot: true },
    { name: "PAIR", kind: "action", sync: "local", desc: "立即发起配对（等同短按按键）" },
    { name: "UNPAIR", kind: "action", sync: "local", desc: "只清除对端，不自动开始配对" },

    { name: "TGT", kind: "param", sync: "local", options: ["L", "R", "B"], desc: "配置目标：本端 L / 对端 R / 两端 B（默认 B）" },

    { name: "ROLE", kind: "param", sync: "local", options: ["TX", "RX"], desc: "角色，改完自动重启", reboot: true },
    { name: "DEST", kind: "param", sync: "asym", options: ["0x01", "0x02", "0x03", "0x04", "0x06", "0x07"], desc: "接收机输出去向位掩码" },
    { name: "ROUTE", kind: "param", sync: "asym", options: ["SRC", "CFG"], desc: "路由策略：SRC 按来源 / CFG 按 DEST" },
    { name: "LOOP", kind: "param", sync: "asym", options: ["0", "1"], desc: "本地回环，同口原样回送一份" },
    { name: "BAUD", kind: "param", sync: "symmetric", options: BAUD_RATES.map(String), desc: "UART1 波特率，立即生效" },
    { name: "CAN", kind: "param", sync: "symmetric", options: CAN_RATES, desc: "CAN 位速率" },
    { name: "CH", kind: "param", sync: "coop", options: Array.from({ length: 13 }, (_, i) => String(i + 1)), desc: "Wi-Fi 信道 1~13" },
    { name: "LR", kind: "param", sync: "coop", options: ["0", "1"], desc: "长距模式（默认 1）" },
    { name: "ENC", kind: "param", sync: "coop", options: ["0", "1"], desc: "ESP-NOW 加密（默认 1）" },
    { name: "ACK", kind: "param", sync: "coop", options: ["0", "1"], desc: "应用层 ACK + 重传（默认 1）" },
    { name: "PAIRMODE", kind: "param", sync: "symmetric", options: ["1", "2"], desc: "配对方式 1=双方按键 / 2=单方按键" },
    { name: "TEMPOFF", kind: "param", sync: "symmetric", options: null, desc: "温度校准偏置 −10.0~+10.0 °C" },
    { name: "LED", kind: "param", sync: "symmetric", options: null, desc: "彩灯亮度上限 0~255（默认 40）" },

    { name: "KEY", kind: "key", sync: "local", desc: "进门密钥：查询只回长度，设置要 32 位十六进制" },

    { name: "VER", kind: "query", sync: "query", desc: "固件版本" },
    { name: "TEMP", kind: "query", sync: "query", desc: "板温（已含 TEMPOFF）" },
    { name: "STATUS", kind: "query", sync: "query", desc: "单行 key=value 状态，给人看" },
    { name: "JSON", kind: "query", sync: "query", desc: "单行 JSON 状态，给上位机" },
    { name: "HELP", kind: "query", sync: "query", desc: "命令名单" }
  ];

  const CMD_BY_NAME = {};
  for (const c of COMMANDS) CMD_BY_NAME[c.name] = c;

  /* 组一条命令行（不含 \n）
   * ? 规则（手册 §4.1）：动作命令不能带 ?，带了设备回 +ERR BADARG 且不执行。
   */
  function buildCommand(name, value, forceQuery) {
    const n = String(name || "").toUpperCase().replace(/^C3\+/, "");
    if (!n) throw new Error("命令名为空");
    const meta = CMD_BY_NAME[n];
    if (meta && meta.kind === "action" && (forceQuery || value != null)) {
      throw new Error(n + " 是动作命令，不能带 ? 或参数（设备会回 +ERR BADARG 且拒绝执行）");
    }
    if (forceQuery) return "C3+" + n + "?";
    if (value == null || value === "") {
      if (meta && meta.kind === "query") return "C3+" + n + "?";
      if (meta && meta.kind === "param") return "C3+" + n + "?";   // 无参即查询
      return "C3+" + n;
    }
    return "C3+" + n + "=" + String(value);
  }

  /* ============================== 应答解析 ============================== */

  const ERRORS = {
    BADARG: "参数不合法（波特率不在白名单 / CAN 速率写错 / 信道超范围 / LED 超 255 / 温度偏移超 ±10 / 密钥不是 32 位十六进制 / 动作命令带了 ?）",
    CMD: "不是合法命令行（前缀不是 C3+，比如用了 AT+）",
    NODEST: "接收机的 DEST 不能为 0（至少要选一个输出口）",
    NOLINK: "链路模块未就绪（正常启动后不会出现）",
    UNKNOWN: "命令名不认识（拼错，或该命令需要 ? 后缀，如 C3+STATUS?）",
    LOCALONLY: "这条命令只能改本端（TGT=R 时敲了 ROLE / KEY / EXIT 之类，先用 C3+TGT=B 或 =L 调回来）"
  };

  /* +WARN 不是错误：命令已经执行成功，只是附带一条提示，不要重发 */
  const WARNS = {
    "ASYM:LOCAL": "非对称参数只改了本端（TGT=B 时敲了 ROUTE / DEST / LOOP）。参数已经生效；要改对端请 C3+TGT=R。",
    "NOT_RECOMMENDED": "这条设置在当前角色上不推荐，但已经生效。",
    "PEER TIMEOUT": "对端没回应（可能没上电 / 没配对 / 暂时失联）。本端参数已经改了，只是没同步到对端。",
    "PEER NAK": "对端拒绝执行（对端回的是 +ERR）。本端参数已经改了。",
    "ROLLBACK": "射频参数（CH/LR/ENC/ACK）切完 60 秒内一帧都收不到对端，已自动切回原值。检查对端是否支持该参数。"
  };

  /* 这些警告是异步产生的，可能「孤立出现」——前面没有对应的本地命令，
   * 是上一条转发命令的迟到结果（几十毫秒到 60 秒）。 */
  const LATE_WARNS = ["PEER TIMEOUT", "PEER NAK", "ROLLBACK"];

  function warnHint(code) {
    return WARNS[String(code || "").trim().toUpperCase()] || "";
  }

  function isLateWarn(code) {
    return LATE_WARNS.indexOf(String(code || "").trim().toUpperCase()) >= 0;
  }

  /* 一行应答 → 结构化对象
   * { kind:"ok" } | { kind:"reboot" } | { kind:"err", code, text }
   * { kind:"warn", text } | { kind:"kv", key, value } | { kind:"status", fields }
   * { kind:"help", names } | { kind:"json", data } | { kind:"raw", text } | null
   */
  function parseReply(line) {
    const text = String(line == null ? "" : line).replace(/\r$/, "").trim();
    if (!text) return null;

    if (text.charAt(0) === "{") {
      try { return { kind: "json", data: JSON.parse(text), text }; }
      catch (e) { return { kind: "raw", text }; }
    }
    if (text.charAt(0) !== "+") return null;

    const body = text.slice(1);

    if (/^OK(\s+REBOOT)?$/i.test(body)) {
      return /REBOOT/i.test(body) ? { kind: "reboot", text } : { kind: "ok", text };
    }
    if (/^ERR\b/i.test(body)) {
      const rest = body.slice(3).trim();
      const code = (rest.split(/\s+/)[0] || "").toUpperCase();
      return { kind: "err", code, text: rest || code, hint: ERRORS[code] || "" };
    }
    if (/^WARN\b/i.test(body)) {
      const rest = body.slice(4).trim();
      return { kind: "warn", code: rest, text: rest, hint: warnHint(rest), late: isLateWarn(rest) };
    }
    if (/^HELP\b/i.test(body)) {
      return { kind: "help", names: body.slice(4).trim().split(/\s+/).filter(Boolean) };
    }
    if (/^STATUS\b/i.test(body)) {
      /* 新格式带对端段：+STATUS ver=1.0 role=RX ... tgt=B peercfg=1 | peer role=TX ok=1 cfg=1 ...
       * 必须按 | 切成两半分别解析，否则对端的 role/temp 会覆盖本端的。
       * 对端从未上报过心跳时是 "| peer -"（就一个短横线）。
       */
      const bar = body.indexOf("|");
      const localPart = bar >= 0 ? body.slice(0, bar) : body;
      const peerPart = bar >= 0 ? body.slice(bar + 1) : "";

      const grab = (text, out) => {
        const re = /([A-Za-z_][A-Za-z0-9_]*)=("[^"]*"|\S+)/g;
        let m;
        while ((m = re.exec(text))) out[m[1]] = m[2].replace(/^"|"$/g, "");
        return out;
      };
      const fields = grab(localPart, {});

      let peer = null;
      if (peerPart) {
        const p = grab(peerPart.replace(/^\s*peer\b/i, " "), {});
        peer = Object.keys(p).length ? p : null;   // "| peer -" 时得到空对象 → null
      }
      return { kind: "status", fields, peer };
    }
    const eq = body.indexOf("=");
    if (eq > 0) {
      const key = body.slice(0, eq).trim().toUpperCase();
      const value = body.slice(eq + 1).trim();
      const num = Number(value);
      return {
        kind: "kv", key, value,
        num: Number.isFinite(num) && value !== "" ? num : null
      };
    }
    return { kind: "raw", text };
  }

  /* ============================== 行切分 ============================== */

  /* 串口字节流 → 文本行。配置模式下设备的所有应答都是 ASCII 行。
   * 上限 199 字节，与固件一致：超长整行丢弃。
   */
  class LineSplitter {
    constructor(limit) {
      this.limit = limit || 199;
      this.buf = new Uint8Array(0);
      this.overflow = false;
      this.dropped = 0;
    }

    reset() {
      this.buf = new Uint8Array(0);
      this.overflow = false;
    }

    push(bytes) {
      const lines = [];
      const b = U.newBytes(bytes);
      for (let i = 0; i < b.length; i++) {
        const byte = b[i];
        if (byte === 0x0a) {                      // \n
          if (this.overflow) { this.overflow = false; this.dropped++; }
          else {
            const text = U.bytesToText(this.buf);
            lines.push(text.replace(/\r/g, ""));
          }
          this.buf = new Uint8Array(0);
          continue;
        }
        if (this.buf.length >= this.limit) { this.overflow = true; continue; }
        const next = new Uint8Array(this.buf.length + 1);
        next.set(this.buf, 0);
        next[this.buf.length] = byte;
        this.buf = next;
      }
      return lines;
    }
  }

  /* ============================== 状态快照 ============================== */

  /* 把 C3+JSON? 的字段归一化成一个稳定结构，界面只认这个
   *
   * 手册 §6.2 特别提醒：JSON 里字段类型是混的，解析时不能一把梭
   *   cfg / peerok / pcfg            → 布尔 true/false
   *   peercfg / host                 → 字符串 "1"/"0"（历史遗留，不能改）
   *   cnt.* / prx_b / ptx_b ...      → 数字
   *   proute / pcan / tgt / role     → 字符串枚举
   * 并且 peerok=false 时 p* 那一整组「根本不存在」，不是 0。
   */
  function normalizeSnapshot(raw) {
    const d = raw || {};
    const cnt = d.cnt || {};

    /* 字符串 "1"/"0" 与布尔统一成 0/1；缺省时给 null 表示「不知道」 */
    const flag = (v) => (v === undefined || v === null || v === "" ? null : (v === true || v === "1" || v === 1 ? 1 : 0));
    const numOf = (v) => (typeof v === "number" ? v : (v === undefined || v === null ? null : Number(v)));
    /* 布尔字段必须按「字面量」判，不能 !! —— +STATUS 里 cfg=0 是字符串 "0"，
     * 而 !!"0" === true，会把「不在配置模式」误判成「在配置模式」。 */
    const boolOf = (v) => v === true || v === 1 || v === "1" || v === "true" || v === "on";

    /* 对端字段：只有 peerok 为真才认，否则整组当「不知道」 */
    const peerOk = d.peerok === true;
    const p = peerOk ? d : {};
    const peerField = (key, conv) => (p[key] === undefined || p[key] === null ? null : (conv ? conv(p[key]) : p[key]));

    return {
      ver: d.ver || "—",
      role: d.role || "UNSET",
      route: d.route || "SRC",
      dst: typeof d.dst === "number" ? d.dst : parseInt(d.dst, 10) || 0,
      loop: Number(d.loop) ? 1 : 0,
      linked: boolOf(d.linked),
      pairing: boolOf(d.pairing),
      cfg: boolOf(d.cfg),
      peer: d.peer || "",
      rssi: typeof d.rssi === "number" ? d.rssi : null,
      rate: typeof d.rate === "number" ? d.rate : 0,
      temp: typeof d.temp === "number" ? d.temp : null,
      tempOff: typeof d.temp_off === "number" ? d.temp_off : 0,
      lr: Number(d.lr) ? 1 : 0,
      enc: Number(d.enc) ? 1 : 0,
      ack: Number(d.ack) ? 1 : 0,
      ch: typeof d.ch === "number" ? d.ch : null,
      baud: typeof d.baud === "number" ? d.baud : null,
      can: d.canspd || d.can || "—",
      uptime: typeof d.uptime === "number" ? d.uptime : 0,
      canst: d.canst || "—",
      /* 双端联动 */
      tgt: d.tgt || "B",
      host: flag(d.host),          // 本端是否是发号施令的主机
      peercfg: flag(d.peercfg),    // 对端是否也在配置态（本端判定）
      peerok: peerOk,              // 对端心跳是否可信
      pcfg: flag(d.pcfg),          // 对端自报它在配置模式
      /* 对端运行状态（peerok 为假时全是 null） */
      prole: peerField("prole"),
      ptemp: peerField("ptemp", Number),
      puptime: peerField("puptime", Number),
      prx_b: peerField("prx_b", Number),
      ptx_b: peerField("ptx_b", Number),
      pdrop: peerField("pdrop", Number),
      ptxfail: peerField("ptxfail", Number),
      pcanerr: peerField("pcanerr", Number),
      /* 对端配置摘要（老固件不输出这组，同样可能是 null） */
      proute: peerField("proute"),
      pdst: peerField("pdst", Number),
      ploop: peerField("ploop", Number),
      pbaud: peerField("pbaud", Number),
      pcan: peerField("pcan"),
      ppairmode: peerField("ppairmode", Number),
      plr: peerField("plr", Number),
      penc: peerField("penc", Number),
      cnt: {
        drop: Number(cnt.drop) || 0,
        txfail: Number(cnt.txfail) || 0,
        rx: Number(cnt.rx) || 0,
        rxfrm: Number(cnt.rxfrm) || 0,
        nods: Number(cnt.nods) || 0,
        tx: Number(cnt.tx) || 0,
        txb: Number(cnt.txb) || 0,
        rxb: Number(cnt.rxb) || 0,
        canerr: Number(cnt.canerr) || 0
      }
    };
  }

  /* 把 +STATUS 的 key=value（本端段 + 对端段）拼成与 JSON 同构的对象，
   * 这样 applyStatusFields 可以直接交给 normalizeSnapshot。
   *
   * ⚠ 手册 §6.1 的坑：本端段的 rx= / tx= 是「消息条数」，
   *   | peer 段里的 rx= / tx= 是「字节数」，同名不同义。
   */
  function statusToRaw(fields, peer) {
    const f = fields || {};
    /* +STATUS 里所有值都是字符串，必须在这里转成数字 —— normalizeSnapshot 对
     * 「不是 number 就归零」的字段（uptime/rssi/rate/temp/ch/baud/dst）用 typeof 判断，
     * 不透传就会静默变 0，界面显示「运行时间 0 s」「板温 null」。 */
    const num = (v) => {
      if (v === undefined || v === null || v === "") return null;
      const n = Number(v);
      return isFinite(n) ? n : null;
    };
    const flagNum = (v) => {
      if (v === undefined || v === null || v === "") return null;
      const s = String(v).toLowerCase();
      return (s === "1" || s === "true" || s === "on") ? 1 : 0;
    };
    const out = {
      ver: f.ver, role: f.role, route: f.route,
      dst: num(f.dst), loop: flagNum(f.loop), linked: flagNum(f.linked),
      pairing: flagNum(f.pairing), cfg: f.cfg,
      rssi: num(f.rssi), rate: num(f.rate), temp: num(f.temp),
      lr: flagNum(f.lr), enc: flagNum(f.enc), ch: num(f.ch),
      baud: num(f.baud), canspd: f.can, uptime: num(f.up), canst: f.canst,
      tgt: f.tgt, peercfg: flagNum(f.peercfg),
      cnt: {
        tx: num(f.tx), rx: num(f.rx), txfail: num(f.txfail),
        drop: num(f.drop), rxfrm: num(f.rxfrm), nods: num(f.nods), canerr: num(f.canerr)
      }
    };
    if (peer) {
      out.peerok = true;
      out.prole = peer.role;
      out.pcfg = flagNum(peer.cfg);     // STATUS 的 peer cfg= 就是「对端自报在配置模式」
      out.ptemp = num(peer.temp);
      out.puptime = num(peer.up);
      out.prx_b = num(peer.rx);         // 对端段的 rx= 是字节数
      out.ptx_b = num(peer.tx);         // 对端段的 tx= 是字节数
      out.pdrop = num(peer.drop);
      out.ptxfail = num(peer.txfail);
      out.pcanerr = num(peer.canerr);
      out.proute = peer.route;
      out.pdst = num(peer.dst);
      out.ploop = flagNum(peer.loop);
      out.pbaud = num(peer.baud);
      out.pcan = peer.can;
      out.ppairmode = num(peer.pairmode);
      out.plr = flagNum(peer.lr);
      out.penc = flagNum(peer.enc);
    } else {
      out.peerok = false;
    }
    return out;
  }

  /* 端口位掩码 → 名称列表 */
  function maskToNames(mask) {
    return LINK.PORT_BITS.filter((p) => mask & p.bit).map((p) => p.name);
  }

  function maskText(mask) {
    const names = maskToNames(mask);
    return "0x" + (mask & 0xff).toString(16).toUpperCase().padStart(2, "0") +
      (names.length ? " · " + names.join("+") : " · 空");
  }

  /* 彩灯状态（手册 §3.2，优先级从上到下）
   *
   * 速率档位带迟滞，两个方向阈值不同：
   *   无数据 → 低速  ≥ 256 B/s ；低速 → 无数据  < 128 B/s
   *   低速 → 高速  ≥ 15 KB/s ；高速 → 低速    < 12 KB/s
   * 这样链路上零星飘过一帧不会把灯刷成彩色又刷回来。
   * 实现上按「上一档」决定用哪组阈值 —— 传 prevKey 进来即可。
   */
  const LED_STATES = [
    { k: "S5", name: "配置模式", color: "yellow", desc: "黄→绿→蓝，各 400 ms 轮换", test: (d) => d && d.cfg },
    { k: "S0", name: "配对窗口", color: "blue", desc: "蓝色慢呼吸，1.2 s 周期", test: (d) => d && d.pairing },
    { k: "S1", name: "未连接", color: "red", desc: "红闪：500 ms 亮 / 灭", test: (d) => !d || !d.linked },
    /* 下面三档带迟滞，由 rateBand() 统一判定 */
    { k: "S2", name: "无数据", color: "green", desc: "绿色常亮，速率 < 128 B/s（退出门限）" },
    { k: "S3", name: "低速", color: "cyan", desc: "色盘慢转 4 s/圈，256 B/s ~ 15 KB/s" },
    { k: "S4", name: "高速", color: "violet", desc: "色盘快转 0.8 s/圈，≥ 15 KB/s（退出 < 12 KB/s）" }
  ];

  const RATE_BAND = {
    toLow: 256,      // 无数据 → 低速
    fromLow: 128,    // 低速 → 无数据
    toHigh: 15000,   // 低速 → 高速
    fromHigh: 12000  // 高速 → 低速
  };

  /* 按速率与上一档判定彩灯档位（S2/S3/S4） */
  function rateBand(rate, prevKey) {
    const r = Number(rate) || 0;
    if (prevKey === "S4") return r < RATE_BAND.fromHigh ? "S3" : "S4";
    if (prevKey === "S3") {
      if (r < RATE_BAND.fromLow) return "S2";
      if (r >= RATE_BAND.toHigh) return "S4";
      return "S3";
    }
    if (prevKey === "S2") {
      if (r >= RATE_BAND.toHigh) return "S4";     // 极少见，一帧就冲上高速
      return r >= RATE_BAND.toLow ? "S3" : "S2";
    }
    /* 没有上一档（首次判定）：直接按门限 */
    if (r >= RATE_BAND.toHigh) return "S4";
    return r >= RATE_BAND.toLow ? "S3" : "S2";
  }

  /* prevKey 可选：传上一次的档位就会应用迟滞，不传则按门限直接判定 */
  function ledStateOf(snapshot, prevKey) {
    for (const s of LED_STATES.slice(0, 3)) {
      if (s.test(snapshot)) return s;
    }
    const k = rateBand(snapshot ? snapshot.rate : 0, prevKey);
    return LED_STATES.find((s) => s.k === k) || LED_STATES[3];
  }

  /* DEST 位掩码的常用组合 */
  const DEST_PRESETS = [
    { mask: 0x02, name: "只出 UART1" },
    { mask: 0x04, name: "只出 USB" },
    { mask: 0x06, name: "UART1 + USB（默认）" },
    { mask: 0x07, name: "三个口全出" },
    { mask: 0x01, name: "只出 CAN" },
    { mask: 0x03, name: "CAN + UART1" }
  ];

  global.PROTO = {
    /* 进门帧 */
    GATE_MAGIC, GATE_KEY_DEFAULT, GATE_LEN, buildGate, keyFromHex, keyToHex, GateScanner,
    /* 链路帧 */
    LINK, linkTypeName, linkPortName, linkFlagsText,
    encodeLinkFrame, decodeLinkFrame, fragmentLink,
    /* 状态帧 */
    STATUS, encodeStatusPayload, decodeStatusPayload,
    /* 命令 */
    COMMANDS, CMD_BY_NAME, BAUD_RATES, CAN_RATES, buildCommand, parseReply, ERRORS,
    WARNS, warnHint, isLateWarn, LATE_WARNS, SYNC_NAMES,
    /* 行切分 */
    LineSplitter,
    /* 快照 */
    normalizeSnapshot, statusToRaw, maskToNames, maskText,
    /* 灯效 / 掩码 */
    LED_STATES, ledStateOf, rateBand, RATE_BAND, DEST_PRESETS
  };
})(window);
