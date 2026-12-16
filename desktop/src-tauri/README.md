# C3Link 2.0 桌面端

## 启动

发布文件位于仓库根目录下的 `dist/desktop`。目标系统是 Windows 10 或 11 x64。当前 C3Link 构建未做代码签名。

### 自带 WebView2 的版本

- Windows 11 直接试用时，打开 `C3Link_2.0.0_x64-Portable-WebView2` 目录中的 `C3Link.exe`。在其他电脑上请把 `C3Link_2.0.0_x64-WebView2.zip` 完整解压到本机可写目录。保留 `WebView2` 目录和 `WebView2Loader.dll`。应用优先使用系统已安装的 WebView2，未检测到时使用包内固定版本。便携版的配置和临时文件保存在程序旁的 `UserData` 目录，转发时请使用原始 ZIP。
- Windows 10 或需要安装时，运行 `C3Link_2.0.0_x64-offline-setup.exe`。安装包自带完整的微软 Evergreen x64 安装程序，目标机缺少运行时就从本地安装，已有则直接复用。两个自带运行时的包各自附有同名 `.sha256` 文件。
- 便携压缩包和离线安装包只需选择一个。便携版请勿放在网络共享盘运行。Windows 10 的解压目录可能需要额外的应用容器读取权限，建议选择离线安装版。详见 [微软 WebView2 分发说明](https://learn.microsoft.com/microsoft-edge/webview2/concepts/distribution)。

### 轻量版本

以下两种小体积版本要求电脑已安装 WebView2 Runtime。

- 安装版运行 `C3Link_2.0.0_x64-setup.exe`，默认安装给当前 Windows 用户。
- 便携版将 `C3Link_2.0.0_x64-portable.zip` **完整解压到同一文件夹**，再启动 `c3link.exe`。GNU 构建随附的 `WebView2Loader.dll` 要和主程序放在一起。
- `SHA256SUMS.txt` 记录这两个发布文件的摘要。可在 PowerShell 中通过 `Get-FileHash -Algorithm SHA256` 核对。

无硬件试用时打开 `SIM-A`，进入配置后查看本端和对端，退出配置后试用串口助手。打开 `SIM-B` 可以测试多设备操作。模拟器返回合成测量值，实际性能需要实机测试。

使用硬件时选择对应的 COM 端口。通过 USB 转 UART 工具接入 UART1 时，主机串口参数须匹配设备。打开端口和重新连接均不自动发送配置命令。直接使用 UART1 配置设备后，若 UART 参数发生变化，退出配置时软件会尝试以新参数重开串口。拔插后只有原 COM 号不变且 VID、PID 和序列号可以唯一识别原设备时才自动连接，其他情况请重新选择端口。

## 本地脚本

仅当需要时，在桌面应用的脚本页启动 HTTP 桥。它只监听 `127.0.0.1:8787`。桥运行期间，其他本机进程也可通过它操作设备和读取数据，用完后请关闭。桥不提供网页跨域调用，不接受带有 `Origin` 或 `Sec-Fetch-Site` 的浏览器请求。

用 PowerShell 依次运行下列示例。示例使用未打开的模拟器，避免向物理设备发送数据。

```powershell
$base = 'http://127.0.0.1:8787/api'
Invoke-RestMethod "$base/ping"
Invoke-RestMethod "$base/methods"

function Invoke-C3Simulation([string]$Method, [object[]]$Params = @()) {
    $payload = @{ method = $Method; target = 'SIM-A'; args = $Params } |
        ConvertTo-Json -Depth 10 -Compress
    $result = Invoke-RestMethod "$base/call" -Method Post -ContentType 'application/json' -Body ([Text.Encoding]::UTF8.GetBytes($payload))
    if (-not $result.ok) { throw $result.error }
    $result.data
}

Invoke-C3Simulation 'connect' @('SIM-A')
try {
    Invoke-C3Simulation 'enter'
    Invoke-C3Simulation 'query'
    Invoke-C3Simulation 'exit'
    Invoke-C3Simulation 'send' @('Hello')
    Invoke-C3Simulation 'log'
} finally {
    Invoke-C3Simulation 'disconnect'
}
```

`GET /api/ping` 返回桥状态，`GET /api/methods` 返回当前应用支持的方法。`POST /api/call` 接收包含 `method`、`args` 和 `target` 的 JSON 对象。`connect` 的首个参数是要打开的端口名。操作已连接设备时建议每次都传 `target`。`state` 读取缓存，`query` 仅在配置中主动查询。应用返回 `{ "ok": true, "data": ... }` 或 `{ "ok": false, "error": ... }`。单次请求体上限为 1 MiB，按接收顺序执行，等待应用应答最长 15 秒。写入超时后应先查询结果，避免重复操作。

页面内部还提供 JavaScript 接口，例如 `window.C3.cmd("state", [], "SIM-A")`。实际方法在 `../src/engine/script.ts` 中定义，旧版 `C3+` 命令不适用。

## 构建与测试

在 Windows x64 的 PowerShell 中执行。需要 Node.js 和 npm、Rust 的 Windows x64 工具链及相应的编译器。可选用 MSVC 配合 Visual Studio 的 C++ 桌面开发工具，或 GNU Rust 配合包含 `gcc` 和 `windres` 的 MinGW-w64。此次构建使用 Node 24、GNU Rust 1.100.1 和 MinGW-w64 GCC 16.2。依赖版本受 `../package-lock.json` 与 `Cargo.lock` 约束。

```powershell
# 从项目根目录开始
Set-Location desktop
npm.cmd ci
.\src-tauri\build.ps1
```

首次准备依赖和 NSIS 打包工具需要网络。构建脚本会编译 Vue 界面、运行 Rust 测试、嵌入前端静态资源，最后生成安装包、便携包和 SHA-256 清单。Cargo 产物与 NSIS 缓存位于 `.build/native/target`。本工作区若保留了 `.build/native/tools/bin` 下的临时 Rust 工具链，可在 `desktop` 下执行 `.\src-tauri\build.ps1 -LocalTools -Offline` 复用完整的本地缓存。换机时可以直接使用已安装的工具链，不需要复制临时目录。

调试前端执行 `npm.cmd run dev`，浏览器模式可操作模拟器。调试原生串口与 HTTP 桥需使用 `npm.cmd run tauri -- dev`。只运行原生测试时从 `desktop/src-tauri` 执行 `cargo test --release --locked`。这些测试覆盖串口参数、二进制收发、短写、保存名称及本地 HTTP 请求和任务匹配。真实 COM 设备的插拔重连、USB/UART 高速压力、串口驱动差异和安装卸载仍需在目标电脑验证。

### 自带运行时的打包方式

在 `desktop` 下执行 `./src-tauri/package-webview.ps1` 生成固定版。脚本会核对微软 CAB 的 SHA-256、签名和版本，在隔离的构建目录将 Tauri 配置设为 `fixedRuntime`，同时生成可运行目录、ZIP 和校验文件。复用已缓存的本机构建工具和运行时可加 `-LocalTools -Offline`。再次打包前请先将同名旧目录、ZIP 和校验文件另存。更新固定版时请同时更新脚本中的微软官方下载地址、版本和期望摘要。

已有常规构建产物时，使用同一个 Rust 工具链与同一 `CARGO_TARGET_DIR`，在 `desktop` 下执行 `npm.cmd run tauri -- bundle --ci --bundles nsis --no-binary-patching --features custom-protocol --config src-tauri/tauri.offline.conf.json`。将生成的 NSIS 包另存为带 `-offline-setup.exe` 后缀的文件。首次打包需要下载完整的运行时安装文件。目标电脑使用时无需联网下载运行时。
