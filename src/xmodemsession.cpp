#include "xmodemsession.h"

#include "flashdump.h"

#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSerialPort>
#include <QThread>

#include <algorithm>
#include <chrono>

namespace {
constexpr char Soh = 0x01;
constexpr char Stx = 0x02;
constexpr char Eot = 0x04;
constexpr char Ack = 0x06;
constexpr char Nak = 0x15;
constexpr char Can = 0x18;
constexpr char CrcRequest = 'C';
constexpr int MaxRetries = 16;

// AIC8800 软复位不走 CPU，只写 PMIC：SDK 的 pmic_chip_reboot 结尾就是这两步，缺一不可。
// 0x70001400 官方是整写；0x70001408 官方用掩码写 bit1，CLI 只能整写，故先读回再合并。
constexpr char PmicTimeoutAddress[] = "70001400";
constexpr char PmicControlAddress[] = "70001408";
constexpr quint32 PmicTimeoutValue = 0x0F;
constexpr quint32 PmicResetBit = 0x02;
constexpr qint32 AicNormalBaudRate = 921600;
constexpr int AicBaudSettleMs = 5;
constexpr int AicBaudRecoveryMs = 3000;

// 回车唤醒后等待 CLI 回显；优先使用应用的 reboot，失败后才允许 PMIC 兜底。
constexpr int WakeGraceMs = 500;
constexpr int SoftwareRebootGraceMs = 1500;
constexpr int ResetRetryIntervalMs = 1500;
constexpr int MaxResetAttempts = 3;
constexpr int BootTriggerTimeoutMs = 14000;
// 复位命令发出后用于抢占 boot 窗口的洪泛时长（bootrom 倒计时约 400ms）。
constexpr int ResetFeedbackMs = 320;
// 复位后设备启动的宽限期：在此期间只洪泛 0x0A，不重复写 PMIC。
constexpr int StartupGraceMs = 3000;

bool isSupportedAicFastBaudRate(qint32 baudRate)
{
    return baudRate == 2000000 || baudRate == 4000000 || baudRate == 5000000;
}

// 设备收到 x 后会先擦除整段区域才打印 Receiving XModem。实测擦除耗时与长度成正比，
// 写入态约 0.6MB/s：3.46MB 需约 6.5s，1.2MB 约 2s。擦除期间设备不响应新命令，重发只会
// 撞上 cmd_free_list empty 并留下残留命令，因此重发间隔取 8s（长于最长擦除）。
constexpr int HandshakeRetryIntervalMs = 8000;
constexpr int MaxHandshakeAttempts = 4;
constexpr int HandshakeActiveMs = 25000;
constexpr int HandshakePassiveExtraMs = 8000;
constexpr int ManualResetHintMs = 12000;

// 只有出现提示符才算真的停在 BOOT。启动日志里的 bootrom/mcu mode/count= 会出现在
// 倒计时阶段，那时设备还没停下来，用它判成功会停止发 0x0A 而错过窗口。
bool hasBootPrompt(const QByteArray &data)
{
    const QByteArray lower = data.toLower();
    return lower.contains("boot >") || lower.contains("boot abort")
        || lower.contains("receiving xmodem");
}

// 设备已开始启动（PMIC 复位已生效）的宽松标志，用于避免重复触发复位。
bool hasBootStartupMarker(const QByteArray &data)
{
    const QByteArray lower = data.toLower();
    return lower.contains("bootrom") || lower.contains("mcu mode")
        || lower.contains("count=") || lower.contains("rstcause");
}

bool hasBootCliPrompt(const QByteArray &data)
{
    const QByteArray lower = data.toLower();
    return lower.contains("boot >") || lower.contains("boot abort");
}

bool hasMarker(const QByteArray &data, const QByteArray &marker)
{
    return data.toLower().contains(marker);
}

}

XmodemSession::XmodemSession(SerialController *controller, QObject *parent)
    : QObject(parent), m_controller(controller)
{
    if (m_controller != nullptr) {
        connect(m_controller, &SerialController::stateChanged, this,
                [this](bool open, const QString &) {
                    if (!open) {
                        m_bootModeKnown.store(false);
                        m_bootCliPromptKnown.store(false);
                    }
                });
    }
}

XmodemSession::~XmodemSession()
{
    stop();
    joinFinishedThread();
}

bool XmodemSession::startBurn(const QString &filePath, quint32 startAddress, quint32 eraseLength,
                              int blockSize, bool useAicFastBaud, qint32 aicFastBaudRate)
{
    if (m_busy.exchange(true)) {
        return false;
    }
    if (!QFileInfo(filePath).isFile()) {
        m_busy.store(false);
        return false;
    }
    if (useAicFastBaud && !isSupportedAicFastBaudRate(aicFastBaudRate)) {
        m_busy.store(false);
        return false;
    }
    if (m_controller == nullptr || !m_controller->isOpenThreadSafe()) {
        m_busy.store(false);
        return false;
    }
    if (blockSize != 128 && blockSize != 1024) {
        blockSize = 128;
    }
    joinFinishedThread();
    m_stop.store(false);
    m_thread = std::thread([this, filePath, startAddress, eraseLength, blockSize,
                            useAicFastBaud, aicFastBaudRate]() {
        runBurn(filePath, startAddress, eraseLength, blockSize, useAicFastBaud,
                aicFastBaudRate);
    });
    return true;
}

bool XmodemSession::startTransferOnly(const QString &filePath, int blockSize,
                                     const QByteArray &runCommand)
{
    if (m_busy.exchange(true)) {
        return false;
    }
    if (!QFileInfo(filePath).isFile()) {
        m_busy.store(false);
        return false;
    }
    if (m_controller == nullptr || !m_controller->isOpenThreadSafe()) {
        m_busy.store(false);
        return false;
    }
    if (blockSize != 128 && blockSize != 1024) {
        blockSize = 1024;
    }
    joinFinishedThread();
    m_stop.store(false);
    m_thread = std::thread([this, filePath, blockSize, runCommand]() {
        m_blockSize = blockSize;
        emit logMessage(QStringLiteral("[XMODEM] 设备已就绪，直接传输（不触发 BOOT、不发地址命令）"));
        bool ok = false;
        // 传完后让设备从指定地址运行：AIC bootrom 用 g <地址>。
        // 完整烧录流程会在握手阶段预置这条命令，直接传输路径必须自己发，否则设备停在 Boot >。
        const auto sendRunCommand = [this, &runCommand]() -> bool {
            if (runCommand.isEmpty()) {
                return true;
            }
            // 命令可能已让设备离开 BOOT；下一次烧录必须重新确认设备状态。
            m_bootModeKnown.store(false);
            m_bootCliPromptKnown.store(false);
            if (!writeData(runCommand + QByteArray("\r\n"))) {
                emit logMessage(QStringLiteral("[XMODEM] 固件已传输，但发送运行命令失败"));
                return false;
            }
            emit logMessage(QStringLiteral("[XMODEM] 已发送运行命令: %1")
                                .arg(QString::fromLatin1(runCommand).trimmed()));
            return true;
        };
        if (m_controller->testPeerActive()) {
            // 回归用例走脚本对端，不需要真实端口
            resetReceiveStateForTransfer();
            ok = sendXmodem(filePath, true);
            if (ok) {
                ok = sendRunCommand();
            }
        } else {
            // 必须独占端口：否则设备发来的 C/NAK 会先被主窗口的后台接收取走，
            // 现场表现就是「设备一直在刷 C，XMODEM 却报未收到 C/NAK 握手」。
            m_controller->setReadPaused(true);
            emit logMessage(QStringLiteral("[XMODEM] 已暂停后台接收，复用当前串口 %1，%2 字节块")
                                .arg(m_controller->settings().portName)
                                .arg(m_blockSize));
            m_controller->executeExclusive([&](QSerialPort *port) {
                m_exclusivePort = port;
                resetReceiveStateForTransfer();
                ok = sendXmodem(filePath, true);
                if (ok) {
                    ok = sendRunCommand();
                }
                if (m_stop.load()) {
                    // 让设备退出 XMODEM 接收态，避免它继续等数据
                    sendCancel();
                    emit logMessage(QStringLiteral("[XMODEM] 已发送取消信号"));
                }
                m_exclusivePort = nullptr;
            });
            m_controller->setReadPaused(false);
        }
        m_busy.store(false);
        emit burnFinished(ok, ok ? QStringLiteral("传输完成，已发送运行命令")
                                : QStringLiteral("传输失败：%1")
                                      .arg(m_stop.load() ? QStringLiteral("用户终止")
                                                         : QStringLiteral("设备未确认")));
    });
    return true;
}

