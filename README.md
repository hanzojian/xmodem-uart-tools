# XMODEM UART Tools

一款 Windows x64 串口调试工具，使用 C++17、Qt 6 Widgets 和 Qt SerialPort。可以查看设备日志、收发文本或十六进制数据、与 ANSI 终端交互，也可以通过 XMODEM 传输文件或烧录固件。

## 快速开始

- **只想使用软件**：从 [GitHub Releases](https://github.com/hanzojian/xmodem-uart-tools/releases) 下载 Windows ZIP，完整解压后运行 `uart-tool-cpp.exe`，无需安装 Qt。
- **运行当前源码（无 OTA）**：[下载 `main` 源码 ZIP](https://github.com/hanzojian/xmodem-uart-tools/archive/refs/heads/main.zip) 或克隆仓库，解压或进入项目目录，**双击 [run.bat](run.bat)**。脚本会检查已安装的工具，配置本次构建需要的环境，再构建、部署并启动。不需要手动改 `PATH`，也不需要 Python。

如果 Qt 装在非默认位置，脚本找不到时会提示输入安装目录（例如 `D:\Qt`）。如果还没安装工具，按下面的说明装一次，再双击启动即可。脚本不会静默安装软件或修改系统环境变量。

<details>
<summary>首次安装依赖 / 开发者选项</summary>

用 [Qt 官方安装器](https://www.qt.io/download-qt-installer) 勾选 **Qt 6.8.3 MinGW 64-bit**、**Qt Serial Port**、**MinGW 13.1.0 64-bit**、**CMake 3.21+** 和 **Ninja**。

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

也可设置 `QT_ROOT` 和 `MINGW_ROOT`。交互提示接受 Qt 安装根目录，显式参数 `-QtRoot` 则指向 `mingw_64` 套件目录。

| 遇到的问题 | 怎么处理 |
| --- | --- |
| 找不到 Qt 或 `Qt6SerialPort` | 确认装的是 **MinGW 64-bit** 套件，而不是 MSVC。缺少串口组件时，用 Qt Maintenance Tool 补装 **Qt Serial Port**。 |
| 找不到 CMake 或 Ninja | 用 Qt Maintenance Tool 补装这两项，或使用已安装并加入 `PATH` 的版本。 |
| 找不到 Qt DLL / Windows 平台插件 | 不要单独移动 EXE；从完整解压目录运行，或双击启动脚本重新部署。 |
| PowerShell 拒绝执行下载的脚本 | 确认来源可信后按本机策略处理；也可以使用 Git 克隆源码。不要为此关闭系统级执行策略。 |

</details>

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

### Easycom V1.1 交互更新

- **后台保存**：点击保存时先抓取当前已显示内容，选定路径后在后台写入，期间仍可接收和检索。普通接收区支持 `Ctrl+S`；右键保存按钮打开自动保存日志设置，右键时钟按钮打开时间戳配置，两者都不会切换开关状态。
- **历史导航**：发送区、检索框支持 `↑` / `↓`。发送历史会记住每条记录的 HEX、CRLF 及原草稿；多行输入在首行/末行边界才切换历史，中间行优先移动光标。清空发送历史和清空检索历史都需左键**双击**对应清除按钮，避免误操作。
- **扩展命令**：右键数字发送按钮可在该行上方编辑注释，自动保存；空注释结束编辑后收起，带注释的命令显示金色角标。悬停命令或发送按钮可预览整行内容及快捷键提示；按住数字按钮可拖动调整顺序。删除命令行、删除配置文件同样使用双击保护；只剩一份配置时双击会重置为新配置。
- **多窗口刷新**：同一 `auto-gen/` 下打开的多个窗口会监听扩展命令、检索历史、发送历史和关键字配置的文件变化并刷新界面；正在编辑的草稿、输入内容和撤销记录不会因刷新被重写。串口连接、接收显示、定时发送和窗口布局仍各自独立。
- **持续收发**：普通发送进入有序后台队列，整包写完后才回显并更新 TX 字节数；上一次发送尚未完成时跳过定时触发，队列满时在界面提示。进入 XMODEM 等独占操作前会停止并清空普通发送队列，避免数据交错。
- **检索与高亮**：关键字预筛与命中区间缓存降低长日志开销；检索结果和关键字高亮只处理可见内容，普通接收、终端和发送回显各自保持原有格式。

### Python 脚本（可选）

从标题栏「脚本」选择已安装依赖的解释器和可信的 `.py`。主窗口可继续接收独立的 Debug 口，但脚本使用的 AT 口不要被其他程序占用。[Wi-Fi 压测示例](examples/wifi_sta_ap_stress.py)需 `pyserial` 和相应 AT 指令支持；请复制到本地再填写 Wi-Fi 信息，不要提交个人凭据。

## 配置、日志与手动更新

配置、历史、扩展命令和默认日志存放在 EXE 同目录的 `auto-gen/`。一键部署会保留 `dist/auto-gen/`，但会重新生成 `dist/` 的其他内容；请将自定义资料和日志保存在 `dist/` 外。

配置文件损坏时，程序会先在原目录保留带内容摘要的 `.bak` 备份再重建。若 `auto-gen/cmd/` 中仍有 `cmd_*.json` 但 `index.json` 丢失或结构异常，程序会保留这些命令文件并停止编辑，不会自动覆盖；请先备份整个 `cmd/` 目录并恢复有效的 `index.json`。

当前 `main` 不包含应用内在线更新；已发布的 `v0.2.23` ZIP 仍是旧构建。手动换版时，先退出旧程序并备份 `auto-gen/`，再把新版完整解压到新目录，按需复制备份。

## 回归与打包

构建后，使用包含 Qt、MinGW 运行库路径的 PowerShell 环境执行 `ctest --test-dir build --output-on-failure`。回归覆盖核心逻辑、接收和 XMODEM 模拟，不代替实际设备验收。

```powershell
.\run.ps1 -Mode Package  # 生成 release/uart-tool-cpp-v<版本>.zip
```

打包使用全新部署目录，不打入 `auto-gen/`，不会覆盖同版本 ZIP 或部署目录。公开分发前核对[发行检查清单](RELEASE_CHECKLIST.md)，包括第三方运行库的许可、对应源码和 SHA-256。

## 许可证与界面素材

项目源码采用 [MIT 许可证](LICENSE)。界面、部分交互与持久化设计参考 [Easycom V1.1](https://github.com/bugman-cn/easycom)，使用内置 Hack、文渊宋体以及深色 Codicons 等素材，具体来源和许可见[界面素材署名](UI_ASSET_NOTICES.md)。Qt、MinGW 及其他第三方运行库仍适用各自的许可。
