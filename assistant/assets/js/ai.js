/* ai.js — AI 接口：window.C3
 *
 * 两个通道：
 *   1. 页面内 API：window.C3.*（浏览器控制台 / DevTools 协议直接调用）
 *   2. 本地 HTTP 桥：bridge.cjs 起一个 HTTP 服务，页面主动轮询它，
 *      AI 用 curl / fetch 就能发命令、读状态，不需要 DevTools 协议。
 *
 * 设计原则：所有方法都返回 JSON 可序列化的对象，绝不抛异常给调用方
 * （除 connect/gate 这类明确要失败信号的），方便 AI 直接消费。
 */
(function (global) {
  "use strict";

  const U = global.U;
  const PROTO = global.PROTO;

  const API_VERSION = "1.0.0";

  /* ---------------- 方法表 ---------------- */

  const METHODS = [
    { name: "connect", signature: "C3.connect({transport, baud})", desc: "连接设备。transport: \"sim\" 内置模拟器 | \"serial\" Web Serial（需用户手势）" },
    { name: "disconnect", signature: "C3.disconnect()", desc: "断开连接" },
    { name: "gate", signature: "C3.gate({key})", desc: "发送 22 字节进门帧。key 是 32 位十六进制，省略用当前值。返回 {ok, reply}" },
    { name: "cmd", signature: "C3.cmd(line, {timeout})", desc: "发一条命令。line 可以带也可以不带 C3+ 前缀。返回结构化应答" },
    { name: "cmdName", signature: "C3.cmdName(name, value)", desc: "按命令名和参数发，自动拼格式。查询传 undefined" },
    { name: "query", signature: "C3.query()", desc: "发 C3+JSON? 并返回归一化快照" },
    { name: "status", signature: "C3.status()", desc: "发 C3+STATUS? 并返回 key=value 对象" },
    { name: "state", signature: "C3.state()", desc: "同步读取当前快照（不发送任何东西）" },
    { name: "send", signature: "C3.send(bytes|string)", desc: "发原始字节（透传业务数据）" },
    { name: "enter", signature: "C3.enter()", desc: "组合动作：进门 + 读 JSON 状态，一步到位" },
    { name: "exit", signature: "C3.exit()", desc: "发 C3+EXIT 退出配置模式" },
    { name: "pair", signature: "C3.pair()", desc: "发 C3+PAIR 立即配对" },
    { name: "setParams", signature: "C3.setParams({ROLE:\"RX\",DEST:\"0x06\"})", desc: "批量发参数命令，返回每条的结果" },
    { name: "tgt", signature: "C3.tgt(\"L\"|\"R\"|\"B\")", desc: "设配置目标（本端/对端/两端），省略则查询当前目标" },
    { name: "peer", signature: "C3.peer()", desc: "读对端状态（心跳里的角色/温度/收发量/配置摘要），peerok=false 时字段为 null" },
    { name: "warnings", signature: "C3.warnings({limit})", desc: "读 +WARN 提示记录（含迟到的 PEER TIMEOUT / ROLLBACK）" },
    { name: "log", signature: "C3.log({limit,dir})", desc: "读收发日志。dir: tx|rx|sys|err" },
    { name: "events", signature: "C3.events({limit})", desc: "读关键事件" },
    { name: "chart", signature: "C3.chart(key, {limit})", desc: "读曲线数据。key: rate|temp|rssi（本端）/ prate|ptemp（对端，无心跳时为空）" },
    { name: "methods", signature: "C3.methods()", desc: "返回本方法表（AI 自描述用）" },
    { name: "ping", signature: "C3.ping()", desc: "探活，返回版本与连接状态" },
    { name: "route", signature: "C3.route(name)", desc: "切到某个页面（home/config/link/log/charts/cmds/docs/api）" },
    { name: "theme", signature: "C3.theme(\"dark\"|\"light\")", desc: "切主题" },
    { name: "bridgeStart", signature: "C3.bridgeStart(url, onLog)", desc: "开始轮询本地 HTTP 桥" },
    { name: "bridgeStop", signature: "C3.bridgeStop()", desc: "停止轮询" },
    { name: "bridgeConnected", signature: "C3.bridgeConnected()", desc: "桥是否在线" }
  ];

  /* ---------------- 内部助手 ---------------- */

  function app() {
    return global.APP;
  }

  function needConnection() {
    const s = app() && app().state;
    if (!s || s.conn !== "open") {
      return { ok: false, error: "未连接设备。先调用 C3.connect({transport:\"sim\"})" };
    }
    return null;
  }

  /* ---------------- 方法实现 ---------------- */

  async function connect(opts) {
    const o = opts || {};
    const s = app() && app().state;
    if (!s) return { ok: false, error: "APP 未就绪" };
    if (o.transport && o.transport !== s.kind) {
      if (s.conn === "open") {
        return { ok: false, error: "已连接，先 disconnect 再切换传输方式" };
      }
      s.kind = o.transport === "serial" ? "serial" : "sim";
      const sel = U.$("#transportSelect");
      if (sel) sel.value = s.kind;
    }
    const before = s.conn;
    await app().connect();
    const now = app().state.conn;
    return {
      ok: now === "open",
      transport: app().state.kind,
      changed: before !== now,
      label: app().state.transport ? app().state.transport.label : ""
    };
  }

  async function disconnect() {
    await app().disconnect();
    return { ok: true, transport: app().state.kind };
  }

  async function gate(opts) {
    const missing = needConnection();
    if (missing) return missing;
    const o = opts || {};
    if (o.key) {
      try { PROTO.keyFromHex(o.key); } catch (e) { return { ok: false, error: e.message }; }
      app().state.keyHex = o.key;
    }
    const r = await app().sendGate();
    return {
      ok: r.kind === "ok",
      reply: r.text || null,
      entered: app().state.entered,
      hint: r.kind === "timeout"
        ? "设备零响应：密钥错、端口不对，或刚错了 3 次被锁 30 秒"
        : undefined
    };
  }

  async function cmd(line, opts) {
    const missing = needConnection();
    if (missing) return missing;
    const text = String(line || "").trim();
    if (!text) return { ok: false, error: "命令为空" };
    const full = /^c3\+/i.test(text) ? text : "C3+" + text;
    const r = await app().sendCommand(full, opts);
    return {
      ok: r.kind === "ok" || r.kind === "reboot" || r.kind === "kv" || r.kind === "json" || r.kind === "status" || r.kind === "help" || r.kind === "warn",
      kind: r.kind,
      text: r.text || null,
      code: r.code,
      hint: r.hint,
      value: r.value,
      fields: r.fields,
      data: r.data
    };
  }

  async function cmdName(name, value) {
    try {
      return await cmd(PROTO.buildCommand(name, value));
    } catch (e) {
      return { ok: false, error: e.message };
    }
  }

  async function query() {
    const missing = needConnection();
    if (missing) return missing;
    const r = await app().sendCommand("C3+JSON?", { timeout: 1500 });
    if (r.kind === "json") {
      return { ok: true, snapshot: PROTO.normalizeSnapshot(r.data), raw: r.data };
    }
    return {
      ok: false,
      kind: r.kind,
      error: r.kind === "timeout" ? "无应答：不在配置模式，或链路卡住" : r.text
    };
  }

  async function status() {
    const missing = needConnection();
    if (missing) return missing;
    const r = await app().sendCommand("C3+STATUS?", { timeout: 1500 });
    if (r.kind === "status") return { ok: true, fields: r.fields };
    return { ok: false, kind: r.kind, error: r.kind === "timeout" ? "无应答" : r.text };
  }

  function state() {
    const s = app() && app().state;
    if (!s) return null;
    return {
      transport: s.kind,
      conn: s.conn,
      entered: s.entered,
      locked: s.locked,
      counters: { txB: s.counters.txB, rxB: s.counters.rxB },
      snapshot: s.snapshot,
      keyHex: s.keyHex,
      historyLen: s.history.length,
      logLen: s.log.length
    };
  }

  async function send(payload) {
    const missing = needConnection();
    if (missing) return missing;
    const bytes = typeof payload === "string" ? U.textToBytes(payload) : U.newBytes(payload);
    if (!bytes.length) return { ok: false, error: "内容为空" };
    await app().writeRaw(bytes);
    return { ok: true, bytes: bytes.length, hex: U.toHex(bytes), passthruPaused: app().state.entered };
  }

  async function enter(opts) {
    const g = await gate(opts);
    if (!g.ok) return g;
    await new Promise((r) => setTimeout(r, 120));
    const q = await query();
    return { ok: true, gate: g, snapshot: q.ok ? q.snapshot : null };
  }

  async function exit() {
    return cmd("EXIT");
  }

  async function pair() {
    return cmd("PAIR");
  }

  /* 配置目标（手册 §5.5）：L 本端 / R 对端 / B 两端 */
  async function tgt(value) {
    if (value == null) return cmd("TGT");
    const v = String(value).toUpperCase();
    if (["L", "R", "B"].indexOf(v) < 0) {
      return { ok: false, error: "配置目标只能是 L（本端）/ R（对端）/ B（两端）" };
    }
    return cmd("TGT=" + v);
  }

  /* 对端状态。手册 §6.2 特别说明：peerok=false 时 p* 那组字段根本不存在，
   * 所以这里一律返回 null 而不是 0 —— 0 会被误读成「对端真配成了 0」。 */
  function peer() {
    const s = app() && app().state && app().state.snapshot;
    if (!s) return { ok: false, error: "还没有设备状态" };
    if (!s.peerok) {
      return {
        ok: false,
        peerok: false,
        cfg: s.peercfg,
        error: "对端从未上报心跳（没上电 / 没配对 / 暂时失联）。本端照常可用，转发类命令会回 +WARN PEER TIMEOUT。"
      };
    }
    return {
      ok: true,
      peerok: true,
      cfg: s.peercfg,      // 1 = 对端此刻也在配置态（本端判定）
      selfCfg: s.pcfg,     // 1 = 对端心跳里自报在配置模式
      role: s.prole,
      temp: s.ptemp,
      uptime: s.puptime,
      rxBytes: s.prx_b,    // ⚠ 字节数，本端那个是消息条数
      txBytes: s.ptx_b,
      drop: s.pdrop,
      txFail: s.ptxfail,
      canErr: s.pcanerr,
      /* 配置摘要：对端固件较老时整组为 null（不是 0） */
      config: s.proute == null ? null : {
        route: s.proute, dst: s.pdst, loop: s.ploop,
        baud: s.pbaud, can: s.pcan, pairmode: s.ppairmode,
        lr: s.plr, enc: s.penc
      }
    };
  }

  /* +WARN 记录：迟到的那几条（PEER TIMEOUT / PEER NAK / ROLLBACK）也在这里 */
  function warnings(opts) {
    const limit = Math.min(Number(opts && opts.limit) || 200, 1000);
    const ev = (app() && app().state && app().state.events) || [];
    return ev.filter((e) => /WARN|ASYM|LOCALONLY|提示/.test(String(e.text || ""))).slice(-limit);
  }

  async function setParams(map) {
    const out = {};
    for (const [k, v] of Object.entries(map || {})) {
      const r = await cmdName(k, v);
      out[k] = r.ok ? (r.value != null ? r.value : "OK") : (r.error || r.text || "失败");
      if (!r.ok) break;
    }
    return { ok: Object.values(out).every((v) => v !== "失败"), results: out };
  }

  function log(opts) {
    const s = app() && app().state;
    if (!s) return { ok: false, error: "APP 未就绪" };
    const o = opts || {};
    const limit = Math.min(Math.max(1, o.limit || 100), 4000);
    let list = s.log;
    if (o.dir) list = list.filter((e) => e.dir === o.dir);
    return {
      ok: true,
      total: s.log.length,
      count: Math.min(limit, list.length),
      entries: list.slice(-limit).map((e) => ({ t: e.t, clock: U.clock(e.t), dir: e.dir, kind: e.kind, text: e.text }))
    };
  }

  function events(opts) {
    const s = app() && app().state;
    if (!s) return { ok: false, error: "APP 未就绪" };
    const limit = Math.min(Math.max(1, (opts && opts.limit) || 100), 1000);
    return {
      ok: true,
      entries: s.events.slice(-limit).map((e) => ({ t: e.t, clock: U.clock(e.t), kind: e.kind, text: e.text }))
    };
  }

  function chart(key, opts) {
    const s = app() && app().state;
    if (!s) return { ok: false, error: "APP 未就绪" };
    const arr = s.series[key];
    if (!arr) return { ok: false, error: "未知曲线：" + key + "（可用 rate / temp / rssi / prate / ptemp）" };
    const limit = Math.min(Math.max(1, (opts && opts.limit) || 300), 900);
    return { ok: true, key, count: Math.min(limit, arr.length), points: arr.slice(-limit) };
  }

  function methods() {
    return METHODS.slice();
  }

  function ping() {
    const s = app() && app().state;
    return {
      ok: true,
      api: API_VERSION,
      bridge: bridge.connected,
      bridgeUrl: bridge.url,
      route: app() ? app().current : null,
      connected: s ? s.conn === "open" : false,
      transport: s ? s.kind : null,
      entered: s ? s.entered : false,
      methods: METHODS.length
    };
  }

  function route(name) {
    if (!app() || !app().routes[name]) {
      return { ok: false, error: "未知页面：" + name + "（可用 " + Object.keys(app().routes).join(" / ") + "）" };
    }
    app().go(name);
    return { ok: true, route: name };
  }

  function theme(name) {
    const t = name === "dark" ? "dark" : "light";
    document.documentElement.dataset.theme = t;
    document.documentElement.style.colorScheme = t;
    try { localStorage.setItem("c3link-theme", t); } catch (e) { }
    return { ok: true, theme: t };
  }

  function on(name, fn) {
    if (!app()) return { ok: false, error: "APP 未就绪" };
    const off = app().bus.on(name, fn);
    return { ok: true, off };
  }

  /* ---------------- 本地 HTTP 桥 ---------------- */

  const bridge = {
    url: "http://127.0.0.1:8787",
    connected: false,
    timer: 0,
    onLog: null,
    busy: false
  };

  function bridgeLog(msg) {
    if (bridge.onLog) { try { bridge.onLog(msg); } catch (e) { } }
  }

  /* 轮询 /api/poll：桥把外部的调用排进队列，页面取出来执行，
   * 再把结果 POST 回去。这样 AI 发来的调用能真正操作页面。
   */
  async function pollOnce() {
    if (bridge.busy) return;
    bridge.busy = true;
    try {
      const res = await fetch(bridge.url + "/api/poll", { cache: "no-store" });
      if (!res.ok) throw new Error("HTTP " + res.status);
      const data = await res.json();
      bridge.connected = true;
      const jobs = data.jobs || [];
      for (const job of jobs) {
        bridgeLog("收到调用：" + job.method);
        let result;
        try {
          result = await dispatch(job.method, job.args || []);
        } catch (e) {
          result = { ok: false, error: String(e && e.message || e) };
        }
        await fetch(bridge.url + "/api/result", {
          method: "POST",
          headers: { "content-type": "application/json" },
          body: JSON.stringify({ id: job.id, result })
        });
      }
    } catch (e) {
      if (bridge.connected) bridgeLog("桥连接中断：" + e.message);
      bridge.connected = false;
    } finally {
      bridge.busy = false;
    }
  }

  const DISPATCH = {
    connect, disconnect, gate, cmd, cmdName, query, status, state, send,
    enter, exit, pair, setParams, tgt, peer, warnings, log, events, chart, methods, ping, route, theme
  };

  async function dispatch(name, args) {
    const fn = DISPATCH[name];
    if (!fn) return { ok: false, error: "未知方法：" + name };
    return await fn.apply(null, args);
  }

  /* 开始轮询 HTTP 桥。
     AI 调用者不该被异常打断，所以连不上时返回 {ok:false, error}
     而不是抛（原先抛 Failed to fetch，调用方没 catch 就成了未处理异常）。 */
  async function bridgeStart(url, onLog) {
    bridgeStop();
    bridge.url = String(url || bridge.url).replace(/\/+$/, "");
    bridge.onLog = onLog || null;
    bridgeLog("开始轮询 " + bridge.url);
    let res;
    try {
      res = await fetch(bridge.url + "/api/ping", { cache: "no-store" });
    } catch (e) {
      const msg = "连不上 " + bridge.url + "（先运行 node bridge.cjs）";
      bridgeLog(msg);
      return { ok: false, error: msg };
    }
    if (!res.ok) {
      const msg = "桥返回 HTTP " + res.status;
      bridgeLog(msg);
      return { ok: false, error: msg };
    }
    bridge.connected = true;
    bridge.timer = setInterval(pollOnce, 200);
    pollOnce();
    return { ok: true, url: bridge.url };
  }

  function bridgeStop() {
    if (bridge.timer) clearInterval(bridge.timer);
    bridge.timer = 0;
    bridge.connected = false;
    bridge.busy = false;
    bridgeLog("已停止轮询");
  }

  function bridgeConnected() {
    return bridge.connected;
  }

  /* ---------------- 挂载 ---------------- */

  global.C3 = {
    api: API_VERSION,
    connect, disconnect, gate, cmd, cmdName, query, status, state, send,
    enter, exit, pair, setParams, tgt, peer, warnings, log, events, chart, methods, ping, route, theme, on,
    bridgeStart, bridgeStop, bridgeConnected,
    /* 逃生口：直接拿底层对象 */
    app: () => app(),
    proto: PROTO,
    util: U
  };

  /* 桥接：window.postMessage 也能触发（用于别的扩展注入） */
  global.addEventListener("message", (ev) => {
    const d = ev.data;
    if (!d || d.type !== "c3-call" || !d.method) return;
    const id = d.id;
    dispatch(d.method, d.args || []).then((result) => {
      if (ev.source && ev.source.postMessage) {
        ev.source.postMessage({ type: "c3-result", id, result }, "*");
      }
    });
  });
})(window);
