# AI 与脚本接口

调试助手对外提供两条通道，都是「发命令 → 拿结构化结果」，区别只在调用位置：

| 通道 | 入口 | 方法数 | 适用 |
| --- | --- | --- | --- |
| 页面内 API | `window.C3` | 26 | 浏览器控制台、DevTools 协议、页面内脚本 |
| 本地 HTTP 桥 | `node bridge.cjs` + `/api/*` | 23 | 外部 AI、Python / PowerShell / shell 脚本 |

桥比页面 API 少 3 个方法：`bridgeStart` / `bridgeStop` / `bridgeConnected` —— 它们本身就是「管桥」的，
通过桥调它们没有意义。

共同约定：

- **所有方法返回 JSON 可序列化对象**，字段 `ok` 是布尔，失败时带 `error` 字符串。
  （例外：`connect` / `gate` 会返回 `ok:false` 而不是抛异常，便于脚本判断。）
- 方法名、参数顺序在两条通道**完全一致**，`/api/call` 的 `args` 数组直接对应页面 API 的形参。
- 时间戳都是 `Date.now()` 毫秒；`clock` 字段是 `HH:MM:SS.mmm` 字符串。
- 接口本身**不做任何业务判断**，命令语义完全由固件决定；助手只负责编解码、超时与快照归一化。

---

## 一、页面内 API：`window.C3`

浏览器 F12 控制台直接调用。页面加载完 `assets/js/ai.js` 后 `C3` 即为全局对象。

### 1.1 连接与进门

```js
await C3.connect({ transport: "sim" });          // 内置模拟器
await C3.connect({ transport: "serial", baud: 115200 });  // Web Serial（需真实用户手势）
await C3.disconnect();

await C3.gate({ key: "7F3A91C4E28B56D0A417CF93B6E05D82" });  // 只发进门帧
await C3.enter();                                 // 进门 + C3+JSON? 一步到位
await C3.exit();                                  // C3+EXIT
await C3.pair();                                  // C3+PAIR
```

- `connect` 返回 `{ok, now, transport, changed, label}`。`transport:"serial"` **必须在用户手势的回调里调用**，
  否则浏览器会以「没有用户激活」拒绝弹窗。
- `gate` 返回 `{ok, reply, entered, hint}`；`ok` 表示收到 `+OK`。密钥错时设备零响应 → `ok:false` + `hint` 提示超时。
- `enter` 在 `gate` 成功后再发 `C3+JSON?`，返回里同时带 `entered` 与快照。

### 1.2 发命令

```js
await C3.cmd("C3+CH=11");                  // 带不带 C3+ 前缀都行
await C3.cmd("STATUS?", { timeout: 3000 }); // 自定义等应答超时（默认 1500 ms）
await C3.cmdName("DEST", "0x07");           // 按命令名拼：C3+DEST=0x07
await C3.cmdName("VER");                    // 查询类不传第二参 → C3+VER?
await C3.setParams({ ENC: "1", ACK: "0", LR: "1" });  // 批量，返回每条结果数组
```

`cmd` 的返回是**解析后的应答对象**，`kind` 区分应答类型：

| `kind` | 原始应答 | 附加字段 |
| --- | --- | --- |
| `ok` | `+OK` | — |
| `reboot` | `+OK REBOOT` | — |
| `kv` | `+CH=11` | `value` |
| `json` | `{"ver":...}` | `data`（已 `JSON.parse`） |
| `status` | `+STATUS ...` | `fields`（键值对） |
| `help` | `+HELP ...` | — |
| `warn` | `+WARN <码>` | `code` |
| `err` | `+ERR <码>` | `code` |
| `timeout` | 无应答 | `hint` |

`ok:true` 的判定包含 `ok/reboot/kv/json/status/help/warn` —— **`+WARN` 记为成功**，它只是附带提示。

### 1.3 读状态

```js
await C3.query();     // C3+JSON? → 归一化快照对象
await C3.status();    // C3+STATUS? → 扁平 key=value（含 | peer 段）
C3.state();           // 同步读内存里的当前快照，不发任何字节
await C3.peer();      // 从快照里取对端心跳摘要
await C3.warnings({ limit: 10 });
await C3.log({ limit: 50, dir: "rx" });   // dir: tx | rx | sys | err
await C3.events({ limit: 20 });
await C3.chart("rate", { limit: 300 });   // rate|temp|rssi|prate|ptemp
```

