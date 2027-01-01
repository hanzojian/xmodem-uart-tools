---
name: aic-flash-export
description: >-
  Export the complete 4 MiB AIC8800 Flash over UART Boot: enter BOOT, send
  r.b 8000000 4194304, parse the text HEX dump with strict contiguous-address
  checks, verify the device CRC32 (CRC-32/JAMCRC) with crc 1, write atomically,
  and compute SHA-256. Includes optional AIC 2/4/5 Mbps fast baud switching,
  restore verification (con.b 921600) and rollback warnings; also records the
  failed bin - Binary Mode experiment. Use when implementing/porting/exporting
  full-flash dumps, verifying CRC, or debugging high-speed restore.
  Chinese triggers: 导出整片Flash、4MiB Flash 读取、r.b、CRC32 校验、AIC 高速、con.b。
---

# 一键导出整片 AIC Flash（固定 4 MiB）

## 1. 目标

在串口已以 921600（推荐）打开的情况下，一键完成：

1. 自动进入 Boot（必要时复位设备）。
2. 发送 `r.b 8000000 4194304` 读取整片 Flash 的**文本 HEX 转储**。
3. 严格解析并原子写入 `.bin`。
4. 发送 `crc 1 8000000 4194304`，用设备 CRC32 与本地 JAMCRC 比对。
5. 可选先切到 AIC 高速（2/4/5 Mbps），完成后切回 921600 并验证设备已回到 `Boot >`。
6. 成功后重新读文件计算 SHA-256，写入日志并向用户展示结果与打开目录按钮。

**范围固定**：起始 `0x08000000`，长度 `4,194,304` 字节（4 MiB）。UI 不允许修改范围；不要为了“通用化”而改掉。底层 `startFlashRead()` 虽带参数，但产品行为按固定范围验证。

## 2. 接口与 UI

```cpp
bool startFlashRead(const QString &filePath, quint32 startAddress, quint64 byteLength,
                    bool useAicFastBaud = false, qint32 aicFastBaudRate = 4000000);
signals:
void flashReadFinished(bool ok, const QString &message, const QString &filePath);
```

界面（`XmodemDialog`）：

- 按钮对象名 `exportFlashButton`，文本「导出整片Flash」，提示中说明固定 4 MiB 与高速条件。
- 文件对话框默认目录：`app.json` 的 `flash_export_dir`（无效则 Documents，再退用户主目录）；默认文件名 `flash_yyyyMMdd_HHmmss.bin`；无后缀自动补 `.bin`；选定后记住所在目录。
- 共用「AIC 高速」复选框与 2/4/5 Mbps 下拉（与烧录共用持久化键），默认不勾选。
- 点击后发出 `flashExportRequested(path, 0x08000000, 4194304, fast, rate)`；主窗口检查串口打开、暂停/恢复 UI 与后台接收；进度显示在对话框进度条；**停止**按钮置 `m_stop`；主窗口忙时阻止关闭窗口，XmodemDialog 忙时拒绝关闭。

前置条件：

- 串口已打开、8N1。初始波特率建议 921600；高速模式要求初始 921600（不是 921600 时安全回退为当前速率读取，不切速）。
- 设备 Bootrom 支持 `r.b`、`crc 1`，可选 `con.b`。
- 输出目标目录存在且可写；目标文件已存在时只有全部校验通过才会被替换。
- 用户已了解导出期间不要断电、拔线或关闭串口。

## 3. 设备协议事实（v0.2.33 实机验证）

| 项目 | 观测 |
| --- | --- |
| 读取命令 | `r.b 8000000 4194304\r\n` |
| 输出格式 | 文本 HEX，每行形如 `08000000: 00 00 17 ...`；实测每行 16 字节、空格分隔、CR/LF；首行可能与前导提示符粘连为 `Boot >08000000: ...`；设备可能回显命令/提示符 |
| 数据量 | 262,144 行 × 约 59 字节 ≈ 15.5 MB 文本（16 字节载荷 → 约 3.7 倍膨胀） |
| 设备 CRC | `crc 1 8000000 4194304\r\n` → `CRC32 = 0xAE8ECAF1, time=980ms`（值随固件内容变化），随后可能出现 `Boot >` |
| CRC 算法 | **CRC-32/JAMCRC**：与标准 zlib CRC32 相同过程但最终**不异或**；即 `~zlib.crc32(data) & 0xFFFFFFFF` |
| 校验向量 | `"123456789"` → `0x340BC6D9` |
| 高速切速 | `con.b <rate>\r`（只有 CR），睡眠 5 ms 后主机切到目标速率；本设备验证 4,000,000 可读 |
| 高速恢复 | `con.b 921600\r`，睡眠 5 ms 后主机切回 921600 |
| 设备默认速率 | 921600 |
| 支持高速选项 | 2,000,000 / 4,000,000 / 5,000,000（界面按此顺序，默认 4M；5M 未实机验证） |
| 波特率恢复验证 | 切回 921600 后需主动发 `\r\n` 并看到 `Boot >`/`Boot abort`，才算主机与设备都在 921600 |