bool XmodemSession::startBoot()
{
    if (m_busy.exchange(true)) {
        return false;
    }
    if (m_controller == nullptr || !m_controller->isOpenThreadSafe()) {
        m_busy.store(false);
        return false;
    }
    joinFinishedThread();
    m_stop.store(false);
    m_thread = std::thread([this]() { runBoot(); });
    return true;
}

bool XmodemSession::startFlashRead(const QString &filePath, quint32 startAddress, quint64 byteLength,
                                   bool useAicFastBaud, qint32 aicFastBaudRate)
{
    if (m_busy.exchange(true)) {
        return false;
    }
    if (filePath.isEmpty() || byteLength == 0
        || static_cast<quint64>(startAddress) + byteLength > 0x100000000ULL) {
        m_busy.store(false);
        return false;
    }
    if (m_controller == nullptr || !m_controller->isOpenThreadSafe()) {
        m_busy.store(false);
        return false;
    }
    joinFinishedThread();
    m_stop.store(false);
    m_thread = std::thread([this, filePath, startAddress, byteLength, useAicFastBaud, aicFastBaudRate]() {
        runFlashRead(filePath, startAddress, byteLength, useAicFastBaud, aicFastBaudRate);
    });
    return true;
}

bool XmodemSession::stop()
{
    if (!m_busy.load()) {
        return false;
    }
    m_stop.store(true);
    emit logMessage(QStringLiteral("[XMODEM] 用户请求停止操作"));
    return true;
}

bool XmodemSession::isBusy() const
{
    return m_busy.load();
}

void XmodemSession::runBurn(QString filePath, quint32 startAddress, quint32 eraseLength,
                            int blockSize, bool useAicFastBaud, qint32 aicFastBaudRate)
{
    bool ok = false;
    bool baudRestoreOk = true;
    QString message;
    m_blockSize = blockSize;
    m_aicFastBaudActive = false;
    m_deferredRunCommand.clear();
    if (m_controller == nullptr || !m_controller->isOpenThreadSafe()) {
        message = QStringLiteral("XMODEM 串口未打开");
    } else if (useAicFastBaud
               && m_controller->settings().baudRate != AicNormalBaudRate) {
        message = QStringLiteral("AIC 高速烧录要求串口初始波特率为 921600");
        emit logMessage(QStringLiteral("[XMODEM] %1；未发送任何设备切速命令").arg(message));
    } else {
        m_baudRateBeforeBurn = m_controller->settings().baudRate;
        m_controller->setReadPaused(true);
        emit logMessage(QStringLiteral("[XMODEM] 已暂停后台接收，复用当前串口 %1，%2 字节块")
                            .arg(m_controller->settings().portName)
                            .arg(m_blockSize));
        m_controller->executeExclusive([&](QSerialPort *port) {
            m_exclusivePort = port;
            ok = waitForXmodemReady(startAddress, eraseLength, useAicFastBaud,
                                    aicFastBaudRate)
                && sendXmodem(filePath);
            if (m_aicFastBaudActive && (!ok || m_stop.load())) {
                sendCancel();
            } else if (m_stop.load()) {
                sendCancel();
            }
            if (m_aicFastBaudActive) {
                baudRestoreOk = restoreAicFastBaud(ok && !m_stop.load(), aicFastBaudRate);
            }
            if (ok && !m_stop.load() && baudRestoreOk && !m_deferredRunCommand.isEmpty()) {
                if (!writeData(m_deferredRunCommand)) {
                    ok = false;
                    emit logMessage(QStringLiteral("[XMODEM] 固件已传输，但发送运行命令失败"));
                } else {
                    emit logMessage(QStringLiteral("[XMODEM] 已发送延后的固件运行命令: %1")
                                        .arg(QString::fromLatin1(m_deferredRunCommand).trimmed()));
                }
            }
            m_exclusivePort = nullptr;
        });
        if (!baudRestoreOk) {
            ok = false;
        }
        message = !baudRestoreOk
            ? QStringLiteral("AIC 高速模式未确认设备状态或未能恢复原波特率，请检查串口/设备状态")
            : (ok ? QStringLiteral("烧录完成")
                  : (m_stop.load() ? QStringLiteral("用户终止烧录")
                                   : QStringLiteral("XMODEM 烧录失败")));
        if (ok && !m_stop.load()) {
            m_bootModeKnown.store(false);
        }
        m_controller->setReadPaused(false);
    }
    m_busy.store(false);
    emit burnFinished(ok && !m_stop.load(), message);
}

void XmodemSession::runBoot()
{
    bool ok = false;
    QString message;
    if (m_controller == nullptr || !m_controller->isOpenThreadSafe()) {
        message = QStringLiteral("BOOT 串口未打开");
    } else {
        m_controller->setReadPaused(true);
        emit logMessage(QStringLiteral("[XMODEM] 已暂停后台接收，复用当前串口 %1")
                            .arg(m_controller->settings().portName));
        m_controller->executeExclusive([&](QSerialPort *port) {
            m_exclusivePort = port;
            ok = triggerBoot();
            m_exclusivePort = nullptr;
        });
        m_bootModeKnown.store(ok && !m_stop.load());
        message = ok ? QStringLiteral("进入 BOOT 成功")
                     : (m_stop.load() ? QStringLiteral("用户终止 BOOT")
                                      : QStringLiteral("未进入 BOOT"));
        m_controller->setReadPaused(false);
    }
    m_busy.store(false);
    emit bootFinished(ok && !m_stop.load(), message);
}

