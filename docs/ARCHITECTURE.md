# 工程架构说明

适用版本：**v0.2.34**（Windows x64）。本文描述工程定位、目录结构、线程模型、模块职责、关键数据流、持久化格式、可移植边界以及测试与发布方式。三个设备操作流程的完整 SOP 见 [skills/README.md](../skills/README.md)。

相关文档：

- [目录说明](DIRECTORY.md)
- [构建、测试与打包](BUILD_TEST_RELEASE.md)
- [Skills 索引](../skills/README.md)

---

## 1. 项目定位

**XMODEM UART Tools** 是一个 Windows x64 串口调试与固件工具，面向 AIC8800 类设备的 Boot 交互，同时保留通用串口工具能力。

技术栈：

- C++17
- Qt 6.8.3：Core、Gui、Widgets、SerialPort（MinGW 64-bit 套件）
- CMake 3.21+、Ninja、MinGW-w64 g++ 13.1.0
- Windows 原生 API：`dwmapi`（无边框窗口自检断言）

主要能力：

1. 串口打开/关闭、端口历史、断线自动重连、DTR/RTS 控制、DTR 复位。
2. 文本/HEX 收发、UTF-8/GBK 编码、时间戳、自动保存日志、搜索/正则/高亮、ANSI 终端。
3. 扩展命令面板（按键发送、注释、拖动排序、多窗口共享）、发送/检索历史、后台发送队列。
4. XMODEM 烧录：**开始烧录**（自动进入 BOOT、擦除、1K 块传输、校验、运行）、**开始传输文件**（设备已在 XMODEM 接收态时只传文件并运行）。
5. 一键进入 BOOT（`BOOT` 按钮）。
6. 一键导出整片 Flash（固定 `0x08000000` 起 4 MiB，文本 HEX 解析、设备 CRC32 校验、SHA-256、原子落盘，可选 AIC 2/4/5 Mbps 高速读取与恢复）。
7. 可选 Python 脚本运行（独立 AT/调试串口场景）。

明确不做 / 已移除：

- 应用内 OTA / 在线自动更新已从工程移除，不参与构建。
- 不支持任意 Flash 范围导出：界面固定 4 MiB，起始 `0x08000000`。底层 `XmodemSession::startFlashRead()` 虽参数化，但产品范围固定。
- 不使用且不逆向设备 Boot 的 `bin - Binary Mode` 二进制协议（见 §8.3）。
- 不自动提交/推送 GitHub；只有维护者明确要求时才发布。

---

## 2. 目录结构

```text
xmodem-uart-tools-cpp/
├─ src/                         # 全部产品源码（52 个文件，C++ / 资源）
├─ tests/                       # 5 个 Qt Test 风格可执行测试 + 1 个 Python 示例压测
├─ assets/                      # 字体、图标、许可与来源说明（编译进 qrc）
├─ examples/                    # 用户可复制的示例脚本（无个人凭据）
├─ docs/                        # 架构、目录、构建测试发布文档
├─ skills/                      # 可移植 Agent Skills（每个含 SKILL.md）
├─ release/                     # [gitignored] 发行 ZIP + 最新版本解压目录
├─ logs/                        # [gitignored] 从旧 release 解压目录归档的测试日志/配置
├─ CMakeLists.txt               # 版本单一来源（project VERSION）、目标与测试定义
├─ build.ps1                    # 配置/编译/部署（windeployqt）
├─ release.ps1                  # 全新目录打包 ZIP，拒绝覆盖已有版本
├─ run.ps1 / run.bat            # 一键检查/构建/部署/运行/打包
├─ README.md                    # 使用与开发入口
├─ RELEASE_CHECKLIST.md         # 公开发布人工检查清单
├─ UI_ASSET_NOTICES.md          # 界面素材署名
├─ LICENSE                      # MIT（第三方组件另按其许可）
└─ .gitignore                   # 忽略 build*/、dist/、release/、logs/、auto-gen/ 等
```

目录的详细说明和清理策略见 [DIRECTORY.md](DIRECTORY.md)。

### 2.1 生成物与用户数据（不在源码树中提交）

| 路径 | 生成方式 | 说明 |
| --- | --- | --- |
| `build/` 或 `-BuildDirectory` 指定目录 | `build.ps1` / `run.ps1` | CMake/Ninja 中间产物与测试可执行文件 |
| `dist/` | `run.ps1 -Mode Deploy/Run`、`build.ps1 -Deploy` | 可运行部署目录；重部署时保留 `dist/auto-gen/` |
| `release/uart-tool-cpp-v<版本>/` | `release.ps1` | 解压后的发行运行目录（不打入 `auto-gen/`） |
| `release/uart-tool-cpp-v<版本>.zip` | `release.ps1` | 可分发的完整运行包 |
| `<exe目录>/auto-gen/` | 程序运行时 | 每个解压目录各自独立的用户配置/历史/日志 |
| `logs/` | 手工整理 | 本地历史测试日志归档，不参与构建 |

`release.ps1` 遇到同名 ZIP 或目录会直接报错，绝不覆盖已有发行物；`build.ps1 -Deploy` 会清空 `dist/` 中除 `auto-gen/` 外的所有内容。

---

## 3. 总体架构

