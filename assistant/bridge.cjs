#!/usr/bin/env node
/* bridge.cjs — C3Link 调试助手的本地 HTTP 桥
 *
 * 作用：给 AI（或任何脚本）一个不用 DevTools 协议就能控制页面的入口。
 *
 *   浏览器页面  <--200ms 轮询-->  本进程  <--HTTP-->  curl / fetch / AI
 *
 * 页面负责真正的串口收发和 UI，桥只做「把调用排进队列 → 等页面回结果」。
 * 同时它也是一个静态服务器，直接用它打开页面就是同源，省掉 CORS 麻烦。
 *
 * 用法：
 *   node bridge.cjs                 # 默认 127.0.0.1:8787
 *   node bridge.cjs --port 9000
 *   node bridge.cjs --host 127.0.0.1 --port 8787
 *
 * 然后浏览器打开 http://127.0.0.1:8787/ ，页面左下「AI 接口」里点「连接桥」。
 *
 * 只用 Node 内置模块，无需 npm install。
 */
"use strict";

const http = require("http");
const fs = require("fs");
const path = require("path");
const url = require("url");
const crypto = require("crypto");

/* ---------------- 参数 ---------------- */

function argOf(name, fallback) {
  const i = process.argv.indexOf("--" + name);
  if (i >= 0 && process.argv[i + 1]) return process.argv[i + 1];
  return fallback;
}

const HOST = argOf("host", "127.0.0.1");
const PORT = Number(argOf("port", "8787"));
const ROOT = path.resolve(__dirname);
const JOB_TIMEOUT_MS = Number(argOf("timeout", "15000"));
const MAX_QUEUE = 200;

/* ---------------- 页面状态 ---------------- */

const state = {
  lastPollAt: 0,
  jobs: new Map(),        // id -> {id, method, args, resolve, timer, createdAt}
  queue: [],              // 待页面取走的 job id
  served: 0,
  calls: 0
};

function pageOnline() {
  return Date.now() - state.lastPollAt < 3000;
}

/* ---------------- 工具 ---------------- */

const MIME = {
  ".html": "text/html; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".js": "application/javascript; charset=utf-8",
  ".mjs": "application/javascript; charset=utf-8",
  ".cjs": "application/javascript; charset=utf-8",
  ".json": "application/json; charset=utf-8",
  ".md": "text/markdown; charset=utf-8",
  ".svg": "image/svg+xml",
  ".png": "image/png",
  ".jpg": "image/jpeg",
  ".jpeg": "image/jpeg",
  ".ico": "image/x-icon",
  ".txt": "text/plain; charset=utf-8"
};

function cors(res) {
  res.setHeader("Access-Control-Allow-Origin", "*");
  res.setHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  res.setHeader("Access-Control-Allow-Headers", "content-type");
  res.setHeader("Access-Control-Max-Age", "86400");
}

function json(res, code, body) {
  const text = JSON.stringify(body, null, 2);
  cors(res);
  res.writeHead(code, {
    "content-type": "application/json; charset=utf-8",
    "content-length": Buffer.byteLength(text),
    "cache-control": "no-store"
  });
  res.end(text);
}

function readBody(req) {
  return new Promise((resolve, reject) => {
    let size = 0;
    const chunks = [];
    req.on("data", (c) => {
      size += c.length;
      if (size > 8 * 1024 * 1024) { reject(new Error("请求体过大")); req.destroy(); return; }
      chunks.push(c);
    });
    req.on("end", () => resolve(Buffer.concat(chunks).toString("utf8")));
    req.on("error", reject);
  });
}

async function readJSON(req) {
  const text = await readBody(req);
  if (!text) return {};
  try { return JSON.parse(text); }
  catch (e) { throw new Error("JSON 解析失败：" + e.message); }
}

/* ---------------- 调用队列 ---------------- */

function enqueue(method, args) {
  // 页面根本没连桥时立刻失败 —— 让人工/AI 调用方马上知道该去点「连接桥」，
  // 而不是干等 15 秒超时。
  if (!pageOnline()) {
    return Promise.resolve({
      ok: false,
      error: "调试助手页面没有连桥。打开页面 → 侧栏「AI 接口」→ 点「连接桥」"
    });
  }
  return new Promise((resolve) => {
    const id = crypto.randomBytes(6).toString("hex");
    const job = {
      id, method, args: Array.isArray(args) ? args : [],
      createdAt: Date.now(), resolve, timer: 0
    };
    job.timer = setTimeout(() => {
      if (state.jobs.delete(id)) {
        const i = state.queue.indexOf(id);
        if (i >= 0) state.queue.splice(i, 1);
        resolve({
          ok: false,
          error: pageOnline()
            ? "页面超时未回结果（" + method + "）"
            : "调试助手页面没有连桥。打开页面 → 侧栏「AI 接口」→ 点「连接桥」"
        });
      }
    }, JOB_TIMEOUT_MS);
    state.jobs.set(id, job);
    state.queue.push(id);
    while (state.queue.length > MAX_QUEUE) {
      const dropId = state.queue.shift();
      const dropped = state.jobs.get(dropId);
      if (dropped) {
        clearTimeout(dropped.timer);
        state.jobs.delete(dropId);
        dropped.resolve({ ok: false, error: "队列溢出，调用被丢弃" });
      }
    }
  });
}

