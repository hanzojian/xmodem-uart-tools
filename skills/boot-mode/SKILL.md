---
name: boot-mode
description: >-
  One-click enter AIC8800 Boot CLI (BOOT) over UART from an application that is
  already running. Use when implementing, porting, or debugging an automatic
  Boot prompt trigger for the BOOT button or as a prerequisite of XMODEM
  flashing and Flash export: detect aic>/Boot >, send reboot, use PMIC reset
  only after confirming AIC, and flood 0x0A to catch the boot window.
  适用于“一键进入 BOOT”、BOOT 按钮、自动复位进 Boot、Boot 提示符识别与失败重试。
---

# 一键进入 AIC8800 BOOT 模式

## 1. 目标与适用范围

在串口已打开、设备可能停在 AIC 应用命令行（`aic>`）、已经在 Boot（`Boot >`）或正在启动的情况下，自动把设备带到可交互的 Bootrom 命令行，返回成功/失败，并保证后台接收在同一串口上安全恢复。

本 Skill 描述的是 **AIC8800 类 Bootrom** 的已验证行为。XMODEM 烧录和 Flash 导出都会调用它，但也可以单独用于“一键 BOOT”按钮或其它工具的进入 Boot 步骤。

## 2. 对外契约

最小接口建议：

```text
bool triggerBoot();          // 成功：设备已停在 Boot CLI
bool startBoot();            // 异步启动；完成后发 bootFinished(ok, message)
```

前置条件：

- 串口已打开，工作波特率通常 921600、8N1（应用 CLI 与 Bootrom 使用同一串口）。
- 当前没有其它设备流程占用；调用方通过工作线程执行，并独占串口访问。
- 后台接收已暂停、普通发送队列已清空（否则 `Boot >` 可能被 UI 接收线程吃掉）。

本流程不擦写 Flash。它只发空行、`reboot`、PMIC 读/写和 `r`（读寄存器）。

## 3. 设备事实（v0.2.33 实机确认）

| 项目 | 行为 |
| --- | --- |
| 应用提示符 | `aic>`（可能带前导空白/换行） |
| Boot 提示符 | `Boot >`；设备进入等待时会显示；有时与回显或数据粘连 |
| Boot 启动日志 | `Bootrom [date, hash]`、`Mcu mode`、`count=4..0`、`Ready to boot...`、`RstCause:...` 等 |
| 应用软复位 | 在 `aic>` 下发送 `reboot`，设备重启进 Bootrom（实测约 0.5 s） |
| PMIC 软复位 | SDK `pmic_chip_reboot` 的末尾：写 `0x70001400 = 0x0F`，再对 `0x70001408` 的 bit1 做掩码写 `|= 0x02` |
| 寄存器读回 | `r 70001408 1` 输出形如 `[0x70001408] = 0x...` |
| 抢 Boot 窗口 | 写 PMIC 后约 5 ms 复位；Bootrom 倒计时窗口约 400 ms，期间持续发 `0x0A`（空行）可在其停下后留下命令行 |
| 重复刷 `x` 的副作用 | 设备擦除时拒绝新命令；重发会留下残留（见 XMODEM skill） |
| 退出 Boot | 复位/重新上电；或按固件流程 `g` 运行应用 |

注意：`Boot >` 识别必须覆盖 `Boot abort` 与 `Receiving XModem`，因为它们也表示设备已停在 Bootrom/等待 XMODEM。单独出现 `Bootrom`/`Mcu mode`/`count=` 只说明启动过程，**不能**据此停止发送 `0x0A` 或判定成功。

## 4. 算法（triggerBoot）

以下超时/次数来自 [src/xmodemsession.cpp](../../src/xmodemsession.cpp) 顶部常量，均可按目标平台重新标定。

### 4.1 唤醒与预判

1. 清零 `bootCliPromptKnown` 等状态（新连接后尤其重要）。
2. 发送 `\r\n`，读取 400 ms，记录 `received`。
3. 若 `received` 命中 Boot 提示标记（`boot >` / `boot abort` / `receiving xmodem`，大小写不敏感）：
   - 记录 `[XMODEM] 设备已在 BOOT 模式`，直接成功返回。
4. 否则，若 `received` 含 `aic>`（不区分大小写），认为已确认应用 CLI（`seenAic=true`）。

### 4.2 主循环（总超时 14 s）

循环条件：未收到停止请求且未超过 deadline。每轮（约 20 ms）：

1. **先判提示符**：若累计输出命中 Boot 提示标记 → 成功返回。
2. **启动标记跟踪**：若本轮/累计输出含 `bootrom`、`mcu mode`、`count=`、`rstcause`，进入 `startingUp` 状态并记录开始时间。
3. **应用命令行处理**：若累计输出含 `aic>`：
   - `seenAic = true`。
   - 如果还没发过软件复位：发送 `reboot\r\n`，标记 `softwareRebootSent`，把下次复位时间设为“现在 + 1500 ms”。
   - 若之前已经处于 `startingUp` 且又看到 `aic>`：说明没抢到 Boot 窗口/设备跑进了应用；清空启动状态，下一轮立即重试。