```mermaid
flowchart TB
    subgraph GUI[GUI 线程]
        Main[MainWindow]
        XDlg[XmodemDialog]
        Ext[ExtCommandPanel]
        OtherUI[TerminalView / 搜索 / 历史 / 对话框]
        Config[AppConfig]
        Watch[SharedDataWatcher]
        LogUI[AsyncLogWriter 调度]
    end

    subgraph Worker[XmodemSession 工作线程]
        XS[XmodemSession::run*]
        FD[FlashDumpParser / FlashDumpFile / FlashJamCrc]
    end

    subgraph IO[SerialController 串口 I/O 线程]
        SC[SerialController]
        QSerial[QSerialPort]
        RXQ[SerialReceiveQueue]
        TXQ[SerialWriteQueue]
    end

    subgraph BG[后台线程]
        ALW[AsyncLogWriter QThread]
        Py[QProcess Python]
    end

    Main <--> Config
    Main --> XDlg
    XDlg --> Main
    Main --> Ext
    Main --> Watch
    Main --> OtherUI
    Main <-->|"enqueueTx / 信号"| SC
    Main -->|"startBurn / startBoot / startFlashRead / stop"| XS
    XS -->|"executeExclusive(QSerialPort*)"| SC
    XS --> FD
    XS -->|"logMessage / progressChanged / *Finished"| Main
    SC --> QSerial
    QSerial --> RXQ
    SC --> TXQ
    RXQ -->|"received 信号"| Main
    Main -->|"writeAutoSavePayload"| ALW
    Main --> Py
    Watch --> Main
```

分层理解：

1. **入口与装配层**：`src/main.cpp` 创建 `QApplication`、初始化诊断/样式/字体环境，构造 `MainWindow`；识别命令行测试模式。
2. **界面层**：`MainWindow` 负责主窗口、接收/发送区、菜单、托盘以外的全部交互与状态；`XmodemDialog` 是 XMODEM / BOOT / Flash 的唯一操作面板。
3. **设备流程层**：`XmodemSession` 在独立 `std::thread` 中执行 BOOT 触发、XMODEM 传输、Flash 读取与校验，独占底层串口。
4. **串口传输层**：`SerialController` 拥有 `QSerialPort` 和独立 I/O 线程，负责打开/关闭、异步有序发送、接收排队与时间戳细化、独占操作调度。
5. **数据与解析层**：`FlashDumpParser`/`FlashDumpFile`/`FlashJamCrc` 完全独立于 UI；`AppConfig`、`ExtPanel::Store`、`SharedData` 负责跨窗口/跨进程持久化与合并。

---

## 4. 线程模型与串口所有权

| 执行单元 | 拥有者 | 职责 | 约束 |
| --- | --- | --- | --- |
| GUI 线程 | `QApplication` | 所有 QWidget、定时器、`AppConfig` 对象、`XmodemDialog`、搜索/高亮、自动日志调度 | 不做阻塞式串口读写 |
| 串口 I/O 线程 | `SerialController::m_ioThread` | 独占 `QSerialPort`；读入接收队列并派发；按序写出 TX 队列；在自身事件循环中执行 `executeExclusive` 回调 | 通过信号/队列与 GUI 交互 |
| 设备流程工作线程 | `XmodemSession::m_thread`（`std::thread`） | 进入 BOOT、XMODEM 传输、Flash 读取/CRC/恢复 | 通过 `executeExclusive` 让回调在 I/O 线程运行，回调内使用 `QSerialPort*` |
| 自动日志线程 | `AsyncLogWriter`（`QThread`） | 追加写日志文件 | 队列上限 8 MiB；关闭时需 flush |
| Python 子进程 | `QProcess` | 运行用户选择的可信 `.py` | 使用自己的串口，不与主窗口争用同一 COM |
| 端口扫描线程池 | `QThreadPool::globalInstance()` | 后台枚举 `QSerialPortInfo::availablePorts()`，结果回到 GUI 线程合并 | 同一时刻只跑一个扫描；期间的新请求只标记合并，完成后再扫描 |

### 4.1 独占操作协议

`XmodemSession` 的所有入口（`startBurn`、`startTransferOnly`、`startBoot`、`startFlashRead`）都遵循同一模式：

1. `m_busy.exchange(true)` 防止重入；参数/串口有效性检查失败时恢复 `m_busy=false` 并返回 `false`。
2. 启动工作线程（先 `joinFinishedThread()` 回收上一轮线程）。
3. 非测试路径调用 `m_controller->setReadPaused(true)` 并记录日志。
4. `m_controller->executeExclusive([&](QSerialPort *port){ m_exclusivePort = port; ...; m_exclusivePort = nullptr; })`。
5. 结束后 `setReadPaused(false)`，恢复后台接收。必要时（Flash 导出、快速波特率恢复）在交还前清空残留输入并探测 `Boot >`。
6. `m_busy.store(false)`，发出 `*Finished` 信号（在 GUI 线程排队执行）。

`SerialController::executeExclusive` 的约束：

- 进入前停止并清空普通异步 TX 队列；独占期间新的 `enqueueTx` 返回 0（拒绝入队）。
- 支持嵌套独占（内部计数），但 `XmodemSession` 只单层使用。
- 后台 `readyRead` 在暂停期间仍读入队列但不派发；独占回调直接读 `QSerialPort`，结束后清空 `m_receivedQueue`/`m_prefetched` 避免残留握手字节污染下一轮。
- `m_busy` 为真时，主窗口禁用发送、扩展命令面板、打开串口按钮，并阻止关闭主窗口；`XmodemDialog::closeEvent` 在忙时拒绝关闭。

### 4.2 接收路径

