---
name: aic-xmodem-burn
description: >-
  Implement or debug AIC8800 XMODEM firmware flashing over the serial port:
  automatically enter Boot, send f/x address commands, transfer 1K/128-byte
  XMODEM blocks (CRC or checksum fallback), handle retries/CAN/cancel, and run
  the new firmware with g. Also covers the transfer-only path when the device
  is already in XMODEM receive mode, plus optional AIC 2/4/5 Mbps fast baud.
  Use when porting 「开始烧录」/「开始传输文件」 or XMODEM flashing to another project.
  Chinese triggers: XMODEM 烧录、固件烧录、串口烧录、传输文件、一键烧录、x 地址 长度、g 地址。
---

# AIC XMODEM 烧录与“只传文件”

## 1. 两种入口，不要混用

| 入口 | 适用场景 | 行为 |
| --- | --- | --- |
| **开始烧录**（`startBurn`） | 设备在应用或任意状态 | 自动进入 BOOT → 发烧录配置 `f` → 发 `x <地址> <擦除长度>` 触发设备擦除并进入 XMODEM 接收态 → 传文件 → 传完发 `g <地址>` 运行 |
| **开始传输文件**（`startTransferOnly`） | 用户已手动进 BOOT 并执行过 `x <地址> <长度>`，串口已出现 `Receiving XModem` 和连续 `C` | **不触发 BOOT、不发 `f`/`x`**，只进行 XMODEM 握手与数据传输；传完可选发送 `g <地址>` |

误用后果：设备已在接收态时再发 `x`，设备会把文本当成 XMODEM 数据，表现为 `xyzModem - CRC mode, 0 packets, ... bytes received` 或立即失败；已确认进入接收态时必须走 `startTransferOnly`。

## 2. 接口与 UI 字段

```cpp
// 工作线程中执行，成功/失败通过信号回 UI
bool startBurn(const QString &filePath, quint32 startAddress, quint32 eraseLength,
               int blockSize = 1024, bool useAicFastBaud = false,
               qint32 aicFastBaudRate = 4000000);
bool startTransferOnly(const QString &filePath, int blockSize = 1024,
                       const QByteArray &runCommand = QByteArray());
bool stop();
bool isBusy() const;
```

界面字段（`XmodemDialog`）：

- 烧录文件：`*.bin`，另存最近 20 条固件路径于 `auto-gen/xmodem-history/recent_firmwares.json`。
- 地址：默认 `0x8000000`，支持 `0x` 十六进制或十进制。
- 擦除大小：默认 `0x377000`；选择固件后自动按文件大小向上对齐到 **64 KiB**（`0x10000`）。实测擦除约 `0.6 MB/s`（3.46 MB ≈ 6.5 s），多擦纯属耗时。
- AIC 高速：勾选状态持久化到 `app.json` 的 `xmodem_aic_fast_baud`（默认 false）；速率持久化到 `xmodem_aic_fast_baud_rate`；选项 `2 / 4 / 5 Mbps`，默认 4 Mbps。
- 进度条：按实际已发送文件字节/文件总大小显示百分比与 MB。
- 按钮：`BOOT`、`开始烧录`、`开始传输文件`、`导出整片Flash`、`停止`；操作期间除停止外全部禁用，并在结束后恢复。

前置条件：串口已打开；设备流程线程空闲；文件存在且非空（传输入口显式拒绝空文件，烧录入口建议同样校验）；若启用 AIC 高速，**初始主机波特率必须是 921600**，否则烧录直接报错、不发送切速命令。

## 3. 完整烧录流程（正常 921600）

### 3.1 进入独占

1. `startBurn` 校验：未忙、文件存在、串口打开、高速速率属于 `{2000000, 4000000, 5000000}`；块大小非法时回落 128。
2. 记录原波特率 `baudRateBeforeBurn`，暂停后台接收，开启独占回调，清空预取/接收队列和串口输入。

### 3.2 等待设备进入 XMODEM 接收态（`waitForXmodemReady`）

