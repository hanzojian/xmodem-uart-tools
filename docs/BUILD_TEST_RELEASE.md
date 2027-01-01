# 构建、测试与打包

本文面向维护者，记录本机工具链、构建脚本、自动化测试矩阵、打包验收步骤与已知环境限制。架构见 [ARCHITECTURE.md](ARCHITECTURE.md)。

## 1. 环境要求

- Windows 10/11 x64
- Qt 6.8.3 **MinGW 64-bit** 套件，包含 Qt SerialPort、Qt Svg（windeployqt 可能部署）、Qt Network
- MinGW-w64 g++ 13.1.0（x86_64-w64-mingw32）
- CMake ≥ 3.21、Ninja
- Windows PowerShell 5.1+ 或 PowerShell 7

本机默认路径：

```text
Qt:    %USERPROFILE%\dev\Qt\6.8.3\mingw_64
MinGW: %USERPROFILE%\dev\Qt\Tools\mingw1310_64
```

`run.ps1` 会在以下位置查找 Qt：`%USERPROFILE%\dev\Qt\6.8.3\mingw_64`、`%USERPROFILE%\Qt\6.8.3\mingw_64`、`C:\Qt\6.8.3\mingw_64`，也会识别 PATH 上的 `windeployqt.exe`。自定义路径可用 `-QtRoot` / `-MinGwRoot` 或环境变量 `QT_ROOT` / `MINGW_ROOT`（两者均指向具体套件目录，如 `...\mingw_64`，不是 Qt 安装根）。

## 2. 日常开发命令

```powershell
# 自检工具链，不构建
.\run.ps1 -Mode Check

# 构建 + 部署 + 启动（默认 Mode=Run）
.\run.ps1

# 只构建到 build/
.\run.ps1 -Mode Build

# 构建 + 部署到 dist/（保留 dist/auto-gen），不启动
.\run.ps1 -Mode Deploy

# 打包发行 ZIP
.\run.ps1 -Mode Package
```

清理可再生成的构建产物/运行数据：

```powershell
.\clean.ps1 -DryRun            # 只预览
.\clean.ps1                    # 删除 build*/、dist/、项目根 auto-gen/
.\clean.ps1 -KeepRuntimeData   # 删除 build*/dist 前把其中 auto-gen 归档到 logs/clean-backup-<时间>/
```

`clean.ps1` 不删除 `release/` 与 `logs/`。

双击 `run.bat` 等价于交互式执行 `run.ps1`（首次找不到 Qt 时可提示输入安装位置）。

`run.ps1` 只在进程内临时拼接 `PATH`（Qt bin、MinGW bin、Qt 自带 CMake/Ninja），退出时恢复，不修改系统环境变量。

### 2.1 手动 CMake 构建

```powershell
$qt = "$env:USERPROFILE\dev\Qt\6.8.3\mingw_64"
$mingw = "$env:USERPROFILE\dev\Qt\Tools\mingw1310_64"
$env:PATH = "$qt\bin;$mingw\bin;$env:PATH"

cmake -S . -B build -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_PREFIX_PATH=$qt `
  -DCMAKE_CXX_COMPILER="$mingw\bin\g++.exe" `
  -DCMAKE_MAKE_PROGRAM=ninja
cmake --build build
```

构建产物：

| 目标 | 可执行文件 |
| --- | --- |
| 主程序 | `uart-tool-cpp.exe` |
| 核心测试 | `uart-tool-core-tests.exe` |
| 接收/终端/界面/模拟测试 | `uart-tool-receive-tests.exe` |
| 共享数据测试 | `uart-tool-shared-data-tests.exe` |
| 发送队列测试 | `uart-tool-serial-tx-tests.exe` |
| 扩展面板测试 | `uart-tool-ext-panel-tests.exe` |

`CMakeLists.txt` 在 `WIN32` 下给资源编译器加 `--codepage=65001`（`app.rc` 是 UTF-8 带中文版本信息），并把 `assets/app.ico`、`src/app.manifest` 声明为 `app.rc` 的依赖，避免增量构建链接到旧图标/清单。MinGW 链接参数强制子系统 6.0（Qt 6 只支持 Win10+）。