注意：设备回显的 CRC 格式可能带 `0X`/`0x`；当前解析正则 `CRC32\s*=\s*0x([0-9A-Fa-f]{8})`（Qt 默认不区分大小写）。若换固件/设备，先抓真实回显再调整解析。

## 4. 导出算法（runFlashRead）

### 4.1 开始前

1. 校验：`filePath` 非空、`byteLength > 0`、`startAddress + byteLength ≤ 2^32`、串口打开。
2. 创建 `FlashDumpFile(filePath, start, len)` 并 `open()`（QSaveFile 写临时文件；打不开则直接失败，不暂停后台接收）。
3. 记录原波特率 `baudBefore`、清空快进度、暂停后台接收、日志：
   ```text
   [Flash] 已暂停后台接收，准备读取 4194304 字节（起始地址 0x08000000）
   ```
4. 进入独占串口。

### 4.2 进入 BOOT 与清场

1. `triggerBoot()`（见 [boot-mode](../boot-mode/SKILL.md)）。失败则 message=`无法进入 BOOT 模式`（停止则 `用户终止 BOOT`），不读数据。
2. 成功后置 `bootModeKnown=true`，`clear(QSerialPort::Input)`、清空 `m_prefetched`/`m_receivedQueue`（清掉进入 BOOT 的提示符/回显，避免首行粘连或噪声）。

### 4.3 可选：切高速

```text
fast = enableAicFastBaud(rate)
  Active   → 继续；m_aicFastBaudActive = true
  Fallback → 继续（非 921600 或驱动预检拒绝；设备未切速，主机保持 921600）
  Failed   → 中止，message = "AIC 高速读取准备失败，未发送 Flash 读取命令"
```

切速细节见 §5。

### 4.4 发送读取命令并循环接收

1. 发送：
   ```text
   r.b 8000000 4194304\r\n
   ```
   写入失败 → 失败，不提交。
2. 计算超时：
   - 估算文本字节 `estimatedTextBytes = ((len + 15) / 16) * 59`（4 MiB → 15,466,496）。
   - 总 deadline = 现在 + `min(estimatedTextBytes * 10 / 当前波特率 * 3 + 60s, 12h)`。
   - 连续 **30 s 没有任何数据** → 失败。
3. 循环直到 `m_stop`、解析完成或出错：
   - 若 `bytesAvailable()==0`，`waitForReadyRead(50)`；`readAll()` 取块。
   - 把每个块交给 `FlashDumpFile::feed(chunk)`；解析出数据时同时追加写入临时文件并更新增量 JAMCRC。
   - `receivedBytes` 增长时更新进度（`receivedBytes * 100 / byteLength`，1% 粒度通过 `emitProgress` 去重）。
4. `feed()` 返回 `Error` 立即中止；`Complete` 退出循环。

**不要使用 UI 接收管线/自动日志来解析数据**：直接读独占端口的原始字节，避免格式化/拆行/编码转换破坏数据。

### 4.5 设备 CRC 校验

只有未停止、无读错误且数据收齐才执行：

1. 清空串口输入、`m_prefetched`、`m_receivedQueue`；发送：
   ```text
   crc 1 8000000 4194304\r\n
   ```
   写失败 → 读错误。
2. 最多等待 **20 s** 累积回显（保留最后 4096 字节），用正则找 `CRC32 = 0xXXXXXXXX`。
3. 记录：
   ```text
   [Flash] CRC32 校验：设备 0xAE8ECAF1，本地 0xAE8ECAF1
   ```
4. 比较设备值与 `output.crc32()`；不等或未收到回显 → 失败（不提交），message 分别说明“不一致”或“未收到 CRC32 回显”。停止则“用户终止设备 CRC 校验”。
5. 记录回显中是否已带 `Boot >`/`Boot abort` 提示符（`crcPromptConfirmed`）。