`state()` 是**同步**的（不发数据），其它都是异步。

### 1.4 快照字段口径（`C3.query()`）

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `ver` / `role` / `route` | string | `role`: `TX` / `RX` / `UNSET`；`route`: `SRC` / `CFG` |
| `dst` / `ch` / `baud` / `uptime` | number | 出向位掩码、信道、波特率、开机秒 |
| `canspd` / `canst` | string | `125K`~`1M`；`running` / `bus-off` / `error-passive` / `stopped` |
| `loop` / `lr` / `enc` / `ack` | 0\|1 | 回环、长距、加密、应用层 ACK |
| `linked` / `pairing` / `cfg` / `peerok` / `pcfg` | **boolean** | 注意 `cfg` 已是布尔，不是 `"1"` |
| `peercfg` / `host` | **string** `"1"`/`"0"` | 历史口径，故意不改 |
| `tgt` | string | `L` / `R` / `B` |
| `peer` | string | `aa:bb:cc:dd:ee:ff`，未配对时空串 |
| `rssi` / `rate` / `temp` / `temp_off` | number | `rate` 单位 B/s（EWMA） |
| `cnt.{drop,txfail,rx,rxfrm,nods,tx,txb,rxb,canerr}` | number | `rx`/`tx` 是**消息条数**，`rxb`/`txb` 是字节 |
| `prole` / `proute` 等 `p*` | — | **`peerok=false` 时整组不存在**，不是 0 |

`C3.peer()` 在 `peerok=false` 时返回明确错误而不是全 0 对象：

```js
{ ok: false, error: "对端还没上报过心跳（没配对、对方没开机，或还在 3 秒窗口内）" }
```

### 1.5 切页面与主题

```js
C3.route("charts");    // home / config / link / log / charts / cmds / docs / api
C3.theme("dark");      // dark | light，写 localStorage["c3link-theme"]
C3.ping();             // {ok, api, bridge, bridgeUrl, route, connected, transport, entered, methods}
C3.methods();          // 方法表（自描述，AI 可先拉这个再决定调什么）
```

### 1.6 桥的页面端

```js
C3.bridgeStart("http://127.0.0.1:8787", onLog);  // 开始 200 ms 轮询
C3.bridgeConnected();
C3.bridgeStop();
```

页面上的「AI 接口 → 连接桥」按钮调的就是 `bridgeStart`。

---

## 二、HTTP 桥：`bridge.cjs`

零依赖，只用 Node 内置 `http` / `fs` / `path` / `url` / `crypto`。Node 16+ 都能跑。

```bash
node bridge.cjs                       # 默认 127.0.0.1:8787
node bridge.cjs --port 8788           # 换端口
node bridge.cjs --host 127.0.0.1 --timeout 15000
```

启动后：

1. 浏览器打开 <http://127.0.0.1:8787/>（桥同时提供静态服务，站点根就是本分支根目录）。
2. 侧栏进「AI 接口」，点 **连接桥**。
3. 从此页面每 200 ms 轮询 `/api/poll`，把外部调用搬进浏览器执行，再把结果 POST 回 `/api/result`。

> **桥本身不碰串口**：串口在浏览器里（Web Serial 只在页面上下文可用），桥只是一条「HTTP → 页面 → 设备」的通道。
> 所以页面没连桥时，所有调用会**立即**返回 `{"ok":false,"error":"调试助手页面没有连桥…"}`，不会干等超时。

### 2.1 端点一览

