# C3Link v2.0.2 烧录说明

## 从固件 2.0.0 / 2.0.1 更新

**两块板都要更新到 2.0.2。** 本版修正 M05/M06 本地直通模式正常业务期间仍常开 Wi-Fi/ESP-NOW 的问题，并补充 CAN 故障分类事件；Windows 上位机请同时使用 **2.0.2**，以便显示“无线已关闭”和新增事件。分区表、配置协议、NVS 绑定与配置记录保持兼容。以下方法仅适用于已经使用 `device/` 工程 2.0.0 或 2.0.1 标准分区表的设备。空板或从 v1 切换时请按下一节完整烧录。

关闭占用串口的程序，在 ESP-IDF 6.1 终端中将 `COM7` 换成当前设备的端口。每块板任选下面一种方式，只写入应用分区。无需执行整片擦除。

从源码更新时，在 `device/` 目录执行

```powershell
idf.py -p COM7 app-flash
```

从发布包更新时，先将 `Get-FileHash *.bin -Algorithm SHA256` 的结果与 `SHA256SUMS.txt` 对照，再在解压目录执行

```powershell
python -m esptool --chip esp32c3 --port COM7 write-flash 0x10000 c3link.bin
```

### 检查升级结果

1. 给两块板上电，分别核对固件版本为 **2.0.2**。已有绑定的设备先观察是否自动回连；若曾经出现加密配对超时，本次已包含 2.0.1 的主密钥一致性修正。
2. 若尚未绑定，装好外置天线后保持另一台上电且未进入配置。从上位机连接一台，进入配置并点击一次“发起配对”。只有一个可用候选时对方自动应答。存在多个候选或目标已绑定时，在目标板短按一次确认。
3. 蓝灯闪烁表示正在握手。配对成功后应能读到对端 MAC 和两端参数。仍在配置时灯光为黄色呼吸，退出配置后默认无线串口模式空闲时亮绿灯。
4. 将一端或两端切到 **M06**（USB 转本机 CAN；M05 同理）并应用保存。退出配置、正常收发后重新进入配置读取状态快照，设备概览的“无线状态”应显示 **无线已关闭**；已绑定对端 MAC 仍会保留。切回 M01～M04 并应用后，该处应恢复为无线运行状态（显示 RSSI 或离线）。在 M05/M06 下通过配置或按键发起配对时，射频会临时唤醒，配对完成后再次关闭。
5. 两端断电重启后检查无线模式能否自动回连。若约 30 秒后配对仍超时，请保留事件记录、两端固件版本和灯光变化，先核对是否存在旧绑定。

## 首次烧录或从 v1 完整升级

此包适用于 ESP32-C3-MINI-1U-H4X，芯片版本 v1.1，4 MB Flash。两台设备烧录相同文件。首次从旧工程切换时使用全部三个文件。

| 起始地址 | 文件 |
| --- | --- |
| 0x0000 | `bootloader.bin` |
| 0x8000 | `partition-table.bin` |
| 0x10000 | `c3link.bin` |

1. 在 ESP-IDF 6.1 终端中进入此目录。用 `Get-FileHash *.bin -Algorithm SHA256` 与包内 `SHA256SUMS.txt` 比对后再写入。
2. 用支持数据传输的 USB-C 线连接一块板，关闭占用该端口的上位机或串口终端。将下方的 `COM7` 改为该板的 USB Serial/JTAG 端口。此命令会覆盖原引导程序、分区表和应用。

```powershell
python -m esptool --chip esp32c3 --port COM7 write-flash --flash-mode dio --flash-freq 80m --flash-size 4MB 0x0000 bootloader.bin 0x8000 partition-table.bin 0x10000 c3link.bin
```

3. 等待镜像校验和复位完成。第二块板重复上述步骤。无需清空整片 Flash，新版不读取旧版绑定与配置。
4. 给两台安装好天线的设备供电。新设备红灯慢闪，短按任意一台，只有一个候选时自动配对。多个候选时按下目标另一台的按键。连接后空闲为绿灯，初始业务为 UART1 双向无线串口，115200 8N1。

## 常见连接问题

- **找不到 COM 口**：换一根确认能传数据的 USB 线，直接连接电脑；在设备管理器里拔插一次，确认哪个端口随板卡出现或消失。
- **VS Code 提示 OpenOCD 未运行**：使用板载 USB 虚拟串口时，选择 `ESP-IDF: Flash (UART) your Project`，不要选 JTAG 烧录。上面的 `esptool` 命令也不需要 OpenOCD。见 [Espressif 的烧录方式](https://docs.espressif.com/projects/vscode-esp-idf-extension/en/latest/flashdevice.html)。
- **串口可见但连不上下载器**：先排除端口占用，再重试自动连接。SW1（GPIO0）是配对键，不是 BOOT；ESP32-C3 在复位时以 GPIO9 为低、GPIO8 为高进入 ROM 串口下载模式。若需手动进入，先核对该版 PCB 的原理图和可用焊盘。见 [Espressif 的启动模式说明](https://docs.espressif.com/projects/esptool/en/latest/esp32c3/advanced-topics/boot-mode-selection.html)。
- **两块 M06 之间 CAN 收不到**：M06 只走“USB ↔ 本机 CAN”，不经过无线。确认两块板各自由 USB 连接电脑、都选择 M06；CAN_H 对 CAN_H、CAN_L 对 CAN_L，并共地；两端波特率一致，总线两端有合适的 120 Ω 终端。先进入配置确认 CAN 为“正常收发”而非只监听，再退出使用 CAN 助手。2.0.2 会在状态快照的最近事件中显示 CAN 无 ACK、位错误、格式/填充错误、总线关闭、仲裁丢失、启动失败或发送失败。若发送端持续报位/格式错误而接收端完全无收帧，断开总线后单独测量故障板的 CAN_TXD（GPIO7，空闲应为高电平）；若被板内拉低，重点检查该板 TJA1051、GPIO7 焊接或短路。若 TX 空闲已为高且能正常输出高/低，但发送仍报位错误，应检查 TJA1051 的 RXD（引脚 4）到 ESP32-C3 GPIO6 是否连通、收发器供电/接地及焊接，必要时更换收发器；本次“先 TX 被拉低、重焊后转为 RX 回环异常”的完整实机定位过程见[验证记录](../验证记录.md)。

完整项目的 `device/README.md` 包含接口定义与板级验收清单。镜像编译与摘要检查无法验证实际无线距离、串口满速稳定性、CAN 时序或温度阈值。