const METHODS = [
  ["connect", "connect([{transport:\"sim\"|\"serial\", baud}])", "连接设备"],
  ["disconnect", "disconnect()", "断开连接"],
  ["gate", "gate([{key}])", "发送 22 字节进门帧"],
  ["cmd", "cmd(\"STATUS?\")", "发一条命令，返回结构化应答"],
  ["cmdName", "cmdName(\"ROLE\",\"RX\")", "按命令名 + 参数发"],
  ["query", "query()", "C3+JSON? → 归一化快照"],
  ["status", "status()", "C3+STATUS? → key=value"],
  ["state", "state()", "同步读当前快照（不发数据）"],
  ["send", "send(\"hello\")", "发原始字节（透传）"],
  ["enter", "enter()", "进门 + 读状态，一步到位"],
  ["exit", "exit()", "C3+EXIT 退出配置模式"],
  ["pair", "pair()", "C3+PAIR"],
  ["setParams", "setParams({ROLE:\"RX\",DEST:\"0x06\"})", "批量下发参数"],
  ["tgt", "tgt(\"R\")", "配置目标：L 本端 / R 对端 / B 两端"],
  ["peer", "peer()", "对端状态（心跳摘要），peerok=false 时字段为 null"],
  ["warnings", "warnings({limit})", "读 +WARN 提示（含迟到的 PEER TIMEOUT / ROLLBACK）"],
  ["log", "log({limit,dir})", "读收发日志"],
  ["events", "events({limit})", "读关键事件"],
  ["chart", "chart(\"rate\",{limit})", "读曲线点"],
  ["methods", "methods()", "方法表（自描述）"],
  ["ping", "ping()", "探活"],
  ["route", "route(\"charts\")", "切页面"],
  ["theme", "theme(\"dark\")", "切主题"]
];

/* ---------------- 静态文件 ---------------- */

function serveStatic(req, res, pathname) {
  let rel = decodeURIComponent(pathname);
  if (rel === "/" || rel === "") rel = "/index.html";
  const abs = path.resolve(ROOT, "." + rel);
  // 目录穿越防护
  if (!abs.startsWith(ROOT)) { json(res, 403, { ok: false, error: "禁止访问" }); return; }
  fs.stat(abs, (err, st) => {
    if (err || !st.isFile()) {
      res.writeHead(404, { "content-type": "text/plain; charset=utf-8" });
      res.end("404 " + rel);
      return;
    }
    const ext = path.extname(abs).toLowerCase();
    cors(res);
    res.writeHead(200, {
      "content-type": MIME[ext] || "application/octet-stream",
      "content-length": st.size,
      "cache-control": "no-store"
    });
    state.served++;
    fs.createReadStream(abs).pipe(res);
  });
}

/* ---------------- 路由 ---------------- */