1. I/O 线程读到字节 → `SerialReceiveQueue::enqueue(data, timestampMs, secondsPerByte)`。队列上限 8 MiB，合批上限 64 KiB；溢出时丢弃最旧数据并累计 `droppedBytes`。
2. `readyRead` 合并定时器触发 `dispatchReceived()` → `SerialController::received(data, stamps)` 信号。
3. GUI 线程 `MainWindow::consumeReceived` / `processReceivedBatch`：
   - 若字节数超过剩余显示预算，按 `buffer_size_mb`（默认 64 MB）裁剪旧行。
   - HEX 模式直接按字节渲染；文本模式按当前编码（UTF-8/GBK）解码并按行缓存，行时间戳由 `stamps` 回推。
   - 半行（未遇到换行）使用 `m_partialReceiveTimer` 延迟刷新：HEX 50 ms、文本 100 ms；**每收到新数据都会重新计时**，只有真正停止输出后才把半行刷成完整一行，避免高速流被拆行。
   - 终端模式由 `TerminalView` 解析 ANSI 转义序列；`m_terminalByteBuf` + 30 ms 刷新避免多字节字符/转义序列被分包截断。
4. 显示条目存入 `m_displayEntries`（正文、原始字节、颜色、时间戳、字节数），用于切换 HEX/编码/字号后的分片重建。
5. 自动保存日志经 `AsyncLogWriter::write()` 追加，不阻塞接收路径。

### 4.3 发送路径

1. `MainWindow::sendCurrent` 根据发送区 HEX/文本与行尾生成 `QByteArray`，调用 `sendBytes`。
2. 普通发送走 `SerialController::enqueueTx(data, echo, forceHex)`：
   - 队列上限：1024 项且总字节 ≤ 1 MiB（**空队列**允许单条任意大包）。
   - I/O 线程按 FIFO 写出；整包写完后才发 `txCompleted(bytes, echoed, forceHex)`，GUI 收到后才回显 `TX->>> ...`、更新 TX 字节数、记录发送历史。
   - 串口未开、空数据、队列已满、独占流程进行中均拒绝并入队（返回 0）。
3. 上一个包未写完时定时发送跳过本次触发；进入 XMODEM/BOOT/Flash 前由 `executeExclusive` 停止并清空队列。
4. Python 脚本运行期间主窗口仍可独立接收另一个 Debug 口，但不允许对同一 COM 二次打开。

### 4.4 异步打开与端口枚举（v0.2.34）

- `SerialController::beginOpen()` 先 `close()` 旧连接并递增请求编号，再在 I/O 线程队列中执行 `QSerialPort::open()`；打开完成后通过 `openFinished(requestId, ok, message)` 回到 GUI 线程。
- 迟到的结果通过请求编号丢弃：`close()` / `cancelPendingOpen()` 会使旧请求失效；如果旧请求已经打开成功，则在其 I/O 线程回调内直接关闭句柄，不再上报界面。
- `MainWindow::openPort()` 只发起请求（不阻塞），`onSerialOpenFinished()` 在成功后设置 DTR/RTS，并在仍有热重配请求时重新调度；打开失败时清除热重配标记。
- `MainWindow::refreshPorts()` 触发后台 `PortScanRunnable`；完整列表由 `applyPortScan()` 在 GUI 线程更新端口下拉框、着色与提示。`refreshPortStatus()` 与自动重连的可用性判断复用最近一次缓存 `m_cachedPorts`，不再在 UI 线程同步枚举。
- 串口读写仍由原有 I/O 线程负责；`open()` 同步接口保留给 CLI 硬件测试/单元测试，GUI 不再调用。

---

## 5. 设备操作流程（摘要）

详细命令、超时、失败回退和移植清单见对应 Skill；这里是实现位置的索引。

### 5.1 一键进入 BOOT

- 入口：`MainWindow::startXmodemBoot()` → `XmodemSession::startBoot()` → `runBoot()` → `triggerBoot()`。
- 核心逻辑：先发 `\r\n` 探测当前是否已在 `Boot >`；已确认 AIC 应用命令行 `aic>` 时优先发 `reboot`；只有确认过 AIC 命令行才允许写 PMIC 寄存器 `0x70001400=0x0F`、`0x70001408 |= 0x02` 复位（先读回再合并）。
- 复位后 bootrom 倒计时仅约 400 ms：在 `ResetFeedbackMs`/开机宽限期内持续发空行 `0x0A` 抢占命令行窗口（每 20 ms 读一次并写一个 `\n`）。
- 成功条件：文本中出现 `Boot >` / `Boot abort` / `Receiving XModem`（大小写不敏感）；仅 `bootrom`、`mcu mode`、`count=` 视为“启动中”，不作为停在 BOOT 的证据。
- 超时：总 14 s；最多 3 次 PMIC 复位；每次重试 1.5 s；启动宽限 3 s。
- 相关常量位于 [src/xmodemsession.cpp](../src/xmodemsession.cpp) 顶部匿名命名空间；流程级说明见 [skills/boot-mode/SKILL.md](../skills/boot-mode/SKILL.md)。

### 5.2 XMODEM 烧录

