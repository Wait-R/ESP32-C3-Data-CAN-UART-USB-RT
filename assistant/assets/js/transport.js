/* transport.js — 传输层：Web Serial 串口 + 内置固件模拟器
 *
 * 真实协议（依据《配置模式使用手册》v1.0）：
 *   - 串口上跑两种东西：22 字节二进制「进门帧」和 C3+ ASCII 命令行
 *   - 业务数据是裸字节，串口上**没有**帧头（9 字节头只存在于空口）
 *   - 非配置模式下设备不解析命令，一切输入当业务数据
 */
(function (global) {
  "use strict";

  const U = global.U;
  const PROTO = global.PROTO;

  class BaseTransport {
    constructor() {
      this.kind = "base";
      this.label = "";
      this.state = "closed";
      this.onData = null;
      this.onState = null;
      this.onLog = null;
      this.onDevice = null;
    }
    _emitState(state, detail) {
      this.state = state;
      if (this.onState) this.onState(state, detail || {});
    }
    _emitData(bytes) {
      if (this.onData) this.onData(bytes);
    }
    _emitDevice(dev) {
      if (this.onDevice) this.onDevice(dev);
    }
    _log(dir, text, kind) {
      if (this.onLog) this.onLog({ dir, text, kind: kind || "", t: Date.now() });
    }
    get isOpen() { return this.state === "open"; }
  }

  /* ---------------- Web Serial ---------------- */

  class SerialTransport extends BaseTransport {
    constructor(cfg) {
      super();
      this.kind = "serial";
      this.cfg = Object.assign({
        baudRate: 115200,
        dataBits: 8,
        stopBits: 1,
        parity: "none",
        flowControl: "none",
        bufferSize: 4096
      }, cfg || {});
      this.port = null;
      this.reader = null;
      this.writer = null;
      this._closing = false;
    }

    static supported() {
      return typeof navigator !== "undefined" && "serial" in navigator;
    }

    async open() {
      if (!SerialTransport.supported()) {
        throw new Error("当前浏览器不支持 Web Serial，请用 Chrome / Edge 桌面版，或改用内置模拟器");
      }
      this._closing = false;
      this._emitState("connecting", { label: "等待选择串口" });
      const port = await navigator.serial.requestPort();
      this.port = port;
      this._emitState("connecting", { label: "打开端口" });
      await port.open({
        baudRate: Number(this.cfg.baudRate) || 115200,
        dataBits: Number(this.cfg.dataBits) || 8,
        stopBits: Number(this.cfg.stopBits) || 1,
        parity: this.cfg.parity || "none",
        flowControl: this.cfg.flowControl || "none",
        bufferSize: Number(this.cfg.bufferSize) || 4096
      });
      const info = port.getInfo ? port.getInfo() : {};
      this.label = "CDC 串口 " + (info.usbVendorId
        ? "(" + info.usbVendorId.toString(16) + ":" + (info.usbProductId || 0).toString(16) + ")"
        : "(USB Serial-JTAG)");
      this._emitState("open", { label: this.label, info });
      this._log("sys", "端口已打开 " + this.label + " @ " + this.cfg.baudRate + " 8N1");
      this._readLoop();
    }

    async _readLoop() {
      try {
        this.reader = this.port.readable.getReader();
        while (!this._closing) {
          const { value, done } = await this.reader.read();
          if (done) break;
          if (value && value.length) this._emitData(new Uint8Array(value));
        }
      } catch (e) {
        if (!this._closing) {
          this._log("err", "读串口失败：" + (e && e.message));
          this._emitState("error", { message: e && e.message });
        }
      } finally {
        try { if (this.reader) this.reader.releaseLock(); } catch (e) { }
        this.reader = null;
        if (!this._closing) this._emitState("closed", { reason: "端口读循环结束" });
      }
    }

    async write(bytes) {
      if (!this.port || !this.port.writable) return;
      const data = U.newBytes(bytes);
      this._log("tx", U.toHex(data), "hex");
      try {
        if (!this.writer) this.writer = this.port.writable.getWriter();
        await this.writer.write(data);
      } catch (e) {
        this._log("err", "写串口失败：" + (e && e.message));
      }
    }

    async close() {
      this._closing = true;
      try { if (this.writer) { this.writer.releaseLock(); this.writer = null; } } catch (e) { }
      try { if (this.reader) await this.reader.cancel(); } catch (e) { }
      try { if (this.port) await this.port.close(); } catch (e) { }
      this.port = null;
      this._emitState("closed", { reason: "用户断开" });
    }
  }

  /* ---------------- 内置固件模拟器 ---------------- */

  class SimTransport extends BaseTransport {
    constructor(cfg) {
      super();
      this.kind = "sim";
      this.cfg = Object.assign({
        business: true,      // 是否生成业务数据（用于曲线和日志）
        rateBps: 4000,       // 业务数据目标速率
        tempC: 27.5,
        linked: true
      }, cfg || {});
      this.t0 = 0;
      this.timers = [];
      this.dev = null;
      this.gate = new PROTO.GateScanner();
      this.gateTimer = 0;
      this.lineBuf = new Uint8Array(0);
      this.lineOverflow = false;
      this._rateMark = 0;
      this._rateBytes = 0;
      this.label = "内置模拟器 · v1.0";
    }

    static supported() { return true; }

    _defaults() {
      return {
        role: "UNSET",
        cfg: true,                  // 出厂没有角色 → 自动进配置模式
        cfgLastCmdAt: 0,
        dst: 0x06,
        route: "SRC",
        loop: 0,
        baud: 115200,
        can: "500K",
        ch: 6,
        lr: 1, enc: 1, ack: 1,
        pairmode: 1,
        tgt: "B",                 // 配置目标：L 本端 / R 对端 / B 两端（默认两端）
        host: 1,                  // 本端是发号施令的主机
        peercfg: 0,               // 对端是否也在配置态（本端判定）
        coop: null,               // 射频协同组的在途切换（CH/LR/ENC/ACK）
        key: PROTO.GATE_KEY_DEFAULT.slice(),
        keyFails: 0,
        lockedUntil: 0,
        peer: "",
        linked: this.cfg.linked,
        pairing: false,
        tempC: this.cfg.tempC,
        tempOff: 0,
        led: 40,
        rxB: 0, txB: 0,
        rxMsg: 0, txMsg: 0,
        drop: 0, txfail: 0, canerr: 0,
        rxfrm: 0, nods: 0,
        canst: "running",
        rate: 0,
        rateEwma: 0
      };
    }

    async open() {
      this._emitState("connecting", { label: "启动模拟器" });
      this.dev = this._defaults();
      this.t0 = Date.now();
      await new Promise((r) => setTimeout(r, 160));
      this._emitState("open", { label: this.label });
      this._log("sys", "模拟器已启动：出厂无角色，自动进入配置模式（彩灯 S5）");
      this._startLoops();
      this._emitDevice();
    }

    _startLoops() {
      // 1 Hz 速率估算 + 温度演化 + 配置超时
      this.timers.push(setInterval(() => this._tick1s(), 1000));
      // 业务数据
      if (this.cfg.business) this.timers.push(setInterval(() => this._tickData(), 250));
    }

    _uptimeS() {
      return Math.floor((Date.now() - this.t0) / 1000);
    }

    _tick1s() {
      const d = this.dev;
      if (!d) return;
      // 速率：每秒用 rx/tx 字节增量算
      const total = d.rxB + d.txB;
      const inst = Math.max(0, total - this._rateMark);
      this._rateMark = total;
      d.rate = d.rateEwma = 0.3 * inst + 0.7 * d.rateEwma;
      // 温度：速率越大越热
      const target = 26 + (d.rateEwma / 15000) * 12;
      d.tempC += (target - d.tempC) * 0.15 + (Math.random() - 0.5) * 0.12;
      // 5 分钟无命令自动退出
      if (d.cfg && d.cfgLastCmdAt && Date.now() - d.cfgLastCmdAt > 300000) {
        this._exitCfg("5 分钟无命令，自动退出");
      }
      // 配置模式仍然发心跳，但业务数据暂停（_tickData 里判断）
      this._emitDevice();
    }

    _tickData() {
      const d = this.dev;
      if (!d || d.cfg) return;              // 配置模式下数据通道全暂停
      if (d.role === "UNSET") return;
      if (!d.linked) return;
      const per = Math.max(1, Math.round((this.cfg.rateBps * 0.25) / 60));
      // 生成一段看起来像 CAN/UART 业务的裸字节
      const n = Math.min(24, per);
      const buf = new Uint8Array(n);
      for (let i = 0; i < n; i++) {
        buf[i] = (d.role === "RX" ? 0x80 : 0x40) | (Math.random() * 0x3f) | 0;
      }
      d.rxB += n;
      d.rxMsg += 1;
      this._emitData(buf);
    }

    /* ---- 设备 → 主机 ---- */

    _send(text) {
      const bytes = U.textToBytes(text + "\n");
      this._emitData(bytes);
    }

    _sendOk() { this._send("+OK"); }

    /* 执行成功，但附带一条提示。+WARN 不是错误，命令已经生效（手册 §4.2）。 */
    _sendOkWarn(warnCode) {
      this._send("+OK");
      if (warnCode) this._send("+WARN " + warnCode);
    }

    _err(code) { this._send("+ERR " + code); }

    _emitDevice() {
      const d = this.dev;
      if (!d) return;
      this._emitDeviceSnapshot(this._snapshot());
    }

    /* 对端心跳（手册 §5.5.5）：对端没配对时 peerok=false，p* 那组字段根本不存在。
     * 模拟器默认「没有对端」——除非配对成功，才把对端数据填进来。 */
    _peerPulse() {
      const d = this.dev;
      if (!d || !d.linked || !d.peer) return null;
      return {
        role: d.role === "RX" ? "TX" : "RX",
        ok: 1,
        cfg: d.peercfg ? 1 : 0,
        temp: Math.round((d.tempC + d.tempOff - 0.3) * 10) / 10,
        up: Math.max(0, this._uptimeS() - 10),
        // ⚠ 对端段的 rx/tx 是「字节数」，不是条数（手册 §6.1）
        rx: d.txB,
        tx: d.rxB,
        txfail: 0,
        drop: 0,
        route: d.role === "RX" ? "SRC" : "CFG",
        dst: d.role === "RX" ? 0x03 : d.dst,
        loop: 0,
        baud: d.baud,
        can: d.can,
        lr: d.lr,
        enc: d.enc,
        pairmode: d.pairmode,
        canerr: 0
      };
    }

    _snapshot() {
      const d = this.dev;
      const up = this._uptimeS();
      const p = this._peerPulse();
      const base = {
        ver: "1.0",
        role: d.role,
        route: d.route,
        dst: d.dst,
        loop: d.loop,
        linked: d.linked,
        pairing: d.pairing,
        cfg: d.cfg,
        /* 手册 §6.2：peercfg / host 是字符串 "1"/"0"（历史遗留，不能改），
         * cfg / peerok / pcfg 才是布尔。这里照实输出，让上位机的类型解析也被测到。 */
        peercfg: d.peercfg ? "1" : "0",
        host: d.host ? "1" : "0",
        tgt: d.tgt,
        peer: d.peer,
        rssi: d.linked ? -47 - Math.round(Math.random() * 6) : 0,
        rate: Math.round(d.rateEwma * 10) / 10,
        temp: Math.round((d.tempC + d.tempOff) * 10) / 10,
        temp_off: d.tempOff,
        lr: d.lr, enc: d.enc, ack: d.ack,
        ch: d.ch, baud: d.baud,
        canspd: d.can,
        uptime: up,
        cnt: {
          drop: d.drop, txfail: d.txfail, rx: d.rxMsg, rxfrm: d.rxfrm,
          nods: d.nods, tx: d.txMsg, txb: d.txB, rxb: d.rxB, canerr: d.canerr
        },
        canst: d.canst,
        peerok: !!p,
        pcfg: !!(p && p.cfg)
      };
      if (p) {
        base.prole = p.role;
        base.ptemp = p.temp;
        base.puptime = p.up;
        base.prx_b = p.rx;
        base.ptx_b = p.tx;
        base.pdrop = p.drop;
        base.ptxfail = p.txfail;
        base.pcanerr = p.canerr;
        base.proute = p.route;
        base.pdst = p.dst;
        base.ploop = p.loop;
        base.pbaud = p.baud;
        base.pcan = p.can;
        base.ppairmode = p.pairmode;
        base.plr = p.lr;
        base.penc = p.enc;
      }
      return base;
    }

    _emitDeviceSnapshot(snap) {
      if (this.onDevice) this.onDevice(snap);
    }

    _statusLine() {
      const d = this.dev;
      const s = this._snapshot();
      let line = "+STATUS ver=" + s.ver +
        " role=" + d.role +
        " cfg=" + (d.cfg ? 1 : 0) +
        " linked=" + (d.linked ? 1 : 0) +
        " pairing=" + (d.pairing ? 1 : 0) +
        " rssi=" + s.rssi +
        " rate=" + s.rate.toFixed(1) +
        " temp=" + s.temp.toFixed(1) +
        " lr=" + d.lr + " enc=" + d.enc +
        " ch=" + d.ch + " baud=" + d.baud +
        " can=" + d.can + " canst=" + d.canst +
        " rx=" + s.cnt.rx + " tx=" + s.cnt.tx +
        " txfail=" + s.cnt.txfail +
        " up=" + s.uptime +
        " tgt=" + d.tgt +
        " peercfg=" + (d.peercfg ? 1 : 0);
      /* 对端段：从未上报过心跳时是 "| peer -"（手册 §6.1） */
      const p = this._peerPulse();
      if (!p) {
        line += " | peer -";
      } else {
        line += " | peer role=" + p.role + " ok=1 cfg=" + p.cfg +
          " temp=" + p.temp.toFixed(1) + " up=" + p.up +
          " rx=" + p.rx + " tx=" + p.tx +
          " txfail=" + p.txfail + " drop=" + p.drop +
          " route=" + p.route + " dst=" + p.dst + " loop=" + p.loop +
          " baud=" + p.baud + " can=" + p.can +
          " lr=" + p.lr + " enc=" + p.enc;
      }
      return line;
    }

    /* ---- 主机 → 设备 ---- */

    async write(bytes) {
      const b = U.newBytes(bytes);
      if (!b.length) return;
      // 文本命令行由 app.js 以明文记过日志了，这里只补二进制收发，
      // 否则一条命令会在日志里留下三行（hex + 命令> + 明文）。
      const printable = /^[\x09\x0a\x0d\x20-\x7e]*$/.test(U.bytesToText(b));
      if (!printable) this._log("tx", U.toHex(b), "hex");
      this._feed(b);
    }

    _feed(bytes) {
      const d = this.dev;
      if (!d) return;

      // 锁门期间：所有输入当业务数据
      if (d.lockedUntil && Date.now() < d.lockedUntil) {
        this._asBusiness(bytes);
        return;
      }
      if (d.lockedUntil && Date.now() >= d.lockedUntil) {
        d.lockedUntil = 0;
        d.keyFails = 0;
      }

      // 先做进门帧扫描
      const res = this.gate.push(bytes, d.key);
      if (res.matched) {
        this._enterCfg();
      }
      if (res.failed) {
        d.keyFails += 1;
        if (d.keyFails >= 3) {
          d.lockedUntil = Date.now() + 30000;
          this._log("err", "密钥连续错 3 次，锁门 30 秒");
        }
      }
      if (res.business.length) {
        // 半截进门帧超时后也走这里
        this._handleInput(res.business);
      }
    }

    _asBusiness(bytes) {
      if (this.dev.cfg) {
        // 配置模式下「业务数据」其实是被吞掉或产生错误应答
        this._handleInput(bytes);
        return;
      }
      // 非配置模式：原样透传给对端（模拟器里表现为计数）
      this.dev.txB += bytes.length;
      this.dev.txMsg += 1;
      this.dev.rateEwma += bytes.length;
    }

    _handleInput(bytes) {
      const d = this.dev;
      const buf = U.concatBytes([this.lineBuf, bytes]);
      let start = 0;
      for (let i = 0; i < buf.length; i++) {
        if (buf[i] !== 0x0a) continue;
        const slice = buf.subarray(start, i);
        start = i + 1;
        if (this.lineOverflow) { this.lineOverflow = false; continue; }
        const line = U.bytesToText(slice).replace(/\r/g, "");
        if (line.length) this._execLine(line);
        else { /* 空行不算命令，不刷新计时 */ }
      }
      const rest = buf.subarray(start);
      if (rest.length >= 199) {
        this.lineOverflow = true;
        this.lineBuf = new Uint8Array(0);
      } else {
        this.lineBuf = rest.slice();
      }
      if (!d.cfg) {
        // 非配置模式：不解析命令，字节当业务数据
        d.txB += bytes.length;
      }
    }

    _enterCfg() {
      const d = this.dev;
      d.cfg = true;
      d.cfgLastCmdAt = Date.now();
      d.linked = true;
      this._sendOk();
      this._log("sys", "进门成功：+OK，进入配置模式（彩灯 S5）");
      this._pullPeer();
      this._emitDevice();
    }

    _exitCfg(reason) {
      const d = this.dev;
      if (!d.cfg) return;
      d.cfg = false;
      d.cfgLastCmdAt = 0;
      d.peercfg = 0;          // 退出时对端也恢复透传
      d.host = 0;
      this.lineBuf = new Uint8Array(0);
      this.gate.reset();
      if (reason) this._log("sys", "退出配置模式：" + reason);
      this._emitDevice();
    }

    _execLine(line) {
      const d = this.dev;
      if (!d.cfg) return;                     // 非配置模式零响应

      const text = line.trim();
      if (!text) return;                      // 空行不刷新计时
      if (text.length > 199) return;

      d.cfgLastCmdAt = Date.now();            // 合法命令行（含执行失败的）都刷新

      if (!/^c3\+/i.test(text)) {
        this._err("CMD");
        return;
      }

      const body = text.slice(3);
      const eq = body.indexOf("=");
      const rawName = eq >= 0 ? body.slice(0, eq) : body;
      const value = eq >= 0 ? body.slice(eq + 1).trim() : "";
      const q = rawName.endsWith("?");
      const name = rawName.replace(/\?$/, "").trim().toUpperCase();

      /* 动作命令不能带 ? 或参数（手册 §4.1）：宁可拒绝，也不猜意图。
       * 这几条一旦执行就回不了头（退出、重启、清配对）。 */
      const ACTIONS = ["EXIT", "SAVE", "RESET", "FACTORY", "PAIR", "UNPAIR"];
      if (ACTIONS.indexOf(name) >= 0 && (q || eq >= 0)) {
        this._err("BADARG");
        return;
      }

      /* 仅本端的命令在 TGT=R 时拒绝（手册 §5.5.2 的 LOCALONLY）。
       * TGT 本身不在名单里：它是那个「开关」，若也挡住就没法从 R 调回 B
       * —— 手册 +ERR LOCALONLY 的说明正是「先用 C3+TGT=B 或 =L 调回来」。 */
      const LOCAL_ONLY = ["ROLE", "KEY", "EXIT", "SAVE", "RESET", "FACTORY", "PAIR", "UNPAIR"];
      if (d.tgt === "R" && LOCAL_ONLY.indexOf(name) >= 0) {
        this._err("LOCALONLY");
        return;
      }

      /* 非对称命令在 TGT=B 时只改本端，附加 +WARN ASYM:LOCAL（手册 §5.5.2） */
      const ASYM = ["ROUTE", "LOOP", "DEST"];
      const asymWarn = (d.tgt === "B" && ASYM.indexOf(name) >= 0 && eq >= 0);

      switch (name) {
        case "TGT": {
          if (!value) { this._send("+TGT=" + d.tgt); return; }
          const v = value.trim().toUpperCase();
          if (["L", "R", "B"].indexOf(v) < 0) { this._err("BADARG"); return; }
          d.tgt = v;
          this._sendOk();
          this._emitDevice();
          return;
        }

        case "EXIT": this._exitCfg("收到 C3+EXIT"); this._sendOk(); return;
        case "SAVE": this._exitCfg("收到 C3+SAVE"); this._sendOk(); return;
        case "RESET": this._send("+OK REBOOT"); this._reboot(false); return;
        case "FACTORY": this._send("+OK REBOOT"); this._reboot(true); return;

        case "PAIR": this._pair(); this._sendOk(); return;
        case "UNPAIR":
          d.peer = "";
          d.linked = false;
          d.peercfg = 0;
          this._sendOk();
          this._emitDevice();
          return;

        case "ROLE": {
          if (!value) { this._send("+ROLE=" + d.role); return; }
          const v = value.toUpperCase();
          if (v !== "TX" && v !== "RX") { this._err("BADARG"); return; }
          d.role = v;
          // 联动：DEST 裁剪 + ROUTE 复位
          if (v === "TX") { d.dst &= 0x03; d.route = "SRC"; }
          else { d.route = "CFG"; if (!d.dst) d.dst = 0x06; }
          this._sendOk();
          this._log("sys", "角色改为 " + v + "，自动重启");
          this._emitDevice();
          this._reboot(false, 400);
          return;
        }

        case "DEST": {
          if (!value) { this._send("+DEST=0x" + d.dst.toString(16).toUpperCase().padStart(2, "0")); return; }
          let v = value.trim();
          const n = /^0x/i.test(v) ? parseInt(v.slice(2), 16) : parseInt(v, 10);
          if (!Number.isFinite(n) || n < 0 || n > 7) { this._err("BADARG"); return; }
          let mask = n & 0x07;
          if (d.role !== "RX") mask &= 0x03;       // 发射机没有 USB 数据口
          if (d.role === "RX" && mask === 0) { this._err("NODEST"); return; }
          d.dst = mask;
          this._sendOkWarn(asymWarn ? "ASYM:LOCAL" : null);
          this._emitDevice();
          return;
        }

        case "ROUTE": {
          if (!value) { this._send("+ROUTE=" + d.route); return; }
          const v = value.toUpperCase();
          if (v !== "SRC" && v !== "CFG") { this._err("BADARG"); return; }
          d.route = v;
          this._sendOk();
          if (asymWarn) this._send("+WARN ASYM:LOCAL");
          if (d.role === "TX" && v === "CFG") this._send("+WARN NOT_RECOMMENDED");
          this._emitDevice();
          return;
        }

        case "LOOP": {
          if (!value) { this._send("+LOOP=" + d.loop); return; }
          if (value !== "0" && value !== "1") { this._err("BADARG"); return; }
          d.loop = Number(value);
          this._sendOkWarn(asymWarn ? "ASYM:LOCAL" : null);
          this._emitDevice();
          return;
        }

        case "BAUD": {
          if (!value) { this._send("+BAUD=" + d.baud); return; }
          const n = Number(value);
          if (!PROTO.BAUD_RATES.includes(n)) { this._err("BADARG"); return; }
          d.baud = n;
          this._sendOkWarn(asymWarn ? "ASYM:LOCAL" : null);
          this._emitDevice();
          this._peerLate();
          return;
        }

        case "CAN": {
          if (!value) { this._send("+CAN=" + d.can); return; }
          let v = value.toUpperCase().replace(/\s/g, "");
          const map = { "125000": "125K", "250000": "250K", "500000": "500K", "800000": "800K", "1000000": "1M" };
          if (map[v]) v = map[v];
          if (!PROTO.CAN_RATES.includes(v)) { this._err("BADARG"); return; }
          d.can = v;
          this._sendOkWarn(asymWarn ? "ASYM:LOCAL" : null);
          this._emitDevice();
          this._peerLate();
          return;
        }

        case "CH": {
          if (!value) { this._send("+CH=" + d.ch); return; }
          const n = Number(value);
          if (!Number.isInteger(n) || n < 1 || n > 13) { this._err("BADARG"); return; }
          this._coopSwitch("ch", n);
          return;
        }

        case "LR": case "ENC": case "ACK": {
          const key = name.toLowerCase();
          if (!value) { this._send("+" + name + "=" + d[key]); return; }
          if (value !== "0" && value !== "1") { this._err("BADARG"); return; }
          this._coopSwitch(key, Number(value));
          return;
        }

        case "PAIRMODE": {
          if (!value) { this._send("+PAIRMODE=" + d.pairmode); return; }
          if (value !== "1" && value !== "2") { this._err("BADARG"); return; }
          d.pairmode = Number(value);
          this._sendOk();
          return;
        }

        case "TEMPOFF": {
          if (!value) { this._send("+TEMPOFF=" + d.tempOff.toFixed(1)); return; }
          const n = Number(value);
          if (!Number.isFinite(n) || n < -10 || n > 10) { this._err("BADARG"); return; }
          d.tempOff = Math.round(n * 10) / 10;
          this._sendOk();
          this._emitDevice();
          return;
        }

        case "LED": {
          if (!value) { this._send("+LED=" + d.led); return; }
          const n = Number(value);
          if (!Number.isInteger(n) || n < 0 || n > 255) { this._err("BADARG"); return; }
          d.led = n;
          this._sendOk();
          return;
        }

        case "KEY": {
          if (!value) { this._send("+KEY=len:" + d.key.length); return; }
          try {
            d.key = PROTO.keyFromHex(value);
          } catch (e) {
            this._err("BADARG");
            return;
          }
          this._sendOk();
          this._log("sys", "进门密钥已更新（只存在设备里，不回显）");
          return;
        }

        case "VER":
          if (!q) { this._err("UNKNOWN"); return; }
          this._send("+VER=1.0");
          return;

        case "TEMP":
          if (!q) { this._err("UNKNOWN"); return; }
          this._send("+TEMP=" + (d.tempC + d.tempOff).toFixed(1));
          return;

        case "STATUS":
          if (!q) { this._err("UNKNOWN"); return; }
          this._send(this._statusLine());
          return;

        case "JSON":
          if (!q) { this._err("UNKNOWN"); return; }
          this._send(JSON.stringify(this._snapshot()));
          return;

        case "HELP":
          if (!q) { this._err("UNKNOWN"); return; }
          this._send("+HELP " + PROTO.COMMANDS.map((c) => c.name).join(" "));
          return;

        default:
          this._err("UNKNOWN");
      }
    }

    /* 射频协同组（CH/LR/ENC/ACK）的切换：手册 §5.5.3
     *
     *   命令 → +OK → 延迟 1.5 秒生效 → 开 60 秒观察窗
     *     窗内收到对端任何一帧 → 成功，这时才写 NVS
     *     60 秒一帧没有       → 自动切回原值，回 +WARN ROLLBACK
     *
     * 连续改同一项会合并成一次切换（只保留最后一次的目标值）。
     * 回滚期间不写 NVS —— 保证盘里永远是「上一次确认成功的那套」。
     */
    _coopSwitch(key, value) {
      const d = this.dev;
      d.coop = d.coop || {};
      const pending = d.coop[key];

      /* 已经在观察窗里（值已切过去、还没确认）：新命令要重开一轮切换，
       * 而不是把 value 塞进已经跑完定时器的 entry 里 —— 那样会「回 +OK 但永不生效」。
       * 回滚基准仍然是这一轮之前的值（切过去的那次从没确认过，不该作为基准）。 */
      if (pending && pending.switched) {
        clearTimeout(pending.window);
        pending.timer = 0;
        pending.window = 0;
        d.coop[key] = { from: pending.from, value, at: Date.now(), switched: false, timer: 0, window: 0 };
        this._sendOk();
        this._scheduleCoop(key, d.coop[key]);
        return;
      }

      /* 已有在途切换（还没切）：更新目标值和时间点，合并成一次 */
      if (pending) {
        pending.value = value;
        this._sendOk();
        this._emitDevice();
        return;
      }

      const from = d[key];
      const entry = { from, value, at: Date.now(), switched: false, timer: 0, window: 0 };
      d.coop[key] = entry;
      this._sendOk();
      this._scheduleCoop(key, entry);
    }

    /* 1.5 秒后真正切换 + 开 60 秒观察窗。抽出来是因为「观察窗里再改一次」也要走同一套。 */
    _scheduleCoop(key, entry) {
      entry.timer = setTimeout(() => {
        if (!this.dev || !this.dev.coop || this.dev.coop[key] !== entry) return;
        this.dev[key] = entry.value;
        entry.switched = true;
        this._log("sys", "射频参数 " + key.toUpperCase() + " 已切到 " + entry.value + "，开 60 秒观察窗");
        this._emitDevice();
        this._peerLate();

        /* 60 秒窗口：对端一帧都收不到就回滚。
         * 对端不在线时必定回滚 —— 这正是手册描述的行为。 */
        entry.window = setTimeout(() => {
          if (!this.dev || !this.dev.coop || this.dev.coop[key] !== entry) return;
          if (entry.switched && !this.dev.linked) {
            this.dev[key] = entry.from;
            this._log("sys", "60 秒收不到对端，" + key.toUpperCase() + " 已回滚到 " + entry.from);
            this._send("+WARN ROLLBACK");
            this._emitDevice();
          }
          delete this.dev.coop[key];
        }, 60000);
      }, 1500);
    }

    _pair() {
      const d = this.dev;
      d.pairing = true;
      d.peer = "AA:BB:CC:DD:EE:FF";
      this._log("sys", "配对窗口开启（60 秒）");
      this.timers.push(setTimeout(() => {
        if (!this.dev) return;
        this.dev.pairing = false;
        this.dev.linked = true;
        this._log("sys", "配对成功，链路建立");
        this._emitDevice();
      }, 1600));
    }

    /* 进入配置模式时把对端也拉进来（手册 §5.5）：两端同时停止透传。
     * 对端不在（没配对）时只警告，本端照常可用。 */
    _pullPeer() {
      const d = this.dev;
      if (!d) return;
      if (d.linked) {
        d.peercfg = 1;
        d.host = 1;
        this._log("sys", "已把对端拉进配置态（peercfg=1）");
      } else {
        this._log("sys", "对端不在线，只配置本端；转发类命令会回 +WARN PEER TIMEOUT");
      }
    }

    /* 转发类命令的对端结果：对端不在就发一条「迟到」的警告。
     * 手册 §4.2：这类 +WARN 可能孤立出现，前面不对应任何刚敲的命令。 */
    _peerLate() {
      const d = this.dev;
      if (!d || d.tgt === "L") return;
      if (d.tgt === "R" && !d.linked) { this._send("+WARN PEER TIMEOUT"); return; }
      if (d.tgt === "B" && !d.linked) this._send("+WARN PEER TIMEOUT");
    }

    _reboot(factory, delay) {
      const run = () => {
        if (!this.dev) return;
        const keepRole = factory ? "UNSET" : this.dev.role;
        const prevKey = this.dev.key;
        this.dev = this._defaults();
        this.dev.role = keepRole;
        this.dev.cfg = factory || keepRole === "UNSET";
        this.t0 = Date.now();
        if (!factory) this.dev.key = prevKey;
        this._rateMark = 0;
        this._log("sys", factory ? "已恢复出厂设置并重启" : "设备已重启");
        this._emitDevice();
      };
      this.timers.push(setTimeout(run, delay || 120));
    }

    async close() {
      this.timers.forEach((t) => { clearInterval(t); clearTimeout(t); });
      this.timers = [];
      this.dev = null;
      this._emitState("closed", { reason: "模拟器停止" });
    }
  }

  global.Transport = { SerialTransport, SimTransport, BaseTransport };
})(window);