## 3. 测试

### 3.1 CTest 一键回归

```powershell
$qt = "$env:USERPROFILE\dev\Qt\6.8.3\mingw_64"
$mingw = "$env:USERPROFILE\dev\Qt\Tools\mingw1310_64"
$env:PATH = "$qt\bin;$mingw\bin;$env:PATH"
ctest --test-dir build --output-on-failure
```

注册的测试：

| CTest 名称 | 覆盖要点 |
| --- | --- |
| `uart-tool-core-tests` | JAMCRC 标准向量、Flash 解析/完整 4 MiB 模拟端到端（262,144 行、粘连首行、任意分片、取消不覆盖）、编码/搜索/高亮、XMODEM CRC 等 |
| `uart-tool-receive-tests` | 接收显示、半行防拆行回归、长流压力（隔离进程）、搜索/高亮、界面必现项 |
| `uart-tool-xmodem-tests` | `--xmodem-sim`：CRC 正常、首包 NAK 回退校验和、单块重传、持续 NAK、静默超时、中途 CAN、用户取消、块号 255→0 回绕 |
| `uart-tool-shared-data-tests` | AppConfig/SharedData/CommandStore/AsyncLogWriter：锁、占用重试、原子替换、损坏备份、多实例合并、暂停/丢弃、99×99 上限；包含 KeywordStore 冲突/备份与 UartStore 字段合并/上限用例 |
| `uart-tool-serial-tx-tests` | 异步 TX 队列：FIFO、1024 项/1 MiB 上限、空队列大包、独占拒绝与清理、析构安全；包含串口异步打开失败回报 |
| `uart-tool-ext-panel-tests` | 扩展命令面板交互与持久化合并 |

### 3.2 测试可执行文件的额外模式

`uart-tool-receive-tests.exe`：

```powershell
# 终端 ANSI 解析
.\uart-tool-receive-tests.exe --ansi

# 功能必现项
.\uart-tool-receive-tests.exe --features

# XMODEM 模拟对端
.\uart-tool-receive-tests.exe --xmodem-sim

# 长流压测：秒数 波特率 [--search] [--chaos] [--fake-open] [--loopback]
.\uart-tool-receive-tests.exe --soak 180 4000000 --search --chaos

# 原生窗口测试（不做 offscreen）；默认无 --native 时自动设置 QT_QPA_PLATFORM=offscreen
.\uart-tool-receive-tests.exe --native --features

# 需要指定 Python 解释器的脚本测试
.\uart-tool-receive-tests.exe --python-script-sim C:\Path\python.exe
```

主程序自检/诊断模式：

```powershell
# 原生桌面无边框/功能自检（需要真实桌面会话）
.\uart-tool-cpp.exe --ui-self-test

# 串口回环测试：COMx [baud] [bytes 128 的倍数，≤16 MiB]
.\uart-tool-cpp.exe --serial-loopback-test COM5 921600 2097152

# 真实设备 XMODEM 烧录自测：COMx baud file addr eraseLen [128|1024]
.\uart-tool-cpp.exe --xmodem-hardware-test COM5 921600 firmware.bin 0x8000000 0x100000 1024
```

`--xmodem-hardware-test` 的日志写到可执行文件同目录的 `xmodem-hardware-test.log`；退出码 0 成功、2 参数错误、3 串口打不开、4 无法启动、5 烧录失败。

启动阶段计时（仅设置环境变量时写文件，正常运行无额外 I/O）：

```powershell
$env:UART_STARTUP_TIMING = "$env:TEMP\uart-startup.log"
.\uart-tool-cpp.exe
```

### 3.3 已知环境限制与前置条件

- 普通测试默认在 `offscreen` 平台运行；涉及 DWM/置顶/原生窗口的断言在离屏下会失败，需要用 `--native` 在真实桌面运行。这属于已知环境限制，不代表产品回归。
- 运行 `--ui-self-test` 或原生界面测试前，建议先准备 `auto-gen/app.json`：
  ```json
  {"first_use_notice_shown": true}
  ```
  避免首次使用提示弹窗阻塞。