随后若数据已收齐但尚未确认提示符且未停止：主动发送 `\r\n` 并等待 `Boot >` 最多 1 s（`waitForBootPrompt(1000)`）。原因是 CRC 回显常常在同一读块里把提示符消费掉，若不确认，后续高速恢复会白等 3 s 并误判失败。

### 4.6 可选：恢复波特率（仅高速激活时）

`restoreAicFastBaud(transferSucceeded, rate, crcPromptConfirmed)`：

- 若未确认提示符且 `waitForBootPrompt(3000)` 超时：
  - 传输失败/停止：尽量把主机切回 `baudBefore`，返回 false，日志“主机串口已恢复到 921600，设备端波特率未知，必要时请复位设备”；
  - 传输成功：**保留当前高速率**不发送恢复命令，返回 false，日志说明原因。
- 已确认提示符：发送 `con.b 921600\r` → 睡眠 5 ms → 主机 `setBaudRate(baudBefore)`。
  - 写失败或主机恢复失败 → 返回 false。
  - 成功 → `m_aicFastBaudActive=false`，日志 `[XMODEM] AIC 与主机串口已恢复到 921600`，返回 true。

恢复成功后的**额外验证（只读路径有）**：

1. `drainDeadline = now + 100 ms`：不断等待 10 ms 并读走缓冲，丢弃切速边界残留。
2. `clear(QSerialPort::Input)`。
3. 发送 `\r\n`（`allowStopped=true`），在 1.5 s 内累积读取并查找 `Boot >`/`Boot abort`（`hasBootCliPrompt`）。
4. 清空输入/预取/接收队列；再恢复后台接收。
5. 确认失败：警告“主机已切回 921600，但未确认设备在该波特率响应 Boot >，请检查或复位”，**已通过 CRC 的文件仍提交**；
   确认成功：日志 `[Flash] 已在 921600 确认设备 Boot >，后台接收已恢复`。

外层处理恢复失败：

```text
若 restore 返回 false：
    若主机波特率 != baudBefore：强制 setBaudRate(baudBefore)
    m_aicFastBaudActive = false
    baudWarning = "；警告：AIC 高速恢复未确认，设备端可能仍为高速，请检查或复位"
    记录 [Flash] ...警告...
```

### 4.7 提交与结果

1. 只有 `!stop && readError.isEmpty() && output.complete()` 才 `output.commit()`：
   - 成功：`ok=true`，进度 100%，message=`Flash 导出完成：4194304 字节` + 可能的高速率警告。
   - 失败：message=`保存 Flash 文件失败：...`。
   - 其它未完成且无显式错误：`用户终止读取（已收到 x / y 字节）` 或 `未收到完整 Flash 数据（x / y 字节）`。
2. 未提交时 `output.cancel()`（当前实现：`committed=false` 时取消；`QSaveFile` 析构也会取消未提交写入）。**目标文件在 commit 前保持原样**。
3. 解除独占，恢复后台接收（即使失败也恢复）；失败时清除 `bootModeKnown`。
4. 发出 `flashReadFinished(ok && !stop, message, filePath)`。
5. `MainWindow::finishFlashRead`：
   - 恢复按钮/面板/打开按钮状态。
   - 成功：重新以只读方式打开文件，用 `QCryptographicHash::Sha256` 流式计算；日志：
     ```text
     [Flash] <message>：<nativePath>；SHA-256: <64 位小写十六进制>
     ```
     弹出完成对话框（文件、SHA-256 可选中，按钮「打开所在目录」「确定」）；打开目录用 `QDesktopServices::openUrl(QUrl::fromLocalFile(...))`。若重读/哈希失败显示“（无法重新读取文件计算 SHA-256）”。
   - 失败：记录 `[Flash] 导出失败：<message>`；除“用户终止”外弹警告框。

## 5. 解析器与 CRC 实现要点

### 5.1 FlashDumpParser（严格）

`FlashDumpParser(startAddress, byteLength)` 每次 `parseLine(line)` 返回 `Ignored / Data / Error`：