| 方法与路径 | 作用 | 返回 |
| --- | --- | --- |
| `GET /api/ping` | 探活 | `{ok, service:"c3link-bridge", version, pageOnline, lastPollAgoMs, queued, calls, hint}` |
| `GET /api/methods` | 方法表 | `{ok, methods:[{name, signature, desc}]}` |
| `GET /api/poll` | 页面取任务（每轮 ≤8 个） | `{ok, jobs:[{id, method, args}], serverTime}` |
| `POST /api/result` | 页面回结果 | `{ok}` / 404 未知任务 id |
| `POST /api/call` | **外部调用主入口** | `{ok, method, result}` |
| `GET /api/state` | `C3.state()` 快捷方式 | 同上 |
| `GET /api/query` | `C3.query()` | 同上 |
| `GET /api/status` | `C3.status()` | 同上 |
| `GET /api/peer` | `C3.peer()` | 同上 |
| `GET /api/warnings?limit=` | `C3.warnings()` | 同上 |
| `GET /api/log?limit=&dir=` | `C3.log()` | 同上 |
| `GET /api/events?limit=` | `C3.events()` | 同上 |
| `GET /api/chart?key=&limit=` | `C3.chart()`，`key` 默认 `rate` | 同上 |
| `GET /api/ping-page` | `C3.ping()` | 同上 |
| `GET /api` | HTML 帮助页（列全部方法 + curl 例子） | text/html |
| `GET /<其它>` | 静态文件服务 | 文件内容 / `404 <路径>` |

`/api/call` 的 body：

```json
{ "method": "cmdName", "args": ["CH", "11"] }
```

`method` 不在 23 条名单里会直接 400，并返回 `available` 数组列出可用方法名。

### 2.2 调用示例

```bash
# 探活：pageOnline=false 说明页面还没点「连接桥」
curl http://127.0.0.1:8787/api/ping

# 读快照
curl http://127.0.0.1:8787/api/query

# 读最近 20 条接收日志
curl "http://127.0.0.1:8787/api/log?limit=20&dir=rx"

# 发命令
curl -X POST http://127.0.0.1:8787/api/call \
     -H "content-type: application/json" \
     -d '{"method":"cmd","args":["STATUS?"]}'

# 批量改参数
curl -X POST http://127.0.0.1:8787/api/call \
     -H "content-type: application/json" \
     -d '{"method":"setParams","args":[{"ROLE":"RX","DEST":"0x06"}]}'

# 配置目标切到对端
curl -X POST http://127.0.0.1:8787/api/call \
     -H "content-type: application/json" \
     -d '{"method":"tgt","args":["R"]}'
```

PowerShell 里注意引号转义（用 `--%` 或 here-string），`bridge.cjs` 的帮助页给的是 bash 写法。

### 2.3 超时与队列

- 单次调用默认 15 s 超时（`--timeout` 可改），超时返回 `{ok:false, error:"调用超时…"}`。
- 队列上限 200 条，满了直接返回 `{ok:false, error:"队列溢出，调用被丢弃"}`。
- 页面每 200 ms 拉一次、每次最多 8 条 —— 高频调用会自然排队，不会打爆设备行缓冲。
- 任务 id 递增；结果回传后立即从 map 里删除，不会泄漏。

### 2.4 安全边界

- 只监听 `--host`（默认 `127.0.0.1`），**不对外网开放**。
- 静态服务用 `path.resolve` + `startsWith(ROOT)` 做目录穿越防护，越界返回 403。
- 响应头带 `cache-control: no-store` 与 `access-control-allow-origin: *`（同源静态服务免 CORS）。
- 桥不存任何设备数据，页面关掉就没了；不联网、不上报。

---

## 三、给 AI 的推荐调用顺序

```text
1. GET /api/ping                 → pageOnline? 否 → 提示用户去页面点「连接桥」，停。
2. GET /api/methods              → 拿到 23 条方法签名，确认要用的方法存在。
3. GET /api/state                → 已连接? entered? 不满足则走 connect / enter。
4. GET /api/query                → 拿到完整快照（角色、链路、DEST、计数）。
5. POST /api/call {cmdName,...}  → 需要改什么就发什么，逐条看 ok 与 code。
6. POST /api/call {method:"query"} → 改完再读一次，确认生效（协同组要等 1.5 s）。
7. GET /api/warnings             → 收末尾提示；ROLLBACK 会在 60 秒后才出现。
```

要点：

