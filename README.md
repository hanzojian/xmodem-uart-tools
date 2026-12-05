# XMODEM UART Tools

一款 Windows x64 串口调试工具，使用 C++17、Qt 6 Widgets 和 Qt SerialPort。可以查看设备日志、收发文本或十六进制数据、与 ANSI 终端交互，也可以通过 XMODEM 传输文件或烧录固件。

## 快速开始

- **使用预编译包**：从 [GitHub Releases](https://github.com/hanzojian/xmodem-uart-tools/releases) 下载 Windows ZIP，完整解压到可写目录，运行 `uart-tool-cpp.exe`。不要只复制 EXE；预编译包不需要另装 Qt SDK。
- **从源码运行**：安装 [Qt 官方工具](https://www.qt.io/download-qt-installer)，勾选 **Qt 6.8.3 MinGW 64-bit**、**Qt Serial Port**、**MinGW 13.1.0 64-bit**、**CMake**（3.21 及以上）和 **Ninja**。在源码根目录双击 [run.bat](run.bat)，或在 PowerShell 运行 `./run.ps1`。脚本检查环境、构建并部署到 `dist/`，然后启动程序，不会自动安装依赖。源码构建不需要 Python。

### 一键检查、构建和部署

```powershell
.\run.ps1 -Mode Check    # 只检查环境，不构建
.\run.ps1 -Mode Build    # 只构建，输出到 build/
.\run.ps1 -Mode Deploy   # 构建并部署到 dist/，不启动
.\run.ps1                # 构建、部署并启动
```

默认查找 `%USERPROFILE%\dev\Qt`、`%USERPROFILE%\Qt` 和 `C:\Qt` 的 Qt 6.8.3 套件，并使用 Qt 附带的或 `PATH` 上的 CMake 和 Ninja。自定义安装路径可以显式指定：

```powershell
.\run.ps1 -Mode Check -QtRoot 'D:\Qt\6.8.3\mingw_64' -MinGwRoot 'D:\Qt\Tools\mingw1310_64'
```

也可设置 `QT_ROOT` 和 `MINGW_ROOT`。`-QtRoot` 应指向 `mingw_64` 套件目录，不是 Qt 安装根目录；不要混用 MSVC 和 MinGW 套件。若缺少 Serial Port，用 Qt 的 Maintenance Tool 补装。对于下载的脚本，若 PowerShell 因来源标记拒绝执行，请先检查脚本并按本机策略处理，不要修改系统级策略。

## 第一次收发

1. 连接设备，在窗口顶部选择串口和波特率。根据设备设置数据位、停止位和校验位，再打开串口。
2. 在下方发送区输入文本并发送。发送原始字节时，打开**发送区**的 `0x`，输入 `48 69` 并关闭追加换行，实际发送两个字节 `0x48 0x69`。
3. 在上方接收区查看返回数据。**接收区**的 `0x` 和时间戳按钮独立控制显示，不影响发送格式。

| 场景 | 操作 |
| --- | --- |
| 搜索设备日志 | 在普通接收模式按 `Ctrl+F`；支持正则、区分大小写和全词匹配，也可在设置中配置关键字高亮。 |
| 交互式终端 | 点击接收区的终端按钮；支持 ANSI 颜色和光标控制序列。 |
| 重发指令 | 从发送历史或扩展命令面板取用指令，可定时发送并按需追加 CR、LF 或 CRLF。 |
| 保存日志 | 点击接收区保存按钮导出，或在设置中配置自动保存。 |
| XMODEM | **开始烧录**前核对固件、地址和擦除范围；设备已处于 XMODEM 接收态时用**开始传输文件**，它不会再触发 BOOT 或擦除。 |

### Python 脚本（可选）

从标题栏「脚本」选择已安装依赖的解释器和可信的 `.py`。主窗口可继续接收独立的 Debug 口，但脚本使用的 AT 口不要被其他程序占用。[Wi-Fi 压测示例](examples/wifi_sta_ap_stress.py)需 `pyserial` 和相应 AT 指令支持；请复制到本地再填写 Wi-Fi 信息，不要提交个人凭据。

## 配置、日志与手动更新

配置、历史、扩展命令和默认日志存放在 EXE 同目录的 `auto-gen/`。一键部署会保留 `dist/auto-gen/`，但会重新生成 `dist/` 的其他内容；请将自定义资料和日志保存在 `dist/` 外。

当前源码不包含应用内在线更新。手动换版时请先退出旧程序并备份 `auto-gen/`，再将新版完整解压到新目录，按需复制备份。旧 Release 的二进制不随 `main` 更新。

## 回归与打包

构建后，使用包含 Qt、MinGW 运行库路径的 PowerShell 环境执行 `ctest --test-dir build --output-on-failure`。回归覆盖核心逻辑、接收和 XMODEM 模拟，不代替实际设备验收。

```powershell
.\run.ps1 -Mode Package  # 生成 release/uart-tool-cpp-v<版本>.zip
```

打包使用全新部署目录，不打入 `auto-gen/`，不会覆盖同版本 ZIP 或部署目录。公开分发前核对[发行检查清单](RELEASE_CHECKLIST.md)，包括第三方运行库的许可、对应源码和 SHA-256。

## 许可证与界面素材

项目源码采用 [MIT 许可证](LICENSE)。界面参考 [Easycom](https://github.com/bugman-cn/easycom)，使用内置 Hack、文渊宋体以及深色 Codicons 等素材，具体来源和许可见[界面素材署名](UI_ASSET_NOTICES.md)。Qt、MinGW 及其他第三方运行库仍适用各自的许可。