- 入口：`XmodemDialog::burnRequested` → `MainWindow::startXmodemBurn()` → `XmodemSession::startBurn(..., blockSize=1024)`。
- 主流程：`waitForXmodemReady` →（必要时触发 BOOT）→ `prepareBootFlashConfig`（`f 1 3 1 2 1`、`f 3`）→ 发送 `x <START> <ERASE>`（大写十六进制）并预置 `g <START>` → 等 `C`/`NAK` → `sendXmodem` → 成功后发送运行命令。
- XMODEM 协议本体位于 `sendXmodem`/`sendPacket`/`sendEot`/`readControl`：CRC-16/XMODEM（poly `0x1021`，init 0）、1K 块用 `STX 0x02`（128 字节块用 `SOH 0x01`）、序号与反码、0x1A 填充、每块最多 16 次重传、EOT 最多 10 次重试。
- `开始传输文件` 走 `startTransferOnly`：设备已自行 `x` 并进入接收态时，不清端口、不再发 `f`/`x`，只传文件，完成后发送 `g <ADDRESS>`；直接传输入口会清掉上一轮残留的 `CAN`/握手字节。
- 擦除长度由 `XmodemDialog` 按固件大小向上对齐到 64 KiB；界面默认地址 `0x8000000`。
- 高速模式中的 `x` 只发一次，`g <ADDR>` 延后到恢复 921600 后发送；普通模式则 `x` 后立即预置 `g`。
- 完整 SOP、异常路径和移植要点见 [skills/aic-xmodem-burn/SKILL.md](../skills/aic-xmodem-burn/SKILL.md)。

### 5.3 一键导出整片 Flash

- 入口：`XmodemDialog`「导出整片Flash」→ `flashExportRequested(filePath, 0x08000000, 4194304, useFast, rate)` → `MainWindow::startFlashRead()` → `XmodemSession::startFlashRead()` → `runFlashRead()`。
- 输出路径：保存对话框默认 `<Documents>/flash_yyyyMMdd_HHmmss.bin`；目录记忆在 `app.json` 的 `flash_export_dir`。未写后缀会自动补 `.bin`。
- 读取：
  1. 触发 BOOT；清空残留。
  2. 若启用高速：`enableAicFastBaud(rate)` 预检主机设置/恢复 921600、发送 `con.b <rate>\r`、5 ms 后主机切到目标速率；返回 `Active` / `Fallback`（非 921600 或驱动拒绝，继续原速率）/ `Failed`（中止读取）。
  3. 发送 `r.b 8000000 4194304\r\n`，在独占端口循环 `waitForReadyRead(50)` + `readAll()`，把分片交给 `FlashDumpFile::feed()`。
  4. `FlashDumpParser` 解析 `AAAAAAAA: XX XX ...` 行（每行 1–16 字节，地址必须连续），忽略提示符/回显；首行兼容 `Boot >08000000:` 粘连。
  5. 收齐 4,194,304 字节后发 `crc 1 8000000 4194304\r\n`，20 s 内解析 `CRC32 = 0x........`，与本地 `FlashJamCrc` 比较；不一致或缺失则失败、不提交文件。
  6. 若 CRC 回显未带 `Boot >`，主动发一次回车重新取得提示符。
  7. 高速模式下 `restoreAicFastBaud()`：`con.b 921600\r`、5 ms 后主机恢复 921600；成功后 drain 100 ms、清空输入、在 921600 下主动发回车并等待 `Boot >` ≤1.5 s，确认后才输出成功日志；失败则保留（或切回）原波特率并给出警告。
  8. 只有 `QSaveFile::commit()` 成功才视为导出成功；结果由 `MainWindow::finishFlashRead()` 重新读文件计算 SHA-256，写日志并弹出带「打开所在目录」的完成框。
- 超时与保护：总读取超时 = 估算文本字节数 × 10 bit / 当前波特率 × 3 + 60 s（上限 12 h）；连续 30 s 无数据失败；`m_stop` 可在读取/CRC/BOOT 任意阶段终止；CRC 不一致/地址断层/格式错误/取消均不会覆盖已有目标文件。
- 本地 CRC 算法：CRC-32/JAMCRC（反射多项式 `0xEDB88320`、初值 `0xFFFFFFFF`、最终不异或，即 `~zlib.crc32(data)`），标准校验向量 `"123456789" → 0x340BC6D9`，与设备实测 `0xAE8ECAF1` 一致。
- 性能基线（用户实机，4 MiB 整片）：921600 约 2 分 50 秒；4 Mbps 约 70.4 秒读取、总流程约 72 秒；5 Mbps 未实测。
- 完整 SOP、异常与移植要点见 [skills/aic-flash-export/SKILL.md](../skills/aic-flash-export/SKILL.md)。

### 5.4 高速波特率（AIC）

- 支持 `2,000,000`、`4,000,000`、`5,000,000`（下拉顺序），仅当初始主机波特率为 921600 时尝试。
- 烧录要求初始即 921600，否则直接报错不发送设备切速命令；Flash 导出在非 921600 时安全回退为当前速率读取。
- 预检顺序：先 `setBaudRate(rate)` 验证驱动支持 → 立即恢复 921600 → 发 `con.b <rate>\r` → 等待 5 ms → `setBaudRate(rate)`。任何一步失败按 `Fallback`/`Failed` 语义处理（见各流程）。
- 恢复失败时日志会给出明确警告；设备端可能停在高速率，需要复位/重新上电后以 921600 重新连接。
- 实机结果：v0.2.33 在 4 Mbps 下完成读取、CRC、恢复 921600、确认 `Boot >`、后台接收恢复，后续手发 `h` 正常，无 `con.b` 回显/乱码泄漏。

---

## 6. 持久化与配置

### 6.1 `AppConfig`（`auto-gen/app.json`）