void XmodemSession::runFlashRead(QString filePath, quint32 startAddress, quint64 byteLength,
                                 bool useAicFastBaud, qint32 aicFastBaudRate)
{
    bool ok = false;
    QString message;
    bool committed = false;
    QString openError;
    FlashDumpFile output(filePath, startAddress, byteLength);
    if (m_controller == nullptr || !m_controller->isOpenThreadSafe()) {
        message = QStringLiteral("串口未打开");
    } else if (!output.open(&openError)) {
        message = QStringLiteral("无法创建输出文件：%1").arg(openError);
    } else {
        m_totalBytes = static_cast<qint64>(byteLength);
        m_sentBytes = 0;
        m_lastProgress = -1;
        m_baudRateBeforeBurn = m_controller->settings().baudRate;
        m_aicFastBaudActive = false;
        emitProgress(0);
        m_controller->setReadPaused(true);
        emit logMessage(QStringLiteral("[Flash] 已暂停后台接收，准备读取 %1 字节（起始地址 0x%2）")
                            .arg(byteLength)
                            .arg(startAddress, 8, 16, QLatin1Char('0')));
        m_controller->executeExclusive([&](QSerialPort *port) {
            m_exclusivePort = port;
            m_prefetched.clear();
            m_receivedQueue.clear();
            if (m_stop.load()) {
                message = QStringLiteral("用户终止读取");
            } else if (!triggerBoot()) {
                message = m_stop.load() ? QStringLiteral("用户终止 BOOT")
                                        : QStringLiteral("无法进入 BOOT 模式");
            } else {
                m_bootModeKnown.store(true);
                // 清掉进入 BOOT 阶段残留的提示符/回显，避免与第一行数据粘连或被误当作转储数据。
                m_exclusivePort->clear(QSerialPort::Input);
                m_prefetched.clear();
                m_receivedQueue.clear();
                bool fastReady = true;
                if (useAicFastBaud) {
                    const FastBaudResult fast = enableAicFastBaud(aicFastBaudRate);
                    if (fast == FastBaudResult::Failed) {
                        message = QStringLiteral("AIC 高速读取准备失败，未发送 Flash 读取命令");
                        fastReady = false;
                    }
                }
                if (fastReady) {
                const QByteArray command = QByteArray("r.b ")
                    + QByteArray::number(startAddress, 16) + ' '
                    + QByteArray::number(static_cast<qulonglong>(byteLength)) + "\r\n";
                emit logMessage(QStringLiteral("[Flash] 已进入 BOOT，发送命令：%1")
                                    .arg(QString::fromLatin1(command).trimmed()));
                if (!writeData(command)) {
                    message = QStringLiteral("发送 Flash 读取命令失败");
                } else {
                    QString readError;
                    auto lastDataAt = std::chrono::steady_clock::now();
                    const quint64 estimatedTextBytes = ((byteLength + 15) / 16) * 59;
                    const qint64 baudRate = qMax(1, m_controller->settings().baudRate);
                    const quint64 estimatedMs = estimatedTextBytes * 10000ULL / quint64(baudRate);
                    const auto deadline = std::chrono::steady_clock::now()
                        + std::chrono::milliseconds(qMin<quint64>(
                            estimatedMs * 3 + 60000ULL, 12ULL * 3600ULL * 1000ULL));
                    while (!m_stop.load() && !output.complete() && readError.isEmpty()) {
                        const auto now = std::chrono::steady_clock::now();
                        if (now >= deadline) {
                            readError = QStringLiteral("读取超时：已收到 %1 / %2 字节")
                                            .arg(output.receivedBytes()).arg(byteLength);
                            break;
                        }
                        if (now - lastDataAt > std::chrono::seconds(30)) {
                            readError = QStringLiteral("超过 30 秒未收到设备的 Flash 数据（已收到 %1 / %2 字节）")
                                            .arg(output.receivedBytes()).arg(byteLength);
                            break;
                        }
                        if (m_exclusivePort->bytesAvailable() == 0) {
                            m_exclusivePort->waitForReadyRead(50);
                        }
                        const QByteArray chunk = m_exclusivePort->readAll();
                        if (chunk.isEmpty()) {
                            continue;
                        }
                        lastDataAt = std::chrono::steady_clock::now();
                        const quint64 before = output.receivedBytes();
                        if (output.feed(chunk, &readError) == FlashDumpFile::FeedResult::Error) {
                            break;
                        }
                        if (output.receivedBytes() != before) {
                            m_sentBytes = static_cast<qint64>(output.receivedBytes());
                            emitProgress(static_cast<int>(output.receivedBytes() * 100 / byteLength));
                        }
                    }
                    bool crcPromptConfirmed = false;
                    if (!m_stop.load() && readError.isEmpty() && output.complete()) {
                        const QByteArray crcCommand = QByteArray("crc 1 ")
                            + QByteArray::number(startAddress, 16) + ' '
                            + QByteArray::number(static_cast<qulonglong>(byteLength)) + "\r\n";
                        m_exclusivePort->clear(QSerialPort::Input);
                        m_prefetched.clear();
                        m_receivedQueue.clear();
                        emit logMessage(QStringLiteral("[Flash] 发送设备 CRC 校验：%1")
                                            .arg(QString::fromLatin1(crcCommand).trimmed()));
                        if (!writeData(crcCommand)) {
                            readError = QStringLiteral("发送设备 CRC 校验命令失败");
                        } else {
                            static const QRegularExpression crcPattern(
                                QStringLiteral("CRC32\\s*=\\s*0x([0-9A-Fa-f]{8})"));
                            QByteArray feedback;
                            QRegularExpressionMatch match;
                            const auto crcDeadline = std::chrono::steady_clock::now()
                                + std::chrono::seconds(20);
                            while (!m_stop.load() && std::chrono::steady_clock::now() < crcDeadline
                                   && !match.hasMatch()) {
                                if (m_exclusivePort->bytesAvailable() == 0) {
                                    m_exclusivePort->waitForReadyRead(50);
                                }
                                const QByteArray chunk = m_exclusivePort->readAll();
                                if (chunk.isEmpty()) {
                                    continue;
                                }
                                feedback.append(chunk);
                                if (feedback.size() > 4096) {
                                    feedback = feedback.right(4096);
                                }
                                match = crcPattern.match(QString::fromLatin1(feedback));
                            }
                            crcPromptConfirmed = hasBootCliPrompt(feedback);
                            if (!match.hasMatch()) {
                                readError = m_stop.load()
                                    ? QStringLiteral("用户终止设备 CRC 校验")
                                    : QStringLiteral("设备 CRC 校验失败：未收到 CRC32 回显");
                            } else {
                                bool deviceOk = false;
                                const quint32 deviceCrc = match.captured(1).toUInt(&deviceOk, 16);
                                const quint32 localCrc = output.crc32();
                                emit logMessage(QStringLiteral(
                                    "[Flash] CRC32 校验：设备 0x%1，本地 0x%2")
                                    .arg(deviceCrc, 8, 16, QLatin1Char('0'))
                                    .arg(localCrc, 8, 16, QLatin1Char('0')).toUpper());
                                if (!deviceOk || deviceCrc != localCrc) {
                                    readError = QStringLiteral(
                                        "Flash CRC32 校验不一致：设备 0x%1，本地 0x%2")
                                        .arg(deviceCrc, 8, 16, QLatin1Char('0'))
                                        .arg(localCrc, 8, 16, QLatin1Char('0')).toUpper();
                                }
                            }
                        }
                    }
                    if (output.complete() && !crcPromptConfirmed && !m_stop.load()) {
                        // CRC 回显常在同一块里把最后的 Boot > 一起读走；若尚未确认提示符，
                        // 主动发一次回车重新取得 Boot >，避免高速恢复时白等 3 秒超时。
                        if (writeData("\r\n")) {
                            crcPromptConfirmed = waitForBootPrompt(1000);
                        }
                    }
                    QString baudWarning;
                    if (m_aicFastBaudActive) {
                        const bool transferSucceeded =
                            !m_stop.load() && readError.isEmpty() && output.complete();
                        if (!restoreAicFastBaud(transferSucceeded, aicFastBaudRate,
                                                crcPromptConfirmed)) {
                            if (m_controller->settings().baudRate != m_baudRateBeforeBurn) {
                                m_controller->setBaudRate(m_baudRateBeforeBurn);
                            }
                            m_aicFastBaudActive = false;
                            baudWarning = QStringLiteral(
                                "；警告：AIC 高速恢复未确认，设备端可能仍为高速，请检查或复位");
                            emit logMessage(QStringLiteral("[Flash] %1").arg(baudWarning));
                        } else {
                            // 切速命令的回显可能在高/低波特率交界处留下杂乱字节；先丢弃，
                            // 再在 921600 下主动发回车确认设备真的回到 Boot >，不要把这些
                            // 内部恢复指令和乱码留给后台接收区/日志。
                            const auto drainDeadline = std::chrono::steady_clock::now()
                                + std::chrono::milliseconds(100);
                            while (std::chrono::steady_clock::now() < drainDeadline) {
                                if (m_exclusivePort->bytesAvailable() == 0) {
                                    m_exclusivePort->waitForReadyRead(10);
                                }
                                m_exclusivePort->readAll();
                            }
                            m_exclusivePort->clear(QSerialPort::Input);
                            bool normalBaudConfirmed = false;
                            if (writeData("\r\n", true)) {
                                QByteArray probe;
                                const auto probeDeadline = std::chrono::steady_clock::now()
                                    + std::chrono::milliseconds(1500);
                                while (std::chrono::steady_clock::now() < probeDeadline
                                       && !hasBootCliPrompt(probe)) {
                                    if (m_exclusivePort->bytesAvailable() == 0) {
                                        m_exclusivePort->waitForReadyRead(30);
                                    }
                                    probe.append(m_exclusivePort->readAll());
                                    if (probe.size() > 1024) {
                                        probe = probe.right(1024);
                                    }
                                }
                                normalBaudConfirmed = hasBootCliPrompt(probe);
                            }
                            m_exclusivePort->clear(QSerialPort::Input);
                            m_prefetched.clear();
                            m_receivedQueue.clear();
                            if (!normalBaudConfirmed) {
                                baudWarning = QStringLiteral(
                                    "；警告：主机已切回 921600，但未确认设备在该波特率响应 Boot >，请检查或复位");
                                emit logMessage(QStringLiteral("[Flash] %1").arg(baudWarning));
                            } else {
                                emit logMessage(QStringLiteral(
                                    "[Flash] 已在 921600 确认设备 Boot >，后台接收已恢复"));
                            }
                        }
                    }
                    if (!m_stop.load() && readError.isEmpty() && output.complete()) {
                        QString commitError;
                        if (output.commit(&commitError)) {
                            committed = true;
                            ok = true;
                            emitProgress(100);
                            message = QStringLiteral("Flash 导出完成：%1 字节%2")
                                          .arg(byteLength).arg(baudWarning);
                        } else {
                            message = QStringLiteral("保存 Flash 文件失败：%1").arg(commitError);
                        }
                    } else if (readError.isEmpty()) {
                        readError = m_stop.load()
                            ? QStringLiteral("用户终止读取（已收到 %1 / %2 字节）")
                                  .arg(output.receivedBytes()).arg(byteLength)
                            : QStringLiteral("未收到完整 Flash 数据（%1 / %2 字节）")
                                  .arg(output.receivedBytes()).arg(byteLength);
                    }
                    if (message.isEmpty() && !readError.isEmpty()) {
                        message = readError + baudWarning;
                    }
                }
                }
            }
            m_exclusivePort = nullptr;
        });
        if (!committed) {
            output.cancel();
        }
        m_controller->setReadPaused(false);
        if (!ok) {
            m_bootModeKnown.store(false);
        }
    }
    m_busy.store(false);
    emit flashReadFinished(ok && !m_stop.load(), message, filePath);
}

