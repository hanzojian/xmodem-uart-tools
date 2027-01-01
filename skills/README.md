# Skills 索引

本目录把本工程的三个设备能力沉淀为可移植的 Agent Skills。每个子目录都遵循 Agent Skills 约定：包含一个带 YAML frontmatter（`name`、`description`）的 `SKILL.md`，正文自包含目标、前置条件、协议流程、失败处理、验证方法与移植清单；不仅描述“这个工程怎么用”，也描述“换一个项目怎么重新实现”。

## 1. 包含的 Skills

| Skill | 目录 | 用途 | 依赖 |
| --- | --- | --- | --- |
| **boot-mode** | [boot-mode/SKILL.md](boot-mode/SKILL.md) | 一键从 AIC 应用进入 BOOT 命令行；识别 `aic>` / `Boot >`、`reboot`、PMIC 复位、复位后抢 boot 窗口 | 串口独占访问 |
| **aic-xmodem-burn** | [aic-xmodem-burn/SKILL.md](aic-xmodem-burn/SKILL.md) | XMODEM 烧录（自动 BOOT、擦除命令、1K 块传输、完成后运行）与设备已就绪时的“只传文件”模式 | boot-mode（自动模式） |
| **aic-flash-export** | [aic-flash-export/SKILL.md](aic-flash-export/SKILL.md) | 一键导出整片 4 MiB Flash：`r.b` 文本 HEX 解析、设备 CRC32/JAMCRC 校验、原子落盘、SHA-256、可选 AIC 高速与恢复 | boot-mode |

## 2. 使用方式

### 在支持 Agent Skills 的宿主中使用

把 `skills/<名称>/` 整个目录复制到宿主的 skills 目录（或在本工程内让 Agent 直接读取）。Agent 根据 `description` 自动选择；也可以显式要求“按 `aic-flash-export` 这个 skill 实现/排查”。

### 人工使用

- 只想知道这个工程怎么操作：直接读对应 `SKILL.md` 的“前置条件 / 操作步骤 / 失败处理”。
- 要移植到另一个 C++/Qt 工程：读“可移植接口”“移植清单”“测试计划”，再对照本仓库源码链接。
- 要改本工程：同时参考 [docs/ARCHITECTURE.md](../docs/ARCHITECTURE.md) 与 [docs/BUILD_TEST_RELEASE.md](../docs/BUILD_TEST_RELEASE.md)。

## 3. 推荐的移植顺序

1. **先有可靠的串口抽象**：能打开/关闭、读写超时、独占访问、暂停后台接收和异步发送队列。三个 skill 都假设 `executeExclusive(QSerialPort*)` 这类能力。
2. **移植 `boot-mode`**：XMODEM 自动烧录、Flash 导出都依赖它；先确保能稳定进入 `Boot >`。
3. **移植 `aic-xmodem-burn`**：XMODEM 协议本体可独立验证（模拟对端），再接入 BOOT 状态机。
4. **移植 `aic-flash-export`**：`flashdump.*` 可几乎原样复用；最难的是设备 `r.b` 格式、CRC 算法与高速恢复，必须实机确认。

## 4. 三个 Skill 共享的硬性约定

1. 设备流程放在工作线程，UI 线程只接收信号；任何 `QSerialPort` 访问都在 I/O 线程或独占回调内完成。
2. 进入流程前暂停后台接收与普通发送队列；结束后恢复，并按需清空残留字节后探测设备状态。
3. 区分“启动日志出现”与“真正停在提示符”：`Bootrom`、`Mcu mode`、`count=`、`RstCause` 只表示启动中；`Boot >` / `Boot abort` / `Receiving XModem` 才算提示符。
4. 失败不提交/不覆盖：Flash 输出用临时文件 + 校验通过后原子提交；XMODEM 失败/停止要发 `CAN` 让设备退出接收态。
5. 高速波特率必须可恢复并验证：切回 921600 后清掉回显/乱码、主动探测 `Boot >`，再恢复后台接收。
6. 不假设未验证的设备行为：例如 `bin - Binary Mode` 是另一套未公开协议，不能当作 `r.b` 的提速开关。

## 5. 设备事实与证据基线（v0.2.34）

- 设备 Boot 为 AIC8800 类 Bootrom，应用提示符 `aic>`，Boot 提示符 `Boot >`。
- 应用 CLI 支持 `reboot`；PMIC 软复位实测需要写 `0x70001400=0x0000000F`、`0x70001408 |= 0x2`（先读回再合并，不能盲写）。
- Boot 支持：`r.b <addr> <len>` 文本 HEX 读取、`crc 1 <addr> <len>`（输出 `CRC32 = 0x........, time=...ms`）、`con.b <baud>`、`f`/`x`/`g` XMODEM 流程。
- 整片 Flash：起始 `0x08000000`，长度 `4,194,304` 字节（4 MiB）；本地 JAMCRC 与设备 CRC 在真实固件上一致（实测 `0xAE8ECAF1`）。
- 默认连接 921600；AIC 高速可选 2/4/5 Mbps，4 Mbps 实机导出约 70 秒，921600 约 2 分 50 秒。
- `bin` 模式：`bin` 后返回 `Boot >` 与 `80 02 82`，文本命令只得到重复 `8C 02 8E` 帧；已判定不可直接利用，设备复位即可恢复文本模式。

## 6. 版本与维护

- 文档基线：v0.2.34（2027-01-01）。
- 设备行为变更（固件升级、提示符/CRC 格式变化）或新实机验证结论出现时，更新对应 Skill 的“设备事实”“失败处理”“验收”章节，并在 `docs/ARCHITECTURE.md` §8 记录决策。
- Skills 中不记录个人电脑路径、串口日志原文中可能含有的凭据或设备隐私信息；测试证据只描述可复现的日志关键字和算法向量。