- 路径：`<exe目录>/auto-gen/app.json`（测试可指定任意配置根目录）。
- 默认配置见 `AppConfig::defaults()`（主题、字号、窗口尺寸/最大化/置顶、编码、发送选项、自动保存开关/目录、时间戳格式与颜色、缓冲区大小、常亮、滚动模式、自动重连、行尾、扩展命令开关等）；`first_use_notice_shown` 等首启标记按需写入。
- 并发模型：
  - 每次保存只提交本窗口真正改过的键；`QMutex` + 锁文件（`app.json.lock`）内重读最新文件、合并 pending、原子写回，避免旧快照覆盖其他窗口。
  - 文件损坏先备份为 `app.json.<sha256前16位>.bak` 再重建默认；备份/读取失败则中止写入。
  - 锁短暂被占用时 `setValue` 不阻塞，pending 由 50 ms 重试定时器提交；非锁错误 1 s 重试并发出 `saveFailed`。
  - 关闭时 `setPersistencePaused(true)` → `flushPending(预算)`；失败由主窗口提示「放弃/取消」；`discardPendingChanges()` 回退到磁盘快照。
- 其他键（代码中读写）：XMODEM 最近固件在独立 JSON、`xmodem_aic_fast_baud`（默认 false）、`xmodem_aic_fast_baud_rate`（默认 4000000）、`flash_export_dir`、各窗口面板宽度/分栏比例等。

### 6.2 `auto-gen/` 数据布局

```text
<exe目录>/auto-gen/
├─ app.json                       # 主设置
├─ app.json.lock                  # 跨进程写锁（临时）
├─ app.json.<hash>.bak            # 损坏配置备份（按需）
├─ cmd/                           # 扩展命令
│  ├─ index.json                  # {"current": id, "files": [{"id":1,"note":""}], "next_id": ...}
│  └─ cmd_<id>.json               # [{"id","text","note","hex","crlf"}]
├─ tx-history/history.json        # 发送历史
├─ search-history/history.json    # 检索历史
├─ uart-history/history.json      # 串口/波特率使用历史
├─ xmodem-history/recent_firmwares.json  # 最近固件路径（最多 20 条）
├─ color-text/color_text.json     # 关键字高亮分组
├─ uart-log/COMxx_<时间>.txt       # 自动保存的接收日志（默认目录）
└─ diagnostics/
   ├─ runtime.log                 # 诊断（最多 512 KiB，轮转）
   └─ runtime.log.1
```

- `SerialWriteQueue` 与 `SerialReceiveQueue` 是纯数据结构/线程安全队列，不读写文件。
- `SharedData`（`shareddata.h/.cpp`）提供：`JsonLock`（`QLockFile`）、`atomicWriteFile/Json*`（临时文件 + 原子替换 + Windows 占用重试）、`readJsonForUpdate`（损坏前先备份）、`SharedJson`（锁内读-改-写）、`SharedDataWatcher`（目录监听 + 防抖 + 周期补查，兼容文件首次创建与原子替换）。
- 多窗口同步：主窗口监听 `auto-gen/cmd`、`search-history`、`tx-history`、根目录 `app.json`；刷新时保留正在编辑的草稿/撤销记录，只更新其他窗口的变更。
- v0.2.34 起新增 `keywordstore.h/.cpp` 与 `uartstore.h/.cpp`：
  - `saveKeywordGroupsChecked()`：在 `color_text.json.lock` 内比较磁盘最新分组与编辑基线，冲突返回 `Conflict` + `latest`，占用返回 `Busy`，写入使用原子替换；损坏/非数组文件先备份 `.bak` 再按基线重建。`KeywordConfigDialog` 负责提示覆盖、自动重试和保存失败提示。
  - 主窗口额外监听 `color-text` 与 `uart-history`：前者刷新关键字高亮并同步未改动的关键字编辑窗；后者仅在本地没有待保存备注时同步当前端口备注（参数仍在切换端口时加载）。
  - `updateUartHistoryFields()`：只合并指定端口的修改字段（备注/参数分开保存，互不覆盖），锁内读-改-写，损坏备份、64 条上限；关闭前会 flush 待保存备注并报告失败。
- 关闭确认：`MainWindow::confirmCloseEdits()` 在首次关闭时暂停 `AppConfig`/`ExtCommandPanel` 自动重试，flush 备注、分栏比例、窗口尺寸、检索历史、应用设置与扩展命令；失败时显示「放弃/取消」，取消后恢复重试与连接状态。关闭期间暂停 `AppConfig` 持久化，避免确认框嵌套事件循环里的重试写入。
- 扩展命令有两份实现需注意：
  - **实际使用**：`src/extpanelstore.h` 的 header-only `ExtPanel::Store`（面板与测试使用，按稳定行 ID 做三方合并，保留其他窗口新增行，最多 99 配置 × 99 行）。
  - **独立实现**：`src/commandstore.cpp/.h` 的 `CommandStore` 仍参与构建与 `uart-tool-shared-data-tests` 测试，但当前面板未引用；后续重构可评估合并或移除。

### 6.3 诊断与日志

- `Diagnostics`：`auto-gen/diagnostics/runtime.log`，记录启动/退出（含 `vX.Y.Z; Qt=...`）、连接/断开、串口异常、重连、接收积压、自动保存失败、Qt 告警；**不记录收发载荷**。每文件 512 KiB，轮转 1 份；同类事件 30 s 内汇总；写盘失败通过 `takeFailure()` 提示一次。
- 用户日志：接收区手动保存或自动保存（默认 `auto-gen/uart-log/`，按时间/端口命名）。自动保存使用 `AsyncLogWriter` 后台线程，队列上限 8 MiB。
- 日志行时间戳默认 `yyyy-MM-dd hh:mm:ss.xxx`；`ts_format` 可配置。

