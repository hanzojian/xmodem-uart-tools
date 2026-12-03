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

## 从源码构建 Windows x64 EXE

下面的命令在 **PowerShell** 中执行。已验证的组合是 **Qt 6.8.3 + MinGW-w64 13.1.0（64 位）+ CMake + Ninja**。编译桌面程序不需要 Python、PySide6 或 Visual Studio。

### 1. 下载源码

如果已安装 [Git for Windows](https://git-scm.com/download/win)：

```powershell
git clone https://github.com/hanzojian/xmodem-uart-tools.git
Set-Location .\xmodem-uart-tools
```

如果没有 Git，直接[下载 main 分支源码 ZIP](https://github.com/hanzojian/xmodem-uart-tools/archive/refs/heads/main.zip)，解压后进入包含 `CMakeLists.txt` 和 `build.ps1` 的目录（通常是 `xmodem-uart-tools-main`）。这个 ZIP 是**源码**，里面没有可运行的 EXE。GitHub 未提供预编译包时，需要按下文自行编译。

### 2. 安装缺少的工具

| 需要 | 没有时怎么做 |
| --- | --- |
| **Qt 6.8.x，MinGW 64 位桌面套件** | 使用 [Qt 官方在线安装器](https://www.qt.io/download-qt-installer)，选自定义安装，勾选 Qt 6.8.3 的 **MinGW 64-bit** 和附加库 **Qt Serial Port**（如果单独列出）。Core、Gui、Widgets 随桌面套件安装。若列表没有旧版本，检查安装器的归档版本筛选。 |
| **与 Qt 套件匹配的 MinGW-w64** | 在 Qt 安装器的 **Developer and Designer Tools** 中安装对应的 **MinGW 13.1.0 64-bit**（用于上述已验证套件）。不要把 `msvc*_64` 的 Qt SDK 与 MinGW 混用。 |
| **CMake 3.21 或更高** | 可用 Qt 安装器附带的 CMake，或从 [CMake 官网](https://cmake.org/download/) 安装 Windows x64 版本并添加到 PATH。 |
| **Ninja** | 可用 Qt 安装器附带的 Ninja，或从 [Ninja 官方 Releases](https://github.com/ninja-build/ninja/releases) 下载 Windows 版，将 `ninja.exe` 解压到自己的工具目录，并把该目录添加到 PATH。 |

Qt 可以装到当前用户可写的目录。如果已装 Qt 但缺少组件，可用 Qt 安装目录中的 `MaintenanceTool.exe` 添加，不需要重装。没有管理员权限时，优先使用用户目录或组织批准的安装渠道。

### 3. 设置路径并验证工具

按**实际安装位置**改下面三行。`$qt` 是包含 `bin/windeployqt.exe` 和 `lib/cmake/Qt6` 的套件目录，不是 Qt 安装根目录；`$mingw` 是包含 `bin/g++.exe` 的工具链目录。如果 CMake 和 Ninja 已在 PATH，可以保留已有的 PATH，只加入 Qt 和 MinGW 的 `bin`。

```powershell
$qtHome = 'C:\Qt'
$qt = Join-Path $qtHome '6.8.3\mingw_64'
$mingw = Join-Path $qtHome 'Tools\mingw1310_64'
$env:PATH = "$qt\bin;$mingw\bin;$qtHome\Tools\CMake_64\bin;$qtHome\Tools\Ninja;$env:PATH"

cmake --version
ninja --version
& "$mingw\bin\g++.exe" --version
Test-Path "$qt\lib\cmake\Qt6SerialPort\Qt6SerialPortConfig.cmake"
Test-Path "$qt\bin\windeployqt.exe"
```

最后两行都应输出 `True`。这里设置的 PATH 只对当前 PowerShell 会话生效；换窗口后请重新执行本节的路径设置，或使用已配好的环境变量。

### 4. 编译、运行和测试

在同一个窗口、源码根目录执行：

```powershell
.\build.ps1 -QtRoot $qt -MinGwRoot $mingw
.\build\uart-tool-cpp.exe
```

成功后会生成 `build/uart-tool-cpp.exe`。这是**开发环境用的 EXE**，在上一步设置了 PATH 的终端里运行；不要只把它复制给没有 Qt 的电脑。可选的无硬件回归（从源码根目录运行）：

```powershell
ctest --test-dir .\build --output-on-failure
```

这些回归不代替实机的串口、驱动和烧录验证。

### 5. 打包成无需安装 Qt 的 ZIP

```powershell
.\release.ps1 -QtRoot $qt -MinGwRoot $mingw
```

这会构建 Release，并用 `windeployqt` 收集 EXE 所需的 Qt DLL、插件和 MinGW 运行库。以 0.2.21 为例：

- `release/uart-tool-cpp-v0.2.21/uart-tool-cpp.exe`：部署目录里的 EXE，运行库和插件在同目录及子目录。
- `release/uart-tool-cpp-v0.2.21.zip`：完整包。把整个 ZIP 解压到新目录，再运行其中的 `uart-tool-cpp.exe`；目标电脑不需要装 Qt、CMake、Ninja 或 MinGW。

如果已用上述默认 Release 配置构建，且只想打包，可以给同一条命令加 `-SkipBuild`。脚本不会覆盖同版本包；需要再打同版本时，先把已有 ZIP **和同名目录**移到备份位置，注意保留目录里已有的 `auto-gen/`。公开分发前请核对[发行检查清单](RELEASE_CHECKLIST.md)；打包脚本不会进行代码签名，也不打入本机日志、配置或 Wi-Fi 凭据。

### 常见问题

| 报错或现象 | 处理办法 |
| --- | --- |
| `cmake` 或 `ninja` 找不到 | 安装缺少的工具，将对应目录加入当前 PowerShell 的 PATH，然后重跑版本命令。 |
| 找不到 `Qt6Config.cmake` 或 `Qt6SerialPortConfig.cmake` | 检查 `$qt` 是否指向 `mingw_64` 套件，并在 Qt 安装器里补装 Qt Serial Port。 |
| 换过 Qt 或编译器后 CMake 仍引用旧路径 | 关闭正在运行的构建产物，备份并移走旧 `build/` 目录（里面可能有开发运行生成的 `auto-gen/`），再重新构建。 |
| PowerShell 不允许运行脚本 | 先检查 `Get-ExecutionPolicy -List`。下载的脚本若仅受 `RemoteSigned` 的下载标记影响，审阅并信任后可对这两个文件执行 `Unblock-File -LiteralPath .\build.ps1, .\release.ps1`；若由公司策略禁止，则使用获批的运行方式，不改机器级策略。 |
| 缺少 Qt DLL 或提示找不到 Windows 平台插件 | 不要只复制裸 EXE。重新解压完整发行 ZIP，保留 DLL 和 `platforms/` 子目录。 |

## 许可证

本项目源码使用 [MIT 许可证](LICENSE)。内置图标和字体按[各自的许可证](UI_ASSET_NOTICES.md)分发。Qt、MinGW 运行库和其他第三方依赖继续适用各自的许可证；MIT 不覆盖由部署工具复制到 Windows 发行包中的第三方文件。源码仓库不包含这些运行库。