int XmodemSession::readPmicReg(const QByteArray &address)
{
    if (!writeData(QByteArray("r ") + address + " 1\r\n")) {
        return -1;
    }

    const QString feedback = QString::fromLatin1(readFor(300));
    static const QRegularExpression pattern(
        QStringLiteral("\\[0x([0-9A-Fa-f]+)\\]\\s*=\\s*0x([0-9A-Fa-f]+)"));
    const uint target = address.toUInt(nullptr, 16);
    int value = -1;
    auto matches = pattern.globalMatch(feedback);
    while (matches.hasNext()) {
        const QRegularExpressionMatch match = matches.next();
        if (match.captured(1).toUInt(nullptr, 16) == target) {
            value = static_cast<int>(match.captured(2).toUInt(nullptr, 16));
        }
    }
    return value;
}

bool XmodemSession::tryApplicationReset(bool allowed, QByteArray &feedback)
{
    // 这两条写就是 SDK 的 pmic_chip_reboot 结尾两步，实测写完后约 5ms 复位。
    // allowed 为真才会发送，避免把 PMIC 寄存器误写给其它平台的 CLI。
    if (!allowed) {
        return false;
    }

    const int previous = readPmicReg(PmicControlAddress);
    if (previous < 0) {
        emit logMessage(QStringLiteral(
            "[XMODEM] 未能读回复位寄存器，取消 PMIC 写入以避免盲写"));
        return false;
    }

    const QString readback = QString::number(static_cast<quint32>(previous), 16)
                                 .toUpper().rightJustified(8, '0');
    const QString resetBitState = (static_cast<quint32>(previous) & PmicResetBit) != 0
        ? QStringLiteral(" (bit1 已置位)") : QString();
    emit logMessage(QStringLiteral("[XMODEM] PMIC 0x70001408 读回值: 0x%1%2")
                        .arg(readback, resetBitState));

    const QByteArray timeoutCommand = QByteArray("w ") + PmicTimeoutAddress + ' '
        + QByteArray::number(PmicTimeoutValue, 16) + " 1\r\n";
    if (!writeData(timeoutCommand)) {
        emit logMessage(QStringLiteral("[XMODEM] 复位命令发送失败"));
        return false;
    }
    const quint32 value = static_cast<quint32>(previous) | PmicResetBit;

    const QByteArray controlCommand = QByteArray("w ") + PmicControlAddress + ' '
        + QByteArray::number(value, 16) + " 1\r\n";
    if (!writeData(controlCommand)) {
        emit logMessage(QStringLiteral("[XMODEM] 复位命令发送失败"));
        return false;
    }

    emit logMessage(QStringLiteral("[XMODEM] 已发送复位命令: %1 / %2")
                        .arg(QString::fromLatin1(timeoutCommand).trimmed(),
                             QString::fromLatin1(controlCommand).trimmed()));

    // 复位后 bootrom 只等约 400ms（count=5..0），必须立刻边读边洪泛 0x0A 抢占窗口。
    // 若在这里做一次长时间阻塞读取，会整段错过窗口，设备直接跑进应用。
    feedback.clear();
    const auto windowEnd = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(ResetFeedbackMs);
    while (!m_stop.load() && std::chrono::steady_clock::now() < windowEnd) {
        feedback += readFor(20, true);
        writeData(QByteArray(1, '\n'));
    }
    return true;
}

