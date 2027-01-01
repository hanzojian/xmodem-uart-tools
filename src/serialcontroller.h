#pragma once

#include <QElapsedTimer>
#include <QMutex>
#include <QObject>

#include <condition_variable>
#include <functional>
#include <QSerialPort>
#include <QThread>
#include <QVector>

#include <atomic>
#include <functional>
#include <mutex>

#include "serialreceivequeue.h"
#include "serialwritequeue.h"

class SerialReceiveQueue;

class SerialController final : public QObject
{
    Q_OBJECT

public:
    static constexpr qsizetype TxQueueMaxItems = SerialWriteQueue::MaxItems;
    static constexpr qsizetype TxQueueMaxBytes = SerialWriteQueue::MaxBytes;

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
    // 异步打开：在 I/O 线程完成配置和 open，不阻塞调用线程。
    // 返回请求编号；close()/cancelPendingOpen() 会使更早的请求失效。
    quint64 beginOpen(const QString &portName, qint32 baudRate, int dataBits,
                      const QString &parity, const QString &stopBits);
    void cancelPendingOpen();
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
    // 异步有序发送队列（语义对齐 Easycom SerialWorker.send），可从任意线程调用：
    // - data 为空、串口未打开、队列已满或正在执行独占流程时返回 0，本次不发送；
    // - 成功时返回已入队字节数（data.size()），整包真正写完后在对象所在线程发出 txCompleted；
    // - 队列上限 1024 项 / 1 MiB（项数与字节数都包含正在写出的队首）；空队列允许单条超限大包。
    qint64 enqueueTx(const QByteArray &data, bool echo = false, bool forceHex = false);
    // 没有待写或正在写出的异步发送。正在写出的队首直到整包写完才算空闲。
    bool txIdle() const;
    // 尚未写完的异步发送项数/字节数（包含正在写出的队首）。
    qsizetype pendingTxItems() const;
    qsizetype pendingTxBytes() const;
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
    void openFinished(quint64 requestId, bool ok, const QString &message);
    void receiveQueueReady();
    // 异步队列中的一包已全部写出（在对象所在线程发出，通常是 UI 线程）。
    // bytes 为整包写入字节数；echoed 为入队时请求回显的完整数据（未请求回显时为空）；
    // forceHex 为入队时记录的十六进制回显标记，异步完成时界面模式可能已经变化。
    void txCompleted(qint64 bytes, const QByteArray &echoed, bool forceHex);

private:
    void queueReceived(const QByteArray &data, qint64 timestampMs);
    void dispatchReceived();
    void scheduleTxPump();
    void pumpTx();
    void handleTxBytesWritten(qint64 count);
    void completeActiveTx();
    void failActiveTx();
    void resetActiveTxInPortThread(bool purgeOutput);
    void beginExclusiveTx();
    void endExclusiveTx();
    static QSerialPort::DataBits toDataBits(int value);
    static QSerialPort::Parity toParity(const QString &value);
    static QSerialPort::StopBits toStopBits(const QString &value);
    static double secondsPerByteFor(const Settings &settings);
    bool inPortThread() const;

    QThread m_ioThread;
    QSerialPort *m_port = nullptr;
    SerialReceiveQueue *m_receiveQueue = nullptr;
    std::atomic_bool m_open{false};
    std::atomic<quint64> m_openRequestId{0};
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

    // 异步发送队列。m_txMutex 保护队列、待发送计数以及独占流程的进入状态。
    SerialWriteQueue *m_txQueue = nullptr;
    mutable std::mutex m_txMutex;
    std::condition_variable m_txExclusiveCondition;
    int m_txExclusiveDepth = 0;
    bool m_txExclusiveTransition = false;
    std::atomic_bool m_txPumpScheduled{false};
    std::atomic_bool m_txShuttingDown{false};
    // 以下仅在 IO 线程访问
    quint64 m_txActiveId = 0;
    QByteArray m_txActiveData;
    qsizetype m_txAccepted = 0;
    qsizetype m_txWritten = 0;
    bool m_txInPortWrite = false;
};