const server = http.createServer(async (req, res) => {
  const parsed = url.parse(req.url, true);
  const pathname = parsed.pathname;

  if (req.method === "OPTIONS") { cors(res); res.writeHead(204); res.end(); return; }

  try {
    /* --- 探活 --- */
    if (pathname === "/api/ping") {
      json(res, 200, {
        ok: true,
        service: "c3link-bridge",
        version: "1.0.0",
        pageOnline: pageOnline(),
        lastPollAgoMs: state.lastPollAt ? Date.now() - state.lastPollAt : null,
        queued: state.queue.length,
        calls: state.calls,
        hint: pageOnline() ? null : "页面未连桥：打开 " + HOST + ":" + PORT + " →「AI 接口」→「连接桥」"
      });
      return;
    }

    /* --- 方法表 --- */
    if (pathname === "/api/methods") {
      json(res, 200, {
        ok: true,
        methods: METHODS.map(([name, signature, desc]) => ({ name, signature: "C3." + signature, desc }))
      });
      return;
    }

    /* --- 页面轮询队列 --- */
    if (pathname === "/api/poll") {
      state.lastPollAt = Date.now();
      const jobs = [];
      while (state.queue.length && jobs.length < 8) {
        const id = state.queue.shift();
        const job = state.jobs.get(id);
        if (!job) continue;
        jobs.push({ id: job.id, method: job.method, args: job.args });
      }
      json(res, 200, { ok: true, jobs, serverTime: Date.now() });
      return;
    }

    /* --- 页面回结果 --- */
    if (pathname === "/api/result" && req.method === "POST") {
      const body = await readJSON(req);
      const job = state.jobs.get(body.id);
      if (!job) { json(res, 404, { ok: false, error: "未知任务 id" }); return; }
      clearTimeout(job.timer);
      state.jobs.delete(body.id);
      job.resolve(body.result);
      json(res, 200, { ok: true });
      return;
    }

    /* --- 外部调用 --- */
    if (pathname === "/api/call" && req.method === "POST") {
      const body = await readJSON(req);
      const method = String(body.method || "").trim();
      if (!method) { json(res, 400, { ok: false, error: "缺少 method" }); return; }
      if (!METHODS.some((m) => m[0] === method)) {
        json(res, 400, {
          ok: false,
          error: "未知方法：" + method,
          available: METHODS.map((m) => m[0])
        });
        return;
      }
      state.calls++;
      const result = await enqueue(method, body.args || []);
      json(res, 200, { ok: true, method, result });
      return;
    }

    /* --- 常用只读快捷方式 --- */
    const shortcuts = {
      "/api/state": () => ["state", []],
      "/api/log": () => ["log", [{ limit: Number(parsed.query.limit || 100), dir: parsed.query.dir || null }]],
      "/api/events": () => ["events", [{ limit: Number(parsed.query.limit || 100) }]],
      "/api/chart": () => ["chart", [parsed.query.key || "rate", { limit: Number(parsed.query.limit || 300) }]],
      "/api/query": () => ["query", []],
      "/api/status": () => ["status", []],
      "/api/peer": () => ["peer", []],
      "/api/warnings": () => ["warnings", [{ limit: Number(parsed.query.limit || 100) }]],
      "/api/ping-page": () => ["ping", []]
    };
    if (shortcuts[pathname] && req.method === "GET") {
      const [method, args] = shortcuts[pathname]();
      const result = await enqueue(method, args);
      json(res, 200, { ok: true, method, result });
      return;
    }

    /* --- 帮助页 --- */
    if (pathname === "/api" || pathname === "/api/") {
      const html = [
        "<!doctype html><meta charset=utf-8><title>C3Link 桥</title>",
        "<style>body{font:14px/1.7 ui-monospace,Consolas,monospace;max-width:60rem;margin:2rem auto;padding:0 1rem;background:#0b1118;color:#e6edf3}",
        "h1{font-size:1.2rem}code{background:#1b2531;padding:.1rem .3rem;border-radius:4px}",
        "table{border-collapse:collapse;width:100%;margin:1rem 0}td,th{border-bottom:1px solid #344252;padding:.35rem .5rem;text-align:left;vertical-align:top}",
        "th{color:#9aa9b8;font-weight:600}</style>",
        "<h1>C3Link 调试助手 · 本地 HTTP 桥</h1>",
        "<p>页面在线：<code>" + (pageOnline() ? "是" : "否 —— 打开 http://" + HOST + ":" + PORT + "/ 并在「AI 接口」点连接桥") + "</code></p>",
        "<h2>可用方法</h2><table><tr><th>调用</th><th>说明</th></tr>",
        METHODS.map(([n, sig, d]) => "<tr><td><code>" + sig.replace(/</g, "&lt;") + "</code></td><td>" + d + "</td></tr>").join(""),
        "</table>",
        "<h2>例子</h2><pre><code>",
        'curl "http://' + HOST + ":" + PORT + '/api/query"\n',
        'curl "http://' + HOST + ":" + PORT + '/api/peer"\n',
        'curl -X POST http://' + HOST + ":" + PORT + "/api/call -H 'content-type: application/json' \\\n",
        '     -d \'{"method":"cmd","args":["STATUS?"]}\'\n',
        'curl -X POST http://' + HOST + ":" + PORT + "/api/call -H 'content-type: application/json' \\\n",
        '     -d \'{"method":"setParams","args":[{"ROLE":"RX","DEST":"0x06"}]}\'\n',
        'curl -X POST http://' + HOST + ":" + PORT + "/api/call -H 'content-type: application/json' \\\n",
        '     -d \'{"method":"tgt","args":["R"]}\'',
        "</code></pre>"
      ].join("\n");
      cors(res);
      res.writeHead(200, { "content-type": "text/html; charset=utf-8" });
      res.end(html);
      return;
    }

    /* --- 其它：静态文件 --- */
    serveStatic(req, res, pathname);
  } catch (e) {
    json(res, 500, { ok: false, error: String(e && e.message || e) });
  }
});

server.listen(PORT, HOST, () => {
  const base = "http://" + HOST + ":" + PORT;
  console.log("");
  console.log("  C3Link 调试助手 · 本地桥已启动");
  console.log("  ────────────────────────────────────────");
  console.log("  页面      " + base + "/");
  console.log("  帮助      " + base + "/api");
  console.log("  探活      " + base + "/api/ping");
  console.log("");
  console.log("  第一步：浏览器打开上面的「页面」，侧栏「AI 接口」→ 点「连接桥」");
  console.log("  第二步：curl \"" + base + "/api/query\"");
  console.log("");
  console.log("  Ctrl+C 退出");
  console.log("");
});

server.on("error", (e) => {
  if (e.code === "EADDRINUSE") {
    console.error("端口 " + PORT + " 已被占用。换个端口：node bridge.cjs --port 8788");
  } else {
    console.error("启动失败：" + e.message);
  }
  process.exit(1);
});

process.on("SIGINT", () => {
  console.log("\n已停止。");
  process.exit(0);
});