1. 去掉 ANSI CSI 转义序列；剥掉行尾 `\r`/`\n`；`trimmed` 为空 → 忽略。
2. 在行内查找 `:`；要求冒号前去掉空白后正好是 **8 位十六进制地址**，且地址首字符前不是十六进制字符（因此 `Boot >08000000:` 可识别，而 `abc08000000:` 不会误认）。找不到 → 忽略（命令行回显/提示符等）。
3. 冒号后按空白切分 token：数量必须 1–16；每个 token 必须恰好 2 位十六进制；否则 `Error`（“字节数无效”/“包含非法字节”）。
4. 计算期望地址 `start + receivedBytes`：
   - `address < expected`：视为重复/滞后旧地址，**忽略**（避免重传破坏数据）；
   - `address > expected`：`Error`“地址不连续：期望 …，收到 …”；
   - 地址等于期望但数据会让总长超过 `byteLength`：`Error`“超过请求长度”。
5. 否则 `Data`：累加 `receivedBytes`，返回负载字节。

`FlashDumpFile::feed(chunk)`：

- 维护 `m_pending` 行缓冲，按 `\r`/`\n`（含 `\r\n`）切行；不完整尾行留待下一块（支持任意串口分片）。
- 对每个完整行调用解析器；`Error` 立即返回；`Data` 追加到文件并更新 JAMCRC。
- 当 `receivedBytes >= byteLength` 返回 `Complete`。
- `commit()` 要求 `complete()` 为真才调用 `QSaveFile::commit()`；成功后 `m_committed=true`。`cancel()` 或未提交析构调用 `cancelWriting()`。

额外要求：解析器/文件的错误信息要带已收字节/期望地址等上下文，便于现场定位（丢字节通常表现为地址断层）。

### 5.2 CRC-32/JAMCRC

```text
poly reflected = 0xEDB88320
init = 0xFFFFFFFF
process each byte: crc ^= byte; 8× (crc = (crc >> 1) ^ (0xEDB88320 if crc&1 else 0))
final = crc            // 不异或！（标准 CRC-32/IEEE 会再 ^ 0xFFFFFFFF）
```

等价：`JAMCRC(data) == (~zlib.crc32(data)) & 0xFFFFFFFF`。

- 不要把设备 `crc 1` 的结果与 zlib 标准 CRC 直接比较；实测差异正是最终异或。
- 增量更新覆盖所有“已接受的数据行”，顺序必须与文件写入一致。
- 单元测试必须包含 `"123456789" → 0x340BC6D9`。
- 若换设备/固件后设备返回不同算法（如标准 CRC32、MPEG-2），先用已知文件离线比对确定多项式/初值/反射/最终异或，再替换 `FlashJamCrc`；不要猜。

## 6. 失败矩阵

| 阶段/原因 | 是否生成/覆盖 .bin | 主机/设备波特率与后续 |
| --- | --- | --- |
| 输出文件打不开 | 否 | 未开始读取；原状态 |
| 无法进入 BOOT / 用户终止 BOOT | 否 | 高速尚未启用；后台接收恢复；清 boot 状态 |
| 高速准备失败（Failed） | 否 | 不发送 `r.b`；可能已在高速/未知，按日志复位 |
| 驱动预检拒绝 4/5 Mbps（Fallback） | — | 设备未切速；继续以当前速率读（安全） |
| 读取超时（总超时/30 s 静默） | 否 | 有高速则尝试恢复；失败给出警告 |
| HEX 非法/地址断层/超范围 | 否 | 同上；报错带期望地址 |
| 用户停止（读取/CRC） | 否 | 有高速则尝试恢复；不弹失败框（仅日志） |
| CRC 未返回（20 s）/不一致 | 否 | 尝试恢复；目标文件不被替换 |
| `QSaveFile::commit` 失败 | 否（旧文件保留） | 报“保存 Flash 文件失败” |
| CRC 通过但高速恢复/921600 确认失败 | **是，文件仍提交** | 主机强制回 921600；日志/结果带警告，设备端可能仍在高速，需复位 |
| CRC 通过且恢复确认 | 是 | 日志含“已在 921600 确认设备 Boot >，后台接收已恢复” |

未知 USB 转串口芯片：

- 驱动直接拒绝高速 → Fallback，设备仍在 921600，正常读取（约 2 分 50 秒）。
- 驱动接受但链路不稳定 → 地址断层/超时/CRC 不一致，不提交文件；恢复可能失败，需要关闭高速并复位设备。
- 不确定时不要勾选「AIC 高速」；或仅在设备与适配器都确认支持时选 2 Mbps。

## 7. 性能数据与已尝试的提速方案

