# XMODEM UART Tools

Windows x64 串口调试工具，使用 C++17、Qt 6 Widgets 和 Qt SerialPort 实现。支持普通/HEX/ANSI 终端显示、时间戳、检索、关键字高亮、自动保存、XMODEM 烧录和独立的 Python 压测脚本。字体使用系统等宽字体和系统回退，不随包分发字体文件。

## 使用预编译包

解压整个 ZIP，再运行 `uart-tool-cpp.exe`；不要单独复制 EXE。初次启动会在同目录创建 `auto-gen/`，用于配置、历史和日志。更新时请保留这个目录。未签名构建可能触发 SmartScreen，企业分发请使用经批准的签名和软件分发渠道。

### XMODEM

- **开始烧录**：按目标设备的 BOOT 流程配置并传输。先核对固件、地址和擦除范围；不要按默认长度推断整片 Flash 容量。
- **开始传输文件**：设备已通过 AT/BOOT 终端进入 XMODEM 接收态时用这个按钮。工具不重复触发 BOOT 或发送擦除指令，传输成功后发送 `g <地址>`。以目标设备的启动日志确认固件实际运行。

### Python 压测（可选）

Python 不是桌面工具的构建或启动依赖。点标题栏「脚本」，从自动发现的解释器中选择已安装依赖的环境，再选择可信的 `.py`。界面显示标准输出、错误和退出状态；脚本自行管理串口与日志，工作目录为脚本所在目录。可保留另一个 Debug 口在主窗口接收，脚本使用的 AT 口不要被工具或其他程序占用。点击「停止」可能终止进程及子进程，未写完的日志和脚本清理代码不保证执行。

[Wi-Fi STA/SoftAP 示例](examples/wifi_sta_ap_stress.py) 默认 `COM12 / 115200 / 10 轮`。请复制到本地再填 SSID、密码；不要把填过密码的脚本提交到仓库。使用所选解释器执行 `python -m pip install pyserial`。示例需要固件支持 `QSTAAPINFO`、`QSTASTOP`、`QSOFTAP`、`QSOFTAPSTOP` 及其状态上报；开始时 STA 和 SoftAP 均应关闭。

## 工程目录

| 路径 | 用途 |
| --- | --- |
| `src/` | C++ 应用、串口线程、XMODEM、脚本启动器及 Windows 版本资源 |
| `assets/` | 界面图标 |
| `tests/` | 无硬件回归、XMODEM 模拟和老化工具 |
| `examples/` | 可选 Python 压测示例 |
| `build.ps1` / `release.ps1` | 构建、部署与打包 |

## 构建与验证

需要 CMake 3.21+、Ninja、Qt 6.8（Core、Gui、Widgets、SerialPort）和与该 Qt 套件匹配的 MinGW-w64。以下路径为示例，可通过参数指定实际安装位置：

```powershell
$qt = "$env:USERPROFILE\dev\Qt\6.8.3\mingw_64"
$mingw = "$env:USERPROFILE\dev\Qt\Tools\mingw1310_64"
$env:PATH = "$qt\bin;$mingw\bin;$env:PATH"
.\build.ps1 -QtRoot $qt -MinGwRoot $mingw
ctest --test-dir build --output-on-failure
```

维护者可在隔离目录中额外运行 `uart-tool-receive-tests.exe --python-script-sim <python.exe>`、`--ansi` 或 `--soak`。这些检查不代替真实设备、驱动及固件验收。

```powershell
.\release.ps1 -QtRoot $qt -MinGwRoot $mingw
```

发行 ZIP 生成在 `release/`。构建脚本不会生成签名，不会带入 `auto-gen/` 或含真实 Wi‑Fi 配置的示例。公开分发预编译包前，请核对[发行检查清单](RELEASE_CHECKLIST.md)。如需移植烧录模块，见 [XMODEM 移植指南](XMODEM移植指南.md)。

## 许可证

本项目源码使用 [MIT 许可证](LICENSE)。Qt、MinGW 运行库和其他第三方依赖继续适用各自的许可证；MIT 不覆盖由部署工具复制到 Windows 发行包中的第三方文件。源码仓库不包含这些运行库，也不包含字体文件。
