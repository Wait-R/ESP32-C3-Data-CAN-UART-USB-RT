# esp32c3_dataradio · ESP32-C3 数据收发器固件

ESP32-C3 上的 CAN / UART1 / USB-CDC ↔ ESP-NOW 双向透传固件。
两台设备配对后组成一条点对点无线链路，把三个本地口的数据互相搬运。

- 目标芯片：**ESP32-C3**（4 MB Flash，实测 ESP32-C3-MINI-1U）
- ESP-IDF：**v6.1**
- 工程名：`esp32c3_dataradio`（`CMakeLists.txt: project(esp32c3_dataradio)`）

> 在 `v1` 分支中，`firmware/` 是 ESP-IDF 工程根，请在这里运行 `idf.py`。
> 参见 [v1 分支总览](../README.md)；配套调试助手在 [assistant/](../assistant/)。

## 快速开始

```bash
# 1) 激活 IDF 环境
C:\esp\v6.1\esp-idf\export.bat          # Windows
# . $HOME/esp/v6.1/esp-idf/export.sh     # Linux / macOS

# 2) 设置目标（只需一次）
idf.py set-target esp32c3

# 3) 编译
idf.py build

# 4) 烧录并监视（把 COM10 换成你的端口）
idf.py -p COM10 flash monitor
```

> ⚠️ **工程路径不能含中文**。ESP-IDF 的 CMake 规则在中文路径下会失败，
> 请克隆到纯 ASCII 路径，例如 `D:\work\fw`。

## 目录结构

```
.
├── CMakeLists.txt          工程定义：set(IDF_TARGET "esp32c3") + project(esp32c3_dataradio)
├── sdkconfig.defaults      可复现的默认配置（唯一入库的配置来源）
├── .clangd                 clangd 配置（过滤 -f* -m* 参数）
├── .vscode/settings.json   IDF 插件配置（已去除本机绝对路径）
├── docs/固件设计说明.md     设计取舍、时序、坑
├── README.md               本文件
└── main/
    ├── CMakeLists.txt      18 个源文件 + REQUIRES 声明
    ├── core/               ★ 纯逻辑层：不依赖 ESP-IDF，可主机侧单测
    │   ├── app_core.h      全部常量、类型、宏（约 36 KB）
    │   ├── app.h / app.c   设备状态机、配置门禁、路由决策、统计
    │   ├── at.c            C3+ 命令解析与应答（含双端联动）
    │   ├── link.c          ESP-NOW 应用层可靠传输（分片/窗口/ACK/重传/心跳/配对/配置转发）
    │   ├── route.c         端口路由 + 串口分片（3.5 字符静默）+ CAN 打包
    │   ├── rb.c            固定容量环形缓冲
    │   ├── cfg.c           配置结构、默认值、NVS 序列化
    │   └── led_ntc.c       彩灯状态渲染 + NTC 温度换算
    └── idf/                ★ 平台层：唯一认识 FreeRTOS / driver 的地方
        ├── main.c          app_main：事件泵 + 主循环
        ├── plat.c          装配回调表 app_env_t
        ├── plat.h          引脚定义与全部 plat_* 接口
        ├── plat_evt.c/h    FreeRTOS 队列 → 单消费者事件通道
        ├── plat_uart.c     UART1 业务串口（含重配）
        ├── plat_can.c      TWAI（CAN 2.0B）
        ├── plat_usb.c      USB-Serial/JTAG
        ├── plat_radio.c    Wi-Fi + ESP-NOW（含长距模式）
        ├── plat_led.c      RMT 驱动 WS2812B
        ├── plat_adc.c      NTC 采样（ADC1 oneshot + 曲线拟合）
        ├── plat_nvs.c      配置持久化
        └── plat_key.c      按键消抖
```

**分层原则**：`core/` 里没有任何 `#include <freertos/...>` 或 `esp_*` 调用，
所有外设动作通过 `app_env_t` 的函数指针回调到 `idf/`。这样 `core/` 可以在 PC 上编译测试，
换平台只需重写 `idf/` 一层。