bool XmodemSession::triggerBoot()
{
    m_bootCliPromptKnown.store(false);
    // 空闲的设备不会主动回显提示符，先回车唤醒，否则无法判断当前是否已在 BOOT。
    writeData("\r\n");
    QByteArray received = readFor(400, true);
    m_bootCliPromptKnown.store(hasBootCliPrompt(received));
    if (hasBootPrompt(received)) {
        emit logMessage(QStringLiteral("[XMODEM] 设备已在 BOOT 模式"));
        return true;
    }

    // 只有确认过 AIC 命令行，才允许后续写 PMIC 寄存器复位。
    bool seenAic = received.toLower().contains("aic>");

    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::milliseconds(BootTriggerTimeoutMs);
    auto nextResetAt = start + std::chrono::milliseconds(WakeGraceMs);
    int resetAttempts = 0;
    bool bootStartupObserved = hasBootStartupMarker(received);
    bool startingUp = bootStartupObserved;   // 复位已发出或已观察到启动日志
    bool softwareRebootSent = false;
    bool manualHintShown = false;
    bool resetFailureHintShown = false;
    auto startingUpSince = bootStartupObserved ? start
        : std::chrono::steady_clock::time_point::min();

    while (!m_stop.load() && std::chrono::steady_clock::now() < deadline) {
        // 只有提示符才算真的停在 BOOT；此时才该停止发 0x0A。
        if (hasBootCliPrompt(received)) {
            m_bootCliPromptKnown = true;
        }
        if (hasBootPrompt(received)) {
            emit logMessage(QStringLiteral("[XMODEM] 检测到 BOOT 提示"));
            return true;
        }

        const auto now = std::chrono::steady_clock::now();
        const QByteArray lower = received.toLower();
        if (hasBootStartupMarker(received)) {
            bootStartupObserved = true;
            if (!startingUp) {
                startingUp = true;
                startingUpSince = now;
            }
        }
        if (lower.contains("aic>")) {
            seenAic = true;
            if (!softwareRebootSent) {
                if (!writeData("reboot\r\n")) {
                    emit logMessage(QStringLiteral("[XMODEM] 发送 AIC reboot 软件复位命令失败"));
                    return false;
                }
                softwareRebootSent = true;
                nextResetAt = now + std::chrono::milliseconds(SoftwareRebootGraceMs);
                emit logMessage(QStringLiteral(
                    "[XMODEM] 已确认 AIC 应用命令行，优先发送 reboot 软件复位"));
            }
            if (startingUp && bootStartupObserved) {
                // 倒计时跑完又回到应用命令行，说明没抢到窗口，立即重新复位。
                emit logMessage(QStringLiteral(
                    "[XMODEM] 检测到启动日志后又返回 aic>，准备重试复位"));
                startingUp = false;
                bootStartupObserved = false;
                received.clear();
                nextResetAt = now;
            }
        }

        // 启动状态设了超时：设备卡住（既无提示符也无启动日志）时允许重试。
        if (startingUp
            && now - startingUpSince > std::chrono::milliseconds(StartupGraceMs)) {
            startingUp = false;
            bootStartupObserved = false;
            received.clear();
            emit logMessage(QStringLiteral("[XMODEM] 启动等待超时，允许下一次复位尝试"));

            if (writeData("\r\n")) {
                const QByteArray stateProbe = readFor(400, true);
                if (hasBootCliPrompt(stateProbe)) {
                    m_bootCliPromptKnown = true;
                }
                if (hasBootPrompt(stateProbe)) {
                    emit logMessage(QStringLiteral("[XMODEM] 探测到设备已进入 BOOT"));
                    return true;
                }
                received = stateProbe;
                if (stateProbe.toLower().contains("aic>")) {
                    seenAic = true;
                    nextResetAt = std::chrono::steady_clock::now();
                    emit logMessage(QStringLiteral(
                        "[XMODEM] 确认设备返回 AIC 应用命令行，可重试复位"));
                } else {
                    seenAic = false;
                    nextResetAt = std::chrono::steady_clock::now()
                        + std::chrono::milliseconds(ResetRetryIntervalMs);
                    emit logMessage(QStringLiteral(
                        "[XMODEM] 未确认设备命令行提示，暂不重试 PMIC 复位"));
                }
            }
        }
        if (resetAttempts < MaxResetAttempts && !startingUp
            && now >= nextResetAt) {
            if (!seenAic) {
                if (!manualHintShown) {
                    manualHintShown = true;
                    emit logMessage(QStringLiteral(
                        "[XMODEM] 未检测到 AIC 提示符 aic>，未发送 PMIC 复位命令；继续等待设备响应或手动复位"));
                }
                // 不消耗复位次数；若 aic> 稍后出现，下一轮即可安全尝试复位。
                nextResetAt = now;
            } else {
                bool canUsePmic = true;
                if (softwareRebootSent && resetAttempts == 0) {
                    if (!writeData("\r\n")) {
                        return false;
                    }
                    const QByteArray stateProbe = readFor(400, true);
                    if (hasBootCliPrompt(stateProbe)) {
                        m_bootCliPromptKnown = true;
                    }
                    if (hasBootPrompt(stateProbe)) {
                        emit logMessage(QStringLiteral("[XMODEM] 软件复位后探测到 BOOT 提示"));
                        return true;
                    }
                    received = stateProbe;
                    canUsePmic = stateProbe.toLower().contains("aic>");
                    seenAic = canUsePmic;
                    if (!canUsePmic) {
                        emit logMessage(QStringLiteral(
                            "[XMODEM] 软件复位后未确认 aic>，暂不执行 PMIC 复位"));
                    }
                }
                if (!canUsePmic) {
                    nextResetAt = std::chrono::steady_clock::now()
                        + std::chrono::milliseconds(ResetRetryIntervalMs);
                    continue;
                }
                QByteArray feedback;
                if (tryApplicationReset(true, feedback)) {
                    ++resetAttempts;
                    received = feedback;
                    // 复位已发出即进入启动态：冷却期内不再写 PMIC，只靠 0x0A 抢窗口。
                    startingUp = true;
                    const auto resetCompletedAt = std::chrono::steady_clock::now();
                    startingUpSince = resetCompletedAt;
                    nextResetAt = resetCompletedAt
                        + std::chrono::milliseconds(ResetRetryIntervalMs);
                    if (hasBootCliPrompt(received)) {
                        m_bootCliPromptKnown = true;
                    }
                    if (hasBootPrompt(received)) {
                        emit logMessage(QStringLiteral("[XMODEM] 检测到 BOOT 提示"));
                        return true;
                    }
                    emit logMessage(
                        QStringLiteral("[XMODEM] 已发送 PMIC 寄存器复位 (第%1次)")
                            .arg(resetAttempts));
                } else {
                    // 已确认 AIC 但复位命令发送失败，不再盲目重复写入。
                    resetAttempts = MaxResetAttempts;
                    if (!resetFailureHintShown) {
                        resetFailureHintShown = true;
                        emit logMessage(QStringLiteral("[XMODEM] AIC 自动复位命令发送失败，请手动按复位键"));
                    }
                    nextResetAt = std::chrono::steady_clock::now()
                        + std::chrono::milliseconds(ResetRetryIntervalMs);
                }
            }
        }

        received += readFor(20, true);
        if (received.size() > 8192) {
            received = received.right(8192);
        }
        if (!writeData(QByteArray(1, '\n'))) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

bool XmodemSession::prepareBootFlashConfig()
{
    for (const QByteArray &command : {QByteArray("f 1 3 1 2 1\r\n"), QByteArray("f 3\r\n")}) {
        if (!writeData(command)) {
            return false;
        }
        emit logMessage(QStringLiteral("[XMODEM] 已发送 BOOT 配置命令"));
        const QByteArray feedback = readFor(500, true).toLower();
        if (feedback.contains("unknown command")) {
            emit logMessage(QStringLiteral("[XMODEM] BOOT 配置命令未被支持，继续尝试烧录"));
        }
    }
    return true;
}

bool XmodemSession::waitForXmodemReady(quint32 startAddress, quint32 eraseLength,
                                       bool useAicFastBaud, qint32 aicFastBaudRate)
{
    m_prefetched.clear();
    m_receivedQueue.clear();
    if (m_exclusivePort != nullptr) {
        m_exclusivePort->clear(QSerialPort::Input);
    } else if (m_controller == nullptr || !m_controller->resetInputBuffer()) {
        return false;
    }

    QByteArray received = readFor(150, true);
    const QByteArray probe = received.toLower();
    bool bootSeen = m_bootModeKnown.load()
        || probe.contains("boot >") || probe.contains("bootrom") || probe.contains("mcu mode");
    bool bootCliConfirmed = m_bootCliPromptKnown || hasBootCliPrompt(received);
    bool fastBaudSkipLogged = false;
    bool bannerSeen = probe.contains("receiving xmodem");
    bool manualResetHintShown = false;
    int handshakeAttempts = 0;
    auto lastHandshake = std::chrono::steady_clock::time_point::min();
    const auto handshakeStartedAt = std::chrono::steady_clock::now();
    const auto activeDeadline = handshakeStartedAt
        + std::chrono::milliseconds(HandshakeActiveMs);
    const auto passiveDeadline = activeDeadline
        + std::chrono::milliseconds(HandshakePassiveExtraMs);
    const QByteArray command = QByteArray("x ") + QByteArray::number(startAddress, 16).toUpper()
        + ' ' + QByteArray::number(eraseLength, 16).toUpper() + "\r\n";
    const QByteArray runCommand = QByteArray("g ") + QByteArray::number(startAddress, 16).toUpper() + "\r\n";
    bool runQueued = false;

    auto prepareBootForHandshake = [&](bool canSwitchBaud) {
        prepareBootFlashConfig();
        if (!useAicFastBaud) {
            return true;
        }
        if (!canSwitchBaud) {
            if (!fastBaudSkipLogged) {
                fastBaudSkipLogged = true;
                emit logMessage(QStringLiteral(
                    "[XMODEM] 未确认 Boot > 命令行，跳过高速切换并保持当前波特率"));
            }
            return true;
        }
        return enableAicFastBaud(aicFastBaudRate) != FastBaudResult::Failed;
    };

    auto sendHandshake = [&](bool force, const QString &reason) {
        const auto now = std::chrono::steady_clock::now();
        if ((!force && handshakeAttempts >= MaxHandshakeAttempts)
            || (!force && lastHandshake != std::chrono::steady_clock::time_point::min()
                && now - lastHandshake
                    < std::chrono::milliseconds(HandshakeRetryIntervalMs))) {
            return false;
        }
        if (!writeData(command)) {
            return false;
        }
        if (!runQueued) {
            if (m_aicFastBaudActive) {
                m_deferredRunCommand = runCommand;
                emit logMessage(QStringLiteral(
                    "[XMODEM] 高速模式下延后运行命令，待恢复原波特率后发送"));
                emit logMessage(QStringLiteral(
                    "[XMODEM] 高速模式下 x 命令只发送一次，等待擦除完成以避免启动重复接收"));
            } else {
                writeData(runCommand);
            }
            runQueued = true;
            if (!m_aicFastBaudActive) {
                emit logMessage(QStringLiteral("[XMODEM] 已预置运行命令"));
            }
        }
        lastHandshake = now;
        ++handshakeAttempts;
        emit logMessage(reason.isEmpty()
                            ? QStringLiteral("[XMODEM] 已发送握手命令 (%1)").arg(handshakeAttempts)
                            : reason);
        return true;
    };

    if (bootSeen) {
        m_bootModeKnown.store(true);
    }
    if (bannerSeen) {
        // 设备已经在 XMODEM 接收态（用户自己进了 BOOT 并敲了 x 地址 长度）：
        // 这里再发 f/x 命令会被设备当成 XMODEM 数据，直接把接收会话冲掉，
        // 现场表现就是「xyzModem - CRC mode, 0 packets, 3(CAN) packets, 0 bytes received」。
        // 因此只等 C/NAK，不再发任何命令。
        emit logMessage(QStringLiteral(
            "[XMODEM] 设备已在 XMODEM 接收态，跳过 BOOT 配置与地址命令，直接握手"));
    } else if (bootSeen) {
        if (!prepareBootForHandshake(bootCliConfirmed)) {
            return false;
        }
        sendHandshake(true, QStringLiteral("[XMODEM] 检测到 BOOT，发送握手命令"));
    } else if (!triggerBoot()) {
        // 复用完整的 BOOT 触发流程：含 0x0A 抢 boot 窗口、PMIC 寄存器复位。
        if (!m_stop.load()) {
            emit logMessage(QStringLiteral("[XMODEM] 未能进入 BOOT，烧录中止"));
        }
        return false;
    } else {
        bootSeen = true;
        m_bootModeKnown.store(true);
        bootCliConfirmed = m_bootCliPromptKnown;
        if (!prepareBootForHandshake(bootCliConfirmed)) {
            return false;
        }
        sendHandshake(true, QStringLiteral("[XMODEM] 已进入 BOOT，发送握手命令"));
    }

    while (!m_stop.load() && std::chrono::steady_clock::now() < passiveDeadline) {
        const QByteArray chunk = readFor(200, true);
        if (!chunk.isEmpty()) {
            received.append(chunk);
            if (received.size() > 4096) {
                received = received.right(4096);
            }
            const QByteArray lowerChunk = chunk.toLower();
            if (lowerChunk.contains("receiving xmodem")
                || (lowerChunk.contains("xmodem") && lowerChunk.contains("data to"))) {
                bannerSeen = true;
            }
            if (bannerSeen) {
                const int nakIndex = chunk.indexOf(Nak);
                const int crcIndex = chunk.indexOf(CrcRequest);
                const int controlIndex = nakIndex >= 0 && (crcIndex < 0 || nakIndex < crcIndex)
                    ? nakIndex : crcIndex;
                if (controlIndex >= 0) {
                    m_prefetched.append(chunk.at(controlIndex));
                }
            }
            if (bannerSeen) {
                emit logMessage(QStringLiteral("[XMODEM] 设备已进入 XMODEM 接收状态"));
                return true;
            }
            const QByteArray lowerAll = received.toLower();
            if ((lowerAll.contains("bootrom") || lowerAll.contains("mcu mode")
                 || lowerAll.contains("count=")) && !bootSeen) {
                bootSeen = true;
                m_bootModeKnown.store(true);
                bootCliConfirmed = m_bootCliPromptKnown || hasBootCliPrompt(received);
                if (!prepareBootForHandshake(bootCliConfirmed)) {
                    return false;
                }
                if (std::chrono::steady_clock::now() < activeDeadline) {
                    sendHandshake(true, QStringLiteral("[XMODEM] 检测到 BOOT，发送握手命令"));
                }
            }
            if (lowerAll.contains("xyzmodem - crc mode")
                && lowerAll.contains("bytes received")) {
                emit logMessage(QStringLiteral("[XMODEM] 发现残留会话，发送 CAN 清理"));
                stopLastTransmission();
                handshakeAttempts = 0;
                lastHandshake = std::chrono::steady_clock::time_point::min();
            }
        }

        const auto now = std::chrono::steady_clock::now();
        if (now < activeDeadline) {
            if (bootSeen && !m_aicFastBaudActive) {
                sendHandshake(false, QStringLiteral("[XMODEM] 等待较慢，重发握手命令"));
            } else if (!manualResetHintShown
                       && !bootSeen
                       && now - handshakeStartedAt
                           > std::chrono::milliseconds(ManualResetHintMs)) {
                manualResetHintShown = true;
                emit logMessage(QStringLiteral("[XMODEM] 设备未进入 BOOT，请手动按复位键"));
            }
        }
    }
    emit logMessage(QStringLiteral("[XMODEM] 等待 XMODEM 接收超时"));
    return false;
}

XmodemSession::FastBaudResult XmodemSession::enableAicFastBaud(qint32 fastBaudRate)
{
    if (m_baudRateBeforeBurn != AicNormalBaudRate) {
        emit logMessage(QStringLiteral("[XMODEM] 当前波特率不是 921600，跳过 AIC 高速模式"));
        return FastBaudResult::Fallback;
    }

    const QString rateText = QStringLiteral("%1 Mbps")
        .arg(fastBaudRate / 1000000.0, 0, 'f', 0);
    if (!m_controller->setBaudRate(fastBaudRate)) {
        if (!m_controller->setBaudRate(m_baudRateBeforeBurn)) {
            emit logMessage(QStringLiteral("[XMODEM] Qt/串口驱动拒绝 %1，且恢复 921600 失败；中止烧录")
                                .arg(rateText));
            return FastBaudResult::Failed;
        }
        emit logMessage(QStringLiteral("[XMODEM] Qt/串口驱动不接受 %1；设备尚未切速，安全回退到 921600 继续")
                            .arg(rateText));
        return FastBaudResult::Fallback;
    }
    if (!m_controller->setBaudRate(m_baudRateBeforeBurn)) {
        emit logMessage(QStringLiteral(
            "[XMODEM] 高速率预检通过，但恢复初始波特率失败；未发送设备切速命令"));
        return FastBaudResult::Failed;
    }

    const QByteArray baudCommand = QByteArray("con.b ")
        + QByteArray::number(fastBaudRate) + '\r';
    if (!writeData(baudCommand)) {
        emit logMessage(QStringLiteral("[XMODEM] 发送 AIC %1 切换命令失败；中止烧录")
                            .arg(rateText));
        return FastBaudResult::Failed;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(AicBaudSettleMs));
    if (!m_controller->setBaudRate(fastBaudRate)) {
        emit logMessage(QStringLiteral("[XMODEM] 设备已收到切速命令，但 Qt 未能切到 %1；设备波特率可能不一致，请手动复位")
                            .arg(rateText));
        return FastBaudResult::Failed;
    }

    m_aicFastBaudActive = true;
    if (m_exclusivePort != nullptr) {
        m_exclusivePort->clear(QSerialPort::Input);
    }
    m_prefetched.clear();
    m_receivedQueue.clear();
    emit logMessage(QStringLiteral("[XMODEM] AIC 与主机串口已切换到 %1").arg(rateText));
    return FastBaudResult::Active;
}

bool XmodemSession::restoreAicFastBaud(bool transferSucceeded, qint32 fastBaudRate,
                                       bool promptConfirmed)
{
    if (!m_aicFastBaudActive) {
        return true;
    }
    if (!promptConfirmed && !waitForBootPrompt(AicBaudRecoveryMs)) {
        const QString rateText = QStringLiteral("%1 Mbps")
            .arg(fastBaudRate / 1000000.0, 0, 'f', 0);
        if (!transferSucceeded && m_controller->setBaudRate(m_baudRateBeforeBurn)) {
            m_aicFastBaudActive = false;
            emit logMessage(QStringLiteral(
                "[XMODEM] 未确认设备返回 Boot >；主机串口已恢复到 %1，设备端波特率未知，必要时请复位设备")
                                .arg(m_baudRateBeforeBurn));
            return false;
        }
        const QString reason = transferSucceeded
            ? QStringLiteral("[XMODEM] 收到传输完成 ACK，但未确认设备返回 Boot >；保留当前 %1，未发送恢复命令")
            : QStringLiteral("[XMODEM] 取消后未确认设备返回 Boot >，且主机串口恢复失败；保留当前 %1，未发送恢复命令");
        emit logMessage(reason.arg(rateText));
        return false;
    }
    if (!writeData(QByteArray("con.b 921600\r"), true)) {
        emit logMessage(QStringLiteral("[XMODEM] 发送恢复 921600 命令失败"));
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(AicBaudSettleMs));
    if (!m_controller->setBaudRate(m_baudRateBeforeBurn)) {
        emit logMessage(QStringLiteral(
            "[XMODEM] 设备收到恢复命令，但 Qt 未能恢复主机串口波特率"));
        return false;
    }
    m_aicFastBaudActive = false;
    emit logMessage(QStringLiteral("[XMODEM] AIC 与主机串口已恢复到 921600"));
    return true;
}

bool XmodemSession::waitForBootPrompt(int timeoutMs)
{
    if (m_exclusivePort == nullptr) {
        return false;
    }
    QByteArray received = m_receivedQueue;
    m_receivedQueue.clear();
    if (!received.isEmpty()) {
        logDeviceOutput(received);
        if (hasBootCliPrompt(received)) {
            return true;
        }
    }
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        const int waitMs = static_cast<int>(std::max<qint64>(
            1, std::min<qint64>(remaining, 50)));
        if (m_exclusivePort->bytesAvailable() == 0) {
            m_exclusivePort->waitForReadyRead(waitMs);
        }
        const QByteArray chunk = m_exclusivePort->readAll();
        if (!chunk.isEmpty()) {
            received.append(chunk);
            if (received.size() > 2048) {
                received = received.right(2048);
            }
            logDeviceOutput(chunk);
            if (hasBootCliPrompt(received)) {
                return true;
            }
        }
    }
    return false;
}

bool XmodemSession::runXmodemForTest(const QString &filePath, int blockSize)
{
    m_blockSize = blockSize;
    m_stop.store(false);
    // 模拟真实流程里 startBurn 维护的忙碌状态，stop() 才会生效
    m_busy.store(true);
    // 测试入口同样先清残留，否则上一轮用例留下的 CAN 会被当成握手
    resetReceiveStateForTransfer();
    const bool ok = sendXmodem(filePath);
    m_busy.store(false);
    return ok;
}

void XmodemSession::resetReceiveStateForTransfer()
{
    // 上一轮失败留下的字节（尤其是 CAN）会被当成握手信号，表现为「刚失败一次，重试立刻又失败」。
    m_prefetched.clear();
    m_receivedQueue.clear();
    // 已进入接收态的真实设备可能已经发出了握手，不能清除串口里的新数据。
    if (m_exclusivePort == nullptr && m_controller != nullptr) {
        m_controller->resetInputBuffer();
    }
}

bool XmodemSession::sendXmodem(const QString &filePath, bool transferOnly)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        emit logMessage(QStringLiteral("[XMODEM] 固件文件打开失败"));
        return false;
    }
    m_totalBytes = file.size();
    m_sentBytes = 0;
    m_lastProgress = -1;
    emitProgress(0);

    // 注意：这里不做接收侧清理。烧录流程的清理仍由 waitForXmodemReady() 负责（原行为），
    // 「直接传输」入口自己在 startTransferOnly() 里调用 resetReceiveStateForTransfer()。
    if (transferOnly && m_totalBytes <= 0) {
        emit logMessage(QStringLiteral("[XMODEM] 固件文件为空"));
        return false;
    }
    const int initialControl = readControl(8000, transferOnly ? ControlRead::TransferHandshake : ControlRead::Raw);
    if (initialControl != CrcRequest && initialControl != static_cast<unsigned char>(Nak)) {
        emit logMessage(QStringLiteral("[XMODEM] 未收到 C/NAK 握手"));
        return false;
    }
    const bool crcMode = initialControl == CrcRequest;
    emit logMessage(crcMode ? QStringLiteral("[XMODEM] 使用 CRC 模式")
                            : QStringLiteral("[XMODEM] 使用校验和模式"));

    int blockNumber = 1;
    while (!m_stop.load()) {
        const QByteArray actual = file.read(m_blockSize);
        if (actual.isEmpty()) {
            break;
        }
        if (!sendPacket(actual, blockNumber, crcMode, transferOnly)) {
            return false;
        }
        m_sentBytes += actual.size();
        emitProgress(static_cast<int>(m_totalBytes > 0 ? (m_sentBytes * 100 / m_totalBytes) : 0));
        blockNumber = (blockNumber + 1) & 0xff;
    }
    if (m_stop.load()) {
        return false;
    }
    if (transferOnly && (file.error() != QFileDevice::NoError || m_sentBytes != m_totalBytes)) {
        emit logMessage(QStringLiteral("[XMODEM] 固件读取不完整，未发送结束或运行命令"));
        return false;
    }
    if (!sendEot(transferOnly)) {
        return false;
    }
    emitProgress(100);
    emit logMessage(QStringLiteral("[XMODEM] 发送完成"));
    return true;
}

