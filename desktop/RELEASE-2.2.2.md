# C3Link 2.2.2 · Windows 桌面版

请把两块板固件和上位机配套更新至 2.2.2。本版是 2.2.1 的补丁发布，保持原有管理协议、配置字段、六分区布局、绑定和历史布局；固件、桌面应用、安装包与下载文件名统一为 2.2.2。固件烧录方法见[烧录说明](../device/FLASH.md)，升级与兼容性确认见[快速开始](../docs/快速开始.md)。

## GitHub Release

2026-12-29 发布 [C3Link v2.2.2 · GitHub Release](https://github.com/Wait-R/ESP32-C3-Data-CAN-UART-USB-RT/releases/tag/v2.2.2)。Release 页面提供 `C3Link_Firmware_2.2.2.zip`、`C3Link_2.2.2.zip`、`C3Link_2.2.2_x64-offline-setup.exe` 和 `C3Link_2.2.2_x64-WebView2.zip`，并附 `SHA256SUMS.txt`、逐文件 `.sha256` 以及 `build-consistency.json` 与 `build-consistency.md`。

本地发布目录由 `./build-local.ps1 -Task Release` 从干净的 `main` 构建生成；其 `构建一致性.json` 记录构建提交号、工作区状态、ESP-IDF 版本、编译器摘要和镜像摘要。具体提交、文件大小与 SHA-256 以 Release 附件、`SHA256SUMS.txt` 和 `构建一致性.json` 为准；不要将 GitHub 自动生成的 “Source code” 压缩包当作固件包。

2026-12-29 实际发布记录：源码提交 `0ba74db6548ad9bcb574921a8a31f55b65d15e6ebfd5b72967587b363109cb03`（`main`，`gitDirty=false`），打包时间 `2026-12-29T17:34:28+08:00`，本地目录 `dist/C3Link-2.2.2-20261229-173225`；GitHub Release 已于 `2026-12-29T09:45:40Z` 正式发布并设为 latest，11 个资产的名称、大小和 `sha256:` digest 均经 API 逐项复核。应用镜像 `c3link.bin` 为 812,912 字节、SHA-256 `9eebf23e0f4dc77be7b44c63b2342ba29fe83108f869981fe76e8b8f25d935bc`；四个主要交付包：`C3Link_Firmware_2.2.2.zip` 566,923 字节 `add043ab216cfa7f7d323b8cb29063fe815d632815f2d61d33f2d6892b7dd8e8`；`C3Link_2.2.2.zip` 9,170,442 字节 `ca3be7ce065c38d816bd5b1c64329da348900a6b784d5e986dc8fa23035baf70`；`C3Link_2.2.2_x64-offline-setup.exe` 309,134,636 字节 `34d61f8bca8c2f22221bd8c968fdc7f4392817935d3a12b2e299cda0d0e94217`；`C3Link_2.2.2_x64-WebView2.zip` 459,619,094 字节 `21bf5fd12c770b9938b630acf7a4c888ca3ecee561cb3473de1345050e34b06f`。

## 升级与兼容性

- **标准 2.2.1、2.2.0（含 2026-12-22 CAN 配置会话修订）或 2.1.0 → 2.2.2**：确认两块板分区相同后，可分别只写应用分区 `0x10000`（`python -m esptool --chip esp32c3 --port COM10 write-flash 0x10000 c3link.bin`）。引导程序、分区表、原设置、绑定、配对和长期历史记录保留。
- **标准 2.0.x → 2.2.2**：两台板都必须同时写入新版分区表与应用，原标准布局下的设置和绑定保留。单独写应用会缺少诊断分区。
- **首次从 v1 或空板**：两台都按烧录说明完整写入引导程序、分区表和应用，完成后重新配对。不要整片擦除或混用旧桌面、旧协议。
- 2.2.2 的两块板和上位机需配套使用。固件身份上报 `2.2.2`；桌面只接受同版配套。

## 包含内容

- 2026-12-26 的固件修订：在本端配置会话切换边界分批结算已到达的 TWAI 中断与故障事件，避免故障历史的会话位归错；不改变线上格式、配置字段或分区布局。
- 2026-12-26 的台架修订：CAN 负载收尾与恢复前持续检查迟到/重复回执和残留数据；`can-config` 增加双节点 M05 单次无 ACK 探针并在切换后独立核对计数；Windows `--precise-host` 将优先级初始化移出首个发送时隙，并记录/恢复优先级状态。
- 2026-12-26 的构建与发布修订：`build-source.ps1` / `release-consistency.ps1` 将 Git 提交、工作区状态、ESP-IDF 版本、编译器和三个镜像摘要写入构建来源记录，历史交付包默认只读复核。
- 2026-12-27 的协议注释更正与双节点回归：区分管理识别码、ENTER 口令和组织校验，说明封装 USB 在会话外处理 ENTER、双端无线状态及测试报告长度，并补全队列清理与上电恢复说明。
- 桌面应用、固件和安装包版本字段统一更新为 2.2.2；不新增业务协议命令或配置字段。

## 验证范围与边界

软件回归：2026-12-26～27 的九组主机 C 测试及 Node 互操作（84 条 PASS）、97 项 Python 台架测试、73 次协议互通、桌面构建/数据/界面/联调检查、ESP-IDF 编译和本地固件打包通过；2.2.2 发布前由 `build-local.ps1 -Task Release` 重新执行完整检查并构建发布包，结果记录在仓库 [验证记录](../验证记录.md)。

实板：2026-12-29 在两块 C3Link 上烧录并回读校验当前功能修订（812,912 字节，SHA-256 `b8cff4e15f32a5cc88facea6a96ddcb4a17b889e9479ec74557df443b4862500`，版本字段为 2.2.1、ELF 含 `wired_can_boundary`/`report_events`），完成 M06 CAN（`check`、`can-config`、`can`、`can-load` 10 秒默认及 10/60 秒 `--precise-host`）、M05/M07 UART（`uart`、`uart-load` 10 秒）、M03 无线（`radio`、`radio-load` 10 秒）全部 PASS；桌面端完成 M06 CAN 助手手工测试（标准/扩展/远程帧、100 ms×10 定时、收发计数、保存记录）。2.2.2 只将版本元数据更新为 `22 02` 并重新构建，未再重复实板测试。

未完成或未覆盖：M01 无线串口、M02 无线 CAN 桥、M04 远端 CAN 需要额外适配器或第三个 CAN 节点，未实测；桌面端串口助手文件回环/限速/取消、拔插恢复、无线断线重连、长稳温升与 M03 600 秒复测未在 2.2.2 上执行；人工 GUI 全流程和空白系统安装未验证。2.2.2 的镜像摘要、完整软件检查输出和发布复核见[验证记录](../验证记录.md)。

## 发布文件与校验

本地发布目录名称形如 `dist/C3Link-2.2.2-<时间戳>`，包含：`C3Link_2.2.2_x64-Portable-WebView2/`、`C3Link_2.2.2_x64-WebView2.zip`、`C3Link_2.2.2_x64-offline-setup.exe`、`C3Link_2.2.2.zip`、`C3Link_Firmware_2.2.2.zip`、`构建一致性.json`、`构建一致性.md`、`SHA256SUMS.txt` 和各 `.sha256` 文件。`dist/latest.json` 只有在记录核对通过后才会指向新目录。