1. 读取约 150 ms 探测当前状态：
   - `bootSeen`：已知在 BOOT，或输出含 `boot >`、`bootrom`、`mcu mode`。
   - `bootCliConfirmed`：`bootModeKnown` 遗留标志或输出含 `Boot >`/`Boot abort`。
   - `bannerSeen`：输出含 `Receiving XModem`（或后文同时出现 `xmodem` 与 `data to`）。
2. 分支：
   - **已处于接收态（bannerSeen）**：不发任何 `f`/`x`/`g`，直接等待 `C`/`NAK`。
   - **已在 BOOT**：准备烧录配置并发送 `x`。
   - **不在 BOOT**：调用 [boot-mode](../boot-mode/SKILL.md) 的 `triggerBoot()`；成功后发配置与 `x`。
3. 烧录配置命令（`prepareBootFlashConfig`）：
   ```text
   f 1 3 1 2 1
   f 3
   ```
   每条命令后读 500 ms；若回显包含 `unknown command`，记录“BOOT 配置命令未被支持，继续尝试烧录”，不视为致命错误。
4. 构造并发送地址命令（地址/长度均为**大写十六进制、不带 0x**）：
   ```text
   x <START_ADDR> <ERASE_LEN>\r\n      例：x 8000000 377000
   ```
   同时预置运行命令：
   ```text
   g <START_ADDR>\r\n                  例：g 8000000
   ```
   - 普通模式：`x` 后**立即**发送 `g`（设备仍在擦除时它只会留在输入缓冲，等回到 CLI 后执行）。
   - 高速模式：`g` 延后到恢复 921600 后发送；`x` 只发一次。
5. 等待设备响应：
   - 活跃等待 `HandshakeActiveMs = 25000 ms`，之后额外被动等待 `HandshakePassiveExtraMs = 8000 ms`（总 33 s）。
   - 每读到块，若含 `Receiving XModem`（或 `xmodem`+`data to`）则 `bannerSeen`；设备通常同时发 `C`（CRC 模式）或 `NAK`（校验和模式）。若控制字符出现在同一块，压入 `m_prefetched` 保留给后续握手，不能丢。
   - 收到 banner 立即视为就绪并返回（不等待超时）。
   - 普通模式下每 8 s 可重发 `x`（最多 4 次），原因是设备擦除期间不响应命令，重发太快会留下残留命令。高速模式下不重发 `x`（只发一次）。
   - 累计输出出现 `xyzmodem - crc mode` 且含 `bytes received`：认为存在上一次残留会话，发送 `CAN` 清理（3 字节 × 8 次、每次读 200 ms），重置重试计数。
   - 12 s 内未识别到 BOOT 且不在高速模式：提示“设备未进入 BOOT，请手动按复位键”。
   - 超时：记录“等待 XMODEM 接收超时”并失败。

### 3.3 XMODEM 发送端

`sendXmodem()` 行为：

1. 打开固件文件，读取失败报“固件文件打开失败”。设置进度 0，`total = 文件大小`。
2. 首包握手：最多等 8000 ms，取第一个有效控制字节：
   - `'C'`（0x43）→ **CRC 模式**；
   - `NAK`（0x15）→ **校验和模式**；
   - 其它/超时 → “未收到 C/NAK 握手”失败。
   - 直接传输入口会过滤回显文本行和重复 `'C'`，只接受真正的握手/应答；自动烧录入口在接收态下直接取控制字节。
3. 逐块发送，块号从 1 开始，每块后 `blockNumber = (blockNumber + 1) & 0xff`（255 后回绕到 0）：
   - 读 `blockSize` 字节，最后一块不足时用 `0x1A`（SUB/CPMEOF）补齐到固定块长。
   - 帧格式：
     ```text
     1024 字节块：STX(0x02) seq ~seq data[1024] CRC16_H CRC16_L   （CRC 模式）
     128 字节块： SOH(0x01) seq ~seq data[128]  CRC16_H CRC16_L
     校验和模式：       …… data           checksum(1 字节，所有块字节之和低 8 位)
     ```
     `~seq = 0xFF - seq`。CRC-16/XMODEM：poly `0x1021`，init `0x0000`，不反转、不异或，高字节先发；空数据 CRC 为 0。
   - 每块发出后最多等 8000 ms：
     - `ACK`（0x06）→ 成功，发送下一块；
     - `CAN`（0x18）→ 立即失败；
     - `NAK`、`'C'` 或超时 → 重发同一块；一块最多重传 16 次（`MaxRetries`），超过失败。
   - 每块成功后累加实际文件字节数并更新进度。