实机数据（4 MiB 整片、同一固件/线路）：

| 模式 | 读取耗时 | 总流程 | 有效文本线速率 |
| --- | --- | --- | --- |
| 921600 | 约 167–170 s（约 2 分 50 秒） | 约 170 s | 约 0.88 Mbps（接近满速） |
| 4 Mbps（AIC 高速） | **70.4 s** | 约 72 s（进入 BOOT → CRC → 恢复总计） | 约 2.2 Mbps（约 54% 理论值） |

结论：4M 比 921600 快约 2.3–2.4 倍；继续升到 5M 可能收益有限（设备文本输出/接收调度可能是瓶颈），可测 2M/5M 做数据对比。

### 7.1 `bin` 二进制模式的实机试验（不要使用）

在 921600 Boot 提示符下发送 `bin`：

```text
TX: bin\r\n
RX: 62 69 6E 0D 0A 0D 0A 42 6F 6F 74 20 3E 80 02 82
    （"bin\r\n\r\nBoot >" 后紧跟 80 02 82）
```

随后发送文本 `r.b 8000000 32\r\n`，设备返回：

```text
8C 02 8E × 12
```

分析：

- `80 ^ 02 = 82`、`8C ^ 02 = 8E`，都像 `[状态][长度=02][异或校验]` 的 3 字节帧。
- 返回 12 组恰好等于命令中 12 个非空格字符，疑似每个文本字节都被当作非法二进制命令逐个回错。
- 结论：`bin` 把控制台切到另一套**未公开二进制命令协议**，不是“让 `r.b` 以二进制输出”。无协议文档，且 Boot 含写/擦除 Flash 命令，盲逆向风险大。**保持文本 HEX 模式**。
- 若设备已被切入该模式：文本命令无效，复位/重新上电后以 921600 重新打开，发 `h` 应能恢复 Boot 帮助。不要用 `bin` 退出或继续猜命令。

## 8. 线程与资源约束

- 读取循环是同步阻塞的，必须运行在 `XmodemSession` 工作线程；`QSerialPort` 由 `SerialController` 的 I/O 线程拥有，通过 `executeExclusive` 回调使用。
- 进入前 `setReadPaused(true)`；退出（包括失败/停止）必须 `setReadPaused(false)`，否则主界面不再显示接收。
- 独占期间普通异步 TX 被停止/拒绝，UI 的发送按钮禁用；不要从另一线程直接调用 `QSerialPort`。
- `m_exclusivePort` 可能为空（测试/独立路径），生产路径始终在独占回调中。任何会阻塞超过 50 ms 的循环都要检查 `m_stop`。
- 输出文件是 `QSaveFile` 临时文件；确保析构/取消路径不 `commit`。读取阶段的 `chunk` 不保留超过必要时间，避免整片 15 MB 缓冲常驻（本实现增量解析）。
- `m_stop` 为原子量；`stop()` 仅置位并发日志，不直接操作串口。

## 9. 移植清单

### 9.1 可直接复用的文件

`src/flashdump.h` + `src/flashdump.cpp` 仅依赖 QtCore 类型与 `QSaveFile`，可原样复制到其它 Qt 工程（建议保留文件头注释与 JAMCRC 测试向量）。它们负责：解析、CRC、原子输出；**不依赖 UI 或串口**。

### 9.2 适配清单

1. **范围**：默认/界面固定 `0x08000000`、`4194304`；若目标设备不同，先修改范围常量并在 UI 提示，不要留可编辑字段（除非需求明确要求）。
2. **设备命令**：`r.b`、`crc 1`、`con.b`、`Boot >`/`Boot abort`/`Receiving XModem` 提示符；替换为目标的命令并实测输出格式。
3. **解析器**：若目标每行不是 8 位地址+冒号+最多 16 字节，需要改 `FlashDumpParser::parseLine`；保持“地址严格连续、旧地址忽略、断层报错、超长报错、非法 token 报错”的原则。
4. **CRC**：抓一次设备回显 + 已知文件内容，离线确认算法；替换 `FlashJamCrc` 并更新测试向量。
5. **高速**：替换 `con.b`、支持速率列表、默认速率（921600）、切速等待（5 ms）、预检顺序、恢复与确认流程。
6. **线程模型**：复制“暂停后台接收 + 独占 + 清场 + 恢复后探测”的模式；若你的项目没有后台接收，可省略暂停，但仍需清空旧输入并保证停止可中断。
7. **UI 体验**：默认文件名/目录记忆、进度百分比、停止、完成对话框显示文件+CRC+SHA-256+打开目录；成功后再提交文件。
8. **安全**：只读命令；绝不在 Boot 下盲发未知二进制命令；不要为了速度取消 CRC 校验。