### 6.4 资源、字体、许可

- `fonts.qrc`：Hack-Regular（约 0.3 MB）、WenYuanSerifSC-Regular（约 15 MB）及两份字体许可，走 `qt_add_big_resources` 编译（避免展开成巨大 C++ 源文件）。
- 启动时若系统存在 SimSun，则界面使用系统宋体、跳过加载内置文渊宋体以节省启动时间；缺少时才注册内置字体。
- `resources.qrc`：应用图标、界面图标（Easycom/Codicons 等）。
- 许可文件：`assets/fonts/LICENSE-Hack.md`、`LICENSE-WenYuanFonts.md`、`assets/icons/easycom/LICENSE-*.txt`、`ATTRIBUTION.md`；部署时复制到 `dist/licenses/`，打包脚本同时写入 `LICENSE.txt` 与 `UI_ASSET_NOTICES.md`。

---

## 7. 搜索、高亮与显示性能

- `DocumentSearch`（`src/docsearch.*`）封装正则/大小写/全词匹配与命中区间；检索在 GUI 线程按 `1 ms` 时间片分步扫描（`searchScanTimer`），避免长日志卡顿；结果只对可见区域与命中缓存处理。
- `KeywordHighlighter` 对关键字分组做预筛与折叠匹配，仅高亮正文；发送回显、时间戳、系统消息不参与关键字着色。
- 缓冲裁剪与显示重建按时间片分块（约 12 ms/片），切换 HEX/编码/字号时把积压接收数据排队、重建后补放，保持时间戳单调。
- 常见误判：日志被“拆行”不是串口丢字节，而是半行刷新计时器未在持续数据到来时重置；v0.2.30 已改为每次新数据重新计时，并有回归测试（`tests/receive_tests.cpp`）。

---

## 8. 关键设计决策与约束

### 8.1 为什么用 `std::thread` 而不是 QThread

设备流程是线性阻塞式串口时序（读超时、等待提示符、写后 sleep 5 ms 等），放在独立线程里最直观；所有与 Qt 对象的交互均通过信号（默认跨线程排队）或 `QMetaObject::invokeMethod` 回到 GUI 线程，不直接跨线程操作控件。`SerialController::executeExclusive` 保证 `QSerialPort` 始终只在 I/O 线程使用。

### 8.2 为什么 XMODEM 要独占串口并暂停后台接收

设备发来的 `C`、`NAK`、`ACK` 等单字节握手若先被主接收管线取走，XMODEM 将永远等不到握手。因此进入设备操作前 `setReadPaused(true)`，普通异步 TX 队列清空，读取直接来自独占 `QSerialPort`。退出时清理残留（Flash 导出还会探测 `Boot >`），防止旧会话字节影响下一轮。

### 8.3 已放弃/不做的方向

- **`bin` 二进制模式**：实机测试（v0.2.33，921600）发送 `bin` 后设备回显 `Boot >` 并输出 `80 02 82`，随后发送文本命令只返回重复的 `8C 02 8E`（每 3 字节满足首字节 XOR 0x02 = 末字节），说明进入了未公开的二进制协议，而不是“`r.b` 改用二进制输出”。无协议文档，且 Boot 含写/擦 Flash 命令，逆向风险与收益不匹配，已放弃。设备需复位/重新上电退出该模式。
- **继续压缩启动时间**：已从约 1.32 s 优化到约 1.13 s（同机热启动中位），后续收益小、回归风险高。
- **应用内 OTA / 在线自动更新**：已全部移除；不恢复。

### 8.4 已知限制

- 仅 Windows x64；仅 MinGW 64-bit Qt 套件验证。
- XMODEM 烧录的 `x` 擦除长度、结束后的 `g` 地址由界面参数决定，设备固件需自行支持 AIC Boot 命令；若设备不识别 `f` 配置命令会打印 `unknown command` 并继续尝试烧录。
- XMODEM 仅实现发送端（设备接收），不支持从设备读取 XMODEM。
- Flash 导出的范围在界面固定为 4 MiB；解析器要求地址严格连续、每行 1–16 字节。
- 4 Mbps 高速读取依赖设备支持 `con.b` 且驱动/线路稳定；未知芯片建议取消勾选「AIC 高速」使用 921600（约 2 分 50 秒）。
- 如果高速传输失败且恢复提示符未确认，主机可能已切回 921600 而设备仍在高速率，需要复位设备后重连。
- 应用无自动更新；v0.2.23 及之前的 GitHub Release 资产仍是旧构建，包含 OTA 的旧说明仅存在于历史记录。
- `--ui-self-test` 需要原生桌面会话（离屏模式下 DWM/置顶相关断言会失败，属环境限制）。
- 以下为 v0.2.34 与上游 easycom V1.1 的**剩余差异**（非功能阻塞）：
  - 上游 `EmojiButton` 的悬停滑出提示动画与深浅主题专属 emoji 图标资源未移植；本工程使用静态 `QToolTip` 与单套图标，功能等价。
  - 终端模式检索使用 Qt `QRegularExpression`（PCRE2），不是 Python `re`；常见正则/跨行匹配等价，Python 专有语法不保证逐项一致。
  - 上游额外提供 PyInstaller 的 `-onefile` 单文件 ZIP 与 Python 环境/单文件发布脚本；本工程保持目录版 ZIP（Qt 运行库就近部署），不提供单文件版。
  - 在线升级/下载更新/更新并重启仍不包含（产品决策）；仅保留手动换版流程。

### 8.5 版本号维护