## 核心设计

### 端口与掩码

```c
PORT_CAN  = 1   bit0 = 0x01
PORT_UART = 2   bit1 = 0x02
PORT_USB  = 3   bit2 = 0x04

PORT_MASK_TX = 0x03   // 发射机只从 CAN + UART1 取数（USB 只做配置）
PORT_MASK_RX = 0x07   // 接收机可往三个口都送
```

发射机不走 USB 数据通道是**需求约束**（USB 端点与控制台共享），不是实现偷懒。

### 可靠传输

| 机制 | 参数 | 说明 |
| --- | --- | --- |
| 帧头 | 9 字节 | ver/type/src/flags/msg_id/total/index/len |
| 单帧载荷 | ≤241 B | ESP-NOW 上限 250 B |
| 分片 | ≤8 片 | 单消息 ≤1928 B |
| 窗口 | 4 片在途 | 总槽位 8 |
| ACK 超时 | 20 ms | 重传 3 次后判失败 |
| 心跳 | 1 s | 3 s 收不到判离线 |
| 去重 | 16 条 | 防 ACK 丢失后的重复投递 |
| 重组超时 | 2000 ms | 超时丢槽并计 `rxfrm` |

### 配置门禁

22 字节进门帧 = 6 字节魔数 `21 5A C3 9E 4D B7` + 16 字节密钥。三条安全设计：

1. **魔数不匹配不算失败**（否则业务数据流会把失败计数顶满、把设备锁死）。
2. **密钥比较用累积 XOR 走完全程**（时序安全，不用 `memcmp`）。
3. **密钥错时静默放行**（整段 22 字节当业务数据发出去，不回错误，防二分探测）。

连错 3 次锁门 30 s。

### 双端联动

`C3+TGT=L|R|B` 决定命令作用于本端 / 对端 / 两端。命令按危险级别分四类：

- **SYM**：两端同改（BAUD / CAN / CH / LR / ENC / ACK …）
- **ASYM**：非对称，只改本端并回 `+WARN ASYM:LOCAL`（ROUTE / DEST / LOOP）
- **LOCAL**：只准本端，`TGT=R` 时回 `+ERR LOCALONLY`（KEY / FACTORY / UNPAIR / PAIR / EXIT / SAVE / RESET / ROLE / TGT）
- **QUERY**：不转发，读心跳缓存（VER / TEMP / STATUS / JSON / HELP）

> LOCAL 类必须拒绝远程执行的理由写在 `at.c` 的注释里：这些命令一旦远程执行会把使用者
> 锁在门外——改 KEY 对端旧密钥立刻失效、FACTORY 清空配对信息链路直接断、
> UNPAIR 之后连心跳都没有、RESET 会中断配置会话。

### 协同组自动回滚

CH / LR / ENC / ACK 四项必须两端同时改，否则改完就失联且再也改不回来。所以：

```
C3+CH=11  →  1.5 s 后生效（留时间把配置帧发出去）
          →  60 s 观察窗内收到任意对端帧 = 成功
          →  窗口内一直收不到 = 自动回滚到旧参数 + +WARN ROLLBACK
```

### 串口分片

UART 没有帧边界，用 **3.5 字符时间的静默**判帧尾：

```c
ms = (35000u + baud - 1u) / baud;   // 3.5 字符 × 10 bit/字符，最小 1 ms
```

115200 → 1 ms；9600 → 4 ms；1200 → 30 ms。单包上限 200 字节（`SEG_MAX_PKT`）。

### CAN 打包

CAN 帧 ≤8 字节，装不下串口包，所以自定义打包：每帧 `flags|dlc|id[4]|data[dlc]`
（最小 6 / 最大 14 字节），241 字节段最多 17 帧。

- **编码宽容**：容量不足截断不失败，但绝不写半帧。
- **解码严格**：不足 6 字节 / `dlc>8` / 越界 → 整包丢弃。

