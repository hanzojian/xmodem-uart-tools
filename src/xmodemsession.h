#pragma once

#include "serialcontroller.h"

#include <QByteArray>
#include <QObject>

#include <atomic>
#include <thread>

class XmodemSession final : public QObject
{
    Q_OBJECT

public:
    explicit XmodemSession(SerialController *controller, QObject *parent = nullptr);
    ~XmodemSession() override;

    bool startBurn(const QString &filePath, quint32 startAddress, quint32 eraseLength,
                   int blockSize = 1024, bool useAicFastBaud = false,
                   qint32 aicFastBaudRate = 4000000);
    // 设备已经进入 XMODEM 接收态（自己发了 x 地址 长度）：只传文件，不触发 BOOT/擦除
    bool startTransferOnly(const QString &filePath, int blockSize = 1024,
                           const QByteArray &runCommand = QByteArray());
    // 自动进入 BOOT 后发送 r.b 并解析文本 HEX 转储，完整校验通过才提交为 .bin 文件。
    bool startFlashRead(const QString &filePath, quint32 startAddress, quint64 byteLength,
                        bool useAicFastBaud = false, qint32 aicFastBaudRate = 4000000);
    bool startBoot();
    bool stop();
    bool isBusy() const;
    static quint16 crc16ForTest(const QByteArray &data);
    // 仅测试用：跳过 BOOT/PMIC 等设备相关流程，直接跑 XMODEM 协议本体
    bool runXmodemForTest(const QString &filePath, int blockSize = 128);

signals:
    void logMessage(const QString &message);
    void progressChanged(int percent, qint64 sentBytes, qint64 totalBytes);
    void burnFinished(bool ok, const QString &message);
    void flashReadFinished(bool ok, const QString &message, const QString &filePath);
    void bootFinished(bool ok, const QString &message);

private:
    enum class FastBaudResult { Active, Fallback, Failed };

    void runBurn(QString filePath,
                 quint32 startAddress, quint32 eraseLength,
                 int blockSize, bool useAicFastBaud, qint32 aicFastBaudRate);
    void runBoot();
    void runFlashRead(QString filePath, quint32 startAddress, quint64 byteLength,
                      bool useAicFastBaud, qint32 aicFastBaudRate);
    bool triggerBoot();
    int readPmicReg(const QByteArray &address);
    bool tryApplicationReset(bool allowed, QByteArray &feedback);
    bool prepareBootFlashConfig();
    bool waitForXmodemReady(quint32 startAddress, quint32 eraseLength,
                            bool useAicFastBaud, qint32 aicFastBaudRate);
    FastBaudResult enableAicFastBaud(qint32 aicFastBaudRate);
    bool restoreAicFastBaud(bool transferSucceeded, qint32 fastBaudRate,
                            bool promptConfirmed = false);
    bool waitForBootPrompt(int timeoutMs);
    bool sendXmodem(const QString &filePath, bool transferOnly = false);
    // 只在「直接传输」入口清理上一轮残留，避免影响烧录流程的原行为
    void resetReceiveStateForTransfer();
    bool sendPacket(const QByteArray &payload, int blockNumber, bool crcMode, bool transferOnly);
    bool sendEot(bool transferOnly);
    QByteArray readFor(int milliseconds, bool logData = false);
    void logDeviceOutput(const QByteArray &data);
    enum class ControlRead { Raw, TransferHandshake, TransferReply };
    int readControl(int timeoutMs, ControlRead mode = ControlRead::Raw);
    bool writeData(const QByteArray &data, bool allowStopped = false);
    void stopLastTransmission();
    void sendCancel();
    void emitProgress(int percent);
    void joinFinishedThread();

    static quint16 crc16(const QByteArray &data);
    SerialController *m_controller;
    QSerialPort *m_exclusivePort = nullptr;
    std::thread m_thread;
    std::atomic_bool m_stop{false};
    std::atomic_bool m_busy{false};
    std::atomic_bool m_bootModeKnown{false};
    std::atomic_bool m_bootCliPromptKnown{false};
    bool m_aicFastBaudActive = false;
    qint32 m_baudRateBeforeBurn = 921600;
    QByteArray m_prefetched;
    QByteArray m_receivedQueue;
    QByteArray m_deferredRunCommand;
    qint64 m_sentBytes = 0;
    qint64 m_totalBytes = 0;
    int m_lastProgress = -1;
    int m_blockSize = 128;
};
