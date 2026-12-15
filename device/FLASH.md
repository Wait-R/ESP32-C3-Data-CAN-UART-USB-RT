# C3Link v2.0.0 烧录说明

此包适用于 ESP32-C3-MINI-1U-H4X，芯片版本 v1.1，4 MB Flash。两台设备烧录相同文件。首次从旧工程切换时使用全部三个文件。

| 起始地址 | 文件 |
| --- | --- |
| 0x0000 | `bootloader.bin` |
| 0x8000 | `partition-table.bin` |
| 0x10000 | `c3link.bin` |

1. 在 ESP-IDF 6.1 终端中进入此目录。可用 `Get-FileHash *.bin` 与 `SHA256SUMS.txt` 比对。
2. 连接一块板，关闭占用该端口的程序。将下方的 `COM7` 改为该板的 USB Serial/JTAG 端口。此命令会覆盖原引导程序、分区表和应用。

```powershell
python -m esptool --chip esp32c3 --port COM7 write-flash --flash-mode dio --flash-freq 80m --flash-size 4MB 0x0000 bootloader.bin 0x8000 partition-table.bin 0x10000 c3link.bin
```

3. 等待镜像校验和复位完成。第二块板重复上述步骤。无需清空整片 Flash，新版不读取旧版绑定与配置。
4. 给两台安装好天线的设备供电。新设备红灯慢闪，短按任意一台，只有一个候选时自动配对。多个候选时按下目标另一台的按键。连接后空闲为绿灯，初始业务为 UART1 双向无线串口，115200 8N1。

完整项目的 `device/README.md` 包含接口定义与板级验收清单。镜像编译与摘要检查无法验证实际无线距离、串口满速稳定性、CAN 时序或温度阈值。
