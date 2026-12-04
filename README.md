# XMODEM UART Tools

Windows x64 串口调试工具，使用 C++17、Qt 6 Widgets 和 Qt SerialPort 实现。支持普通/HEX/ANSI 终端显示、时间戳、检索、关键字高亮、自动保存、XMODEM 烧录和独立的 Python 压测脚本。界面采用 Easycom 的 Hack 等宽字体、文渊宋体中文回退及深色 Codicons 工具栏图标。字体随程序内置，无需安装；字号仍可在「设置 → 字体大小」调整。来源与许可见 [界面素材署名](UI_ASSET_NOTICES.md)。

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
| `assets/` | 界面图标、内置字体和对应许可 |
| `tests/` | 无硬件回归、XMODEM 模拟和老化工具 |
| `examples/` | 可选 Python 压测示例 |
| `build.ps1` / `release.ps1` | 构建、部署与打包 |

## 构建与验证

需要 CMake 3.21+、Ninja、Qt 6.8（Core、Gui、Widgets、Network、SerialPort）和与该 Qt 套件匹配的 MinGW-w64。以下路径为示例，可通过参数指定实际安装位置：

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

发行 ZIP 生成在 `release/`。构建脚本不会生成签名，不会带入 `auto-gen/` 或含真实 Wi‑Fi 配置的示例。公开前见[发行检查清单](RELEASE_CHECKLIST.md)。

## 在线升级

**v0.2.23 起支持在线升级。**入口是标题栏 **关于 → 检查更新…**。程序向 `https://api.github.com/repos/hanzojian/xmodem-uart-tools/releases/latest` 查询最新正式版，版本号按整数分段比较（`1.10` 高于 `1.9`），因此 `v1.1` 与 `v1.1.0` 等价。

- **包名与校验**：只认 `uart-tool-cpp-v<版本>.zip`（与 `release.ps1` 的产物同名）。Release 附件必须带 GitHub 的 `sha256` 摘要，下载后同时核对字节数与 SHA-256，任一不符即中止，不做任何替换。
- **下载信任边界**：正式模式只通过 HTTPS 查询 `api.github.com`，发行附件仅接受 GitHub Release 下载地址及 GitHub 的签名附件域名重定向；测试模式不读取环境变量，仅接受显式的 `http://127.0.0.1:<端口>` 同源地址。API 响应、安装包体积和请求时长均有限制。
- **安装**：下载先写入临时文件，只有精确字节数和 SHA-256 都匹配才原子提交。用户需显式确认安装；串口连接、XMODEM 或脚本运行时会拒绝开始。PowerShell 助手在隔离临时目录再次校验副本摘要、ZIP 安全路径及可执行文件版本，然后备份并替换；不会触碰 `auto-gen/` 里的配置、历史和日志。
- **回滚**：新进程需在 GUI 初始化后 30 秒内用原子 ready 标记完成握手；若启动失败、提前退出、握手超时或标记不匹配，助手会恢复备份并尝试重启旧版本。握手成功后更新提交。若文件系统异常导致回滚无法完整完成，助手会保留事务目录供人工检查，并阻止后续覆盖。日志位于 `%TEMP%\uart-tool-update\run-*\update.log`。
- **本地联调**：`uart-tool-cpp.exe --update-download-test <owner/repo> http://127.0.0.1:<端口> <临时目标.zip> [当前版本]` 仅检查并下载到显式目标文件，不启动安装器、更不修改安装目录。助手安装器的端到端回归应始终在临时安装目录运行。

正式发行标签须使用 `v主.次.修订` 格式（例如 `v0.2.23`）。只有在完成[发行检查清单](RELEASE_CHECKLIST.md)中的二进制分发审核后，才能将 `release.ps1` 产出的 ZIP 作为 Release 附件上传。GitHub 自动生成的源码 ZIP 不能用于在线升级。

## 许可证

本项目源码使用 [MIT 许可证](LICENSE)。内置图标和字体按[各自的许可证](UI_ASSET_NOTICES.md)分发。Qt、MinGW 运行库及其他第三方依赖继续适用各自的许可证；项目的 MIT 许可证不覆盖这些运行库。