4. **启动宽限**：`startingUp` 持续超过 3000 ms 仍无提示符：
   - 清空启动状态，允许重试。
   - 发送 `\r\n` 探测 400 ms；若探测到 Boot 提示符 → 成功。
   - 若探测到 `aic>` → `seenAic=true`，让下一轮立刻复位；否则把下次复位推迟 1500 ms，并且之后必须重新确认 `aic>` 才允许写 PMIC。
5. **发送复位**（`resetAttempts < 3 && !startingUp && now >= nextResetAt`）：
   - 没有确认过 `aic>`：不写 PMIC；只记录一次“未检测到 aic>，继续等待或手动复位”的提示，不消耗重试次数。
   - 已确认过 `aic>`：
     - 如果本轮是软件复位后的第一次检查（`softwareRebootSent && resetAttempts == 0`）：发 `\r\n` 探测 400 ms；若探测到 Boot 提示符 → 成功；只有探测回显里仍有 `aic>` 才允许继续用 PMIC，否则等待下一轮重新确认。
     - 调用 PMIC 复位（见 §4.3）；成功后 `resetAttempts++`、`startingUp=true`、`startingUpSince=now`，下次复位时间 = now + 1500 ms。若读回/写入失败：不再盲目重试，提示手动复位。
6. **持续喂空行**：读取约 20 ms，发送一个 `\n`，睡眠 20 ms；累计输出截断到 8 KiB。
7. 超时返回 false。

### 4.3 PMIC 复位（只在确认 AIC 后调用）

1. 发送 `r 70001408 1\r\n`，读取 300 ms。
2. 解析所有形如 `[0x<addr>] = 0x<value>` 的行，取地址等于 `0x70001408` 的最后一条。
   - 读不到对应地址：输出“未能读回复位寄存器，取消 PMIC 写入以避免盲写”，返回失败。
   - 日志打印读回值与 bit1 是否已置位。
3. 发送 `w 70001400 f 1\r\n`（timeout/控制寄存器值 `0x0F`）。
4. 发送 `w 70001408 <prev | 2 的十六进制> 1\r\n`。
5. 立即进入“抢窗口”循环，持续 `ResetFeedbackMs = 320 ms`：每轮读 20 ms 并写一个 `\n`。
6. 返回成功，主循环继续按 §4.2 跟踪启动日志与提示符。

安全约束：**绝不能在未确认 `aic>` 的情况下写 PMIC 寄存器**；否则在非 AIC 设备或已停机的设备上会盲写未知地址。`readPmicReg` 用地址回查校验，而不是取任意数值。

### 4.4 判定常量速查

| 常量 | 值 | 用途 |
| --- | --- | --- |
| `WakeGraceMs` | 500 | 唤醒后允许应用处理/回显的宽限 |
| `SoftwareRebootGraceMs` | 1500 | `reboot` 后等待启动/复位的宽限 |
| `ResetRetryIntervalMs` | 1500 | 两次复位尝试最小间隔 |
| `MaxResetAttempts` | 3 | PMIC 复位最多 3 次 |
| `BootTriggerTimeoutMs` | 14000 | 整个 triggerBoot 总超时 |
| `ResetFeedbackMs` | 320 | 复位后立即喂 `0x0A` 的时长（覆盖约 400 ms 倒计时） |
| `StartupGraceMs` | 3000 | 观察不到提示符时允许重新复位的等待 |
| 循环节拍 | 20 ms 读 + 写 `\n` + sleep 20 ms | 抢占/保持 Boot CLI 窗口 |

## 5. 失败处理与日志

| 现象 | 处理 |
| --- | --- |
| 串口未打开/已关闭 | 不启动流程；返回 `false`；日志“BOOT 串口未打开” |
| 初始无 `aic>`、无任何响应 | 不发 PMIC；等待到 14 s 超时；日志提示手动复位或检查波特率/接线 |
| `reboot` 后回到 `aic>` | 允许 PMIC 复位重试（最多 3 次） |
| 写 PMIC 后设备跑进应用 | 重新探测；仍需确认 `aic>` 才允许下一次复位 |
| PMIC 读回失败 | 取消写入，停止自动复位；提示手动复位 |
| 用户点停止 | 在循环边界尽快返回失败；日志“用户终止 BOOT” |
| 成功 | 返回 `true`；UI 恢复按钮与后台接收 |

所有日志使用 `[XMODEM] ...` 前缀（本工程约定），便于在接收区筛选。

## 6. 线程、串口与 UI 集成