- 单一来源：`CMakeLists.txt` 的 `project(XmodemUartTools VERSION x.y.z ...)`。
- 显示/文件版本：`src/app.rc` 中的 `FILEVERSION`、`PRODUCTVERSION` 与 4 处字符串版本（`0,x,y,z` 与 `0.x.y.z`）；`release.ps1` 会校验生成的 EXE 文件版本与 CMakeLists 一致。
- 打包前如需更新版本：同步修改以上两处（含 app.rc 4 处），再运行 `release.ps1 -BuildDirectory <唯一目录>`。当前版本为 **0.2.34**（`0.2.34.0`）。

---

## 9. 模块清单（src/）

| 文件 | 职责 |
| --- | --- |
| `main.cpp` | 程序入口；初始化诊断、样式、字体/主题、`MainWindow`；解析 `--serial-loopback-test`、`--xmodem-hardware-test`、`--ui-self-test` 等命令行自检模式；主循环与退出清理。 |
| `mainwindow.h/.cpp` | 主窗口与全部串口收发 UI、接收管线、时间戳/HEX/编码、搜索、历史、自动保存、扩展面板集成、主题/字体、XMODEM/BOOT/Flash 入口与结果处理、窗口生命周期。 |
| `xmodemDialog`（`xmodemdialog.h/.cpp`） | 「XMODEM 烧录」对话框：文件/地址/擦除长度、最近固件、AIC 高速选项、进度条、五个按钮（BOOT、开始烧录、开始传输文件、导出整片Flash、停止）；关闭保护。 |
| `xmodemsession.h/.cpp` | 设备流程核心：BOOT 触发与 PMIC 复位、XMODEM-1K 发送、握手/超时/重试、高速切速与恢复、Flash 读取/CRC/恢复/提交；独立工作线程。 |
| `flashdump.h/.cpp` | `FlashJamCrc`（JAMCRC）、`FlashDumpParser`（文本 HEX 行解析、地址连续性检查）、`FlashDumpFile`（`QSaveFile` 原子输出、任意分片 feed、取消）。无 UI 依赖。 |
| `serialcontroller.h/.cpp` | `QSerialPort` 的所有者与 I/O 线程；异步打开（`beginOpen`/`openFinished`）/关闭/设置、DTR/RTS、同步写、独占调度、异步 TX 队列泵、接收队列与时间戳派发、测试注入/回环/脚本对端。 |
| `serialwritequeue.h/.cpp` | 纯数据结构的异步发送 FIFO：1024 项 / 1 MiB 上限，队首在整包写完前保留。 |
| `serialreceivequeue.h/.cpp` | 线程安全接收缓冲：8 MiB 上限、64 KiB 合批、到达时间戳分段、溢出计数。 |
| `appconfig.h/.cpp` | `auto-gen/app.json` 持久化；跨窗口/跨进程合并、锁重试、损坏备份、暂停/丢弃语义。 |
| `shareddata.h/.cpp` | 通用共享数据设施：`JsonLock`、原子写、损坏备份、`SharedJson` 事务、`SharedDataWatcher` 目录监听。 |
| `keywordstore.h/.cpp` | 关键字配置的锁内保存/冲突检测/保存结果（`KeywordSaveResult`），供关键字编辑窗与测试使用。 |
| `uartstore.h/.cpp` | 串口历史单端口字段合并写入、读取、锁/损坏保护与 64 条上限。 |
| `commandstore.h/.cpp` | 独立的扩展命令索引/行存储实现（锁内合并、99×99 限制）；当前界面未引用，测试覆盖。 |
| `extpanelstore.h` | 当前扩展命令面板实际使用的 header-only `ExtPanel::Store`（稳定行 ID、三方合并、并发安全）。 |
| `extcommandpanel.h/.cpp` | 右侧扩展命令面板 UI：数字按钮、注释、预览、拖动排序、双击保护、多窗口刷新、配置切换、发送回调。 |
| `asynclogwriter.h/.cpp` | 后台异步追加日志的 `QThread`（8 MiB 队列、失败信号、关闭 flush）。 |
| `diagnostics.h/.cpp` | 低频运行诊断日志（`runtime.log`，512 KiB 轮转）。 |
| `docsearch.h/.cpp` | 接收区搜索匹配逻辑（正则、大小写、全词）与命中区间。 |
| `encodingutils.h/.cpp` | UTF-8/GBK 编解码辅助。 |
| `receivetextexport.h` | 接收文本保存快照（后台写文件）。 |
| `rxtextformat.h` | 接收正文/ANSI 片段的自定义文本格式与种类标记（供关键字高亮识别正文）。 |
| `keywordhighlighter.h/.cpp` | 关键字分组匹配与增量高亮（预筛、命中缓存、仅正文）。 |
| `keywordconfigdialog.h/.cpp` | 关键字高亮配置对话框（分组、颜色、增删）。 |
| `sendinputedit.h` | 发送输入框/多行编辑辅助：行号栏、高度计算、占位、历史导航协作。 |
| `terminalview.h/.cpp` | ANSI 终端视图：转义序列解析、颜色/光标控制、选择/滚动。 |
| `themeddialog.h/.cpp` | 无边框主题对话框基类（标题栏、拖动、主题）。 |
| `windowtitlebar.h/.cpp` | 自定义窗口标题栏（置顶、最小化、最大化、关闭、拖动、主题图标）。 |
| `pythonscriptdialog.h/.cpp` | 选择解释器与 `.py`、启动 `QProcess`、输出/错误显示、停止/退出。 |
| `startuptiming.h` | 启动阶段计时（仅 `UART_STARTUP_TIMING` 设置时写文件，正常运行无 I/O）。 |
| `app.rc` / `app.manifest` | Windows 资源：图标、版本信息、清单。 |
| `fonts.qrc` / `resources.qrc` | 字体与图标资源清单。 |