4. 文件读完后发送 `EOT`（0x04）：
   - 等 `ACK` → 成功；`NAK` → 重发 EOT；`CAN` → 失败；其它/超时 → 重试；最多 10 次。
5. 失败/取消清理：
   - 任一阶段 `m_stop` 被置位：不再发送新块。
   - 烧录入口在 `finally` 路径上（成功且未停止之外）发送 `CAN`；`stop()` 后发送 `CAN`×3，让设备退出接收态。
   - 直接传输入口在停止时也会发送 `CAN` 并记录“已发送取消信号”。
6. 全部成功日志：`[XMODEM] 发送完成`，进度 100%。

> 说明：设备只实现 XMODEM 接收；本工具不做 XMODEM 接收端。

### 3.4 运行命令与收尾

- 普通模式：
  - `g <地址>` 在 `x` 后已经预置；`sendXmodem` 成功后无需重发。
  - 停止/失败时不会发送 `g`（如果普通模式下 `g` 已预置在设备输入中，则需复位设备避免设备执行半旧命令；界面会提示失败）。
- 高速模式：
  - 只有在 **传输成功、未停止、波特率恢复成功** 后，才发送延后的 `g <地址>\r\n`，日志“已发送延后的固件运行命令”。
  - 若恢复失败，整个烧录按失败处理，**不发送 `g`**。
- 成功后清空 `m_bootModeKnown`（设备已被 `g` 带离 BOOT，下一轮必须重新确认状态）；失败也会清空。
- 收尾：结束独占，恢复后台接收，恢复 UI 按钮；成功后关闭 XMODEM 配置窗口并记录 `[XMODEM] 烧录成功`；失败记录 `烧录失败: <message>`。

## 4. 直接传输（设备已就绪）

入口：界面「开始传输文件」→ `MainWindow::startXmodemTransfer` → `startTransferOnly(file, 1024, "g <ADDRESS>")`。

1. 暂停后台接收并进入独占。
2. `resetReceiveStateForTransfer()`：清空本地 `m_prefetched`、`m_receivedQueue`；但此时 `m_exclusivePort != nullptr`，**不清空串口驱动的输入缓冲**（设备可能已经发出 `C`，清掉会导致握手永远等不到）。
   - 独立调用（无独占端口时）才会 `resetInputBuffer()`，避免上一轮残留的 `CAN` 被当成本轮应答。
3. `sendXmodem(file, true)`：协议同上，但控制字节读取模式会过滤回显/文本行，只认握手/应答；并要求文件读取完整（`file.error()` 无错且已发送字节 == 文件大小），否则失败。
4. 成功后发送运行命令 `g <地址>\r\n`；发送前清除 boot 状态标志（执行 `g` 后设备离开 Boot）。UI 传空命令时跳过。
5. 停止时发送 `CAN`；恢复后台接收；`burnFinished` 汇报。

失败定位提示：

| 日志现象 | 常见原因 |
| --- | --- |
| `未收到 C/NAK 握手` | 设备未进入接收态（未手动 `x` 或已超时）、COM 口被占用、波特率不对、后台接收未暂停导致控制字节被抢走 |
| 一启动就 `0 packets, 3(CAN)` 或 `bytes received` | 设备已处于 XMODEM 接收态但走了自动烧录路径，重复发 `x` 冲掉会话；改用「开始传输文件」 |
| 擦除很久没有 `Receiving XModem` | 大长度擦除（约 0.6 MB/s）；等待/重试逻辑会等 33 s，别手动重复发 `x` |
| 单块反复超时后失败 | 线路质量/波特率/块大小不匹配；先降到 921600、块大小 128 验证 |
| 烧录完成但设备不运行 | `g` 未发送或地址错误；检查日志“已发送延后的固件运行命令”/`g` 是否被子串口吞掉，确认地址正确 |