```cpp
// 工作线程内（简化）
session->setReadPaused(true);                  // 暂停后台接收
controller->executeExclusive([&](QSerialPort *port) {
    m_exclusivePort = port;
    ok = triggerBoot();                        // 阻塞在此线程，但 QSerialPort 在 I/O 线程
    m_exclusivePort = nullptr;
});
setReadPaused(false);                          // 恢复后台接收
emit bootFinished(ok, message);
```

- 读写都必须带短超时（≤50 ms）循环，避免主循环一次阻塞错过 400 ms Boot 窗口。
- 成功后置 `bootModeKnown=true`；连接断开时清除该状态与提示符已知状态（新连接可能对应另一个设备）。
- 停止标志为原子量；阻塞读最多 50 ms，保证停止请求能及时生效。
- UI 层禁用发送/扩展命令/打开/关闭按钮（或由统一的 busy 状态管理），完成后恢复。
- 本流程不负责恢复波特率（不改变波特率）；若设备之前被高速模式切到 4/5 Mbps，需要先复位到默认 921600 再重试（见 aic-flash-export）。

## 7. 移植清单（换项目/换设备）

1. 确认设备的应用命令行与 Boot 提示符，替换 `aic>`、`Boot >`、`Boot abort`、`Receiving XModem` 等匹配串。
2. 找到设备实际可用的软复位方式：
   - 有 CLI 命令（如 `reboot`）优先；
   - 否则确认可写寄存器/GPIO 的**组合**与只读回地址；寄存器值必须“读回-修改-写回”，不覆盖其它位；
   - 只有真正确认设备型号/提示符后才允许写寄存器。
3. 测量复位到 Boot 提示符的窗口与倒计时长度，重新设定 `ResetFeedbackMs`、循环节拍、总超时。原则：复位后必须在窗口内持续发唤醒/空字符，不能做长时间阻塞读。
4. 保留“启动日志 ≠ 提示符”的区分；把成功条件写成测试覆盖的纯函数。
5. 若设备没有命令行/需要按键或 DTR 复位，替换触发策略，但保持状态机（尝试上限、冷却时间、停止响应）与日志。
6. 移植后必须用实机验证：从应用 `aic>` 进入 Boot、已在 Boot 时直接成功、启动中重试、连续 3 次失败退出、停止按钮。

## 8. 测试计划

- **纯状态机/提示符识别**：可抽出 `received` 分类函数做单元测试：仅 `bootrom`/`count=` 不应成功；`Boot >`、`Boot abort`、`Receiving XModem` 应成功；`aic>` 应触发软复位流程。
- **自动回归**：现有 `uart-tool-receive-tests --xmodem-sim` 覆盖 XMODEM 协议与部分模拟串口，不覆盖真实 Bootrom 复位时序；`triggerBoot` 相关改动需要实机日志验收。
- **实机验收（921600）**：
  1. 应用运行时点击 BOOT：日志出现 `aic>` → `reboot` → Bootrom 日志（`count=...`）→ `Boot >`，耗时通常 <1 s（设备响应慢时允许更久，上限 14 s）。
  2. 已在 Boot 时再点 BOOT：应立即报“设备已在 BOOT 模式”，不重复复位。
  3. 关闭设备或换空串口：14 s 后失败且**没有** PMIC 写入日志。
  4. 点击停止：在约 50 ms 内退出并恢复按钮状态。
  5. 失败后重新打开串口/复位设备可再次成功（验证状态复位）。

## 9. 不要做

- 不要在未确认 `aic>` 时写 PMIC 或其它未知寄存器。
- 不要在启动日志出现时就停止喂 `\n` 或返回成功；倒计时阶段误判会直接错过窗口。
- 不要在 UI 线程同步执行整个流程，也不要在流程进行时让后台接收抢走字节。
- 不要发送 `bin` 试图“加速”：`bin` 会切入未知二进制协议；设备若已被切入，复位/重新上电恢复即可（详见 [aic-flash-export](../aic-flash-export/SKILL.md) §8）。
- 不要把 `Boot >` 写成 `Boot>` 的唯一匹配；实际输出可能带空格、尾部无换行、或与其它文本粘连，匹配应大小写不敏感并容忍包含关系。

## 10. 参考实现

- [src/xmodemsession.cpp](../../src/xmodemsession.cpp)：匿名命名空间提示符函数、`triggerBoot`、`tryApplicationReset`、`readPmicReg`、`runBoot`
- [src/xmodemsession.h](../../src/xmodemsession.h)：`startBoot` / `bootFinished` / 状态标志
- [src/xmodemdialog.cpp](../../src/xmodemdialog.cpp)：`BOOT` 按钮与 `bootRequested`
- [src/mainwindow.cpp](../../src/mainwindow.cpp)：`startXmodemBoot`、`finishBoot`、按钮/关闭保护
- [docs/ARCHITECTURE.md](../../docs/ARCHITECTURE.md) §5.1、§8
