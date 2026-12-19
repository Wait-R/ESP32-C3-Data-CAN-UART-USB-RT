# 换一台 Windows 电脑测试 C3Link

本指南适用于两块独立的 C3Link、Windows 10/11 x64 与原生 USB Serial/JTAG。推荐两块都用固件 **2.0.6**，桌面程序 **2.0.4**。如果设备已经处于 M06 且没有配置口令，仅运行自动台架只需要 Python 和 pySerial。首次使用先完成第 1～3 节，**每次改线都要先拔掉两根 USB**。

| 阶段 | 两块板怎么接 | 命令 |
| --- | --- | --- |
| 离线验证 | 不接板 | `setup` 或 `selftest` |
| 标记和预检 | 只接天线和各自的 USB | `list`、`check` |
| CAN | 同名 H、同名 L、共地 | `can`、`can-load` |
| 本地串口 | 每块 TX 各自接本板 RX | `uart`、`uart-load` |
| 无线串口 | 只在 B 板接本板 TX 和 RX | `radio`、`radio-load` |
| 其他硬件与上位机 | 按项目独立接线 | [手工验收手册](MANUAL.md) |

## 1. 获取文件与安装

1. 在 GitHub [main 分支](https://github.com/Wait-R/ESP32-C3-Data-CAN-UART-USB-RT/tree/main) 选择 **Code → Download ZIP**，完整解压到本机可写目录。也可使用下面的 Git 命令。不要在压缩包内启动，换电脑不要复制旧的 `bench/.venv`。
2. 安装带 pip 和 venv 的 Windows x64 Python。推荐 3.11 或更新版本，最低 3.10。让 `py -3` 或 `python` 在终端可用。仅跑 Python 台架无需安装 ESP-IDF、GCC、Node、Rust 或 VS Code。
3. 在能看到 `bench`、`device`、`desktop` 三个目录的仓库根目录打开 PowerShell。若用本地换机包，直接打开解压后的项目目录。该包的 `packages/` 提供固件和桌面 ZIP，使用前分别解压所需的内层压缩包。GitHub 源码下载不含预编译程序，可按[固件构建](../device/README.md)和[桌面端构建](../desktop/src-tauri/README.md)自行生成。

```powershell
# 仅在使用 Git 克隆时执行，已解压 ZIP 可跳过这两行
git clone --branch main https://github.com/Wait-R/ESP32-C3-Data-CAN-UART-USB-RT.git
Set-Location ESP32-C3-Data-CAN-UART-USB-RT
```

首次安装与复查分别执行下列命令。安装会在 `bench/.venv` 新建隔离环境，按 SHA-256 校验并安装 pySerial 3.5，随后运行全部离线自检。无需激活环境。第二条命令可单独重跑，不安装依赖、不开串口。

```powershell
.\bench\start.cmd setup
.\bench\start.cmd selftest
```

应看到 `OK` 与退出码 0。本次发布包含 57 个离线测试。安装失败时先核对 Python 版本、网络和目录写权限。仅有 Python 也可在仓库根目录执行 `python -B -m unittest discover -s bench -v`。

**新电脑不能联网时**，本地换机包已经附带所需的 pySerial wheel。若自行准备，在一台联网电脑的项目根目录执行下列命令，把生成的 `bench/wheels/` 与项目一起带走。新电脑仍需先安装 Python，随后照常执行 `setup`。检测到指定 wheel 时安装器会禁用网络索引。

```powershell
python -m pip --no-cache-dir download --only-binary=:all: --no-deps --require-hashes -r bench/requirements.txt -d bench/wheels
```

## 2. 识别板卡，保留原配置

1. 两板完全断电，装好各自外置天线，拆下全部板间连线和 UART 跳线。只接 A 板原生 USB 数据线，运行下方命令，记录完整 MAC，给板子贴 A。拔 A 换 B，再运行并标记。最后两台都接上，再列一次。
2. 只把原生 USB 设备当作候选，VID/PID 为 `303A:1001`。列表不打开端口。COM 编号和列表序号会随插拔变化，每次都按完整 MAC 识别。旧电脑的 COM8、COM10 无需沿用。
3. 用桌面端分别打开实物端口，进入配置，先导出原参数与事件，核对版本、本机 MAC、对端 MAC、模式、实际温度和告警。无线模式下只从一端进入配置，退出后再操作另一块。手动备份与导入方法见[手工验收第 1、8 节](MANUAL.md)。若设备已满足要求，已有备份且无须改配置，可跳过桌面端。
4. 两端 2.0.5 可跑 CAN、UART 和预检。**无线和连续统计回复验收需两端 2.0.6**。标准 v2 分区按[烧录说明](../device/FLASH.md)只更新应用。不要擦除、解绑或重置。若未绑定且要测无线，在 M01、UART 断开时完成配对并核对双端身份，原本已互绑则跳过。
5. 两块板各自配置成 **M06 本机 USB 转 CAN**，建议 500 kbit/s、正常收发。自动台架要求无配置口令，已有口令请使用手工方式，不在命令行传密码。应用保存后退出，等待至少 1 秒。关闭上位机、串口助手及 Monitor，防止抢占。USB 转 UART 适配器不能替代原生 USB 跑自动脚本。

```powershell
.\bench\start.cmd list
```

## 3. 先预检，不发送业务帧

```powershell
.\bench\start.cmd check
```

从列表各选一个序号代表 A、B。看到两块完整 MAC 和接线提示后核对实物，输入大写 `OK` 才打开端口。其他输入取消。后面的每个项目都有独立确认，也可双击 `bench/start.cmd` 输入项目名。

- 预检读两端状态，不调用保存或清统计。**进入配置仍会暂停业务并清空缓存**，因此只允许两块专用测试板，不接车辆、现场设备或其他总线节点。
- 预期两端 USB 身份匹配、M06、生效的射频已关闭、无温度告警或配对。2.0.6 还检查命令 15 不含故障、待确认或活跃档位。JSON 内的 `mutual_pair` 只代表 MAC 互指，CAN 与本地串口不要求配对。
- 只有最后出现 `PASS check` 才继续。预检失败时按第 7 节排查。严禁靠 COM 号猜测或绕过设备身份检查。

## 4. 第一轮 M06 双板 CAN

拔下两根 USB。只连三根短线，两端各有 120 Ω 终端。两板的 R34 已实装时不要再并接终端。保持天线，接好后分别插 USB。UART TX、RX、5V 和 3V3 全部悬空。

```text
  电脑 USB                  电脑 USB
      │                         │
    A.USB                     B.USB
    A.CAN_H ───────────────── B.CAN_H
    A.CAN_L ───────────────── B.CAN_L
    A.GND   ───────────────── B.GND
```

依次执行，前一个项目失败就先排查。不要在脚本运行时打开 CAN 助手。

```powershell
.\bench\start.cmd can
.\bench\start.cmd can-load
```

- `can` 依次核对 20、50、100、125、250、500、800、1000 kbit/s。每档 A 发标准数据帧、B 发扩展数据帧，分别检查控制器成功回执、对端内容和统计。回到 500 kbit/s 后测每端 16 条连续统计回复、六种 RTR 双向、A→B 24 帧突发、两端各六种非法输入和 B 只监听。2.0.5 会跳过连续统计项并显示 SKIP。
- 只监听负例中，B 主动发送预期拒发码 02，A 的 5 次发送预期均为失败码 01，同时 B 收到对应内容。这会自然增加无 ACK 与失败统计，第三个节点会破坏该测试前提。
- `can-load` 默认 10 秒，500 kbit/s 正常收发。A 标准 ID `321`、B 扩展 ID `18FF0052`，均为 8 字节数据帧，ID 用十六进制。每端每 10 ms 一帧，B 比 A 错开 5 ms。每端应提交 1,000 帧、成功 1,000 次、收到对方 1,000 帧，16 项计数中其余 13 项增量为零。发出与接收顺序、票号、方向、数据都须匹配。
- 主机单个 5 ms 时隙超时或积压到 100 帧时停止。报告记录主机 FPS、最大延迟和写耗时。主机调度超时须单独复测。电脑的发送时间无法代替 CAN 总线分析仪的线上时间戳。

## 5. 第二轮 M05、M07 本地回环

断电，拆掉全部 CAN 线及板间 GND。A 板自身 UART1 TX 接 A 板 RX，B 板自身 TX 接 B 板 RX，两板之间没有信号线。恢复两根 USB。运行前仍保持 M06 基线，脚本自动切换。**两块板同时有自环跳线时不要运行 M01。**

```powershell
.\bench\start.cmd uart
.\bench\start.cmd uart-load
```

1. `uart` 对 A、B 依次做 M05 透明 115200 8N1、9600 7E2、230400 8E1、460800 8O1、921600 8N1 和封装 115200 8N1。7 位用 129 个字节，其余每次 4096 字节。最后各测 M07 原生 USB 回环。M07 通过而 M05 失败时，先核对本板 UART1 跳线。
2. `uart-load` 用 M05 透明、921600 8N1，A、B 依次各 10 秒，目标各 80,000 B/s、800,000 字节。两板需各自通过。前后读取状态，核对无线关闭、温度和丢弃等计数。

## 6. 第三轮 M03 无线闭环

断电后**只保留 B 板 TX 接本板 RX**，A 板拆掉跳线。CAN 和其他信号线保持断开。两板各自接 USB 和天线。要求两端 2.0.6、原有绑定互指、加密开关一致。A 始终是 USB 端，选择前再次核对 MAC。

```text
电脑 → A.USB → ESP-NOW → B.TX ─┐
电脑 ← A.USB ← ESP-NOW ← B.RX ─┘
```

```powershell
.\bench\start.cmd radio
.\bench\start.cmd radio-load
```

1. `radio` 逐字节核对透明和封装回环，分别在自动、高速、均衡、远距离档进行约 9 秒内建探测。每档都退出配置再重进，测速前、中、后均检查两端实际档位。固定档不符、回退或有重试、断线、丢失均不通过。记录的 B/s 是探针吞吐。
2. `radio-load` 使用高速、可靠模式、115200 8N1 透明回环。A 发送文件样本，经 B 的 UART1 跳线原路返回，默认 10 秒，目标 10,000 B/s、100,000 字节。运行前后检查两端实际档位。这项测业务回环有效字节，和内建探针分开看。
3. 两种字节持续测试都约每 25 ms 发送一块。必须字节数和内容完全一致，尾部最多等 2 秒，收齐后再观察至少 250 ms，不得多出字节。设备丢弃、接口错误、断线增量应为零。报告 `effective_Bps` 是按主机耗时折算的有效回环吞吐。低于目标 95% 判失败，95% 至不足 100% 为计时容差内通过且 `target_met=false`，请保留实测值。95% 是台架判据，不代表设备的长期性能保证。

## 7. 结果、故障和恢复

每次 `check` 或业务测试产生一份新的 `bench/reports/日期-时间-项目.json`。波特率、温度、绑定和配置以本次实际读到的为准。进入配置前确保没有业务数据需要保留。实机项目会反复保存参数，请勿在测试中途拔线、改配置或启动别的测试。

```powershell
# 一项执行结束后立即查看返回码和最新报告
$LASTEXITCODE
$file = Get-ChildItem .\bench\reports\*.json | Sort-Object LastWriteTime -Descending | Select-Object -First 1
$r = Get-Content -LiteralPath $file.FullName -Raw -Encoding UTF8 | ConvertFrom-Json
$r.summary
$r.records | Select-Object -Last 5
```

完整通过须同时满足退出码 0、`summary.FAIL` 为 0、最后一条记录状态为 PASS 且名称等于项目名。SKIP 代表未覆盖。业务测试在首次保存前先将两端基线落盘。仅有基线、没有最终 PASS 的报告应判为中断。报告含 MAC、设备名和配置，分享前请检查。不要将本机报告提交到 GitHub。

| 症状 | 处理 |
| --- | --- |
| 只看到一台、序列号无效或重复 | 逐一插拔，确认设备管理器及数据线。只使用原生 USB，先排除其他同型号设备 |
| 端口被占用、ENTER 超时或码 2 | 关闭桌面软件、监视器和其他终端。检查口令与固件版本，口令设备走手工验收 |
| 温度或配对异常、命令 15 状态异常 | 停止负载，分别记录温度、事件、无线状态和版本。配对未结束时先等待，避免盲目重配 |
| CAN 缺回执、出现位错误或无 ACK | 先核对接线、终端、波特率、监听开关和是否在负例。未知结果不自动补发 |
| 主机调度超时 | 接电脑直连 USB，关闭高负载程序，使用 Python 3.11+，先缩短时长复测，再核对报文与统计 |
| UART 首处偏移异常、无线收不到回环 | 核对跳线所在板和 A/B 身份，先复测 M05，再看无线档位、同步与温度。测前确认双方未处于配置 |
| 出现「恢复失败」、拔线或程序被强制结束 | 停止下一项。按最初标记分别直连，读取并对照本次基线及原始 JSON，再决定如何恢复。设备身份或配置与预期不符时禁止套用其他设备的备份 |

测试不会主动清统计、重启、换绑、修改加密或恢复出厂。运行中断时尽量按一次 Ctrl+C 并等待清理结束。脚本只对可能改过的设备尝试恢复本轮 M06 基线，退出后重读并核对。若最初手动从其他模式切换到 M06，整轮完成后仍需按最初备份恢复原用途。运行结束先关闭端口，断电拆跳线，再恢复正常接线。

## 8. 固定 MAC 的命令行与扩展验收

需要复跑时可显式传入完整 MAC。以下方式不会再弹出接线确认，请先完成对应接线。三个 `-load` 命令支持 1～600 的整数秒，默认 10 秒。不要用循环跨接线自动执行。

```powershell
$macA = Read-Host 'A 板完整 MAC'
$macB = Read-Host 'B 板完整 MAC'
.\bench\start.cmd can-load --mac-a $macA --mac-b $macB --seconds 60
```

如需指定报告路径，使用 `.\bench\.venv\Scripts\python.exe -B bench\run.py can-load --mac-a $macA --mac-b $macB --seconds 60 --report .build\can-60.json`，文件必须尚不存在。更多互操作和开发检查见[台架说明](README.md)。GUI 首包、拔插、无线断线恢复、M01/M02/M04 的设备要求和配对检查见[手工验收](MANUAL.md)。