## 命令速查

配置前先发 22 字节进门帧，然后：

```
C3+VER?            版本
C3+ROLE=TX|RX      角色（改后需重启）
C3+DEST=0x06       接收机输出口掩码（CAN=0x01 UART=0x02 USB=0x04）
C3+ROUTE=SRC|CFG   路由策略
C3+LOOP=0|1        本地回环
C3+BAUD=115200     串口波特率（1200~921600 十一档）
C3+CAN=500K        CAN 速率（125K/250K/500K/800K/1M）
C3+CH=6            信道 1..13
C3+LR=1            长距模式（默认 1）
C3+ENC=1           加密（默认 1）
C3+ACK=1           应用层 ACK（默认 1）
C3+PAIRMODE=1      配对方式：1=双方按键 0=单方按键
C3+PAIR           开始配对
C3+UNPAIR         清除对端
C3+TGT=L|R|B      命令作用目标
C3+TEMP?           温度
C3+STATUS?         状态摘要
C3+JSON?           单行 JSON（给上位机）
C3+KEY=<32 hex>    进门密钥
C3+TEMPOFF=x.x     温度偏置
C3+LED=0..255      彩灯亮度上限
C3+NTCR=3300..100000  NTC 上拉电阻
C3+SAVE            落盘并退出
C3+EXIT            退出（不落盘）
C3+RESET / C3+FACTORY   重启 / 恢复出厂并重启
```

完整协议（错误码、提示码、帧格式、心跳布局）见 `main` 分支的 `docs/通信协议.md`。

## 第一次上手（两端各做一次）

```bash
# 发射机
C3+ROLE=TX
C3+DEST=0x06
C3+SAVE

# 接收机
C3+ROLE=RX
C3+DEST=0x06
C3+SAVE

# 两端各短按一次配对键（<1 s）
```

彩灯从红色闪烁转绿色常亮表示链路连通。`C3+STATUS?` 里 `linked=1`、`rssi` 优于 -50 dBm 为正常。

## 已知限制

- **无 CAN FD**：TWAI 只支持 CAN 2.0B。
- **无 USB OTG**：ESP32-C3 只有 USB-Serial/JTAG，设备表现为 CDC 串口。
- **USB 与控制台共享端点**：控制台固定在 UART0（测试焊盘），USB 全部让给数据。
- **ESP-NOW 单帧 ≤250 B**：超过必须分片，单消息上限 1928 B。
- **TX 角色不走 USB 数据通道**（需求约束）。
- **没有 OTA 分区**：升级只能串口烧录。
- **工程路径不能含中文**。

## 构建配置要点

`sdkconfig.defaults` 里几项非默认选择及理由：

| 配置 | 值 | 理由 |
| --- | --- | --- |
| `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ` | 160 | 满速，射频+协议栈余量足 |
| `CONFIG_FREERTOS_HZ` | 1000 | 1 ms 时基，匹配 20 ms 主循环与 20 ms ACK 超时 |
| `CONFIG_LOG_DEFAULT_LEVEL` | NONE | 不干扰数据通道，也省 CPU |
| `CONFIG_ESP_CONSOLE_UART` | UART0 115200 | USB 端点让给数据通道 |
| `CONFIG_ESP_TASK_WDT_TIMEOUT_S` | 5 | 主循环不订阅 TWDT（静默待机是正常态） |
| `CONFIG_ESPTOOLPY_FLASHSIZE` | 4MB DIO 80MHz | 模组实际配置 |
| `CONFIG_ESP_MAIN_TASK_STACK_SIZE` | 6144 | 主循环里有多层调用（路由+打包） |
| `CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM` | 8 | 静态 RX 缓冲，够收发用 |
| `CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM` | 16 | |
| `CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM` | 16 | |
| `CONFIG_ESP_WIFI_SLP_IRAM_OPT` | n | 省电会拉高 ESP-NOW 延迟 |

## 许可

内部项目，未附开源许可证。
