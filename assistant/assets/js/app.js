/* app.js — C3Link 调试助手主程序
 *
 * 真实协议（《配置模式使用手册》v1.0）：
 *   - 进门：22 字节二进制帧（6 魔数 + 16 密钥），成功回一行 +OK，失败零响应
 *   - 命令：C3+ 前缀 ASCII 行，\n 结尾，回复 +OK / +ERR <码> / +<键>=<值> / 一行 JSON
 *   - 非配置模式：设备完全不解析命令，零响应
 *   - 链路帧（9 字节头）只存在于空口，串口上看不到
 */
(function (global) {
  "use strict";

  const U = global.U;
  const PROTO = global.PROTO;
  const Charts = global.Charts;
  const Transport = global.Transport;

  /* ============================== 状态 ============================== */

  const state = {
    kind: "sim",
    conn: "closed",            // closed | connecting | open
    transport: null,
    entered: false,            // 是否在配置模式
    locked: false,             // 密钥错 3 次锁门 30 s
    snapshot: null,            // PROTO.normalizeSnapshot 的产物
    history: [],               // [{t, snapshot}]
    log: [],                   // {t, dir, text, kind}
    events: [],                // {t, kind, text}
    rxRaw: [],                 // 非配置模式收到的业务字节（保留最近 200 条）
    series: { rate: [], temp: [], rssi: [], ptemp: [], prate: [] },
    peerRateMark: null,        // 算对端速率的上一拍 {t, total}
    counters: { txB: 0, rxB: 0 },
    pollTimer: 0,
    polling: false,
    lastReply: null,
    keyHex: PROTO.keyToHex(PROTO.GATE_KEY_DEFAULT),
    simOpts: { business: true, rateBps: 4000 }
  };

  const bus = {
    map: new Map(),
    on(name, fn) {
      if (!this.map.has(name)) this.map.set(name, new Set());
      this.map.get(name).add(fn);
      return () => this.map.get(name).delete(fn);
    },
    emit(name, payload) {
      const set = this.map.get(name);
      if (set) for (const fn of Array.from(set)) { try { fn(payload); } catch (e) { console.error(e); } }
    }
  };

  const MAX_LOG = 4000;
  const MAX_EVENTS = 300;

  /* ============================== 日志 ============================== */

  function addLog(dir, text, kind) {
    const entry = { t: Date.now(), dir, text: String(text), kind: kind || "" };
    state.log.push(entry);
    if (state.log.length > MAX_LOG) state.log.splice(0, state.log.length - MAX_LOG);
    bus.emit("log", entry);
    return entry;
  }

  function addEvent(kind, text) {
    state.events.push({ t: Date.now(), kind, text });
    if (state.events.length > MAX_EVENTS) state.events.shift();
    bus.emit("event");
  }

  /* ============================== 连接与传输 ============================== */

  function makeTransport() {
    if (state.kind === "sim") {
      return new Transport.SimTransport({
        business: state.simOpts.business,
        rateBps: state.simOpts.rateBps
      });
    }
    return new Transport.SerialTransport({ baudRate: Number(baudRate) || 115200 });
  }

  let baudRate = 115200;

  async function connect() {
    if (state.conn === "open") {
      U.toast("已经连着了。要换连接方式，先断开。", "warn");
      return;
    }
    if (state.conn === "connecting") {
      U.toast("正在连接中，请稍候…", "warn");
      return;
    }
    const t = makeTransport();
    state.transport = t;
    t.onState = onTransportState;
    t.onData = onData;
    t.onLog = (e) => addLog(e.dir === "tx" ? "tx" : e.dir, e.text, e.kind);
    t.onDevice = (snap) => applySnapshot(snap);
    state.conn = "connecting";
    syncChrome();
    try {
      await t.open();
    } catch (e) {
      state.conn = "closed";
      state.transport = null;
      addLog("err", "打开失败：" + (e && e.message));
      U.toast("打开失败：" + (e && e.message), "err");
      syncChrome();
    }
  }

  async function disconnect() {
    stopPolling();
    if (state.transport) {
      try { await state.transport.close(); } catch (e) { }
    }
    state.transport = null;
    state.conn = "closed";
    state.entered = false;
    state.snapshot = null;
    syncChrome();
    bus.emit("device");
  }

  /* 「连接」按钮是开关：没连就连接，连上了就断开。
     之前已连接时点它直接 return，静默无反应，看起来像界面死了。 */
  async function toggleConnect() {
    if (state.conn === "open") return disconnect();
    if (state.conn === "connecting") {
      U.toast("正在连接中，请稍候…", "warn");
      return;
    }
    return connect();
  }

  function onTransportState(s, detail) {
    state.conn = s === "open" ? "open" : (s === "connecting" ? "connecting" : "closed");
    if (s === "open") {
      addEvent("sys", "已连接：" + (detail.label || ""));
      U.toast("已连接", "ok");
    }
    if (s === "closed") {
      stopPolling();
      state.entered = false;
      addEvent("sys", "连接已断开" + (detail.reason ? "：" + detail.reason : ""));
    }
    if (s === "error") {
      addLog("err", "传输错误：" + (detail.message || ""));
    }
    syncChrome();
  }

  /* ============================== 数据接收 ============================== */

  /* 接收侧行切分器。
     注意上限不是 199 —— 那是**命令输入**的限制（设备拒绝超长命令行）。
     设备的**应答**可以很长：C3+JSON? 一行就有 370+ 字节。
     这里放宽到 4 KB，超长行仍会被丢弃以防内存被撑爆。 */
  const splitter = new PROTO.LineSplitter(4096);
  let waiters = [];

  function onData(bytes) {
    const b = U.newBytes(bytes);
    state.counters.rxB += b.length;
    bus.emit("bytes", b);

    const lines = splitter.push(b);
    if (lines.length) {
      for (const line of lines) handleLine(line);
    } else if (!state.entered) {
      // 配置模式下设备只回文本行；非配置模式收到的都是业务数据
      state.rxRaw.push({ t: Date.now(), bytes: b, text: U.bytesToText(b) });
      if (state.rxRaw.length > 200) state.rxRaw.shift();
      bus.emit("raw", b);
    } else {
      bus.emit("raw", b);
    }
  }

  function handleLine(line) {
    const reply = PROTO.parseReply(line);
    if (reply) {
      state.lastReply = reply;
      addLog("rx", line, reply.kind);
      // 注意：这里不按 +OK 直接置 entered —— 那由 sendCommand 按命令名判定，
      // 否则 C3+EXIT 成功回的那条 +OK 会把状态又拨回「已进门」。
      if (reply.kind === "ok" || reply.kind === "reboot") {
        state.locked = false;
      }
      if (reply.kind === "err") {
        if (reply.code === "UNKNOWN" && !state.entered) {
          // 不该发生：非配置模式设备零响应
        }
      }
      if (reply.kind === "json") {
        applySnapshot(reply.data);
      }
      if (reply.kind === "status") {
        applyStatusFields(reply.fields, reply.peer);
      }
      if (reply.kind === "warn") {
        addEvent(reply.late ? "warn" : "sys",
          "设备提示 +WARN " + reply.code + "（命令已生效，不是错误）" +
          (reply.hint ? "：" + reply.hint : ""));
        // 迟到的 +WARN 不属于任何在途命令，不能让它把等待者唤走
        if (reply.late) { bus.emit("reply", reply); return; }
      }
      if (reply.kind === "err" && reply.code === "LOCALONLY") {
        addEvent("warn", "这条命令只能改本端 —— 当前配置目标是「对端」，先用 C3+TGT=L 或 =B 调回来");
      }
      if (reply.kind === "kv" && reply.key === "KEY") {
        addEvent("sys", "密钥长度：" + reply.value);
      }
      bus.emit("reply", reply);
      resolveReply(reply);
      return;
    }
    // 不是应答 → 业务文本
    state.rxRaw.push({ t: Date.now(), bytes: U.textToBytes(line), text: line });
    if (state.rxRaw.length > 200) state.rxRaw.shift();
    addLog("rx", line, "text");
    bus.emit("raw", U.textToBytes(line));
  }

  /* 应答配对：设备是「一问一答」的，但 1 Hz 的 JSON 轮询和用户命令会交错。
     三道防线：
     1) 命令排队（下面 sendCommand 里的 cmdChain）——同一时刻只有一条命令在途；
     2) 每个等待者可选声明期待的类型（accept）；
     3) +ERR CMD 是「野」应答 —— 按手册它只可能来自不以 C3+ 开头的输入，
        而 sendCommand 发出的每一行都以 C3+ 开头。所以收到 +ERR CMD 说明
        配置模式下有裸业务字节被当命令行解析了，这条应答不属于任何命令，
        绝不能让它被下一条真正的命令领走。 */
  function isStrayReply(reply) {
    return reply.kind === "err" && reply.code === "CMD";
  }

  function replyMatches(w, reply) {
    if (isStrayReply(reply)) return false;
    if (!w.accept) return true;                 // 不挑食：任何应答都收
    if (reply.kind === "timeout") return false;
    const list = Array.isArray(w.accept) ? w.accept : [w.accept];
    return list.indexOf(reply.kind) >= 0;
  }

  function resolveReply(reply) {
    if (!waiters.length) return;
    const i = waiters.findIndex((w) => replyMatches(w, reply));
    if (i < 0) return;                          // 没人等这条，就只记日志
    const w = waiters.splice(i, 1)[0];
    clearTimeout(w.timer);
    w.resolve(reply);
  }

  function waitReply(timeoutMs, accept) {
    let waiter = null;
    const promise = new Promise((resolve) => {
      waiter = { resolve, timer: 0, accept: accept || null };
      waiter.timer = setTimeout(() => {
        waiters = waiters.filter((x) => x !== waiter);
        resolve({ kind: "timeout", text: "超时未收到应答（非配置模式下设备零响应）" });
      }, timeoutMs || 1600);
      waiters.push(waiter);
    });
    // 允许调用方在写入失败时撤销这个等待者
    promise.cancel = (reason) => {
      const i = waiters.indexOf(waiter);
      if (i >= 0) {
        clearTimeout(waiter.timer);
        waiters.splice(i, 1);
        waiter.resolve({ kind: "timeout", text: reason || "已取消" });
      }
    };
    return promise;
  }

  /* 命令串行化：链式排队，保证一次只有一条命令在途 */
  let cmdChain = Promise.resolve();
  function enqueue(fn) {
    const run = cmdChain.then(fn, fn);
    cmdChain = run.then(() => { }, () => { });
    return run;
  }

  /* ============================== 发送 ============================== */

  /* 裸业务字节：不经过命令队列，也不认领应答。
     配置模式下设备会把这些字节当命令行解析，吐出 +ERR CMD 之类的应答 ——
     那条应答属于「没人等的」，不能让它被下一条真正的命令领走。 */
  async function writeRaw(bytes) {
    if (!state.transport || state.conn !== "open") {
      U.toast("还没连接设备", "warn");
      throw new Error("未连接");
    }
    await state.transport.write(bytes);
    state.counters.txB += bytes.length;
  }

  async function sendCommand(line, opts) {
    const text = String(line).replace(/\r?\n$/, "");
    const name = text.replace(/^c3\+/i, "").replace(/[=?].*$/, "").toUpperCase();
    return enqueue(async () => {
      if (!state.transport || state.conn !== "open") {
        return { kind: "timeout", text: "未连接设备" };
      }
      addLog("tx", text, "cmd");
      const wait = waitReply(opts && opts.timeout, opts && opts.accept);
      try {
        await writeRaw(U.textToBytes(text + "\n"));
      } catch (e) {
        wait.cancel("写入失败：" + e.message);
      }
      // 关键：占住队列直到应答回来（或超时）。
      // 只串行「写」是不够的 —— 写完就放行的话，下一秒的 JSON 轮询会立刻
      // 再写一条，两条命令同时在途，应答就会错配给先到的那个等待者。
      const reply = await wait;
      // 会话状态按「发的是什么命令」推导，而不是见 +OK 就当已进门 ——
      // C3+EXIT / C3+SAVE 成功也会回 +OK，那时其实已经离开配置模式了。
      if (reply.kind === "ok" || reply.kind === "reboot") {
        if (name === "EXIT" || name === "SAVE") {
          state.entered = false;
          stopPolling();
        } else if (name !== "HELP" && name !== "VER" && name !== "TEMP" && name !== "STATUS" && name !== "JSON") {
          // 非查询命令能执行成功，说明设备当时就在配置模式
          state.entered = true;
        }
      }
      return reply;
    });
  }

  async function sendGate() {
    let key;
    try {
      key = PROTO.keyFromHex(state.keyHex);
    } catch (e) {
      U.toast(e.message, "err");
      throw e;
    }
    const frame = PROTO.buildGate(key);
    addLog("tx", "进门帧 " + U.toHex(frame), "gate");
    addEvent("sys", "发送 22 字节进门帧");
    const wait = waitReply(2500, "ok");
    await writeRaw(frame);
    const reply = await wait;
    if (reply.kind === "ok") {
      state.entered = true;
      state.locked = false;
      addEvent("ok", "进门成功，进入配置模式");
      U.toast("进门成功", "ok");
      startPolling();
    } else if (reply.kind === "timeout") {
      addEvent("err", "进门无响应：密钥错或端口不对（设备故意零响应）");
      U.toast("无响应：密钥错或端口不对", "err");
    }
    syncChrome();
    bus.emit("device");
    return reply;
  }

  /* ============================== 轮询状态 ============================== */

  function startPolling() {
    if (state.pollTimer) return;
    state.polling = true;
    const tick = async () => {
      if (!state.entered || state.conn !== "open") { stopPolling(); return; }
      const before = state.snapshot;
      const r = await sendCommand("C3+JSON?", { timeout: 1200, accept: "json" });
      if (r.kind === "timeout" && !before) {
        // 一次没回不代表失败，继续
      }
    };
    state.pollTimer = setInterval(tick, 1000);
    tick();
  }

  function stopPolling() {
    if (state.pollTimer) clearInterval(state.pollTimer);
    state.pollTimer = 0;
    state.polling = false;
  }

  /* ============================== 设备状态 ============================== */

  function applySnapshot(raw) {
    const snap = PROTO.normalizeSnapshot(raw);
    state.snapshot = snap;
    state.entered = snap.cfg;
    if (snap.cfg) state.locked = false;
    const t = performance.now();
    state.history.push({ t, snapshot: snap });
    if (state.history.length > 600) state.history.shift();

    pushSeries("rate", t, snap.rate);
    pushSeries("temp", t, snap.temp);
    pushSeries("rssi", t, snap.rssi);
    /* 对端数据来自心跳（dev.peerok 为真才有），画进同一张图好对比。
       peerok 为假时 ptemp 是 null，pushSeries 会自己跳过，不会画出假 0。 */
    pushSeries("ptemp", t, snap.ptemp);
    pushSeries("prate", t, snap.peerok ? peerRate(snap) : null);

    bus.emit("device");
    syncChrome();
  }

  /* 对端速率没有直接字段（心跳只给累计字节 prx_b/ptx_b），
     用相邻两次快照的字节差除以时间差算瞬时速率。
     对端掉线期间必须清掉基准，否则它回来那一拍会算出「停机几分钟的字节数
     全堆在 1 秒里」的天文数字。 */
  function peerRate(snap) {
    const now = performance.now();
    const tot = (Number(snap.prx_b) || 0) + (Number(snap.ptx_b) || 0);
    const prev = state.peerRateMark;
    state.peerRateMark = { t: now, total: tot };
    if (!prev) return null;
    const dt = (now - prev.t) / 1000;
    /* 相邻两次超过 5 秒说明中间断过（轮询停了 / 对端失联），这一拍丢弃 */
    if (dt < 0.2 || dt > 5) return null;
    return Math.max(0, (tot - prev.total) / dt);
  }

  /* +STATUS 的 key=value → 与 JSON 同构的快照对象。
   * 对端段（| peer ...）现在由 PROTO.statusToRaw 统一处理 —— 因为两段的
   * rx=/tx= 含义不同（本端是条数，对端是字节数），混在一起解会算错。 */
  function applyStatusFields(f, peer) {
    applySnapshot(PROTO.statusToRaw(f, peer));
  }

  function pushSeries(key, t, v) {
    if (v == null || Number.isNaN(v)) return;
    const arr = state.series[key];
    if (!arr) return;
    arr.push({ t, v });
    if (arr.length > 900) arr.shift();
  }

  /* ============================== 顶栏 / 侧栏同步 ============================== */

  function envLabel() {
    return Transport.SerialTransport.supported() ? "Web Serial 可用" : "无 Web Serial";
  }

  function syncChrome() {
    const direct = U.$("#connectButtonLabel");
    const connectBtn = U.$("#connectButton");
    const disc = U.$("#disconnectButton");
    const linkDot = U.$("#linkState");
    const badge = U.$("#workspaceBadge");
    const secure = U.$("#secureState");

    if (direct) {
      // 连接后主按钮变成「断开」，点了就断开 —— 否则一个写着「已连接」的按钮
      // 点下去毫无反应，人会以为界面卡死了。
      direct.textContent = state.conn === "open" ? "断开" : (state.conn === "connecting" ? "连接中…" : "连接");
    }
    if (connectBtn) {
      connectBtn.disabled = state.conn === "connecting";
      connectBtn.dataset.mode = state.conn === "open" ? "off" : "on";
    }
    if (disc) disc.disabled = state.conn !== "open";

    if (linkDot) {
      const dotState = state.conn !== "open" ? "off" : (state.entered ? "on" : "warn");
      linkDot.dataset.state = dotState;
      linkDot.textContent = state.conn !== "open"
        ? "未连接"
        : (state.entered ? "配置模式" : "透传中");
    }

    if (secure) {
      if (state.conn === "open") {
        secure.dataset.state = state.entered ? "on" : "warn";
        secure.textContent = state.entered ? "配置模式" : "透传模式";
      } else {
        secure.dataset.state = "idle";
        secure.textContent = envLabel();
      }
    }

    if (badge) {
      if (state.conn !== "open") badge.textContent = "未连接";
      else if (state.snapshot) badge.textContent = "v" + state.snapshot.ver + " · " + state.snapshot.role;
      else badge.textContent = state.kind === "sim" ? "内置模拟器" : "串口已打开";
    }

    const openBtn = U.$("#portOpenButton");
    if (openBtn) {
      openBtn.textContent = state.conn === "open" ? "关闭连接" : (state.conn === "connecting" ? "连接中…" : "打开连接");
      openBtn.disabled = state.conn === "connecting";
    }

    bus.emit("chrome");
  }

  function currentLed() {
    if (!state.snapshot) return null;
    return PROTO.ledStateOf(state.snapshot);
  }

  /* 复制 + 反馈。copyText 可能因浏览器权限被拒而失败，
     原先各按钮只 .then() 不 .catch()，失败时静默留下一条 unhandledrejection，
     用户点了复制毫无反应也不知道为什么。统一走这里给出明确提示。 */
  function copyAndToast(text, okText) {
    return U.copyText(text).then(
      () => { U.toast(okText || "已复制", "ok"); return true; },
      (e) => { U.toast("复制失败：" + ((e && e.message) || e), "err"); return false; }
    );
  }

  /* ============================== 页面：概览 ============================== */

  function pageHome(root) {
    const statsHost = U.el("div", { class: "stat-grid" });
    const alertsHost = U.el("div", { class: "stack", style: "gap:.4rem" });
    const routeHost = U.el("div", { class: "port-map" });
    const ledHost = U.el("div", { class: "led-strip" });
    const ledBadge = U.el("span", { class: "badge", text: "—" });
    const eventHost = U.el("div", { class: "console side-console", id: "homeConsole" });
    const quick = U.el("div", { class: "button-row" });
    const peerHost = U.el("div", { class: "stat-grid" });
    const peerBadge = U.el("span", { class: "badge", id: "peerBadge", text: "无对端" });

    const cardStats = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [
          U.el("h3", { text: "设备状态" }),
          U.el("p", { text: "数据来自 C3+JSON? 轮询（1 Hz）。非配置模式下设备零响应，这里会显示占位。" })
        ]),
        U.el("div", { class: "button-row" }, [
          U.el("button", { class: "ghost-button small", text: "读状态", onclick: () => refreshNow() }),
          U.el("button", { class: "ghost-button small", text: "发送进门帧", onclick: () => sendGate().catch(() => { }) })
        ])
      ]),
      statsHost,
      alertsHost
    ]);

    const cardRoute = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [
          U.el("h3", { text: "输出去向（DEST）" }),
          U.el("p", { text: "接收机把链路数据投递到哪几个本地口。位掩码可多选。" })
        ]),
        U.el("span", { class: "badge", id: "destBadge", text: "—" })
      ]),
      routeHost
    ]);

    const cardPeer = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [
          U.el("h3", { text: "对端设备" }),
          U.el("p", { text: "配对后两端会互相拉进配置态，一台电脑就能配两台。数据来自对端心跳（1 秒一次）。" })
        ]),
        peerBadge
      ]),
      peerHost
    ]);

    const cardLed = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [
          U.el("h3", { text: "彩灯状态" }),
          U.el("p", { text: "不用看串口也能判断设备状态。优先级：配置模式 > 配对 > 未连接 > 无数据 > 低速 > 高速" })
        ]),
        ledBadge
      ]),
      ledHost
    ]);

    const cardQuick = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [U.el("div", {}, [U.el("h3", { text: "快捷操作" }), U.el("p", { text: "常用动作一键完成" })])]),
      quick
    ]);

    const cardEvents = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [U.el("h3", { text: "最近事件" }), U.el("p", { text: "连接、进门、配对、错误等关键节点" })]),
        U.el("button", { class: "ghost-button small", text: "清空", onclick: () => { state.events.length = 0; renderEvents(); } })
      ]),
      eventHost
    ]);

    root.append(U.el("div", { class: "split sticky-side" }, [
      U.el("div", { class: "stack" }, [cardStats, cardPeer, cardRoute, cardLed]),
      /* 右列跟随视口 —— 左列（设备状态 + 对端 + 去向 + 彩灯）比右列长得多，
         不吸附的话「快捷操作 / 最近事件」滚上去就看不见了，下面留一大片空白。 */
      U.el("div", { class: "stack side-rail" }, [cardQuick, cardEvents])
    ]));

    /* ---- 渲染 ---- */

    function stat(label, value, foot, tone) {
      return U.el("div", { class: "stat", dataset: tone ? { tone } : null }, [
        U.el("span", { class: "stat-label", text: label }),
        U.el("strong", { class: "stat-value", text: value }),
        foot ? U.el("span", { class: "stat-foot", text: foot }) : null
      ]);
    }

    function renderStats() {
      const s = state.snapshot;
      const nodes = [];
      if (!s) {
        nodes.push(stat("连接", state.conn === "open" ? "已连" : "未连", state.kind === "sim" ? "内置模拟器" : "Web Serial", state.conn === "open" ? "ok" : null));
        nodes.push(stat("配置模式", state.entered ? "已进入" : "未进入", state.entered ? "命令可下发" : "设备零响应"));
        nodes.push(stat("说明", "—", "连接后在配置模式读状态"));
        statsHost.replaceChildren(...nodes);
        alertsHost.replaceChildren(U.el("p", { class: "hint", text: "还没有设备状态。点「发送进门帧」进入配置模式，设备才会应答。" }));
        return;
      }
      nodes.push(stat("角色", s.role, "TX 发射机 / RX 接收机", s.role === "UNSET" ? "warn" : "ok"));
      nodes.push(stat("链路", s.linked ? "已连接" : (s.pairing ? "配对中" : "未连接"), s.peer || "无对端", s.linked ? "ok" : "warn"));
      nodes.push(stat("RSSI", s.rssi == null ? "—" : s.rssi + " dBm", s.rssi != null && s.rssi < -85 ? "低于 −85 不稳" : "信号正常", s.rssi != null && s.rssi < -85 ? "warn" : null));
      nodes.push(stat("速率", U.fmtRate(s.rate), "EWMA，只算业务数据"));
      nodes.push(stat("板温", s.temp == null ? "—" : s.temp.toFixed(1) + " °C", "偏置 " + (s.tempOff > 0 ? "+" : "") + s.tempOff.toFixed(1) + " °C"));
      nodes.push(stat("运行时间", U.fmtDuration(s.uptime * 1000), "开机秒数 " + s.uptime));
      nodes.push(stat("收发消息", s.cnt.rx + " / " + s.cnt.tx, "rx 收 / tx 发"));
      nodes.push(stat("丢包 / 失败", s.cnt.drop + " / " + s.cnt.txfail, "环缓冲丢最旧 / 重传耗尽", (s.cnt.drop || s.cnt.txfail) ? "warn" : null));
      nodes.push(stat("畸形帧", s.cnt.rxfrm, "长度/版本/分片矛盾或重组超时", s.cnt.rxfrm ? "err" : null));
      nodes.push(stat("无去向", s.cnt.nods, "路由策略或 DEST 配错", s.cnt.nods ? "warn" : null));
      nodes.push(stat("CAN", s.canst, "位率 " + s.can, s.canst === "running" ? "ok" : "warn"));
      statsHost.replaceChildren(...nodes);

      /* 告警 */
      const alerts = [];
      const push = (tone, text) => alerts.push(U.el("div", { class: "badge " + tone, text }));
      if (s.cfg) push("warn", "正在配置模式：所有端口透传已暂停，数据会丢");
      if (s.role === "UNSET") push("warn", "角色未设置（UNSET）：设备不会透传任何数据");
      if (!s.linked) push("warn", "链路未建立：检查两台是否同信道 / 同 LR / 已配对");
      if (s.rssi != null && s.rssi < -85) push("err", "RSSI " + s.rssi + " dBm 偏弱：低于 −85 别指望稳定");
      if (s.cnt.txfail > 0) push("warn", "txfail = " + s.cnt.txfail + "：发出去没人确认，偏无线问题");
      if (s.cnt.rxfrm > 0) push("err", "rxfrm = " + s.cnt.rxfrm + "：收到的东西不对劲（版本不符 / 重组超时）");
      if (s.cnt.nods > 0) push("warn", "nods = " + s.cnt.nods + "：找不到去向被丢，路由或 DEST 配错");
      if (s.cnt.drop > 0) push("warn", "drop = " + s.cnt.drop + "：下游太慢，环缓冲满");
      if (s.lr && s.enc) push("ok", "长距 + 加密都在开");

      /* 双端联动（手册 §5.5.5）：
       *   peercfg=1 而 pcfg=false → 本端已拉过对端，还没收到它新的心跳（等 1 秒再看）
       *   pcfg=true 而 peercfg=0 → 对端自己在进门，本端没参与
       */
      if (s.peercfg === 1 && s.pcfg === 0) {
        push("warn", "已把对端拉进配置态，但还没收到它更新的心跳（等 1 秒再看）");
      }
      if (s.pcfg === 1 && s.peercfg === 0) {
        push("warn", "对端自己在进门，本端没有参与，看不到它的配置摘要");
      }

      if (!alerts.length) {
        alertsHost.replaceChildren(U.el("div", { class: "badge ok", text: "一切正常" }));
      } else {
        alertsHost.replaceChildren(U.el("div", { class: "button-row", style: "gap:.35rem" }, alerts));
      }
    }

    /* 对端卡：手册 §5.5.5
     * peerok=false 时 p* 那组字段根本不存在（不是 0），所以每一项都要判 null，
     * 显示「不知道」而不是显示 0 —— 显示 0 会让人误以为对端真配成了 0。 */
    function renderPeer() {
      const s = state.snapshot;
      const unknown = "—";
      if (!s) {
        peerBadge.textContent = "未连接";
        peerBadge.className = "badge";
        peerHost.replaceChildren(U.el("p", { class: "hint", text: "连接设备并进入配置模式后，这里显示对端的角色、温度、收发量和配置摘要。" }));
        return;
      }
      const ok = s.peerok;
      const hasCfg = s.prole != null;    // 老固件不输出配置摘要

      if (!ok) {
        peerBadge.textContent = "无对端心跳";
        peerBadge.className = "badge warn";
      } else if (!hasCfg) {
        peerBadge.textContent = "对端数据不全";
        peerBadge.className = "badge warn";
      } else {
        peerBadge.textContent = "对端在线";
        peerBadge.className = "badge ok";
      }

      const v = (x, unit) => (x == null ? unknown : String(x) + (unit || ""));

      /* 没有对端时不要摆 7 个「—」的格子 —— 那看起来像界面坏了。
         换成一句能行动的说明，把真正重要的两个事实（配对没做 / 没上电）讲清楚。 */
      if (!ok) {
        peerHost.replaceChildren(U.el("div", { class: "peer-empty" }, [
          U.el("strong", { text: "还没有收到对端的心跳" }),
          U.el("p", { text: "本端这台可以用，只是看不到另一台的状态。两台都设了 ROLE 且配对成功后，对端会在 1 秒内自动出现在这里。" }),
          U.el("p", { class: "peer-empty-why", text: "转发类命令（ROUTE / DEST / LOOP）此时会回 +WARN PEER TIMEOUT —— 那条提示不是错误，是「对端没收到」的意思。" })
        ]));
        const notes0 = [];
        if (s.tgt === "R") {
          notes0.push(U.el("p", { class: "hint err-text", text: "当前配置目标是「对端」（TGT=R）：对端不在线，这时候下发的命令无人接收。先用 C3+TGT=L 或 =B 调回来。" }));
        }
        if (notes0.length) peerHost.append(...notes0);
        return;
      }

      const nodes = [];
      nodes.push(stat("对端角色", v(s.prole), ok ? "来自对端心跳" : "没有收到过对端心跳", s.prole === "TX" || s.prole === "RX" ? "ok" : "warn"));
      nodes.push(stat("对端板温", s.ptemp == null ? unknown : s.ptemp.toFixed(1) + " °C", ok ? "已含对端校准偏置" : "未知"));
      nodes.push(stat("对端在线", v(s.puptime, " s"), ok ? "对端开机时长" : "未知"));
      nodes.push(stat("对端收发", s.prx_b == null ? unknown : U.fmtBytes(s.prx_b) + " / " + U.fmtBytes(s.ptx_b),
        "字节数（本端那一栏是消息条数，同名不同义）", (s.ptxfail || 0) ? "warn" : null));
      nodes.push(stat("对端失败", v(s.ptxfail), "发送失败条数", s.ptxfail ? "warn" : null));
      nodes.push(stat("对端丢包", v(s.pdrop), "环缓冲丢最旧", s.pdrop ? "warn" : null));

      /* 配置摘要 */
      const cfgBits = [];
      if (s.proute != null) cfgBits.push("路由 " + s.proute);
      if (s.pdst != null) cfgBits.push("去向 " + PROTO.maskText(s.pdst));
      if (s.ploop != null) cfgBits.push("回环 " + (s.ploop ? "开" : "关"));
      if (s.pbaud != null) cfgBits.push("串口 " + s.pbaud);
      if (s.pcan != null) cfgBits.push("CAN " + s.pcan);
      if (s.plr != null) cfgBits.push("长距 " + (s.plr ? "开" : "关"));
      if (s.penc != null) cfgBits.push("加密 " + (s.penc ? "开" : "关"));
      if (s.ppairmode != null) cfgBits.push("配对方式 " + s.ppairmode);
      nodes.push(stat("对端配置", hasCfg ? (cfgBits.length ? cfgBits.length + " 项" : "—") : unknown,
        hasCfg ? cfgBits.join(" · ") : "对端固件较老，心跳里没有这段摘要"));

      peerHost.replaceChildren(...nodes);

      /* 联动说明 */
      const notes = [];
      if (!ok) {
        notes.push(U.el("p", { class: "hint", text: "对端没上电或没配对。配置照常可用，只是转发类命令会回 +WARN PEER TIMEOUT。" }));
      } else if (s.peercfg === 1 && s.pcfg === 0) {
        notes.push(U.el("p", { class: "hint", text: "本端已拉过对端，但还没收到它更新的心跳 —— 等 1 秒再看。" }));
      } else if (s.pcfg === 1 && s.peercfg === 0) {
        notes.push(U.el("p", { class: "hint", text: "对端自己在进门，本端没参与 —— 只能在主机侧改它。" }));
      }
      if (s.tgt === "R") {
        notes.push(U.el("p", { class: "hint err-text", text: "当前配置目标是「对端」（TGT=R）：ROLE / KEY / EXIT 这类只改本端的命令会被拒绝（+ERR LOCALONLY）。" }));
      }
      if (notes.length) peerHost.append(...notes);
    }

    function renderRoute() {
      const s = state.snapshot;
      const mask = s ? s.dst : 0;
      const badge = U.$("#destBadge");
      if (badge) badge.textContent = s ? PROTO.maskText(mask) : "—";
      routeHost.replaceChildren(...PROTO.LINK.PORT_BITS.map((p) => {
        const on = !!(mask & p.bit);
        return U.el("div", { class: "port-node" + (on ? " on" : "") }, [
          U.el("strong", { text: p.name }),
          U.el("small", { text: "0x" + p.bit.toString(16).toUpperCase().padStart(2, "0") + " · " + p.desc }),
          U.el("span", { class: "badge " + (on ? "ok" : ""), text: on ? "输出" : "关闭" })
        ]);
      }));
    }

    function renderLed() {
      const cur = currentLed();
      ledBadge.textContent = cur ? cur.name : "—";
      ledBadge.className = "badge " + (cur && cur.k === "S5" ? "warn" : cur && cur.k === "S1" ? "err" : "ok");
      ledHost.replaceChildren(...PROTO.LED_STATES.map((s) => {
        const on = cur && cur.k === s.k;
        return U.el("div", { class: "led-chip" + (on ? " on" : ""), dataset: { led: s.color } }, [
          U.el("span", { class: "led-dot" }),
          U.el("strong", { text: s.name }),
          U.el("small", { text: s.desc })
        ]);
      }));
    }

    function renderEvents() {
      if (!state.events.length) {
        eventHost.replaceChildren(U.el("p", { class: "console-empty", text: "还没有事件。连接设备后就会有记录。" }));
        return;
      }
      eventHost.replaceChildren(...state.events.slice(-80).map((e) => {
        const cls = e.kind === "err" ? "err" : e.kind === "ok" ? "rx" : "sys";
        return U.el("div", { class: "console-line" }, [
          U.el("span", { class: "t", text: U.clock(e.t) }),
          U.el("span", { class: cls, text: e.text })
        ]);
      }));
      eventHost.scrollTop = eventHost.scrollHeight;
    }

    function renderQuick() {
      quick.replaceChildren(
        U.el("button", { class: "ghost-button small", text: "进入配置模式", onclick: goCfg }),
        U.el("button", { class: "ghost-button small", text: "读 JSON 状态", onclick: () => refreshNow() }),
        U.el("button", { class: "ghost-button small", text: "配对（C3+PAIR）", onclick: () => cmd("C3+PAIR") }),
        U.el("button", { class: "ghost-button small", text: "退出配置（C3+EXIT）", onclick: () => cmd("C3+EXIT") }),
        U.el("button", { class: "ghost-button small", text: "切到透传测试", onclick: () => go("link") }),
        U.el("button", { class: "ghost-button small", text: "导出本次事件", onclick: () => exportEvents() })
      );
    }

    function goCfg() { go("config"); }

    function refreshNow() {
      if (state.conn !== "open") { U.toast("先连接设备", "warn"); return; }
      sendCommand("C3+JSON?", { timeout: 1500 }).then((r) => {
        if (r.kind === "timeout") U.toast("无应答：不在配置模式？", "warn");
        else U.toast("状态已更新", "ok");
      });
    }

    async function cmd(line) {
      if (state.conn !== "open") { U.toast("先连接设备", "warn"); return; }
      const r = await sendCommand(line);
      if (r.kind === "timeout") U.toast("无应答：" + line, "warn");
      else if (r.kind === "err") U.toast(line + " → +ERR " + r.text, "err");
      else U.toast(line + " → " + (r.text || "OK"), "ok");
    }

    function exportEvents() {
      const text = state.events.map((e) => U.clock(e.t) + "\t" + e.kind + "\t" + e.text).join("\n");
      U.download("c3-events-" + Date.now() + ".txt", text || "(空)");
    }

    renderQuick();
    renderEvents();
    const render = () => { renderStats(); renderPeer(); renderRoute(); renderLed(); };
    render();
    const offs = [bus.on("device", render), bus.on("chrome", render), bus.on("event", renderEvents)];
    const t = setInterval(renderStats, 2000);
    return () => { offs.forEach((f) => f()); clearInterval(t); };
  }

  /* ============================== 页面：配置模式 ============================== */

  function pageConfig(root) {
    /* ---- 进门卡 ---- */
    const keyInput = U.el("input", { type: "text", value: state.keyHex, id: "gateKey", spellcheck: "false" });
    const enterBadge = U.el("span", { class: "badge", id: "cfgStateBadge", text: "未进入" });
    const keyHint = U.el("p", { class: "hint err-text", text: "" });
    keyInput.addEventListener("input", () => {
      keyInput.classList.remove("invalid");
      keyHint.textContent = "";
    });

    const gateCard = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [
          U.el("h3", { text: "进门帧（唯一入口）" }),
          U.el("p", { text: "22 字节二进制：6 字节魔数 21 5A C3 9E 4D B7 + 16 字节密钥。成功回一行 +OK，失败零响应。" })
        ]),
        enterBadge
      ]),
      U.el("div", { class: "grid-2" }, [
        U.el("label", { class: "field" }, [
          U.el("span", { text: "密钥（32 位十六进制 = 16 字节）" }),
          keyInput
        ]),
        U.el("div", { class: "field" }, [
          U.el("span", { text: "操作" }),
          U.el("div", { class: "button-row" }, [
            U.el("button", { class: "primary-button small", text: "发送进门帧", onclick: () => {
              // 密钥非法时只弹提示、输入框照旧留着错内容，用户会反复点 ——
              // 标红输入框把注意力指到真正要改的地方。
              // 注意：校验通过才写 state.keyHex，否则会把非法值记进去，
              // 之后每次进门都失败，用户还找不到原因。
              let key;
              try {
                key = PROTO.keyFromHex(keyInput.value);
                keyInput.classList.remove("invalid");
                keyHint.textContent = "";
              } catch (e) {
                keyInput.classList.add("invalid");
                keyInput.focus();
                keyHint.textContent = e.message;
                U.toast(e.message, "err");
                return;
              }
              state.keyHex = PROTO.keyToHex(key);
              sendGate().catch(() => { });
            } }),
            U.el("button", { class: "ghost-button small", text: "恢复出厂密钥", onclick: () => {
              state.keyHex = PROTO.keyToHex(PROTO.GATE_KEY_DEFAULT);
              keyInput.value = state.keyHex;
              keyInput.classList.remove("invalid");
              keyHint.textContent = "";
            } }),
            U.el("button", { class: "ghost-button small", text: "复制进门帧 HEX", onclick: () => {
              try {
                copyAndToast(U.toHex(PROTO.buildGate(PROTO.keyFromHex(state.keyHex))), "已复制 22 字节 HEX");
              } catch (e) { U.toast(e.message, "err"); }
            } })
          ])
        ])
      ]),
      keyHint,
      U.el("p", { class: "hint", text: "⚠️ 连续错 3 次密钥锁门 30 秒，期间连正确密钥也不认。密钥错时设备故意一个字都不回——没收到 +OK 就是没进去。" })
    ]);

    /* ---- 会话控制 ---- */
    const sessionCard = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [U.el("h3", { text: "会话控制" }), U.el("p", { text: "退出 / 落盘 / 重启 / 出厂 / 配对。多项操作会让设备重启。" })]),
        U.el("span", { class: "badge", id: "sessionBadge", text: "—" })
      ]),
      U.el("div", { class: "button-row" }, [
        btn("C3+EXIT", "退出配置模式", "primary-button small"),
        btn("C3+SAVE", "落盘并退出", "ghost-button small"),
        btn("C3+PAIR", "立即配对", "ghost-button small"),
        btn("C3+UNPAIR", "清除对端", "ghost-button small"),
        btn("C3+RESET", "重启", "ghost-button small"),
        confirmBtn("C3+FACTORY", "恢复出厂", "danger small")
      ]),
      U.el("p", { class: "hint", text: "FACTORY 会清空 NVS、清配对、把进门密钥重置为出厂值。密钥丢了没有后门，只能 erase-flash。" })
    ]);

    /* ---- 配置参数 ----
       这一栏只回答「我要设备怎么工作」。协议命令名（ROLE/DEST/PAIRMODE）、
       位掩码（0x06）、bit0~bit2 这些一律不出现 —— 用户不该为底层细节操心。
       每行固定四段：这是什么 → 选什么 → 现在是什么 → 应用。 */
    const REG = new Map();     // 命令名 -> { setCur(raw) }
    const paramNames = [];

    /* 用户正在改的行不能被后台刷新覆盖 —— 这是本页最容易踩的坑：
       1 Hz 的 C3+JSON? 轮询会把设备当前值推回来，如果无条件写进控件，
       用户刚勾上「长距模式」还没点应用，下一秒就被打回原样，
       看起来像「点了勾自己重新覆盖」，实际上是他自己没机会点应用。
       做法：控件被用户动过（dirty）就只更新「当前值」文字，不碰控件本身；
       应用成功后或用户手动「刷新当前值」时再清 dirty。 */
    const DIRTY = new Set();
    function markDirty(name) { DIRTY.add(name); }
    function clearDirty(name) { DIRTY.delete(name); }

    /* 把控件接上「用户动过」的监听。注意开关类参数的 control 是包着
       checkbox 的 <label>，事件要挂在里面真正的 input 上，所以这里往下找一层。 */
    function controlTargets(control) {
      const out = [control];
      const inner = control && control.querySelectorAll ? control.querySelectorAll("input,select") : [];
      for (const n of inner) if (out.indexOf(n) < 0) out.push(n);
      return out;
    }

    function wireDirty(name, control, onChange) {
      for (const t of controlTargets(control)) {
        t.addEventListener("change", () => { markDirty(name); if (onChange) onChange(); });
        t.addEventListener("input", () => { markDirty(name); if (onChange) onChange(); });
      }
    }

    function maskToText(mask) {
      // 设备回的是 "0x03" 这种字符串，Number() 会得到 NaN，必须先认十六进制
      const n = typeof mask === "string" ? parseInt(mask.replace(/^0x/i, ""), 16) : (Number(mask) || 0);
      const out = [];
      if (n & 0x01) out.push("CAN");
      if (n & 0x02) out.push("串口");
      if (n & 0x04) out.push("USB");
      return out.length ? out.join(" + ") : "全关（收不到数据）";
    }

    function maskNum(mask) {
      return typeof mask === "string" ? parseInt(mask.replace(/^0x/i, ""), 16) : (Number(mask) || 0);
    }

    /* 协同组（CH/LR/ENC/ACK）点应用后 1.5 秒才真正生效（手册 §5.5.3），
       这段时间设备回报的仍是旧值。若不处理，控件会被轮询拉回旧值再跳回新值，
       看起来像「设置了又自己变回去」。做法：记一个「期望值 + 截止时间」，
       期间显示「切换中…」，快照追上期望值就提前结束。 */
    const PENDING = new Map();   // 命令名 -> { value, until }
    const COOP = new Set(["CH", "LR", "ENC", "ACK"]);
    const COOP_MS = 2200;

    function paramRow(opts) {
      const name = opts.name;
      const curVal = U.el("strong", { class: "param-now-value", text: "—" });
      const stateTag = U.el("span", { class: "param-tag", text: "" });
      const btn = U.el("button", { class: "primary-button small", text: "应用" });

      const row = U.el("div", { class: "param-row" }, [
        U.el("div", { class: "param-label" }, [
          U.el("strong", { text: opts.title }),
          U.el("small", { text: opts.desc })
        ]),
        U.el("div", { class: "param-control" }, [opts.control]),
        U.el("div", { class: "param-now" }, [
          U.el("span", { class: "param-now-label", text: "当前" }),
          curVal
        ]),
        U.el("div", { class: "param-act" }, [stateTag, btn])
      ]);
      if (opts.note) row.append(U.el("p", { class: "param-note", text: opts.note }));

      /* 未应用的改动：行加左边框、标签写「未应用」、按钮转强调 */
      function syncDirty() {
        const dirty = DIRTY.has(name);
        row.classList.toggle("dirty", dirty);
        stateTag.textContent = dirty ? "未应用" : "";
        stateTag.className = "param-tag" + (dirty ? " warn" : "");
        btn.classList.toggle("attention", dirty);
        if (typeof syncDirtyBar === "function") syncDirtyBar();
      }

      /* 下发一行。单行「应用」按钮和顶部「全部应用」都走这里，
         避免两条路径行为不一致（之前只有按钮有逻辑，批量就调不到）。 */
      async function commit(silent) {
        const v = opts.value();
        if (v == null || v === "") {
          if (!silent) U.toast("先选一个值", "warn");
          return false;
        }
        if (opts.before && opts.before(v) === false) return false;
        btn.disabled = true;
        try {
          const r = await run("C3+" + name + "=" + v);
          if (r && (r.kind === "ok" || r.kind === "reboot")) {
            /* 应用成功：清掉未应用标记，把期望值挂上（协同组要等 1.5 秒） */
            clearDirty(name);
            if (COOP.has(name)) {
              PENDING.set(name, { value: String(v), until: Date.now() + COOP_MS });
            }
            if (opts.after) opts.after(v);
            if (!silent) {
              U.toast(
                r.kind === "reboot" ? opts.title + " 已提交，设备正在重启…" : opts.title + " 已应用",
                "ok"
              );
            }
            syncDirty();
            renderState();
            return true;
          }
          if (r && r.kind === "err" && !silent) {
            /* 失败保留未应用标记 —— 用户改的值还在控件里，别让他重填 */
            U.toast(opts.title + " 没生效：" + (r.hint || r.code), "err");
          }
          return false;
        } finally { btn.disabled = false; }
      }

      btn.addEventListener("click", () => commit(false));

      wireDirty(name, opts.control, syncDirty);

      REG.set(name, {
        apply: () => commit(true),
        setCur(raw) {
          const pending = PENDING.get(name);
          if (pending) {
            /* 协同组切换中：值对上了就结束等待，否则先按旧值显示但标注切换中 */
            const same = String(raw == null ? "" : raw).toUpperCase() === pending.value.toUpperCase();
            if (same || Date.now() > pending.until) {
              PENDING.delete(name);
            } else {
              curVal.textContent = opts.curText ? opts.curText(raw) : String(raw);
              stateTag.textContent = "切换中";
              stateTag.className = "param-tag busy";
              return;
            }
          }
          /* 关键：用户动过、还没应用的控件，后台刷新绝不覆盖它 */
          if (!DIRTY.has(name) && opts.setCur) opts.setCur(raw);
          curVal.textContent = opts.curText
            ? opts.curText(raw)
            : (raw == null || raw === "" ? "未读到" : String(raw));
          syncDirty();
        }
      });
      paramNames.push(name);
      return row;
    }

    /* 下拉：选项用大白话，协议值藏在 value 里 */
    function selectRow(o) {
      const sel = U.el("select", {}, o.options.map((x) => U.el("option", { value: x.value, text: x.label })));
      return paramRow({
        name: o.name, title: o.title, desc: o.desc, note: o.note,
        control: sel,
        value: () => sel.value,
        setCur: (raw) => {
          const want = String(raw == null ? "" : raw).toUpperCase();
          const hit = Array.from(sel.options).find((x) => String(x.value).toUpperCase() === want);
          if (hit) sel.value = hit.value;
        },
        curText: (raw) => {
          const want = String(raw == null ? "" : raw).toUpperCase();
          const hit = Array.from(sel.options).find((x) => String(x.value).toUpperCase() === want);
          return hit ? hit.text : (raw == null ? "未读到" : String(raw));
        }
      });
    }

    /* 开关：开/关两态，底层发 1/0 */
    function switchRow(o) {
      const box = U.el("input", { type: "checkbox" });
      const control = U.el("label", { class: "checkbox" }, [box, U.el("span", { text: o.onText || "开启" })]);
      return paramRow({
        name: o.name, title: o.title, desc: o.desc, note: o.note,
        control,
        value: () => (box.checked ? "1" : "0"),
        setCur: (raw) => { box.checked = String(raw) === "1"; },
        curText: (raw) => (raw == null || raw === "" ? "未读到" : (String(raw) === "1" ? "开" : "关"))
      });
    }

    /* 数字 */
    function numberRow(o) {
      const inp = U.el("input", { type: "number", min: o.min, max: o.max, step: o.step });
      return paramRow({
        name: o.name, title: o.title, desc: o.desc, note: o.note,
        control: inp,
        value: () => inp.value,
        setCur: (raw) => { inp.value = raw == null ? "" : String(raw).replace(/[^\d.\-+]/g, ""); },
        curText: (raw) => (raw == null || raw === "" ? "未读到" : (o.curText ? o.curText(raw) : String(raw)))
      });
    }

    function group(title, desc, rows) {
      return U.el("div", { class: "param-group" }, [
        U.el("div", { class: "param-group-head" }, [
          U.el("h4", { text: title }),
          desc ? U.el("p", { text: desc }) : null
        ]),
        ...rows
      ]);
    }

    /* 组 0：改谁（双端联动）—— 放在最前面，因为下面每一行的作用范围都由它决定 */
    const tgtHint = U.el("p", { class: "param-note", text: "" });
    const gTgt = group("改哪一台", "配对好的两台会一起进配置态。这里决定下面的「应用」作用到哪一台。", [
      paramRow({
        name: "TGT", title: "配置目标",
        desc: "选了「对端」之后，下面所有「应用」都打到对面那台",
        control: U.el("select", { id: "tgtSel" }, [
          U.el("option", { value: "B", text: "两端一起改（默认）" }),
          U.el("option", { value: "L", text: "只改本端" }),
          U.el("option", { value: "R", text: "只改对端" })
        ]),
        value: () => (U.$("#tgtSel") ? U.$("#tgtSel").value : "B"),
        setCur: (raw) => { const s = U.$("#tgtSel"); if (s && raw) s.value = String(raw).toUpperCase(); },
        curText: (raw) => ({ B: "两端（默认）", L: "只改本端", R: "只改对端" }[String(raw || "").toUpperCase()] || (raw == null ? "未读到" : String(raw))),
        note: "「角色 / 密钥 / 退出 / 恢复出厂」这几条只能改本端，在「只改对端」下会被拒绝（+ERR LOCALONLY）。"
      }),
      tgtHint
    ]);

    /* 组 1：这台设备做什么 */
    const gRole = group("这台设备做什么", "发射机把接到的数据发到空中；接收机把收到的数据送到本地口。", [
      selectRow({
        name: "ROLE", title: "工作角色",
        desc: "发射机：CAN / 串口 / USB 进来的数据发出去",
        options: [
          { value: "TX", label: "发射机 —— 把数据发到空中" },
          { value: "RX", label: "接收机 —— 把收到的数据送到本地口" }
        ],
        note: "改完设备会自动重启一次，约 0.4 秒后重连。发射机上的 USB 口只用于配置，不转发数据。"
      })
    ]);

    /* 组 2：数据从哪些口出来（接收机用） */
    const destCan = U.el("input", { type: "checkbox", id: "destCan" });
    const destUart = U.el("input", { type: "checkbox", id: "destUart", checked: true });
    const destUsb = U.el("input", { type: "checkbox", id: "destUsb", checked: true });
    const destHint = U.el("p", { class: "param-note", text: "" });
    const destMask = () => (destCan.checked ? 0x01 : 0) | (destUart.checked ? 0x02 : 0) | (destUsb.checked ? 0x04 : 0);

    /* 角色不是接收机时，设备会裁掉 USB 位（发射机上 USB 只做配置口）。
       与其让用户勾了没反应，不如直接禁用并说明 —— 这才是开箱即用的行为。 */
    function syncDestAvailability() {
      const s = state.snapshot;
      const isRx = s && s.role === "RX";
      const known = !!s;
      destUsb.disabled = known && !isRx;
      const label = destUsb.closest("label");
      if (label) label.classList.toggle("disabled", known && !isRx);
      destHint.textContent = !known
        ? "读不到设备状态时先按全部可选处理。"
        : (isRx
          ? "接收机：勾选的口都会收到数据。至少要勾一个。"
          : "当前不是接收机，USB 口只用于配置，不会输出数据，所以暂时不能勾。把上面的「工作角色」改成接收机后再来设置。");
    }
    const gDest = group("数据从哪些口出来", "接收机收到数据后，从勾选的口送出去。可以多选。", [
      paramRow({
        name: "DEST", title: "输出口",
        desc: "勾哪个，哪个口就有数据出来",
        control: U.el("div", { class: "check-row" }, [
          U.el("label", { class: "checkbox" }, [destCan, U.el("span", { text: "CAN" })]),
          U.el("label", { class: "checkbox" }, [destUart, U.el("span", { text: "串口 UART1" })]),
          U.el("label", { class: "checkbox" }, [destUsb, U.el("span", { text: "USB" })])
        ]),
    value: () => String(destMask()),
        before: (v) => {
          if (v === "0") { U.toast("至少要选一个输出口，否则收到的数据无处可去", "err"); return false; }
          const s = state.snapshot;
          if (s && s.role !== "RX" && (destMask() & 0x04)) {
            U.toast("当前不是接收机，USB 口不会输出数据", "warn");
          }
          return true;
        },
        setCur: (raw) => {
          const n = maskNum(raw);
          destCan.checked = !!(n & 0x01);
          destUart.checked = !!(n & 0x02);
          destUsb.checked = !!(n & 0x04);
        },
        curText: (raw) => (raw == null || raw === "" ? "未读到" : maskToText(raw)),
        note: "出厂默认「串口 + USB」。只有 CAN 来源的数据能出 CAN 口，串口/USB 来源的数据不能转成 CAN。"
      }),
      destHint
    ]);

    /* 组 3：怎么决定往哪儿送 */
    const gRoute = group("怎么决定往哪儿送", "一般保持默认即可。", [
      selectRow({
        name: "ROUTE", title: "转发方式",
        desc: "从哪个口来的，就按这套规则送出去",
        options: [
          { value: "SRC", label: "按来源原样转发（推荐）" },
          { value: "CFG", label: "按上面勾选的口统一转发" }
        ],
        note: "选「按来源」时，CAN 进来的还是从 CAN 出，串口进来的还是从串口出。"
      }),
      switchRow({
        name: "LOOP", title: "回环自测",
        desc: "把自己发出去的数据再收回来，用来测链路通不通",
        onText: "开启回环",
        note: "开启前需把「转发方式」设为「按勾选的口统一转发」，并确保勾选的口包含数据进来的那个口。"
      })
    ]);

    /* 组 4：无线链路 */
    const gRadio = group("无线链路", "两台设备之间通信的参数。成对使用时，两台的设置要一致。", [
      selectRow({
        name: "CH", title: "信道",
        desc: "两台设备必须在同一个信道",
        options: Array.from({ length: 13 }, (_, i) => ({ value: String(i + 1), label: "信道 " + (i + 1) })),
        note: "2.4 GHz 共有 13 个信道，默认 6。两台的设置必须完全一致，否则收不到对方。"
      }),
      switchRow({
        name: "LR", title: "长距模式",
        desc: "牺牲速度换距离，适合空旷远距离",
        onText: "开启长距",
        note: "两台必须都开或都关。开启后速率会明显下降。"
      }),
      switchRow({
        name: "ENC", title: "空中加密",
        desc: "ESP-NOW 数据在空中加密传输",
        onText: "开启加密",
        note: "两台必须一致。开启后每帧多几个字节开销。"
      }),
      switchRow({
        name: "ACK", title: "可靠重传",
        desc: "对方没收到就自动重发",
        onText: "开启重传",
        note: "建议保持开启。关掉后丢一帧就永久少一帧，且无法察觉。"
      })
    ]);

    /* 组 5：本地口的速率 */
    const gPort = group("本地口的速率", "串口和 CAN 的通信速率，要和接在对面那台设备对上。", [
      selectRow({
        name: "BAUD", title: "串口波特率",
        desc: "UART1 的通信速率",
        options: PROTO.BAUD_RATES.map((b) => ({ value: String(b), label: b + " bps" })),
        note: "改完立即生效。上位机 / 你的串口工具也要改成一样，否则是乱码。"
      }),
      selectRow({
        name: "CAN", title: "CAN 速率",
        desc: "CAN 总线的位速率",
        options: PROTO.CAN_RATES.map((c) => ({ value: c, label: c + " bps" })),
        note: "要和 CAN 总线上的其它节点一致。总线上有报文时切换，当前那一帧会丢。"
      })
    ]);

    /* 组 6：其它 */
    const gMisc = group("其它", "", [
      selectRow({
        name: "PAIRMODE", title: "配对方式",
        desc: "按下按键配对时，需要几台设备配合",
        options: [
          { value: "1", label: "双方都按键（更安全）" },
          { value: "2", label: "只有一台按键（更方便）" }
        ]
      }),
      numberRow({
        name: "TEMPOFF", title: "温度校准",
        desc: "板温读数偏高或偏低时，在这里补一个偏差",
        min: -10, max: 10, step: 0.1,
        curText: (v) => (Number(v) > 0 ? "+" : "") + Number(v).toFixed(1) + " °C",
        note: "例如实测 25 °C 而界面显示 27 °C，就填 −2.0。范围 −10.0 ~ +10.0 °C。"
      }),
      numberRow({
        name: "LED", title: "彩灯亮度",
        desc: "板载 WS2812B 的亮度上限",
        min: 0, max: 255, step: 1,
        curText: (v) => String(v) + " / 255",
        note: "0 = 熄灭，40 是出厂值。夜里嫌刺眼可以调低。"
      })
    ]);

    /* 待应用汇总条：用户在多个组里改了东西时，光靠行内标记不够醒目，
       在参数卡顶部给一条横幅 + 一个「全部应用」，避免改完忘了点。 */
    const dirtyBar = U.el("div", { class: "dirty-bar" });
    const dirtyText = U.el("span", { class: "dirty-text", text: "" });
    const applyAllBtn = U.el("button", { class: "primary-button small", text: "全部应用", onclick: () => applyAll() });
    const revertBtn = U.el("button", { class: "ghost-button small", text: "放弃改动", onclick: () => queryAll() });
    dirtyBar.append(U.el("span", { class: "dirty-icon", text: "✎" }), dirtyText, U.el("div", { class: "dirty-actions" }, [applyAllBtn, revertBtn]));
    dirtyBar.hidden = true;

    const paramCard = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [
          U.el("h3", { text: "配置参数" }),
          U.el("p", { text: "改成你要的值，点该行的「应用」下发。勾选框/下拉改完会标黄提示未应用。" })
        ]),
        U.el("button", { class: "ghost-button small", text: "刷新当前值", onclick: () => queryAll() })
      ]),
      dirtyBar,
      U.el("div", { class: "param-groups" }, [gTgt, gRole, gDest, gRoute, gRadio, gPort, gMisc])
    ]);

    /* 汇总条随 dirty 变化刷新 —— 每次 REG 的 setCur / 用户操作都会触发 */
    function syncDirtyBar() {
      const n = DIRTY.size;
      dirtyBar.hidden = n === 0;
      if (!n) return;
      const names = Array.from(DIRTY).map((k) => {
        const meta = PROTO.CMD_BY_NAME[k];
        return meta ? k : k;
      });
      dirtyText.textContent = "有 " + n + " 项改动还没下发（" + names.join("、") + "）";
    }

    /* 批量应用：按 paramNames 顺序逐条下发，单项失败不阻断后面的 —— 
       用户可能一次改了好几项，不该因为其中一项非法就全部作废。 */
    async function applyAll() {
      const todo = paramNames.filter((n) => DIRTY.has(n));
      if (!todo.length) { U.toast("没有待应用的改动", "warn"); return; }
      const set = new Set(todo);
      let ok = 0, fail = 0;
      applyAllBtn.disabled = true;
      try {
        for (const name of paramNames) {
          if (!set.has(name)) continue;
          const reg = REG.get(name);
          if (!reg || !reg.apply) continue;
          const r = await reg.apply();
          if (r) ok++; else fail++;
          syncDirtyBar();
        }
      } finally { applyAllBtn.disabled = false; }
      syncDirtyBar();
      if (fail) U.toast("批量应用：" + ok + " 项成功，" + fail + " 项失败（见下方标黄的行）", "warn");
      else U.toast("批量应用：" + ok + " 项全部成功", "ok");
    }

    /* ---- 密钥卡 ---- */
    const newKeyInput = U.el("input", { type: "text", id: "newKey", placeholder: "32 位十六进制，例如 a1b2c3d4e5f60718293a4b5c6d7e8f90", spellcheck: "false" });
    const keyCard = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [U.el("h3", { text: "改进门密钥" }), U.el("p", { text: "改完立即生效，下次进门必须用新密钥。设备永不回显密钥本身。" })])
      ]),
      U.el("div", { class: "grid-2" }, [
        U.el("label", { class: "field" }, [U.el("span", { text: "新密钥" }), newKeyInput]),
        U.el("div", { class: "field" }, [
          U.el("span", { text: "操作" }),
          U.el("div", { class: "button-row" }, [
            U.el("button", { class: "ghost-button small", text: "查询长度", onclick: () => run("C3+KEY?") }),
            U.el("button", { class: "danger small", text: "下发新密钥", onclick: () => setKey() })
          ])
        ])
      ]),
      U.el("p", { class: "hint", text: "🔴 密钥丢了没有后门，只能 idf.py erase-flash 整片擦除。量产建议每台一个独立密钥并记进台账。" })
    ]);

    /* ---- 控制台 ---- */
    const consoleEl = U.el("div", { class: "console tall", id: "cfgConsole" });
    const cmdInput = U.el("input", { type: "text", placeholder: "直接输命令行，例如 C3+STATUS? 或 C3+DEST=0x06", style: "flex:1" });
    const consoleCard = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [U.el("h3", { text: "命令行控制台" }), U.el("p", { text: "前缀 C3+，\\n 结尾；带参数的命令 ? 可省，纯查询命令必须带 ?" })]),
        U.el("div", { class: "button-row" }, [
          U.el("button", { class: "ghost-button small", text: "复制全部", onclick: () => copyAndToast(consoleText()) }),
          U.el("button", { class: "ghost-button small", text: "清屏", onclick: () => consoleEl.replaceChildren() })
        ])
      ]),
      consoleEl,
      U.el("div", { class: "send-row" }, [
        cmdInput,
        U.el("button", { class: "primary-button", text: "发送", onclick: () => sendManual() })
      ])
    ]);

    root.append(U.el("div", { class: "split sticky-side" }, [
      U.el("div", { class: "stack" }, [gateCard, sessionCard, paramCard, keyCard]),
      U.el("div", { class: "stack side-rail" }, [consoleCard])
    ]));

    /* ---- 逻辑 ---- */

    function btn(line, label, cls) {
      return U.el("button", { class: cls || "ghost-button small", text: label, onclick: () => run(line) });
    }

    function confirmBtn(line, label, cls) {
      return U.el("button", { class: cls || "danger small", text: label, onclick: () => {
        if (!confirm(label + "？这会清空 NVS 并重启设备。")) return;
        run(line);
      } });
    }

    function consoleText() {
      return Array.from(consoleEl.childNodes).map((n) => n.textContent).join("\n");
    }

    function logLine(dir, text, cls) {
      const node = U.el("div", { class: "console-line" }, [
        U.el("span", { class: "t", text: U.clock() }),
        U.el("span", { class: cls || dir, text: text })
      ]);
      consoleEl.append(node);
      while (consoleEl.childNodes.length > 500) consoleEl.firstChild.remove();
      consoleEl.scrollTop = consoleEl.scrollHeight;
    }

    async function run(line) {
      if (state.conn !== "open") { U.toast("先连接设备", "warn"); return null; }
      logLine("tx", "› " + line, "tx");
      const r = await sendCommand(line, { timeout: 2000 });
      if (r.kind === "timeout") {
        logLine("err", "‹ 超时无应答（不在配置模式？设备会零响应）", "err");
      } else {
        logLine("rx", "‹ " + r.text, r.kind === "err" ? "err" : "rx");
        if (r.kind === "err" && r.hint) logLine("sys", "  " + r.hint, "sys");
        if (r.kind === "err" && r.code === "UNKNOWN" && !state.entered) {
          logLine("sys", "  提示：非配置模式下设备不解析命令，先发进门帧。", "sys");
        }
      }
      renderState();
      return r;
    }

    async function setKey() {
      const v = newKeyInput.value.trim();
      try { PROTO.keyFromHex(v); } catch (e) { U.toast(e.message, "err"); return; }
      const r = await run("C3+KEY=" + v);
      if (r && r.kind === "ok") {
        state.keyHex = v;
        keyInput.value = v;
        newKeyInput.value = "";
        U.toast("密钥已更新，下次进门用新密钥", "ok");
      }
    }

    function sendManual() {
      const v = cmdInput.value.trim();
      if (!v) return;
      cmdInput.value = "";
      run(v.startsWith("C3+") || /^c3\+/i.test(v) ? v : "C3+" + v);
    }

    cmdInput.addEventListener("keydown", (e) => { if (e.key === "Enter") sendManual(); });

    async function queryAll() {
      /* 手动刷新 = 用户明确表示「以设备为准」，所以先清掉所有未应用标记，
         否则被 dirty 保护挡住的控件会表现得像刷新没生效。 */
      const dirtyBefore = DIRTY.size;
      DIRTY.clear();
      let ok = 0, fail = 0;
      for (const name of paramNames) {
        const r = await sendCommand("C3+" + name + "?");
        if (r.kind === "kv") { setCur(name, r.value); ok++; }
        else { setCur(name, null); fail++; }
      }
      U.toast(
        dirtyBefore
          ? "已按设备当前值刷新（" + dirtyBefore + " 项未应用的改动被丢弃）"
          : "当前值已刷新（" + ok + " 项）",
        fail ? "warn" : "ok"
      );
    }

    function setCur(name, value) {
      const reg = REG.get(name);
      if (reg) reg.setCur(value == null ? null : String(value));
    }

    function renderState() {
      syncDestAvailability();
      enterBadge.textContent = state.entered ? "已进入" : (state.locked ? "已锁门" : "未进入");
      enterBadge.className = "badge " + (state.entered ? "ok" : state.locked ? "err" : "");

      const sb = U.$("#sessionBadge");
      if (sb) {
        const s = state.snapshot;
        sb.textContent = s ? "角色 " + s.role + " · 链路 " + (s.linked ? "通" : "断") : "—";
      }

      const s = state.snapshot;
      if (s) {
        setCur("TGT", s.tgt);
        setCur("ROLE", s.role);
        setCur("DEST", String(s.dst));        setCur("ROUTE", s.route);
        setCur("LOOP", String(s.loop));
        setCur("BAUD", String(s.baud));
        setCur("CAN", s.can);
        setCur("CH", String(s.ch));
        setCur("LR", String(s.lr));
        setCur("ENC", String(s.enc));
        setCur("ACK", String(s.ack));
        setCur("TEMPOFF", s.tempOff.toFixed(1));
      }

      /* 配置目标的实时提示 —— 选「只改对端」时后面每一行的作用范围都变了 */
      const tgt = (s && s.tgt) || "B";
      const peerOk = !!(s && s.peerok);
      if (tgt === "R") {
        tgtHint.className = "param-note err-text";
        tgtHint.textContent = peerOk
          ? "现在「应用」只会打到对端。注意：角色 / 密钥 / 退出 / 恢复出厂只能改本端，在这个模式下会被拒绝。"
          : "现在是「只改对端」，但还没收到对端心跳 —— 命令会回 +WARN PEER TIMEOUT，本端参数照样会改。";
      } else if (tgt === "L") {
        tgtHint.className = "param-note";
        tgtHint.textContent = "现在「应用」只改本端，对端不受影响。";
      } else {
        tgtHint.className = "param-note";
        tgtHint.textContent = peerOk
          ? "两端一起改。「转发方式 / 输出口 / 回环」这三项天然两端不同，会只改本端并提示 +WARN ASYM:LOCAL。"
          : "两端一起改，但还没收到对端心跳 —— 对端那部分不会生效，会回 +WARN PEER TIMEOUT。";
      }

      if (state.entered) {
        keyHint.textContent = "✓ 已在配置模式：设备正在等待命令，5 分钟无命令会自动退出。";
      } else if (state.conn === "open") {
        keyHint.textContent = "尚未进入配置模式。设备不解析任何命令，所有输入都当业务数据透传。";
      } else {
        keyHint.textContent = "还没连接。用左侧「连接参数」打开串口或启动模拟器。";
      }
    }

    renderState();
    logLine("sys", "配置模式就绪。先「发送进门帧」，成功后 +OK。", "sys");
    const offs = [bus.on("device", renderState), bus.on("chrome", renderState)];
    return () => offs.forEach((f) => f());
  }

  /* ============================== 页面：透传测试 ============================== */

  function pageLink(root) {
    const mode = U.el("select", { id: "rawMode" }, [
      U.el("option", { value: "text", text: "文本（UTF-8）" }),
      U.el("option", { value: "hex", text: "HEX 字节" })
    ]);
    const payload = U.el("textarea", { rows: 5, placeholder: "要发出去的原始字节" });
    payload.value = "HELLO ESP-NOW";

    const sendCard = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [
          U.el("h3", { text: "发送原始字节" }),
          U.el("p", { text: "串口上是裸字节，没有帧头。链路帧的 9 字节头只存在于空口。" })
        ]),
        U.el("span", { class: "badge", id: "passthruBadge", text: "—" })
      ]),
      U.el("div", { class: "grid-2" }, [
        U.el("label", { class: "field" }, [U.el("span", { text: "编码" }), mode]),
        U.el("div", { class: "field" }, [U.el("span", { text: "提示" }), U.el("p", { class: "hint", text: "配置模式下数据通道全暂停，发出去的数据会被吞掉或当命令解析。" })])
      ]),
      U.el("label", { class: "field" }, [U.el("span", { text: "内容" }), payload]),
      U.el("div", { class: "button-row" }, [
        U.el("button", { class: "primary-button", text: "发送", onclick: () => doSend() }),
        U.el("button", { class: "ghost-button small", text: "连发 10 次", onclick: () => burst(10) }),
        U.el("button", { class: "ghost-button small", text: "发 1KB 随机", onclick: () => random1k() }),
        U.el("button", { class: "ghost-button small", text: "清空接收区", onclick: () => rxHost.replaceChildren() })
      ])
    ]);

    const rxHost = U.el("div", { class: "console tall", id: "rxConsole" });
    const rxCard = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [U.el("h3", { text: "收到" }), U.el("p", { text: "非配置模式下设备只透传业务数据；配置模式下这里是命令应答" })]),
        U.el("span", { class: "badge", id: "rxCountBadge", text: "0 条" })
      ]),
      rxHost
    ]);

    const loopCard = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [U.el("div", {}, [U.el("h3", { text: "本地回环自测" }), U.el("p", { text: "不接对端也能验证「切帧 → 环缓冲 → 路由 → 输出」" })])]),
      U.el("ol", { class: "hint", style: "margin:0;padding-left:1.2rem;line-height:1.9" }, [
        U.el("li", { text: "进门：C3+CFG:ESP32C3-2026 之前要先发 22 字节进门帧" }),
        U.el("li", { text: "C3+ROUTE=CFG（回环只在 CFG 策略下生效）" }),
        U.el("li", { text: "C3+DEST=0x06（掩码里要包含数据自己的来源口）" }),
        U.el("li", { text: "C3+LOOP=1" }),
        U.el("li", { text: "C3+EXIT 退出（配置模式下透传是暂停的）" }),
        U.el("li", { text: "往 UART1 发数据，UART1 上应原样收到回显" }),
        U.el("li", { text: "测完记得 C3+LOOP=0" })
      ]),
      U.el("div", { class: "button-row" }, [
        U.el("button", { class: "ghost-button small", text: "一键配置回环", onclick: () => loopSetup() })
      ])
    ]);

    root.append(U.el("div", { class: "split" }, [
      U.el("div", { class: "stack" }, [sendCard, rxCard]),
      U.el("div", { class: "stack" }, [loopCard, linkStatsCard()])
    ]));

    function linkStatsCard() {
      const host = U.el("div", { class: "stat-grid" });
      const card = U.el("section", { class: "card" }, [
        U.el("div", { class: "card-head" }, [U.el("div", {}, [U.el("h3", { text: "本机收发计数" }), U.el("p", { text: "上位机侧统计，与设备内部计数不同" })])]),
        host
      ]);
      const render = () => {
        host.replaceChildren(
          U.el("div", { class: "stat" }, [
            U.el("span", { class: "stat-label", text: "已发字节" }),
            U.el("strong", { class: "stat-value", text: U.fmtBytes(state.counters.txB) })
          ]),
          U.el("div", { class: "stat" }, [
            U.el("span", { class: "stat-label", text: "已收字节" }),
            U.el("strong", { class: "stat-value", text: U.fmtBytes(state.counters.rxB) })
          ])
        );
      };
      render();
      const off = bus.on("bytes", render);
      setTimeout(render, 200);
      const t = setInterval(render, 1000);
      card._teardown = () => { off(); clearInterval(t); };
      return card;
    }

    function pushRx(text, cls) {
      const node = U.el("div", { class: "console-line" }, [
        U.el("span", { class: "t", text: U.clock() }),
        U.el("span", { class: cls || "rx", text })
      ]);
      rxHost.append(node);
      while (rxHost.childNodes.length > 400) rxHost.firstChild.remove();
      rxHost.scrollTop = rxHost.scrollHeight;
      const badge = U.$("#rxCountBadge");
      if (badge) badge.textContent = rxHost.childNodes.length + " 条";
    }

    async function doSend() {
      if (state.conn !== "open") { U.toast("先连接设备", "warn"); return; }
      let bytes;
      try {
        bytes = mode.value === "hex" ? U.parseHex(payload.value) : U.textToBytes(payload.value);
      } catch (e) { U.toast(e.message, "err"); return; }
      await writeRaw(bytes);
      pushRx("→ 已发 " + bytes.length + " 字节：" + U.hexPreview(bytes, 20), "tx");
      if (state.entered) U.toast("配置模式下透传暂停，这批数据可能被吞掉", "warn");
    }

    async function burst(n) {
      for (let i = 0; i < n; i++) {
        await writeRaw(U.textToBytes("BURST-" + i + "-" + Math.random().toString(36).slice(2, 8) + "\n"));
        await new Promise((r) => setTimeout(r, 40));
      }
      U.toast("已发 " + n + " 条", "ok");
    }

    async function random1k() {
      const buf = new Uint8Array(1024);
      for (let i = 0; i < buf.length; i++) buf[i] = (Math.random() * 256) | 0;
      await writeRaw(buf);
      U.toast("已发 1 KB", "ok");
    }

    async function loopSetup() {
      if (!state.entered) { U.toast("先发进门帧进入配置模式", "warn"); return; }
      await sendCommand("C3+ROUTE=CFG");
      await sendCommand("C3+DEST=0x06");
      await sendCommand("C3+LOOP=1");
      const r = await sendCommand("C3+EXIT");
      if (r.kind === "ok") U.toast("回环已配置并退出，现在往 UART1 发数据应能收到回显", "ok");
      else U.toast("配置未完成：" + r.text, "warn");
    }

    const offs = [
      bus.on("raw", (b) => pushRx(U.hexPreview(b, 32) + (state.entered ? "" : "  「" + U.bytesToText(b).replace(/[\r\n]/g, " ") + "」"))),
      bus.on("chrome", () => {
        const b = U.$("#passthruBadge");
        if (b) b.textContent = state.entered ? "配置模式 · 透传暂停" : (state.conn === "open" ? "透传中" : "未连接");
        if (b) b.className = "badge " + (state.entered ? "warn" : state.conn === "open" ? "ok" : "");
      })
    ];
    if (state.conn === "open") bus.emit("chrome");
    return () => offs.forEach((f) => f());
  }

  /* ============================== 页面：收发日志 ============================== */

  function pageLog(root) {
    const consoleEl = U.el("div", { class: "console tall", id: "logConsole" });
    const countBadge = U.el("span", { class: "badge", id: "logCount", text: "0 条" });
    let filter = "all";
    let paused = false;
    let showHex = false;

    const filterRow = U.el("div", { class: "seg" }, [
      segBtn("all", "全部"), segBtn("tx", "TX 发送"), segBtn("rx", "RX 接收"),
      segBtn("sys", "系统"), segBtn("err", "错误")
    ]);

    function segBtn(key, label) {
      const b = U.el("button", { class: "seg-button" + (key === "all" ? " active" : ""), text: label, dataset: { key } });
      b.addEventListener("click", () => {
        filter = key;
        Array.from(filterRow.children).forEach((c) => c.classList.toggle("active", c.dataset.key === key));
        renderAll();
      });
      return b;
    }

    const card = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [U.el("h3", { text: "收发流水" }), U.el("p", { text: "最多保留 " + MAX_LOG + " 条；TX/RX/系统/错误混排，带毫秒时间戳" })]),
        countBadge
      ]),
      U.el("div", { class: "button-row" }, [
        filterRow,
        U.el("button", { class: "ghost-button small", text: "暂停", onclick: (e) => {
          paused = !paused;
          e.target.textContent = paused ? "继续" : "暂停";
          if (!paused) renderAll();
        } }),
        U.el("button", { class: "ghost-button small", text: "复制全部", onclick: () => copyAndToast(plain(), "已复制 " + state.log.length + " 条") }),
        U.el("button", { class: "ghost-button small", text: "导出 CSV", onclick: () => exportCsv() }),
        U.el("button", { class: "ghost-button small", text: "导出 TXT", onclick: () => exportTxt() }),
        U.el("button", { class: "ghost-button danger small", text: "清空", onclick: () => { state.log.length = 0; renderAll(); } })
      ]),
      U.el("label", { class: "checkbox" }, [
        U.el("input", { type: "checkbox", onchange: (e) => { showHex = e.target.checked; renderAll(); } }),
        U.el("span", { text: "载荷以 HEX 显示" })
      ]),
      consoleEl
    ]);
    root.append(card);

    function visible() {
      if (filter === "all") return state.log;
      return state.log.filter((e) => e.dir === filter);
    }

    function lineFor(e) {
      let text = e.text;
      if (showHex && e.kind !== "cmd" && e.kind !== "gate") {
        text = U.toHex(U.textToBytes(e.text));
      }
      const cls = e.dir === "tx" ? "tx" : e.dir === "rx" ? "rx" : e.dir === "err" ? "err" : "sys";
      return U.el("div", { class: "console-line" }, [
        U.el("span", { class: "t", text: U.clock(e.t) }),
        U.el("span", { class: "dir", text: e.dir.toUpperCase() }),
        U.el("span", { class: cls, text }),
        e.kind ? U.el("span", { class: "badge", text: e.kind }) : null
      ]);
    }

    function renderAll() {
      const list = visible();
      countBadge.textContent = list.length + " / " + state.log.length + " 条";
      if (!list.length) {
        consoleEl.replaceChildren(U.el("p", { class: "console-empty", text: "没有匹配的日志。连接设备后开始记录。" }));
        return;
      }
      const tail = list.slice(-600);
      consoleEl.replaceChildren(...tail.map(lineFor));
      consoleEl.scrollTop = consoleEl.scrollHeight;
    }

    function appendOne(e) {
      if (paused) return;
      const ok = filter === "all" || e.dir === filter;
      if (!ok) { countBadge.textContent = visible().length + " / " + state.log.length + " 条"; return; }
      if (consoleEl.querySelector(".console-empty")) consoleEl.replaceChildren();
      consoleEl.append(lineFor(e));
      while (consoleEl.childNodes.length > 600) consoleEl.firstChild.remove();
      consoleEl.scrollTop = consoleEl.scrollHeight;
      countBadge.textContent = visible().length + " / " + state.log.length + " 条";
    }

    function plain() {
      return visible().map((e) => U.clock(e.t) + "\t" + e.dir.toUpperCase() + "\t" + e.text).join("\n");
    }

    function exportCsv() {
      const rows = [["时间", "方向", "类型", "内容"]];
      for (const e of visible()) rows.push([U.clock(e.t), e.dir, e.kind, e.text]);
      const csv = rows.map((r) => r.map((c) => '"' + String(c).replace(/"/g, '""') + '"').join(",")).join("\r\n");
      U.download("c3-log-" + Date.now() + ".csv", "\ufeff" + csv, "text/csv;charset=utf-8");
    }

    function exportTxt() {
      U.download("c3-log-" + Date.now() + ".txt", plain() || "(空)");
    }

    renderAll();
    const off = bus.on("log", appendOne);
    return () => off();
  }

  /* ============================== 页面：曲线监测 ============================== */

  function pageCharts(root) {
    /* 每张图可以有两条线：本端一条、对端一条（对端来自心跳，1 Hz）。
       对端没心跳时那条线根本不出现 —— 不画假 0，免得看起来像「对端冻住了」。 */
    /* 一项指标一张卡，卡内上下两格：上面本端、下面对端。
       以前两条线叠在同一张图里 —— 本端 60 B/s、对端 3 B/s 这种量级差时，
       对端那条会被压成贴着 0 的直线，等于看不见。分行画，各自用满纵轴。 */
    const defs = [
      {
        key: "rate", title: "链路速率", desc: "只算业务数据字节。对端由心跳里的累计字节差推算",
        unit: " B/s", windowMs: 60000, yMin: 0,
        local: { key: "rate", color: "#0f766e" },
        peer: { key: "prate", color: "#b45309" }
      },
      {
        key: "temp", title: "板温", desc: "本端 NTC ADC1_CH1；对端温度来自心跳里报的 temp",
        unit: " °C", windowMs: 120000, auto: true,
        local: { key: "temp", color: "#b42318" },
        peer: { key: "ptemp", color: "#6d28d9" }
      },
      {
        key: "rssi", title: "RSSI", desc: "最近一帧的接收信号强度（dBm），只有本端这一个来源",
        unit: " dBm", windowMs: 120000, auto: true,
        local: { key: "rssi", color: "#2563eb" },
        peer: null
      }
    ];
    const charts = [];                    // 每一格一个实例
    const cardMetas = new Map();          // 指标 key -> 卡片头的采集时长
    const grid = U.el("div", { class: "chart-grid" });
    const rateHint = U.el("p", { class: "hint", text: "" });
    const peerHint = U.el("p", { class: "hint", text: "" });

    for (const d of defs) {
      const meta = U.el("span", { class: "chart-meta", text: "尚未采集" });
      const rows = [];

      /* 一格 = 一个来源（本端 / 对端）的一条曲线 */
      const makeRow = (label, color, ser) => {
        const canvas = U.el("canvas");
        const overlay = U.el("div", { class: "chart-empty", text: "" });
        const box = U.el("div", { class: "chart-box" }, [canvas, overlay]);
        const rowEl = U.el("div", { class: "chart-row" }, [
          U.el("div", { class: "chart-row-head" }, [
            U.el("i", { class: "chart-dot", style: "background:" + color }),
            U.el("span", { class: "chart-row-label", text: label })
          ]),
          box
        ]);
        const chart = new Charts.LineChart(canvas, {
          series: [{ key: ser.key, color, label }],
          windowMs: d.windowMs,
          adaptiveWindow: true,
          minWindowMs: 8000,
          unit: d.unit,
          yMin: d.yMin,
          autoScale: d.auto !== false
        });
        const entry = { def: d, level: ser === d.peer ? "peer" : "local", chart, row: rowEl, overlay, key: ser.key };
        charts.push(entry);
        rows.push(entry);
        return rowEl;
      };

      const body = [makeRow("本端", d.local.color, d.local)];
      if (d.peer) body.push(makeRow("对端", d.peer.color, d.peer));

      const card = U.el("section", { class: "card chart-card" }, [
        U.el("div", { class: "chart-head" }, [
          U.el("div", { class: "chart-title" }, [
            U.el("h3", { text: d.title }),
            U.el("p", { text: d.desc })
          ]),
          meta
        ]),
        U.el("div", { class: "chart-rows" }, body)
      ]);
      grid.append(card);
      cardMetas.set(d.key, { meta, rows });
    }

    /* 对端那一格在没有心跳时不能画一条贴着 0 的假线 —— 
       直接把格子标成「无心跳」并盖一层说明，比画假数据诚实。 */
    function syncLegends() {
      const s = state.snapshot;
      const peerOk = !!(s && s.peerok);
      for (const c of charts) {
        if (c.level !== "peer") continue;
        const off = !peerOk;
        c.row.classList.toggle("is-off", off);
        if (off) {
          c.overlay.textContent = s
            ? "对端没有心跳（peerok=false），这一格暂无数据"
            : "连接设备后才有数据";
        } else {
          const arr = state.series[c.key] || [];
          const hasOld = s.prole == null;
          c.overlay.textContent = (hasOld && !arr.length) ? "对端固件较老，没上报这一项" : "";
        }
      }
      if (peerHint) {
        if (!s) peerHint.textContent = "";
        else if (!s.peerok) peerHint.textContent = "对端还没有心跳 —— 下面对端那几格是空的。两台配对成功、对端上电后，对端数据会自动填进来。";
        else peerHint.textContent = "";
      }
    }

    root.append(U.el("div", { class: "stack" }, [
      U.el("section", { class: "card" }, [
        U.el("div", { class: "card-head" }, [
          U.el("div", {}, [
            U.el("h3", { text: "采样说明" }),
            U.el("p", { text: "数据来自配置模式下的 C3+JSON? 轮询（1 Hz）。非配置模式设备零响应，曲线会停。" })
          ]),
          U.el("button", { class: "ghost-button small", text: "清空曲线", onclick: () => {
            state.series = { rate: [], temp: [], rssi: [], ptemp: [], prate: [] };
            state.peerRateMark = null;
            drawn.clear();
            charts.forEach((c) => c.chart.clear());
            refresh();
          } })
        ])
      ]),
      rateHint,
      peerHint,
      grid
    ].filter(Boolean)));

    /* 每格记录「已经画到哪个点」，只补增量。
       seed() 必须同步写游标：否则首次 drawAll 会把刚回填的历史再推一遍，
       折线按数组顺序连线，数据变成「旧→新→又跳回旧」，
       图上就会从最新点拉一条长直线回到旧点（用户看到的「首尾被连起来」）。 */
    const drawn = new Map();

    function seed() {
      for (const c of charts) {
        const arr = state.series[c.key] || [];
        for (const p of arr.slice(-120)) c.chart.push(p.v, p.t, c.key);
        if (arr.length) drawn.set(c.key, arr[arr.length - 1].t);
        c.chart.draw();
      }
    }

    function drawAll() {
      for (const c of charts) {
        const arr = state.series[c.key] || [];
        let lastT = drawn.get(c.key) || 0;
        for (const p of arr) {
          if (p.t <= lastT) continue;
          c.chart.push(p.v, p.t, c.key);
          lastT = p.t;
        }
        drawn.set(c.key, lastT);
      }
    }

    function refresh() {
      for (const [key, cm] of cardMetas) {
        const main = state.series[key === "rssi" ? "rssi" : key] || [];
        const secs = main.length ? Math.max(0, (performance.now() - main[0].t) / 1000) : 0;
        let txt = main.length ? "已采集 " + secs.toFixed(0) + " s · " + main.length + " 点" : "尚未采集";
        cm.meta.textContent = txt;
      }
      for (const c of charts) c.chart.draw();
      syncLegends();
      // 速率为 0 未必是故障：出厂未配角色（UNSET）或链路未连时，
      // 设备按协议本就不发任何业务数据。不解释清楚，用户会以为统计坏了。
      if (rateHint) {
        const snap = state.snapshot;
        const zero = (state.series.rate || []).every((p) => !p.v);
        if (!snap) rateHint.textContent = "";
        else if (snap.role === "UNSET") rateHint.textContent = "当前角色为 UNSET（出厂未配），设备不会透传任何数据，速率为 0 是预期的。在「配置模式」里设 ROLE=TX 或 RX 后就有流量了。";
        else if (!snap.linked) rateHint.textContent = "链路未连接（linked=0），此时没有业务数据，速率为 0 是预期的。";
        else if (zero) rateHint.textContent = "链路已连接但暂时没有业务数据流过，速率会停在 0，属正常空闲状态。";
        else rateHint.textContent = "";
      }
    }

    seed();
    syncLegends();
    /* 暴露给测试与 AI 接口：每个 LineChart 实例（数据是否按时间单调只能在这层验证） */
    state.__charts = charts.map((c) => c.chart);
    const off = bus.on("device", () => { drawAll(); refresh(); });
    const t = setInterval(refresh, 1000);
    return () => {
      off(); clearInterval(t);
      state.__charts = null;
      charts.forEach((c) => c.chart.destroy());
    };
  }

  /* ============================== 页面：命令参考 ============================== */

  function pageCmds(root) {
    const groups = [
      { title: "会话控制", names: ["EXIT", "SAVE", "RESET", "FACTORY", "PAIR", "UNPAIR"] },
      { title: "身份与路由", names: ["ROLE", "DEST", "ROUTE", "LOOP"] },
      { title: "物理层", names: ["BAUD", "CAN", "CH"] },
      { title: "无线链路", names: ["LR", "ENC", "ACK"] },
      { title: "配对", names: ["PAIRMODE"] },
      { title: "状态查询", names: ["VER", "TEMP", "STATUS", "JSON", "HELP"] },
      { title: "其他", names: ["KEY", "TEMPOFF", "LED"] }
    ];

    const sel = U.el("select", {});
    for (const g of groups) {
      const og = U.el("optgroup", { label: g.title });
      for (const n of g.names) {
        const meta = PROTO.CMD_BY_NAME[n];
        if (!meta) continue;
        og.append(U.el("option", { value: n, text: n + " — " + meta.desc }));
      }
      sel.append(og);
    }

    const valueInput = U.el("input", { id: "valueInput", type: "text", placeholder: "参数值（留空 = 查询）" });
    const preview = U.el("div", { class: "console", style: "min-height:5rem" });
    const metaHint = U.el("p", { class: "hint", text: "" });

    const builder = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [U.el("div", {}, [U.el("h3", { text: "命令构造器" }), U.el("p", { text: "选命令、填参数，右边实时预览要发出去的字节" })])]),
      U.el("div", { class: "grid-2" }, [
        U.el("label", { class: "field" }, [U.el("span", { text: "命令" }), sel]),
        U.el("label", { class: "field" }, [U.el("span", { text: "参数" }), valueInput])
      ]),
      metaHint,
      preview,
      U.el("div", { class: "button-row" }, [
        U.el("button", { class: "primary-button", text: "发送", onclick: send }),
        U.el("button", { class: "ghost-button small", text: "复制命令行", onclick: () => copyAndToast(currentLine()) }),
        U.el("button", { class: "ghost-button small", text: "复制 HEX", onclick: () => copyAndToast(U.toHex(U.textToBytes(currentLine() + "\n"))) })
      ])
    ]);

    const tableCard = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [U.el("div", {}, [U.el("h3", { text: "完整命令表" }), U.el("p", { text: "共 " + PROTO.COMMANDS.length + " 条。带参数的 ? 可省，纯查询必须带 ?，动作命令不能带 ?。最后一列是对端联动的行为。" })])]),
      U.el("div", { class: "table-wrap" }, [
        U.el("table", { class: "table" }, [
          U.el("thead", {}, [U.el("tr", {}, ["命令", "类型", "取值", "说明", "两端联动"].map((h) => U.el("th", { text: h })))]),
          U.el("tbody", {}, PROTO.COMMANDS.map((c) => U.el("tr", {}, [
            U.el("td", { class: "mono", text: "C3+" + c.name }),
            U.el("td", { text: c.kind === "action" ? "动作" : c.kind === "param" ? "可查可设" : c.kind === "query" ? "仅查询" : "特殊" }),
            U.el("td", { class: "mono", text: c.options ? c.options.join(" / ") : (c.kind === "param" ? "自定义" : "—") }),
            U.el("td", { text: c.desc + (c.reboot ? " ⚠️ 需重启" : "") }),
            U.el("td", { text: PROTO.SYNC_NAMES[c.sync] || "—" })
          ])))
        ])
      ])
    ]);

    root.append(U.el("div", { class: "split" }, [
      U.el("div", { class: "stack" }, [builder]),
      U.el("div", { class: "stack" }, [
        U.el("section", { class: "card" }, [
          U.el("div", { class: "card-head" }, [U.el("div", {}, [U.el("h3", { text: "应答格式" }), U.el("p", { text: "三类应答，全部以 + 开头、\\n 结尾" })])]),
          U.el("div", { class: "table-wrap" }, [
            U.el("table", { class: "table compact" }, [
              U.el("thead", {}, [U.el("tr", {}, ["形式", "例子", "含义"].map((h) => U.el("th", { text: h })))]),
              U.el("tbody", {}, [
                U.el("tr", {}, [U.el("td", { class: "mono", text: "+OK" }), U.el("td", { class: "mono", text: "+OK" }), U.el("td", { text: "执行成功" })]),
                U.el("tr", {}, [U.el("td", { class: "mono", text: "+ERR <码>" }), U.el("td", { class: "mono", text: "+ERR BADARG" }), U.el("td", { text: "失败，见错误码表" })]),
                U.el("tr", {}, [U.el("td", { class: "mono", text: "+<键>=<值>" }), U.el("td", { class: "mono", text: "+BAUD=115200" }), U.el("td", { text: "查询结果" })]),
                U.el("tr", {}, [U.el("td", { class: "mono", text: "+WARN <码>" }), U.el("td", { class: "mono", text: "+WARN ASYM:LOCAL" }), U.el("td", { text: "命令已执行成功，附带提示。不是错误，不要重发。" })]),
                U.el("tr", {}, [U.el("td", { class: "mono", text: "+OK REBOOT" }), U.el("td", { class: "mono", text: "+OK REBOOT" }), U.el("td", { text: "RESET / FACTORY 会重启" })]),
                U.el("tr", {}, [U.el("td", { class: "mono", text: "{...}" }), U.el("td", { class: "mono", text: '{"ver":"1.0",...}' }), U.el("td", { text: "C3+JSON? 的返回" })])
              ])
            ])
          ]),
          U.el("p", { class: "hint", text: "PEER TIMEOUT / PEER NAK / ROLLBACK 这三个可能单独出现、前面没有对应命令 —— 它们是上一条转发命令的迟到结果（几十毫秒到 60 秒），不要去猜刚才那条本地命令失败了。" })
        ]),
        tableCard
      ])
    ]));

    function currentLine() {
      const name = sel.value;
      const meta = PROTO.CMD_BY_NAME[name];
      const v = valueInput.value.trim();
      if (meta && meta.kind === "query") return "C3+" + name + "?";
      if (!v) return meta && meta.kind === "param" ? "C3+" + name + "?" : "C3+" + name;
      return "C3+" + name + "=" + v;
    }

    function refreshPreview() {
      const line = currentLine();
      const meta = PROTO.CMD_BY_NAME[sel.value];
      metaHint.textContent = meta
        ? meta.desc + (meta.options ? " · 可选值：" + meta.options.join(" / ") : "") + (meta.reboot ? " · ⚠️ 这条命令会让设备重启" : "")
        : "";
      preview.replaceChildren(
        U.el("div", { class: "console-line" }, [U.el("span", { class: "sys", text: "命令行" }), U.el("span", { class: "txt", text: line })]),
        U.el("div", { class: "console-line" }, [U.el("span", { class: "sys", text: "实际字节" }), U.el("span", { class: "hex", text: U.toHex(U.textToBytes(line + "\n")) })]),
        U.el("div", { class: "console-line" }, [U.el("span", { class: "sys", text: "长度" }), U.el("span", { class: "payload", text: (line.length + 1) + " 字节（含 \\n，上限 199）" })])
      );
    }

    async function send() {
      if (state.conn !== "open") { U.toast("先连接设备", "warn"); return; }
      const line = currentLine();
      const r = await sendCommand(line, { timeout: 2500 });
      if (r.kind === "timeout") U.toast("无应答：不在配置模式？", "warn");
      else if (r.kind === "err") U.toast("+ERR " + r.text, "err");
      else U.toast(r.text || "OK", "ok");
    }

    sel.addEventListener("change", refreshPreview);
    valueInput.addEventListener("input", refreshPreview);
    refreshPreview();
    return () => { };
  }

  /* ============================== 页面：协议手册 ============================== */

  function pageDocs(root) {
    function table(headers, rows, cls) {
      return U.el("div", { class: "table-wrap" }, [
        U.el("table", { class: "table " + (cls || "") }, [
          U.el("thead", {}, [U.el("tr", {}, headers.map((h) => U.el("th", { text: h })))]),
          U.el("tbody", {}, rows.map((r) => U.el("tr", {}, r.map((c, i) => U.el("td", { class: i === 0 ? "mono" : "", text: c })))))
        ])
      ]);
    }

    function card(title, desc, body, badge) {
      return U.el("section", { class: "card" }, [
        U.el("div", { class: "card-head" }, [
          U.el("div", {}, [U.el("h3", { text: title }), U.el("p", { text: desc })]),
          badge || null
        ]),
        body
      ]);
    }

    const gateCard = card(
      "进门帧（22 字节二进制）",
      "唯一的入口。成功回一行 +OK，失败零响应。只走 UART1 或 USB，CAN 不参与。",
      U.el("div", { class: "stack" }, [
        table(["偏移", "长度", "内容", "说明"], [
          ["0", "6", "魔数", "21 5A C3 9E 4D B7，固定不变"],
          ["6", "16", "密钥", "出厂 " + U.toHex(PROTO.GATE_KEY_DEFAULT, "").toUpperCase() + "，可用 C3+KEY= 改"]
        ]),
        U.el("div", { class: "console", style: "min-height:auto" }, [
          U.el("div", { class: "console-line" }, [
            U.el("span", { class: "sys", text: "出厂进门帧" }),
            U.el("span", { class: "hex", text: U.toHex(PROTO.buildGate(PROTO.GATE_KEY_DEFAULT)) })
          ])
        ]),
        U.el("p", { class: "hint", text: "连续错 3 次密钥锁门 30 秒，期间连正确密钥也不认。密钥丢了自己没法恢复，只能 erase-flash。" })
      ])
    );

    const gateCases = card(
      "进门的四种情况",
      "为什么成功回 +OK、失败一个字不回",
      table(["情况", "设备行为"], [
        ["22 字节全对", "回一行 +OK，进入配置模式"],
        ["魔数没中", "不算失败。这压根不是进门帧，就是业务数据，原样透传，不回复"],
        ["魔数中了、密钥错", "计一次失败；22 字节按业务数据吐回；不回应任何东西"],
        ["连续错 3 次", "锁门 30 秒。这 30 秒内所有输入都当业务数据透传，连正确的进门帧也不认"]
      ])
    );

    const linkFrame = card(
      "链路帧（9 字节头 + ≤241 字节净荷）",
      "只存在于 ESP-NOW 空口。串口上看不到帧头——串口上是裸字节流",
      table(["偏移", "字段", "宽度", "说明"], [
        ["0", "ver", "1", "= 0x01"],
        ["1", "type", "1", "0=DATA 1=ACK 2=STATUS 3=PAIR 4=PAIR_RSP"],
        ["2", "src", "1", "来源端口：1=CAN 2=UART1 3=USB"],
        ["3", "flags", "1", "bit0=首片 bit1=末片 bit2=加密 bit3=保留"],
        ["4", "msg_id", "2", "小端，16 位自然回绕"],
        ["6", "total", "1", "分片总数 1~255"],
        ["7", "index", "1", "分片索引，0 基"],
        ["8", "len", "1", "本片净荷字节数 ≤241"],
        ["9", "payload", "len", "单帧总长 = 9 + len ≤ 250"]
      ])
    );

    const statusPayload = card(
      "状态帧载荷（type=2，心跳 1 Hz）",
      "对端 3000 ms 收不到即判离线。rx/tx 字节只算业务数据帧",
      table(["偏移", "字节", "字段", "说明"], PROTO.STATUS.ROWS)
    );

    const cmdTable = card(
      "命令总表（C3+ ASCII 行协议）",
      "\\n 结尾，\\r\\n 也行；单行最长 199 字节，超了整行丢弃且不回错误",
      table(["命令", "类型", "取值", "说明"], PROTO.COMMANDS.map((c) => [
        "C3+" + c.name,
        c.kind === "action" ? "动作" : c.kind === "param" ? "可查可设" : c.kind === "query" ? "仅查询" : "特殊",
        c.options ? c.options.join(" / ") : (c.kind === "param" ? "自定义" : "—"),
        c.desc + (c.reboot ? " ⚠️ 重启" : "")
      ]))
    );

    const errTable = card(
      "错误码（+ERR）",
      "没有 +ERR NOCFG——不在配置模式时设备什么都不回；也没有密钥错误码——密钥错时零响应是故意的",
      table(["码", "含义"], Object.entries(PROTO.ERRORS).map(([k, v]) => ["+ERR " + k, v]))
    );

    const warnTable = card(
      "提示（+WARN）",
      "+WARN 不是错误：命令已经执行成功，只是附带一条提示，不要重发",
      table(["码", "含义"], Object.entries(PROTO.WARNS).map(([k, v]) => ["+WARN " + k, v]))
    );

    const ledTable = card(
      "彩灯状态（WS2812B，GPIO10）",
      "优先级：配置模式 > 配对中 > 未连接 > 无数据 > 低速 > 高速。速率档位带迟滞（无数据→低速 ≥256 B/s，低速→无数据 <128 B/s；低速→高速 ≥15 KB/s，高速→低速 <12 KB/s），这样零星飘过一帧不会把灯刷成彩色又刷回来。",
      table(["状态", "显示", "判定"], PROTO.LED_STATES.map((s) => [
        s.k, s.desc,
        s.k === "S2" ? "rate < 256 B/s（退出门限 128）"
          : s.k === "S3" ? "256 B/s ≤ rate < 15 KB/s（退出门限 12 KB/s）"
            : s.k === "S4" ? "rate ≥ 15 KB/s"
              : "最高优先级，盖住后面所有档位"
      ]))
    );

    const destTable = card(
      "端口位掩码（C3+DEST）",
      "接收机不能为 0；自动裁剪成该板真实存在的端口",
      table(["值", "含义"], PROTO.DEST_PRESETS.map((p) => ["0x" + p.mask.toString(16).toUpperCase().padStart(2, "0"), p.name]))
    );

    const constraints = card(
      "硬约束与容易踩的坑",
      "这些不是故障，是设计如此",
      U.el("ul", { class: "hint", style: "margin:0;padding-left:1.2rem;line-height:2" }, [
        U.el("li", { text: "CAN 输出口只接受 CAN 来源的数据。UART1 / USB 来源的数据不允许出 CAN 口" }),
        U.el("li", { text: "CAN 不参与配置交互。CAN 上任何数据都当业务数据" }),
        U.el("li", { text: "配置模式下所有透传暂停、环缓冲全清、在途分片丢弃" }),
        U.el("li", { text: "发射机的 USB 只用来做配置，不参与数据透传" }),
        U.el("li", { text: "非配置模式下设备完全不解析命令，也不回应任何东西" }),
        U.el("li", { text: "ROLE 改完会自动重启；其余参数立即生效" }),
        U.el("li", { text: "每条设置命令执行完都会立刻写 NVS，不需要额外 C3+SAVE" }),
        U.el("li", { text: "5 分钟无命令自动退出配置模式；空行和超长行不刷新计时" }),
        U.el("li", { text: "LOOP 只在 ROUTE=CFG 且 DEST 含来源口时生效，且是同口回送不是跨口" }),
        U.el("li", { text: "一端进门后对端会被一起拉进配置态（peercfg=1）。被接管的那台本地串口是哑的：进门帧不收、命令不回、数据丢弃 —— 只能在主机侧用 C3+TGT=R 或 =B 改它" }),
        U.el("li", { text: "CH/LR/ENC/ACK 是「必须协同」的四项：TGT=B 时两端一起改，延迟 1.5 秒生效，然后开 60 秒观察窗；窗内一帧都收不到对端就自动回滚并回 +WARN ROLLBACK" }),
        U.el("li", { text: "ROUTE / DEST / LOOP 是「非对称」的：TGT=B 时只改本端，并回 +WARN ASYM:LOCAL。要改对端必须显式 C3+TGT=R" }),
        U.el("li", { text: "DEST 的位会按当前角色静默裁剪且仍回 +OK。发射机上 DEST=0x04 等价于 0x00 —— 设完一定裸写查询一次确认" }),
        U.el("li", { text: "动作命令（EXIT/SAVE/RESET/FACTORY/PAIR/UNPAIR）带 ? 会回 +ERR BADARG 且不执行；有参数的命令裸写和带 ? 等价" }),
        U.el("li", { text: "STATUS? 本端段的 rx=/tx= 是消息条数，| peer 段里的 rx=/tx= 是字节数，同名不同义" }),
        U.el("li", { text: "JSON 里 cfg/peerok/pcfg 是布尔，peercfg/host 是字符串 \"1\"/\"0\"，类型不同别一起解析；peerok=false 时 p* 那组字段根本不存在（不是 0）" })
      ])
    );

    root.append(U.el("div", { class: "stack" }, [
      gateCard, gateCases, linkFrame, statusPayload, cmdTable, errTable, warnTable, ledTable, destTable, constraints
    ]));
    return () => { };
  }

  /* ============================== 页面：AI 接口 ============================== */

  function pageApi(root) {
    const methods = global.C3 ? global.C3.methods() : [];
    const tableRows = methods.map((m) => [
      m.signature, m.desc
    ]);

    const card1 = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [
          U.el("h3", { text: "window.C3 —— 页面内 API" }),
          U.el("p", { text: "浏览器控制台、DevTools 协议、桥接脚本都能直接调用。返回 Promise。" })
        ]),
        U.el("button", { class: "ghost-button small", text: "复制方法表", onclick: () => copyAndToast(JSON.stringify(methods, null, 2)) })
      ]),
      U.el("div", { class: "table-wrap" }, [
        U.el("table", { class: "table" }, [
          U.el("thead", {}, [U.el("tr", {}, [U.el("th", { text: "调用" }), U.el("th", { text: "说明" })])]),
          U.el("tbody", {}, tableRows.map((r) => U.el("tr", {}, [
            U.el("td", { class: "mono", text: r[0] }),
            U.el("td", { text: r[1] })
          ])))
        ])
      ])
    ]);

    const bridgeState = U.el("span", { class: "badge", id: "bridgeBadge", text: global.C3 && global.C3.bridgeConnected() ? "已连接" : "未连接" });
    const bridgeUrl = U.el("input", { type: "text", value: "http://127.0.0.1:8787", id: "bridgeUrl" });
    const bridgeLog = U.el("div", { class: "console", style: "min-height:6rem" });

    const card2 = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [
        U.el("div", {}, [
          U.el("h3", { text: "本地 HTTP 桥" }),
          U.el("p", { text: "页面主动轮询桥接进程。AI 用 curl / fetch 发命令，不需要 DevTools 协议。" })
        ]),
        bridgeState
      ]),
      U.el("div", { class: "grid-2" }, [
        U.el("label", { class: "field" }, [U.el("span", { text: "桥地址" }), bridgeUrl]),
        U.el("div", { class: "field" }, [U.el("span", { text: "操作" }), U.el("div", { class: "button-row" }, [
          U.el("button", { class: "primary-button small", text: "连接桥", onclick: () => startBridge() }),
          U.el("button", { class: "ghost-button small", text: "断开", onclick: () => { if (global.C3) global.C3.bridgeStop(); syncBadge(); } })
        ])])
      ]),
      bridgeLog,
      U.el("div", { class: "console", style: "min-height:auto" }, [
        U.el("div", { class: "console-line" }, [U.el("span", { class: "sys", text: "启动桥" }), U.el("span", { class: "txt", text: "node bridge.cjs" })]),
        U.el("div", { class: "console-line" }, [U.el("span", { class: "sys", text: "看能力" }), U.el("span", { class: "txt", text: "curl \"http://127.0.0.1:8787/api/methods\"" })]),
        U.el("div", { class: "console-line" }, [U.el("span", { class: "sys", text: "读状态" }), U.el("span", { class: "txt", text: "curl \"http://127.0.0.1:8787/api/state\"" })]),
        U.el("div", { class: "console-line" }, [U.el("span", { class: "sys", text: "发命令" }), U.el("span", { class: "txt", text: "curl -X POST http://127.0.0.1:8787/api/call -d '{\"method\":\"query\"}' -H 'content-type: application/json'" })]),
        U.el("div", { class: "console-line" }, [U.el("span", { class: "sys", text: "读日志" }), U.el("span", { class: "txt", text: "curl \"http://127.0.0.1:8787/api/log?limit=50\"" })])
      ])
    ]);

    const card3 = U.el("section", { class: "card" }, [
      U.el("div", { class: "card-head" }, [U.el("div", {}, [U.el("h3", { text: "在控制台里直接用" }), U.el("p", { text: "打开浏览器开发者工具，Console 里粘这几行" })])]),
      U.el("div", { class: "console", style: "min-height:auto" }, [
        "await C3.connect({ transport: \"sim\" });",
        "await C3.gate();                 // 发 22 字节进门帧",
        "await C3.query();                // C3+JSON? → 结构化对象",
        "await C3.cmd(\"ROLE\", \"RX\");      // C3+ROLE=RX",
        "await C3.cmd(\"DEST\", \"0x06\");",
        "await C3.cmd(\"EXIT\");",
        "C3.state();                      // 当前快照（同步）",
        "C3.log({ limit: 20 });           // 最近的日志",
        "C3.on(\"device\", d => console.log(d))"
      ].map((t) => U.el("div", { class: "console-line" }, [U.el("span", { class: "txt", text: t })])))
    ]);

    root.append(U.el("div", { class: "stack" }, [card1, card2, card3]));

    function syncBadge() {
      const b = U.$("#bridgeBadge");
      if (!b || !global.C3) return;
      const on = global.C3.bridgeConnected();
      b.textContent = on ? "已连接" : "未连接";
      b.className = "badge " + (on ? "ok" : "");
    }

    async function startBridge() {
      if (!global.C3) { U.toast("AI 接口未加载", "err"); return; }
      const url = bridgeUrl.value.trim().replace(/\/+$/, "");
      bridgeLog.replaceChildren();
      try {
        const started = await global.C3.bridgeStart(url, (msg) => {
          bridgeLog.append(U.el("div", { class: "console-line" }, [
            U.el("span", { class: "t", text: U.clock() }),
            U.el("span", { class: "sys", text: msg })
          ]));
          bridgeLog.scrollTop = bridgeLog.scrollHeight;
          syncBadge();
        });
        if (started && started.ok) {
          U.toast("已连接桥 " + url, "ok");
        } else {
          const msg = (started && started.error) || "未知错误";
          U.toast("连接失败：" + msg, "err");
          bridgeLog.append(U.el("div", { class: "console-line" }, [
            U.el("span", { class: "err", text: "连接失败：" + msg + "（先运行 node bridge.cjs）" })
          ]));
        }
      } catch (e) {
        U.toast("连接失败：" + e.message, "err");
        bridgeLog.append(U.el("div", { class: "console-line" }, [
          U.el("span", { class: "err", text: "连接失败：" + e.message + "（先运行 node bridge.cjs）" })
        ]));
      }
      syncBadge();
    }

    syncBadge();
    const t = setInterval(syncBadge, 1500);
    return () => clearInterval(t);
  }

  /* ============================== 路由 ============================== */

  const ROUTES = {
    home: { title: "概览", desc: "设备状态、输出去向与彩灯。", cat: "工作台", render: pageHome },
    config: { title: "配置模式", desc: "进门帧、参数下发、命令行控制台。", cat: "工作台", render: pageConfig },
    link: { title: "透传测试", desc: "发原始字节、本地回环自测、收发计数。", cat: "工作台", render: pageLink },
    log: { title: "收发日志", desc: "TX / RX / 系统 / 错误混排，可过滤导出。", cat: "工具", render: pageLog },
    charts: { title: "曲线监测", desc: "速率、板温、RSSI 的实时曲线。", cat: "工具", render: pageCharts },
    cmds: { title: "命令参考", desc: "命令构造器与完整命令表。", cat: "工具", render: pageCmds },
    docs: { title: "协议手册", desc: "进门帧、链路帧、状态帧、命令与错误码。", cat: "工具", render: pageDocs },
    api: { title: "AI 接口", desc: "window.C3 与本地 HTTP 桥。", cat: "工具", render: pageApi }
  };

  let teardown = null;
  let current = "home";

  function go(route) {
    const name = ROUTES[route] ? route : "home";
    if (window.location.hash !== "#" + name) {
      history.pushState(null, "", "#" + name);
    }
    renderRoute(name);
  }

  function renderRoute(name) {
    const r = ROUTES[name] || ROUTES.home;
    current = name;
    if (typeof teardown === "function") { try { teardown(); } catch (e) { } }
    teardown = null;

    const mount = U.$("#pageMount");
    if (!mount) return;
    mount.replaceChildren();

    const title = U.$("#workspaceTitle");
    const desc = U.$("#workspaceDescription");
    const cat = U.$("#workspaceCategory");
    if (title) title.textContent = r.title;
    if (desc) desc.textContent = r.desc;
    if (cat) cat.textContent = r.cat;
    document.title = r.title + " · C3Link 调试助手";

    U.$$("[data-route]").forEach((n) => {
      const on = n.dataset.route === name;
      n.classList.toggle("active", on);
      if (on) n.setAttribute("aria-current", "page");
      else n.removeAttribute("aria-current");
    });

    try {
      teardown = r.render(mount) || null;
    } catch (e) {
      mount.replaceChildren(U.el("div", { class: "card" }, [
        U.el("h3", { text: "页面渲染出错" }),
        U.el("p", { class: "hint", text: String(e && e.message || e) })
      ]));
    }
    syncChrome();
    window.scrollTo({ top: 0, behavior: "instant" in window ? "instant" : "auto" });
  }

  /* ============================== 连接参数 ============================== */

  function renderTransportFields() {
    const host = U.$("#transportFields");
    const sel = U.$("#transportSelect");
    if (!host || !sel) return;
    host.replaceChildren();
    if (sel.value === "sim") {
      host.append(
        U.el("label", { class: "field" }, [
          U.el("span", { text: "业务数据速率" }),
          U.el("input", {
            type: "range", min: 0, max: 20000, step: 500, value: state.simOpts.rateBps,
            oninput: (e) => { state.simOpts.rateBps = Number(e.target.value); }
          })
        ]),
        U.el("label", { class: "checkbox" }, [
          U.el("input", {
            type: "checkbox", checked: state.simOpts.business,
            onchange: (e) => { state.simOpts.business = e.target.checked; }
          }),
          U.el("span", { text: "生成业务数据" })
        ]),
        U.el("p", { class: "hint", text: "模拟器内置一台 v1.0 固件：出厂无角色、自动进配置模式、响应全部 C3+ 命令。" })
      );
    } else {
      const baudSel = U.el("select", {}, PROTO.BAUD_RATES.map((b) => U.el("option", { value: String(b), text: String(b), selected: b === baudRate ? "" : undefined })));
      baudSel.value = String(baudRate);
      baudSel.addEventListener("change", (e) => { baudRate = Number(e.target.value); });
      host.append(
        U.el("label", { class: "field" }, [U.el("span", { text: "波特率（8N1，无流控）" }), baudSel]),
        U.el("p", { class: "hint", text: "USB-C 走 ESP32-C3 内置 USB-Serial/JTAG，Windows 免驱，不需要 CH340/CP2102。" })
      );
    }
  }

  /* ============================== 主题 ============================== */

  function initTheme() {
    const btn = U.$("#themeSwitchButton");
    const apply = (t) => {
      document.documentElement.dataset.theme = t;
      document.documentElement.style.colorScheme = t;
      if (btn) btn.textContent = t === "dark" ? "☀" : "☾";
      try { localStorage.setItem("c3link-theme", t); } catch (e) { }
      bus.emit("theme", t);
    };
    const cur = document.documentElement.dataset.theme === "dark" ? "dark" : "light";
    apply(cur);
    if (btn) {
      btn.addEventListener("click", () => {
        apply(document.documentElement.dataset.theme === "dark" ? "light" : "dark");
      });
    }
  }

  /* ============================== 折叠 ============================== */

  function initCollapse() {
    U.$$(".collapse-toggle").forEach((btn) => {
      btn.addEventListener("click", () => {
        const panel = btn.closest(".sidebar-panel");
        if (!panel) return;
        const body = panel.querySelector(".panel-body");
        const collapsed = panel.classList.toggle("collapsed");
        btn.setAttribute("aria-expanded", collapsed ? "false" : "true");
        btn.textContent = collapsed ? "▸" : "▾";
        if (body) body.style.display = collapsed ? "none" : "";
      });
    });
  }

  /* ============================== 导出 ============================== */

  function exportLog(kind) {
    const rows = state.log.map((e) => [U.clock(e.t), e.dir, e.kind, e.text]);
    if (kind === "csv") {
      const csv = [["时间", "方向", "类型", "内容"]].concat(rows)
        .map((r) => r.map((c) => '"' + String(c).replace(/"/g, '""') + '"').join(",")).join("\r\n");
      U.download("c3-log-" + Date.now() + ".csv", "\ufeff" + csv, "text/csv;charset=utf-8");
    } else {
      U.download("c3-log-" + Date.now() + ".txt", rows.map((r) => r.join("\t")).join("\n") || "(空)");
    }
  }

  /* ============================== 初始化 ============================== */

  function init() {
    initTheme();
    initCollapse();
    renderTransportFields();

    const sel = U.$("#transportSelect");
    if (sel) {
      sel.value = state.kind;
      sel.addEventListener("change", () => {
        if (state.conn === "open") {
          U.toast("先断开再切换传输方式", "warn");
          sel.value = state.kind;
          return;
        }
        state.kind = sel.value;
        renderTransportFields();
        syncChrome();
      });
    }

    const openBtn = U.$("#portOpenButton");
    if (openBtn) openBtn.addEventListener("click", () => toggleConnect());
    const connBtn = U.$("#connectButton");
    if (connBtn) connBtn.addEventListener("click", () => toggleConnect());
    const discBtn = U.$("#disconnectButton");
    if (discBtn) discBtn.addEventListener("click", () => disconnect());

    U.$$("[data-route]").forEach((n) => {
      n.addEventListener("click", (e) => {
        e.preventDefault();
        go(n.dataset.route);
      });
    });

    window.addEventListener("popstate", () => {
      renderRoute((location.hash || "#home").slice(1));
    });

    const clockEl = U.$("#footerClock");
    const tick = () => { if (clockEl) clockEl.textContent = new Date().toLocaleTimeString("zh-CN", { hour12: false }); };
    tick();
    setInterval(tick, 1000);

    const start = (location.hash || "#home").slice(1);
    renderRoute(ROUTES[start] ? start : "home");
    syncChrome();
    addEvent("sys", "调试助手已就绪");
  }

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", init);
  } else {
    init();
  }

  global.APP = {
    state, bus, routes: ROUTES,
    connect, disconnect, toggleConnect, go, syncChrome,
    sendCommand, sendGate, writeRaw,
    exportLog,
    get current() { return current; },
    renderRoute
  };
})(window);