### 9.1 tests/

| 文件 | 覆盖 |
| --- | --- |
| `core_tests.cpp` | 核心逻辑：JAMCRC 向量与 Flash 4 MiB 端到端模拟（262,144 行、粘连首行、任意 4093 字节分片、取消不覆盖）、编码、搜索/高亮、Flash 解析、XMODEM CRC 等。 |
| `receive_tests.cpp` | 接收/终端/搜索/高亮、半行防拆行回归、长流压测；`--ansi` 终端 ANSI；`--features` 界面必现项。 |
| `xmodem_tests.cpp` | XMODEM 模拟对端：CRC 正常、首包 NAK 校验和、重传、持续 NAK、静默超时、中途 CAN、用户取消、块号回绕。 |
| `feature_tests.cpp` | 真实控件级功能回归（无需串口）。 |
| `extpanel_tests.cpp` | 扩展命令面板：键盘/拖动/注释/合并/双击保护等。 |
| `shareddata_tests.cpp` | AppConfig/SharedData/CommandStore/AsyncLogWriter：锁、占用重试、原子替换、损坏备份、多实例合并、暂停/丢弃、99×99 限制；KeywordStore 冲突/备份与 UartStore 字段合并/上限。 |
| `serialwritequeue_tests.cpp` | 发送队列：FIFO、容量、空队列大包、独占拒绝、取消清理、析构安全；串口异步打开失败回报。 |
| `test_wifi_sta_ap_stress.py` | 示例 Wi-Fi AT 压测脚本（占位凭据，不参与 CTest）。 |
| `ansi_tests.cpp` | 终端 ANSI 解析逐项验证（由 `--ansi` 触发）。 |

---

## 10. 构建、测试、打包（速览）

```powershell
# 环境自检
.\run.ps1 -Mode Check

# 构建并运行（默认 build/ 与 dist/）
.\run.ps1

# 只构建 / 只部署
.\run.ps1 -Mode Build
.\run.ps1 -Mode Deploy

# 打包（要求 CMakeLists 版本与 app.rc 一致；不会覆盖同版本）
.\run.ps1 -Mode Package
# 或指定唯一构建目录
.\release.ps1 -BuildDirectory "$env:TEMP\uart-package-build-xxxx"

# 清理可再生成的构建/运行数据（-DryRun 预览，-KeepRuntimeData 归档 auto-gen）
.\clean.ps1 -DryRun
```

- 默认 Qt：`%USERPROFILE%\dev\Qt\6.8.3\mingw_64`；MinGW：`%USERPROFILE%\dev\Qt\Tools\mingw1310_64`。
- 完整参数、测试命令、已知环境限制见 [BUILD_TEST_RELEASE.md](BUILD_TEST_RELEASE.md)。

---

## 11. 可移植性评估（把这套功能搬到别的项目）

三个设备能力依赖的 AIC 特性不同，移植成本从低到高：

| 能力 | 可复用部分 | 设备相关假设 | 移植难度 |
| --- | --- | --- | --- |
| 一键 BOOT | `triggerBoot` 状态机、`aic>`/`Boot >` 识别、复位后 0x0A 抢占、超时重试结构 | 提示符字符串、`reboot`、PMIC 寄存器 0x70001400/0x70001408 | 中；换平台需替换复位方式与提示符 |
| XMODEM 烧录/传输 | 完整 XMODEM 发送端（1K/128、CRC/校验和、重传、Cancel）、独占串口模式、`waitForXmodemReady` 结构 | `f 1 3 1 2 1`/`f 3` 配置、`x <addr> <len>`、`g <addr>`、`C`/`NAK` 语义 | 中；协议本体通用，BOOT 命令需适配 |
| Flash 导出 | `FlashDumpParser`/`FlashDumpFile`/`FlashJamCrc`、CRC 比对、原子落盘、SHA-256 | `r.b addr len` 文本 HEX 格式、`crc 1 addr len` 回显格式与 JAMCRC、固定 4 MiB、`con.b` 高速命令 | 中高；格式/CRC/切速命令需设备确认 |

移植时推荐保持以下边界不变：

1. `XmodemSession` 不直接操作 UI；通过信号汇报日志/进度/结果。
2. 任何后台接收/异步 TX 与独占流程必须互斥（暂停 + executeExclusive + 结束后清理/恢复）。
3. 大文件输出先写临时文件，全部校验通过后原子提交；校验失败绝不覆盖目标。
4. 高速切速必须双向恢复，并在恢复后主动验证设备回到已知状态。
5. 提示符匹配要区分“启动日志”与“真正停在 BOOT”，避免在倒计时阶段误判。

各流程的移植清单、精确命令和验收用例分别写在三个 Skill 中。

---

## 12. 文档维护约定

- 版本行为变更时同步更新：`README.md`、本文件相关章节、受影响 Skill、`RELEASE_CHECKLIST.md`（如涉及发布）。
- 不把个人电脑绝对路径、串口日志内容、设备私钥/凭据、`release/`、`logs/`、`auto-gen/` 写入提交内容。
- 任何“实机验证”结论必须注明版本、波特率、设备型号/固件条件与观察到的日志关键字；模拟测试不能替代实机验收。