bool XmodemSession::sendPacket(const QByteArray &payload,
                               int blockNumber, bool crcMode, bool transferOnly)
{
    QByteArray body = payload;
    body.resize(m_blockSize);
    for (int index = payload.size(); index < m_blockSize; ++index) {
        body[index] = 0x1a;
    }
    QByteArray packet;
    // 1024 字节块用 STX，128 字节块用 SOH；尾部一律补齐，与原 Python 版一致
    packet.append(m_blockSize == 1024 ? Stx : Soh);
    packet.append(static_cast<char>(blockNumber & 0xff));
    packet.append(static_cast<char>(0xff - (blockNumber & 0xff)));
    packet.append(body);
    if (crcMode) {
        const quint16 crc = crc16(body);
        packet.append(static_cast<char>((crc >> 8) & 0xff));
        packet.append(static_cast<char>(crc & 0xff));
    } else {
        unsigned char checksum = 0;
        for (const char byte : body) checksum += static_cast<unsigned char>(byte);
        packet.append(static_cast<char>(checksum));
    }
    for (int retry = 0; retry < MaxRetries && !m_stop.load(); ++retry) {
        if (!writeData(packet)) return false;
        const int response = readControl(8000, transferOnly ? ControlRead::TransferReply : ControlRead::Raw);
        if (response == Ack) return true;
        if (response == Can) return false;
        // NAK/C 以及超时等异常一律重传，与原 Python 版 xmodem 库的重传语义一致
    }
    return false;
}