## 5. AIC 高速（仅烧录）

启用条件（严格）：

- `useAicFastBaud = true`，速率 ∈ `{2000000, 4000000, 5000000}`；
- **初始串口波特率必须为 921600**，否则在 `runBurn` 最前面报“AIC 高速烧录要求串口初始波特率为 921600”，不发送任何设备命令；
- 已确认 `Boot >` 命令行（`bootCliConfirmed`）。若未确认，只记录“未确认 Boot > 命令行，跳过高速切换并保持当前波特率”，仍按 921600 烧录。

切速步骤（`enableAicFastBaud`）：

1. 主机先 `setBaudRate(rate)` 预检驱动是否接受，然后立刻 `setBaudRate(921600)` 恢复。
   - 预检失败但恢复成功 → `Fallback`：设备尚未切速，安全回退 921600 继续烧录。
   - 预检失败且恢复也失败 → `Failed`：中止。
2. 发送 `con.b <rate>\r`（注意只有 CR，无 LF）。
3. 等待 5 ms；主机切到 `rate`。
   - 发送失败或主机切换失败 → `Failed`（设备可能已收到命令，需人工复位）。
4. 成功返回 `Active`，记录“AIC 与主机串口已切换到 X Mbps”。

传输后恢复（`restoreAicFastBaud`）：

1. 若未显式确认提示符先等待 `Boot >`/`Boot abort` 最多 3 s（等待时会把读到内容写日志）。
2. 等不到：
   - 传输成功：保留当前高速率、返回 false（之后外层会把主机切回原波特率并警告“设备端可能仍为高速，请检查或复位”）；
   - 传输失败/取消：若能把主机切回 921600 则切回并返回 false，记录设备端波特率未知。
3. 等到提示符：发送 `con.b 921600\r`，等待 5 ms，主机恢复 921600；失败返回 false。
4. 成功返回 true，记录“AIC 与主机串口已恢复到 921600”。

注意：烧录路径的恢复没有 Flash 导出路径的额外 drain/探测清理；恢复失败会直接将烧录判为失败。设备停在高速率时，Host 可能已回 921600，需要复位设备再以 921600 重连。高速读取的完整恢复流程见 [aic-flash-export](../aic-flash-export/SKILL.md)。

## 6. 移植清单

### 6.1 可直接复用的部分

- XMODEM 发送端状态机：`sendXmodem`/`sendPacket`/`sendEot`/`readControl`/`crc16`。
- 串口独占与暂停后台接收协议。
- 快慢波特率切换/恢复骨架（按目标设备替换 `con.b` 命令与速率）。
- 重试上限、块号回绕、0x1A 填充、CRC/校验和回退、CAN 取消。

### 6.2 必须按目标设备替换的部分

| 项目 | 本工程值 | 替换建议 |
| --- | --- | --- |
| 进入 BOOT | [boot-mode](../boot-mode/SKILL.md) | 提示符、软复位/PMIC 命令 |
| 烧录配置 | `f 1 3 1 2 1`、`f 3` | 查目标 Boot 帮助；不支持可跳过（本工程容忍 `unknown command`） |
| 擦除/接收触发 | `x <ADDR> <LEN>`，大写十六进制无 `0x` | 查目标 Boot CLI 的地址/长度格式与顺序 |
| 完成运行 | `g <ADDR>` | 目标 Boot 的运行命令；可能为 `go`/`run` 等 |
| 地址/擦除范围 | 默认 `0x8000000` / 自动 64 KiB 对齐 | 按目标 Flash 分区，并**主动校验**范围、重叠、擦除≥文件大小；本工程当前只校验数值可解析，未做范围校验 |
| 高速命令 | `con.b <baud>`，默认 921600 | 目标 Boot 的切速命令与支持速率 |
| 块大小 | 界面固定 1024（128 仍由协议支持） | 接收端不支持 1K 时使用 128（SOH） |