- 真实设备验收不能由模拟测试替代：至少各做一次普通 921600 导出、4 Mbps 导出（如设备支持）并检查 CRC 与 `Boot >` 恢复。

## 4. 打包与发布

### 4.1 版本升级

1. 修改 `CMakeLists.txt` 第 3 行 `project(XmodemUartTools VERSION x.y.z ...)`。
2. 修改 `src/app.rc`：
   - `FILEVERSION x,y,z,0`
   - `PRODUCTVERSION x,y,z,0`
   - 两处 `FileVersion` 字符串 `x.y.z.0`
   - 两处 `ProductVersion` 字符串 `x.y.z.0`
3. 更新 `README.md`（如功能行为变化）与受影响文档/Skill。
4. 运行测试。

`APP_VERSION` 来自 CMake `PROJECT_VERSION`；`release.ps1` 在打包前检查生成 EXE 的 `FileVersion` 必须等于 `x.y.z.0`，不一致会中止。

### 4.2 生成发行包

```powershell
$qt = "$env:USERPROFILE\dev\Qt\6.8.3\mingw_64"
$mingw = "$env:USERPROFILE\dev\Qt\Tools\mingw1310_64"
$env:PATH = "$qt\bin;$mingw\bin;$env:PATH"
$b = Join-Path $env:TEMP ("uart-package-build-" + [guid]::NewGuid().ToString('N').Substring(0,8))
.\release.ps1 -QtRoot $qt -MinGwRoot $mingw -BuildDirectory $b
```

行为：

- 版本取自 `CMakeLists.txt`；目标为 `release/uart-tool-cpp-v<版本>/` 与 `release/uart-tool-cpp-v<版本>.zip`。
- 若同名目录或 ZIP 已存在，立即报错，**绝不覆盖**现有版本或用户数据。
- 在 `release/.staging-<随机>/payload` 全新构建并部署（`build.ps1 -Deploy -DeployDirectory payload`），不碰 `dist/`。
- 打包内容：`uart-tool-cpp.exe`、`windeployqt` 部署的 Qt DLL/插件、MinGW 运行库、`licenses/`、`README.md`、`RELEASE_CHECKLIST.md`、`LICENSE.txt`、`examples/wifi_sta_ap_stress.py`（脚本中的 4 个 Wi-Fi 占位符会被校验）、`UI_ASSET_NOTICES.md`。
- 不包含 `auto-gen/`、测试、源码、历史日志。
- 打包后自动删除自己的临时 staging；不会删除其他目录。

构建中可能出现 `Cannot find any version of the dxcompiler.dll and dxil.dll` 警告，这是 windeployqt 对可选 D3D 着色器编译器的提示，已知无害。

### 4.3 打包后验收

```powershell
$zip = ".\release\uart-tool-cpp-v0.2.34.zip"
"bytes=$((Get-Item $zip).Length)"
"sha256=$((Get-FileHash $zip -Algorithm SHA256).Hash.ToLowerInvariant())"
$dir = Join-Path $env:TEMP ("uart-verify-" + [guid]::NewGuid().ToString('N').Substring(0,8))
Expand-Archive -LiteralPath $zip -DestinationPath $dir
(Get-Item (Join-Path $dir 'uart-tool-cpp.exe')).VersionInfo.FileVersion

# 原生桌面自检（先写首次提示标记）
$auto = Join-Path $dir 'auto-gen'
New-Item -ItemType Directory -Path $auto -Force | Out-Null
[IO.File]::WriteAllText((Join-Path $auto 'app.json'), '{"first_use_notice_shown": true}', [Text.UTF8Encoding]::new($false))
Push-Location $dir
.\uart-tool-cpp.exe --ui-self-test
"exit=$LASTEXITCODE"
Pop-Location
```

验收清单：

- ZIP 能完整解压，`uart-tool-cpp.exe` 的 FileVersion 为 `x.y.z.0`。
- 独立目录（无 Qt SDK 的 PATH）能启动。
- 原生 `--ui-self-test` 退出码 0。
- 版本/变更说明/SHA-256 记录在交付信息中，不写入源码树。
- 用当前发行包在目标硬件上至少验证：普通收发、BOOT、开始烧录、开始传输文件、整片 Flash 导出（含 CRC）。