### 9.3 移植后的验收清单

- [ ] 正常 921600 导出：日志顺序为 进入 BOOT → 发送 `r.b` → 收到 4 MiB → 发送 `crc 1` → 设备/本地 CRC 一致 → 完成 + SHA-256；文件大小 4,194,304，SHA-256 稳定。
- [ ] 已有同名目标文件时，中途停止/断电/CRC 不一致不会覆盖旧文件；重新成功后原子替换。
- [ ] 连续读两次（或多次导出到不同文件）SHA-256 相同。
- [ ] 格式化错误、地址断层、丢行可由解析器拒绝；不生成“看似完整但错误”的 bin。
- [ ] 勾选高速 4 Mbps：日志出现切速、CRC 一致、恢复 921600、`已在 921600 确认设备 Boot >，后台接收已恢复`；无 `con.b 921600` 回显/乱码泄漏到接收区/自动日志；随后手动 `h` 有正常 Boot 帮助。
- [ ] 高速恢复失败/未知芯片：给出警告并按 §6 处理；不误报成功。
- [ ] 用户点停止：尽快结束、恢复后台接收、不弹“导出失败”框（仅日志）。
- [ ] 完成对话框：显示路径、CRC/SHA-256，可复制，可打开所在目录。

## 10. 自动化测试

- `uart-tool-core-tests`：
  - JAMCRC 标准向量 `"123456789"`；
  - 合成完整 4 MiB 文本 HEX（262,144 行、首行 `Boot >08000000:` 粘连）；
  - 以 4093 字节任意分片喂入 `FlashDumpFile::feed`，生成的 bin 逐字节等于注入字节且 CRC 等于 JAMCRC；
  - 中途取消不覆盖已有目标文件；
  - 各种解析错误（地址断层、非法 token、越界等）。
- `uart-tool-receive-tests`：接收管线/防拆行回归，确保日志/显示不会破坏持续输出（与 Flash 解析器无关，但防止“日志看起来缺行”的误导）。
- 原生 UI 自检：独立包解压后 `--ui-self-test`；需要真实桌面（offscreen 下 DWM/置顶断言会失败）。
- 注意：目前没有覆盖 `runFlashRead` 完整串口时序（BOOT → 高速切换 → CRC → 恢复）的自动化硬件仿真；这部分改动必须实机验收，或自行抽象串口接口后补端到端模拟。

### 实机参考日志（通过标准）

```text
[Flash] 已进入 BOOT，发送命令：r.b 8000000 4194304
[Flash] 发送设备 CRC 校验：crc 1 8000000 4194304
[FLASH] CRC32 校验：设备 0XAE8ECAF1，本地 0XAE8ECAF1
[XMODEM] AIC 与主机串口已恢复到 921600
[Flash] 已在 921600 确认设备 Boot >，后台接收已恢复
[Flash] Flash 导出完成：4194304 字节：<path>；SHA-256: <hash>
```

随后发送 `h` 应返回 Boot 帮助。日志中不应再出现 `con.b 921600` 或切速乱码。

## 11. 参考实现

- [src/flashdump.cpp](../../src/flashdump.cpp) / [src/flashdump.h](../../src/flashdump.h)：解析、JAMCRC、QSaveFile 原子输出、取消
- [src/xmodemsession.cpp](../../src/xmodemsession.cpp)：`runFlashRead`、`enableAicFastBaud`、`restoreAicFastBaud`、`waitForBootPrompt`
- [src/xmodemsession.h](../../src/xmodemsession.h)：`startFlashRead`、`flashReadFinished`
- [src/xmodemdialog.cpp](../../src/xmodemdialog.cpp)：`exportFlashButton`、默认文件名/目录记忆、高速选项
- [src/mainwindow.cpp](../../src/mainwindow.cpp)：`startFlashRead`、`finishFlashRead`（SHA-256、结果对话框、打开目录）
- [tests/core_tests.cpp](../../tests/core_tests.cpp)：JAMCRC 向量与 4 MiB 模拟端到端
- [docs/ARCHITECTURE.md](../../docs/ARCHITECTURE.md) §5.3、§5.4、§8
