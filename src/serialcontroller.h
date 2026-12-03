#pragma once

#include <QElapsedTimer>
#include <QMutex>
#include <QObject>

#include <functional>
#include <QSerialPort>
#include <QThread>
#include <QVector>

#include <atomic>
#include <functional>
#include <mutex>

#include "serialreceivequeue.h"

class SerialReceiveQueue;

class SerialController final : public QObject
{
    Q_OBJECT

public:
    struct Settings {
        QString portName;
        qint32 baudRate = 115200;
        int dataBits = 8;
        QString parity = "N";
        QString stopBits = "1";
        bool dtr = false;
        bool rts = false;
    };

    explicit SerialController(QObject *parent = nullptr);
    ~SerialController() override;

    bool open(const QString &portName, qint32 baudRate, int dataBits,
              const QString &parity, const QString &stopBits);
    // 返回 true 表示句柄已关闭（对齐 python SerialWorker.close 的 bool 返回）
    bool close();
    qint64 write(const QByteArray &data);
    bool isOpen() const;
    Settings settings() const;
    bool reopenLast();
    bool isOpenThreadSafe() const;
    // 尚未交给 UI 的接收字节数（对齐 python pending_received_bytes）
    qsizetype pendingReceivedBytes() const;
    bool setReadPaused(bool paused);
    QByteArray readBlocking(int timeoutMs);
    qint64 writeSync(const QByteArray &data, int timeoutMs = 1000);
    bool resetInputBuffer();
    bool executeExclusive(const std::function<void(QSerialPort *)> &operation);
    void setDtr(bool enabled);
    void setRts(bool enabled);
    bool setBaudRate(qint32 baudRate);
    // 仅用于无硬件回归：按指定到达时刻注入接收数据，并同步派发（生产路径走 readyRead + 合并定时器）。
    // timestampMs <= 0 表示取当前时间；secondsPerByte <= 0 表示不做批内细化。
    void injectReceivedForTest(const QByteArray &data, qint64 timestampMs = 0,
                               double secondsPerByte = 0.0);
    // 仅用于无硬件回归：把「已打开」标记置真，让自动保存等依赖 isOpen() 的路径可被测。
    // 不会真的去打开设备，写串口仍会失败。
    void setSimulatedOpenForTest(bool open) { m_open.store(open); }
    // 仅用于无硬件回归：写出去的数据立刻当作接收数据回灌（等价于 TX-RX 回环），
    // 用来验证发送内容/CRLF/HEX/回显/发送历史等本地逻辑。
    void setLoopbackForTest(bool enabled) { m_loopback.store(enabled); }
    // 仅用于无硬件回归：用一段脚本模拟对端设备（例如 XMODEM 接收方与异常注入）。
    // writeFn 收到写出的字节，返回要投递给读端的字节；readFn 在读端空闲时被轮询。
    using TestPeerWriteFn = std::function<QByteArray(const QByteArray &)>;
    using TestPeerReadFn = std::function<QByteArray()>;
    void setTestPeer(TestPeerWriteFn writeFn, TestPeerReadFn readFn);
    void clearTestPeer();
    // 回归用例判断是否需要走真实的独占端口路径
    bool testPeerActive() const { return m_testPeerActive; }
signals:
    // stamps 携带每段数据的到达时刻，供接收区按线路时间把时间戳细化到行
    void received(const QByteArray &data, const QVector<SerialReceiveStamp> &stamps);
    void receiveOverflow(quint64 droppedBytes);
    void bytesWritten(qint64 count);
    void stateChanged(bool open, const QString &message);
    void receiveQueueReady();

private:
    void queueReceived(const QByteArray &data, qint64 timestampMs);
    void dispatchReceived();
    static QSerialPort::DataBits toDataBits(int value);
    static QSerialPort::Parity toParity(const QString &value);
    static QSerialPort::StopBits toStopBits(const QString &value);
    static double secondsPerByteFor(const Settings &settings);
    bool inPortThread() const;

    QThread m_ioThread;
    QSerialPort *m_port = nullptr;
    SerialReceiveQueue *m_receiveQueue = nullptr;
    std::atomic_bool m_open{false};
    std::atomic_bool m_loopback{false};
    QMutex m_testPeerMutex;
    QByteArray m_testPeerRx;
    bool m_testPeerActive = false;
    TestPeerWriteFn m_testPeerWrite;
    TestPeerReadFn m_testPeerRead;
    std::atomic_bool m_readPaused{false};
    // 每字节线路时间（秒）：由波特率与帧格式算出，供批内逐行回推时间戳
    std::atomic<double> m_secondsPerByte{0.0};
    mutable std::mutex m_settingsMutex;
    Settings m_settings;
};