bool XmodemSession::sendEot(bool transferOnly)
{
    for (int retry = 0; retry < 10 && !m_stop.load(); ++retry) {
        if (!writeData(QByteArray(1, Eot))) return false;
        const int response = readControl(8000, transferOnly ? ControlRead::TransferReply : ControlRead::Raw);
        if (response == Ack) return true;
        if (response == Nak) continue;
        if (response == Can) return false;
    }
    return false;
}

QByteArray XmodemSession::readFor(int milliseconds, bool logData)
{
    QByteArray data;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (!m_stop.load() && std::chrono::steady_clock::now() < deadline) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        QByteArray chunk;
        const int waitMs = static_cast<int>(std::max<qint64>(1, std::min<qint64>(remaining, 50)));
        if (m_exclusivePort != nullptr) {
            if (m_exclusivePort->bytesAvailable() == 0) {
                m_exclusivePort->waitForReadyRead(waitMs);
            }
            chunk = m_exclusivePort->readAll();
        } else if (m_controller != nullptr) {
            chunk = m_controller->readBlocking(waitMs);
        }
        if (!chunk.isEmpty()) {
            data.append(chunk);
            // 与原 Python 实现 _read_serial_for(..., log_cb) 一致：
            // BOOT/握手阶段读到的设备原始输出回显到主接收区。
            if (logData) {
                logDeviceOutput(chunk);
            }
        }
        if (chunk.isEmpty()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return data;
}

void XmodemSession::logDeviceOutput(const QByteArray &data)
{
    const QString text = QString::fromUtf8(data).trimmed();
    if (!text.isEmpty()) {
        emit logMessage(QStringLiteral("[XMODEM] %1").arg(text));
    }
}

int XmodemSession::readControl(int timeoutMs, ControlRead mode)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    bool inTextLine = false;
    while (!m_stop.load() && std::chrono::steady_clock::now() < deadline) {
        QByteArray &buffer = m_prefetched.isEmpty() ? m_receivedQueue : m_prefetched;
        if (!buffer.isEmpty()) {
            const int value = static_cast<unsigned char>(buffer.at(0));
            buffer.remove(0, 1);
            if (mode == ControlRead::Raw || value == Can || value == Nak) {
                return value;
            }
            if (mode == ControlRead::TransferReply) {
                // 接管前后到达的重复 C 不是数据块的应答。
                if (value == Ack) return value;
            } else if (value == '\r' || value == '\n') {
                inTextLine = false;
            } else if (!inTextLine && value == CrcRequest) {
                const int next = buffer.isEmpty() ? -1 : static_cast<unsigned char>(buffer.at(0));
                if (next < 0 || next == CrcRequest || next == '\r' || next == '\n'
                    || next == Nak || next == Can) return value;
                inTextLine = true;
            } else if (value != ' ' && value != '\t') {
                inTextLine = true;
            }
            continue;
        }
        // 等到有数据就立刻返回。不能用 readFor(窗口) 轮询，那会把整个窗口耗满，
        // 每包白等一个窗口会让整包传输慢一个数量级。
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        const int waitMs = static_cast<int>(std::max<qint64>(1, std::min<qint64>(remaining, 50)));
        QByteArray chunk;
        if (m_exclusivePort != nullptr) {
            if (m_exclusivePort->bytesAvailable() == 0) {
                m_exclusivePort->waitForReadyRead(waitMs);
            }
            chunk = m_exclusivePort->readAll();
        } else if (m_controller != nullptr) {
            chunk = m_controller->readBlocking(waitMs);
        }
        if (!chunk.isEmpty()) {
            m_receivedQueue.append(chunk);
        }
    }
    return -1;
}