### 4.4 v0.2.33 基线

| 项目 | 值 |
| --- | --- |
| ZIP | `release/uart-tool-cpp-v0.2.33.zip` |
| 大小 | 33,891,974 字节 |
| SHA-256 | `cb95703ad03cf9dd3c8fd0de0601d723fffd5b571c47785b9045b170b82e0bf6` |
| EXE FileVersion | 0.2.33.0 |
| 4 Mbps 实机导出 | 通过（CRC `0xAE8ECAF1`，恢复 921600 并确认 `Boot >`） |
| 打包验收 | 独立解压后原生 `--ui-self-test` 通过 |

### 4.5 v0.2.34 基线

| 项目 | 值 |
| --- | --- |
| ZIP | `release/uart-tool-cpp-v0.2.34.zip` |
| 大小 | 33,904,691 字节 |
| SHA-256 | `0e79b499d8eba2293e2523bab184744d8c680a97f8552cd7aacdefbe25589fb3` |
| EXE FileVersion | 0.2.34.0 |
| 本轮新增 | 多窗口关键字/串口历史同步与冲突保护、关闭前保存确认、异步串口打开与后台端口枚举、Windows 启动集成、clean 脚本 |
| 测试 | 核心、接收、XMODEM 16/16、ANSI 26/26、共享数据 637 checks 0 failures、发送队列 102/102、扩展面板通过 |
| 打包验收 | 独立解压后原生 `--ui-self-test` 通过 |

更高版本打包后请在本文件末尾追加新的基线行，不要覆盖旧版本记录。

## 5. Git 与公开发布边界

- 当前工作区**不是 Git 仓库**（只有 `.gitignore`）；历史集成分支位于临时 worktree，进度可能落后于工作区。需要提交/推送时，先同步最新源码到集成分支并审阅 diff（排除 `release/`、`logs/`、`build*/`、`dist/`、`auto-gen/`、个人配置、日志与桌面 bin）。
- `.gitignore` 已排除：`/build*/`、`/dist/`、`/release/`、`/logs/`、任意 `auto-gen/`、`.venv/`、`__pycache__/`、`*.pyc`、`*.log`、`*.user`、证书/密钥（`*.pfx`、`*.p12`、`*.key`、`*.pem`）、`/examples/*_local.py`。
- **只有用户明确说“提交 GitHub / 推送”时才执行推送或 GitHub Release**；本地打包不等于授权发布。未推送前不要声称 GitHub 上已有新版本。
- 公开发布前逐项核对 [RELEASE_CHECKLIST.md](../RELEASE_CHECKLIST.md)：许可证、第三方运行库许可/源码义务、无凭据/日志/固件、标签与 SHA-256。
- 不要强推、清空或重写远端已有历史；需要替换现行 Release 资产时先得到明确许可并使用正常流程。

## 6. 常见问题

| 现象 | 处理 |
| --- | --- |
| 找不到 Qt / `Qt6SerialPort` | 确认安装的是 MinGW 64-bit 套件并补装 Qt Serial Port；用 `-QtRoot` 指向 `...\mingw_64` |
| 找不到 CMake/Ninja | 用 Qt Maintenance Tool 安装，或把可执行文件加入 PATH |
| `windeployqt` 警告缺少 dxcompiler.dll/dxil.dll | 已知无害，可忽略 |
| 测试界面断言在 CI/离屏失败 | 原生窗口相关用 `--native`；离屏只跑非 DWM 断言 |
| `release.ps1` 报版本不匹配 | 同步 `CMakeLists.txt` 与 `src/app.rc` 的所有版本字段并重新构建 |
| `release.ps1` 拒绝覆盖 | 版本号必须递增；或删除/移走旧版本目录与 ZIP 后重试（确认不再需要）并记录原因 |
| 打包后运行缺 DLL | 必须从完整解压目录启动；重新运行 `build.ps1 -Deploy` 或 `windeployqt` |