- **改完必须回读确认**。协同组（CH / LR / ENC / ACK）延迟 1.5 s 生效，紧接着读会读到旧值。
- **`+WARN` 不等于失败**，别把它当错误重试。
- **对端字段可能整组缺失**（`peerok=false`），代码里要判空而不是当 0。
- **查询类命令不转发**：`VER?` / `TEMP?` / `STATUS?` / `JSON?` / `HELP?` 永远只反映本端，
  对端数据来自心跳缓存（1 秒一拍，最多差 3 秒）。

---

## 四、页面 API 的完整方法表

`C3.methods()` 返回的就是这张表（26 条）：

| 方法 | 签名 | 说明 |
| --- | --- | --- |
| connect | `C3.connect({transport, baud})` | 连接设备，`"sim"` 模拟器 / `"serial"` Web Serial |
| disconnect | `C3.disconnect()` | 断开连接 |
| gate | `C3.gate({key})` | 发 22 字节进门帧，`key` 是 32 位十六进制 |
| cmd | `C3.cmd(line, {timeout})` | 发一条命令，返回结构化应答 |
| cmdName | `C3.cmdName(name, value)` | 按命令名拼命令行，查询不传第二参 |
| query | `C3.query()` | `C3+JSON?` → 归一化快照 |
| status | `C3.status()` | `C3+STATUS?` → key=value |
| state | `C3.state()` | 同步读当前快照 |
| send | `C3.send(bytes\|string)` | 发原始字节（透传业务数据） |
| enter | `C3.enter()` | 进门 + 读 JSON 状态 |
| exit | `C3.exit()` | `C3+EXIT` |
| pair | `C3.pair()` | `C3+PAIR` 立即配对 |
| setParams | `C3.setParams({ROLE:"RX",DEST:"0x06"})` | 批量下发参数 |
| tgt | `C3.tgt("L"\|"R"\|"B")` | 配置目标，省略则查询 |
| peer | `C3.peer()` | 对端状态（心跳摘要） |
| warnings | `C3.warnings({limit})` | `+WARN` 记录 |
| log | `C3.log({limit,dir})` | 收发日志，`dir`: `tx`/`rx`/`sys`/`err` |
| events | `C3.events({limit})` | 关键事件 |
| chart | `C3.chart(key, {limit})` | 曲线点，`rate`/`temp`/`rssi`/`prate`/`ptemp` |
| methods | `C3.methods()` | 方法表（自描述） |
| ping | `C3.ping()` | 探活 |
| route | `C3.route(name)` | 切页面 |
| theme | `C3.theme("dark"\|"light")` | 切主题 |
| bridgeStart | `C3.bridgeStart(url, onLog)` | 开始轮询 HTTP 桥 |
| bridgeStop | `C3.bridgeStop()` | 停止轮询 |
| bridgeConnected | `C3.bridgeConnected()` | 桥是否在线 |

`bridge.cjs` 的 23 条 = 上面去掉最后三行。

---

## 五、常见问题

| 现象 | 原因 | 处理 |
| --- | --- | --- |
| `/api/ping` 返回 `pageOnline:false` | 页面没打开，或没点「连接桥」 | 打开页面 → AI 接口 → 连接桥 |
| 所有调用返回「页面没有连桥」 | 同上 | 同上 |
| `connect({transport:"serial"})` 报无用户激活 | 非用户手势调用 Web Serial | 让用户点按钮，或在按钮回调里调 |
| `cmd` 返回 `kind:"timeout"` | 不在配置模式（设备零响应），或链路卡住 | 先 `enter()`；再查 `state()` 里 `entered` |
| `peer()` 返回 `ok:false` | `peerok=false`：没配对 / 对方没开机 / 3 秒窗口内 | 等心跳，或先 `C3+PAIR` |
| 改了 CH 马上读还是旧值 | 协同组延迟 1.5 s 生效 | 等 1.6 s 再 `query()` |
| 60 秒后突然出现 `+WARN ROLLBACK` | 观察窗内没收到对端任何帧，已自动回滚 | 检查对端是否在线；重新下发并确认 `linked:true` |
| `+ERR NODEST` | RX 角色下 `DEST=0x00` | 至少开一个输出口 |
| `+ERR LOCALONLY` | 对 `TGT=R` 发了仅本端命令 | 先 `C3+TGT=L` 或 `B` |