bool XmodemSession::writeData(const QByteArray &data, bool allowStopped)
{
    if ((!allowStopped && m_stop.load()) || m_controller == nullptr
        || !m_controller->isOpenThreadSafe()) return false;
    qint64 written = -1;
    if (m_exclusivePort != nullptr) {
        written = m_exclusivePort->write(data);
        if (written >= 0 && m_exclusivePort->bytesToWrite() > 0) {
            m_exclusivePort->waitForBytesWritten(1000);
        }
    } else {
        written = m_controller->writeSync(data, 1000);
    }
    if (written != data.size()) {
        emit logMessage(QStringLiteral("[XMODEM] 串口写入失败，期望 %1 字节，实际 %2 字节")
                            .arg(data.size()).arg(written));
        return false;
    }
    return true;
}

void XmodemSession::stopLastTransmission()
{
    for (int attempt = 0; attempt < 8 && !m_stop.load(); ++attempt) {
        writeData(QByteArray(3, Can));
        readFor(200, true);
    }
}

void XmodemSession::sendCancel()
{
    writeData(QByteArray(3, Can), true);
}

void XmodemSession::emitProgress(int percent)
{
    const int bounded = qBound(0, percent, 100);
    if (bounded == m_lastProgress) {
        return;
    }
    m_lastProgress = bounded;
    emit progressChanged(bounded, m_sentBytes, m_totalBytes);
}

void XmodemSession::joinFinishedThread()
{
    if (m_thread.joinable()) m_thread.join();
}

quint16 XmodemSession::crc16(const QByteArray &data)
{
    quint16 crc = 0;
    for (const unsigned char byte : data) {
        crc ^= static_cast<quint16>(byte) << 8;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000) ? static_cast<quint16>((crc << 1) ^ 0x1021)
                                 : static_cast<quint16>(crc << 1);
        }
    }
    return crc;
}

quint16 XmodemSession::crc16ForTest(const QByteArray &data)
{
    return crc16(data);
}
