# C3Link 调试助手（v1）

此助手配套使用 [v1 固件](../firmware/)。请看 [v1 分支总览](../README.md)。

给 **ESP32-C3 数据收发器**（ESP-NOW 双向透传链路，固件 v1.0 / 协议 v1.1）用的本地调试台。
纯静态 HTML + 原生 JS，双击 `index.html` 就能跑 —— **不需要构建、不联网、不上传任何数据**。

界面语言与交互范式参考 [modusignal.cn](https://modusignal.cn/)：扁平、细边框、无阴影、青绿强调色，
深浅两套主题（`localStorage["c3link-theme"]` 记忆）。仅借鉴设计语言，未复用其代码。

**两个入口**

1. **人工操作** —— 双击 `index.html`，看界面、点按钮。
2. **AI / 脚本操作** —— 页面内 `window.C3`（26 个方法），或开 `node bridge.cjs` 后用 `curl` 打 HTTP 接口。

> 本分支的根目录就是调试助手的站点根，`index.html` 直接在这里。
> 固件在 `firmware` 分支，仓库总览与协议文档在 `main` 分支。

> **v1.1 能力**：双端联动（`C3+TGT` 改本端 / 对端 / 两端）、`+STATUS` 带对端段、`+WARN` 提示码、
> `+ERR LOCALONLY`、协同组 60 秒回滚、对端设备卡片。

---

## 一、打开

直接双击 `index.html`，或在浏览器地址栏打开它。

- **推荐 Chrome / Edge 89+**（要用 Web Serial 连真实硬件）。
- 没有硬件也能玩：「传输方式」选 **内置模拟器（无硬件）**，点「打开连接」即可。
  模拟器内置一台设备：出厂无角色、自动进配置模式、响应全部 `C3+` 命令。
- 数据全部在浏览器内存里，关掉页面就清空。

> 六个 JS 用普通 `<script>` 顺序加载（非 ES module），所以 `file://` 直接打开不会被 CORS 拦截。

## 二、八个页面

| 页面 | 作用 |
| --- | --- |
| **概览** | 设备状态 11 项指标（角色 / 链路 / RSSI / 速率 / 板温 / 运行时间 / 收发消息 / 丢包失败 / 畸形帧 / 无去向 / CAN）、**对端设备卡片**（角色 / 板温 / 在线 / 收发字节 / 失败 / 丢包 / 配置摘要）、告警列表、DEST 输出去向、彩灯状态、快捷操作、最近事件 |
| **配置模式** | 22 字节进门帧（密钥可改 / 恢复出厂 / 复制 HEX）；会话控制 EXIT / SAVE / PAIR / UNPAIR / RESET / FACTORY；**7 组语义化参数栏**（改哪一台 / 这台设备做什么 / 数据从哪些口出来 / 怎么决定往哪儿送 / 无线链路 / 本地口的速率 / 其它），每行「这是什么 → 选什么 → 当前值 → 应用」；改进门密钥；命令行控制台 |
| **透传测试** | 发原始字节（文本 / HEX 两种编码）、连发 10 次、1 KB 随机；接收区；一键配置回环自测；本机收发计数 |
| **收发日志** | TX / RX / 系统 / 错误四向过滤、暂停、载荷 HEX 显示、复制全部、导出 CSV / TXT |
| **曲线监测** | 链路速率、板温、RSSI 三张实时曲线（采样不足时自动收窄时间窗，卡片头标注「已采集 N s · N 点」） |
| **命令参考** | 26 条命令的构造器（按组分 optgroup、填参数、实时预览命令行与实际字节）、应答格式表（含 `+WARN`）、完整命令表（带「两端联动」列） |
| **协议手册** | 进门帧偏移表、四种进门情况、链路帧 9 字节头、状态帧载荷、命令总表、错误码、**提示（+WARN）码表**、彩灯状态机、端口位掩码、硬约束 |
| **AI 接口** | `window.C3` 方法表、HTTP 桥连接开关、curl 与控制台示例 |

## 三、连真实硬件

1. 用 USB 线把 C3 接到电脑（走 USB-Serial/JTAG，Windows 免驱）。
2. 「传输方式」选 **Web Serial 串口** → 点「打开连接」→ 在浏览器弹窗里选串口设备。
3. 默认 **115200 8N1**，波特率可在「连接参数」里改（改完要重新打开端口）。
4. 顶栏 pill 显示 `Web Serial 可用 / 无 Web Serial`，说明当前浏览器支不支持。

若提示「无 Web Serial」，换 Chrome / Edge 打开。

## 四、协议速览

> 完整协议以 `main` 分支的 `docs/通信协议.md` 为准，本节是给上手用的摘要。

### 进门帧（22 字节二进制）

| 偏移 | 长度 | 内容 |
| --- | --- | --- |
| 0 | 6 | 魔数 `21 5A C3 9E 4D B7` |
| 6 | 16 | 密钥（出厂 `7F3A91C4E28B56D0A417CF93B6E05D82`） |

- 22 字节全对 → 回一行 `+OK`，进配置模式。
- 魔数没中 → 不算失败，当业务数据原样透传。
- 魔数中但密钥错 → 计一次失败、**零响应**；连续错 3 次锁门 30 秒。
- **只有 UART1 与 USB 能进配置模式**；CAN 一帧只有 8 字节，不参与配置交互。

### 命令

`C3+<名>[=<参数>]\n`，大小写不敏感，单行最长 199 字节（超了整行静默丢弃）。

- 带参数的命令（ROLE / DEST / ROUTE / LOOP / BAUD / CAN / CH / LR / ENC / ACK / PAIRMODE / KEY / TEMPOFF / LED / NTCR / TGT）`?` 可有可无。
- 纯查询（VER / TEMP / STATUS / JSON / HELP）**必须带 `?`**，否则回 `+ERR UNKNOWN`。
- **动作命令（EXIT / SAVE / RESET / FACTORY / PAIR / UNPAIR）不能带 `?` 或参数** —— 带了回 `+ERR BADARG` 且**不执行**。
- 应答：`+OK` / `+ERR <码>` / `+<键>=<值>` / `+OK REBOOT` / `+WARN <码>` / 一行 JSON。
- 错误码 6 个：`BADARG` / `CMD` / `NODEST` / `NOLINK` / `UNKNOWN` / **`LOCALONLY`**。
- **`+WARN` 不是错误**：命令已经执行成功，只是附带提示（`ASYM:LOCAL` / `NOT_RECOMMENDED` / `PEER TIMEOUT` / `PEER NAK` / `ROLLBACK`）。其中后三个会**孤立出现** —— 前面没有对应命令，是上一条转发命令的迟到结果（几十毫秒到 60 秒）。
- 非配置模式下设备**完全不解析命令、零响应**，输入全当业务数据透传。
- 5 分钟无命令自动退出；`C3+EXIT` 退出，`C3+SAVE` 落盘并退出。

### 双端联动（`C3+TGT`）

任意一端进门后会把**对端也拉进配置态**，两台同时停止透传。之后命令按 `TGT` 决定作用在哪一端：

```
C3+TGT?          → +TGT=B     当前目标（默认 B = 两端）
C3+TGT=L|R|B     → +OK        只改本端 / 只改对端 / 两端
```

| 类别 | 命令 | `TGT=B` 时 |
| --- | --- | --- |
| 可对称 | BAUD CAN LED PAIRMODE TEMPOFF NTCR | 两端一起改 |
| 必须协同 | CH LR ENC ACK | 两端一起改，**延迟 1.5 秒生效**，随后 60 秒观察窗 |
| 非对称 | ROUTE DEST LOOP | **只改本端**，回 `+WARN ASYM:LOCAL` |
| 查询 | VER? TEMP? STATUS? JSON? HELP? | **只查本端，从不转发** |
| 仅本端 | KEY FACTORY UNPAIR PAIR EXIT SAVE RESET ROLE | `TGT=R` 时回 `+ERR LOCALONLY` |

**60 秒回滚**：CH/LR/ENC/ACK 切过去后开观察窗，收到对端任何一帧（心跳就够）才算成功并写 NVS；
60 秒一帧没有就**自动切回原值并回 `+WARN ROLLBACK`**。回滚期间不写 NVS。

**被接管的那台本地串口是哑的**：进门帧不收、命令不回、业务数据丢弃。想改它只能在主机侧用 `C3+TGT=R`。

### 状态快照（`C3+JSON?`）

```json
{"ver":"1.0","role":"RX","route":"CFG","dst":6,"loop":0,"linked":true,"pairing":false,
 "cfg":false,"peer":"aa:bb:cc:dd:ee:ff","rssi":-52,"rate":1234.5,"temp":31.5,"temp_off":0.0,
 "lr":1,"enc":1,"ack":1,"ch":6,"baud":115200,"canspd":"500K","uptime":3600,"tgt":"B",
 "peercfg":"1","host":"1","peerok":true,
 "prole":"TX","pcfg":true,"ptemp":31.2,"puptime":3590,"prx_b":9821,"ptx_b":10453,
 "pdrop":0,"ptxfail":0,"pcanerr":0,"proute":"SRC","pdst":2,"ploop":0,
 "cnt":{"drop":0,"txfail":0,"rx":10453,"rxfrm":0,"nods":0,"tx":9821,"txb":2210444,"rxb":2351201,"canerr":0},
 "canst":"running"}
```

一行可达 374 字节 —— 助手接收侧的行缓冲是 4 KB，不是命令输入的 199 字节限制。

**类型混用是真的**：`cfg`/`peerok`/`pcfg` 是布尔；`peercfg`/`host` 是字符串 `"1"`/`"0"`；`cnt.*`/`prx_b`/`ptx_b` 是数字。
**`peerok=false` 时 `p*` 那整组根本不存在**（不是 0）—— 助手界面显示 `—` 而不是 `0.0`。

### `+STATUS` 的对端段

```
+STATUS ver=1.0 role=RX cfg=0 linked=1 ... up=3600 tgt=B peercfg=1 | peer role=TX ok=1 cfg=1 temp=31.2 up=3590 rx=9821 tx=10453 ...
```

- `|` 之后是对端段，**对端从没上报过心跳时是 `| peer -`**（一个短横线）。
- **同名不同义**：本端段的 `rx=`/`tx=` 是**消息条数**，`| peer` 段里的 `rx=`/`tx=` 是**字节数**。

### 链路帧（空口 9 字节头 + ≤241 净荷）

`ver(0x01) | type(0=DATA 1=ACK 2=STATUS 3=PAIR 4=PAIR_RSP 5=CFG) | src(1=CAN 2=UART1 3=USB) | flags | msg_id(2, 小端) | total | index | len`

**这 9 字节头只存在于 ESP-NOW 空口，串口上是裸字节流，看不到帧头。**

### 端口与 DEST

`CAN=bit0(0x01) · UART1=bit1(0x02) · USB=bit2(0x04)`。常用 `0x06` = UART1+USB（出厂默认）。
硬约束：CAN 输出口只接受 CAN 来源数据；UART1/USB 来源的数据禁止出 CAN 口。

## 五、给 AI / 脚本的接口

详细说明见 [`docs/AI与脚本接口.md`](docs/AI与脚本接口.md)。速览：

### 方式一：页面内 `window.C3`

在浏览器控制台（F12）直接调，全部返回 Promise 或同步对象：

```js
await C3.connect({ transport: "sim" });   // 连内置模拟器（或 "serial"）
await C3.enter();                          // 发进门帧 + 拉快照
await C3.state();                          // 读当前连接/快照/计数
await C3.query();                          // C3+JSON? → 归一化快照
await C3.status();                         // C3+STATUS? → key=value
await C3.cmd("C3+CH=11");                  // 发任意命令行
await C3.cmdName("DEST", "0x07");          // 按命令名下发（自动拼命令行）
await C3.setParams({ ENC: "1", ACK: "0", LR: "1" });
await C3.tgt("R");                         // 配置目标切到对端
await C3.peer();                           // 读对端心跳摘要（peerok=false 时给明确错误）
await C3.warnings({ limit: 10 });          // 读 +WARN 提示（含迟到的 ROLLBACK）
await C3.exit();                           // 退出配置模式
```

完整 26 个方法：`connect · disconnect · gate · cmd · cmdName · query · status · state · send ·
enter · exit · pair · setParams · log · events · chart · methods · ping · route · theme · on ·
tgt · peer · warnings · bridgeStart · bridgeStop · bridgeConnected`。
`C3.methods()` 返回带签名与说明的完整列表。

### 方式二：HTTP 桥（给外部 AI 用）

```powershell
node bridge.cjs                  # 默认 127.0.0.1:8787
node bridge.cjs --port 8788      # 换端口
```

打开 <http://127.0.0.1:8787/>，切到侧栏「AI 接口」页，点 **连接桥**（这一步让页面开始每 200 ms 轮询桥）。

之后外部程序就能这样调：

```bash
curl http://127.0.0.1:8787/api/ping
curl http://127.0.0.1:8787/api/methods
curl http://127.0.0.1:8787/api/state
curl http://127.0.0.1:8787/api/peer
curl http://127.0.0.1:8787/api/warnings
curl "http://127.0.0.1:8787/api/log?limit=20&dir=rx"
curl http://127.0.0.1:8787/api/query
curl -X POST http://127.0.0.1:8787/api/call -H "content-type: application/json" -d "{\"method\":\"cmdName\",\"args\":[\"CH\",\"11\"]}"
curl -X POST http://127.0.0.1:8787/api/call -H "content-type: application/json" -d "{\"method\":\"tgt\",\"args\":[\"R\"]}"
```

`/api` 本身返回一份 HTML 帮助页，列全部方法。页面没连桥时调用会**立即**返回
`{"ok":false,"error":"调试助手页面没有连桥…"}`，不会干等。

桥只监听 `127.0.0.1`，不对外网开放；同源静态服务免 CORS。

## 六、文件结构

```
.                              ← 分支根 = 站点根
├─ index.html                  应用外壳（顶栏 / 侧栏 / 主区 / 页脚）
├─ README.md                   本文件
├─ bridge.cjs                  HTTP 桥 + 静态服务（只依赖 Node 内置模块）
├─ .gitignore
├─ docs/
│  └─ AI与脚本接口.md           window.C3 与 HTTP 桥的完整说明
└─ assets/
   ├─ styles.css               设计系统：深浅两套 token + 全部组件样式
   └─ js/
      ├─ util.js               U：DOM 助手、HEX、字节工具、格式化、Toast、下载
      ├─ protocol.js           PROTO：进门帧、链路帧、状态帧、命令、应答解析、快照归一化
      ├─ charts.js             Charts：Canvas 多曲线折线图 + sparkline
      ├─ transport.js          Transport：SerialTransport（Web Serial）+ SimTransport（虚拟设备）
      ├─ app.js                APP：状态、命令队列、八个页面、日志、导出
      └─ ai.js                 C3：给 AI / 脚本的公开接口 + 桥的页面端
```

6 个脚本按顺序用普通 `<script>` 加载（非 module），所以 `file://` 直接打开也不会被 CORS 拦。
`ai.js` 必须最后加载（它依赖 `APP` / `PROTO` / `U`）。

## 七、已知限制

- 无头浏览器截图无法验证 Web Serial（要真实用户手势 + 权限弹窗），串口路径需真机验证。
- 图表时间轴用 `performance.now()`，页面切后台再回来曲线不会断，但休眠唤醒后时间轴会跳。
- 日志上限 4000 条，超出丢最旧的。
- **配置模式下发的裸业务字节会被设备当命令行解析**（真机同样如此）。助手已经做到：裸字节不
  经过命令队列、产生的 `+ERR CMD` 永远不会被下一条命令领走。但字节没带换行时会滞留在设备
  行缓冲里，和下一条命令粘成一行 —— 发业务数据请带 `\n`。
- 模拟器无法模拟「两台真实设备互相拉配置态」：对端心跳由本机合成，`peercfg` / `peerok` 是
  按规则推算的，不是真的空中往返。真机的双端联动需两台硬件验证。
- 工程路径不要含中文再交给 ESP-IDF 编译，但本助手本身放在中文路径下没问题。
- **本项目零依赖**：`bridge.cjs` 只用 Node 内置的 `http`/`fs`/`path`/`url`/`crypto`，
  `package.json` 都不需要，不存在 `npm install` 这一步。

## 八、自检

本项目交付时通过了 **112 项自动化断言**（2026-11-12）：Node 逻辑层 67 项 +
无头 Edge 真实 DOM 端到端 45 项，覆盖协议编解码、模拟器固件行为（含协同组延迟与回滚）、
八页渲染与按钮扫描、`window.C3` 全部 26 个方法、`bridge.cjs` 的 HTTP 端点与越权防护、
`+WARN` 不抢应答、主题持久化、窄屏折叠、`console.error` 零容忍。

自检脚本依赖本机绝对路径（浏览器安装位置、工作区目录布局），**未纳入本仓库**。
如需复现，最小做法是：

```bash
# 1) 无头浏览器端到端：用 Chrome/Edge 打开页面，看 console 有无报错
"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe" --headless --disable-gpu \
    --dump-dom "file:///<本仓库绝对路径>/index.html"

# 2) 桥的 HTTP 端点
node bridge.cjs --port 8787 &
curl http://127.0.0.1:8787/api/ping
curl http://127.0.0.1:8787/api/methods
```

## 九、与固件的对应关系

| 项 | 固件 | 助手 |
| --- | --- | --- |
| 版本号 | `APP_FW_VER = "1.0"` | 页面页脚 v1.0.0 |
| 协议能力 | 含 TGT / +WARN / 对端心跳段 | 按 v1.1 能力集实现 |
| 进门密钥 | `CFG_DEF_KEY`（16 字节） | 配置模式页可改、可复制 HEX |
| 命令集 | `at.c` 的 `at_exec_local()` | `protocol.js` 的 COMMANDS 表 |

> 版本号口径差异是历史遗留：固件常量仍写着 `1.0`，但字段集合与行为已经是助手所称的 v1.1。
> **以字段集合与命令行为为准**，不要以版本号为兼容判断依据。