### 6.3 移植时必须保留的约束

1. XMODEM 期间必须独占串口并暂停后台接收/TX 队列；否则控制字节会被抢走。
2. 握手字符 `C`/`NAK` 可能和设备回显在同一块，必须保留预取缓冲；文本行不能当作握手。
3. 擦除期间不要更频繁地重发 `x`；等待窗口要覆盖最大擦除时间（本设备约 0.6 MB/s）。
4. 失败/停止要发 `CAN` 让设备退出接收态；已预置运行命令的情况下要提示设备可能处于未知状态。
5. 只有传输成功（且高速模式下恢复成功）才发送运行命令。
6. 所有耗时操作在后台线程；UI 通过信号更新进度并保持可停止。
7. `g` 发送后清除 BOOT 已知状态；连接断开也清除。

## 7. 测试计划

### 7.1 自动化（无需硬件）

```powershell
# XMODEM 异常路径与正常路径（模拟设备）
uart-tool-receive-tests.exe --xmodem-sim
```

覆盖：正常 CRC 传输、首包 NAK 切换校验和、单包重传、持续 NAK 达到上限、对端沉默超时、传输中途 `CAN`、用户中途取消、块号 255→0 回绕。测试用 `SerialController::setTestPeer` 注入脚本对端，不依赖真实 COM。

另外：

- `uart-tool-core-tests` 验证 `XmodemSession::crc16ForTest` 等。
- `uart-tool-serial-tx-tests` 验证独占入口清空/拒绝普通 TX 队列。
- 编译全部测试目标可发现信号/头文件回归。

### 7.2 硬件命令行自测

```powershell
uart-tool-cpp.exe --xmodem-hardware-test COM5 921600 firmware.bin 0x8000000 0x100000 1024
```

第 7 个参数可选 `128|1024`（默认 1024）；日志写到 EXE 同目录 `xmodem-hardware-test.log`（含进度与 `[RESULT] OK elapsed=...`）。退出码：0 成功、2 参数错、3 串口打开失败、4 无法启动、5 失败。

### 7.3 实机 UI 验收

1. 应用运行时点「开始烧录」：日志应出现进入 BOOT、`x` 地址命令、握手、进度到 100%、`发送完成`、运行命令生效（设备启动/打印应用日志）。
2. 先在 Boot 手动 `x`，看到 `Receiving XModem` 与 `C` 后点「开始传输文件」：不应出现新的 `x`/`f`，传完设备执行 `g`。
3. 传输中点停止：日志发送取消，设备回到可交互 Boot（或需复位），UI 恢复。
4. 分别验证无高速（921600）与 4 Mbps（若设备/芯片支持）：4 Mbps 成功后日志有恢复到 921600 且设备仍可响应 `h`。
5. 失败路径：断开设备、错误 COM、无响应设备提示手动复位，且不发送 `g`。

## 8. 参考实现

- [src/xmodemsession.cpp](../../src/xmodemsession.cpp)：`runBurn`、`waitForXmodemReady`、`prepareBootFlashConfig`、`sendXmodem`、`sendPacket`、`sendEot`、`readControl`、`enableAicFastBaud`、`restoreAicFastBaud`、`startTransferOnly`
- [src/xmodemsession.h](../../src/xmodemsession.h)
- [src/xmodemdialog.cpp](../../src/xmodemdialog.cpp)：字段、校验、64 KiB 对齐、历史、按钮状态
- [src/mainwindow.cpp](../../src/mainwindow.cpp)：`startXmodemBurn`、`startXmodemTransfer`、`finishXmodem`、`appendXmodemLog`
- [tests/xmodem_tests.cpp](../../tests/xmodem_tests.cpp)、[tests/serialwritequeue_tests.cpp](../../tests/serialwritequeue_tests.cpp)
- [docs/ARCHITECTURE.md](../../docs/ARCHITECTURE.md) §4、§5.2、§5.4
