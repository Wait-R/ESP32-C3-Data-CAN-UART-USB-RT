# C3Link v1 · 历史版本

本分支归档早期 ESP32-C3 数据收发器固件与网页版调试助手。新项目请用 [`main` 分支上的 C3Link 2.0](https://github.com/Wait-R/ESP32-C3-Data-CAN-UART-USB-RT/tree/main)。调试旧设备时，建议使用本分支的固件和助手成套联调，不要假设与 2.0 的配对、配置或协议兼容。

## 目录

| 目录 | 用途 |
| --- | --- |
| [`firmware/`](firmware/) | ESP-IDF 6.1 工程。使用 ESP32-C3 的 UART1、TWAI（经典 CAN）和 USB Serial/JTAG，通过 ESP-NOW 做双向转发。 |
| [`assistant/`](assistant/) | 静态网页调试助手，含内置模拟器、Web Serial 串口方式和可选的本机 HTTP 桥。无需 `npm install`。 |

## 固件：编译和烧录

在已激活 ESP-IDF 6.1 的终端中，从仓库根目录运行：

```text
cd firmware
idf.py build
idf.py -p COM10 flash monitor
```

`COM10` 改成实际串口；烧录前关闭占用端口的程序。使用的是 ESP32-C3、4 MB Flash，项目已在 CMake 中设置目标芯片。两台板应使用同一版本固件。详见[固件 README](firmware/README.md)和[固件设计说明](firmware/docs/固件设计说明.md)。

## 调试助手：先用模拟器，再接板

1. 用 Chrome 或 Edge 打开 [`assistant/index.html`](assistant/index.html)。没有硬件时，把传输方式选成「内置模拟器」并打开连接。
2. 接真板时换成「Web Serial 串口」，选择对应 COM 口，使用与设备一致的串口参数。USB 线需要支持数据传输。
3. 需要脚本访问时，在 `assistant/` 执行 `node bridge.cjs`。桥默认只监听本机 `127.0.0.1:8787`；在页面的「AI 接口」页连接桥即可。不要把调试桥映射到公网。

详见[助手操作手册](assistant/README.md)和[AI 与脚本接口](assistant/docs/AI与脚本接口.md)。

> 这是旧版本归档，不包含 2.0 的 Tauri 桌面程序或新版协议。本次入库检查文件、配置与文档入口，未用真实板卡复测。
