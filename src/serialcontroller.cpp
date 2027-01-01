#include "serialcontroller.h"

#include <QDateTime>
#include <QMetaObject>
#include <QScopeGuard>
#include <QTimer>
#include <QThread>

#include "serialreceivequeue.h"

#include <mutex>

namespace {
constexpr int ReceiveCoalesceDelayMs = 5;
constexpr int ReceiveDispatchIntervalMs = 1;

double stopBitsValue(const QString &value)
{
    bool ok = false;
    const double parsed = value.toDouble(&ok);
    return ok && parsed > 0.0 ? parsed : 1.0;
}
}

SerialController::SerialController(QObject *parent)
    : QObject(parent)
    , m_port(new QSerialPort)
    , m_receiveQueue(new SerialReceiveQueue)
    , m_txQueue(new SerialWriteQueue)
{
    m_port->moveToThread(&m_ioThread);
    connect(m_port, &QSerialPort::readyRead, m_port, [this]() {
        if (m_readPaused.load()) {
            return;
        }
        const QByteArray data = m_port->readAll();
        if (!data.isEmpty()) {
            // 对齐 python 读线程：先记录读到数据的时刻，再入队。
            // 时间戳必须在这里取，界面渲染时刻会因排队、重绘而整体落后。
            queueReceived(data, QDateTime::currentMSecsSinceEpoch());
        }
    });
    connect(this, &SerialController::receiveQueueReady,
            this, &SerialController::dispatchReceived, Qt::QueuedConnection);
    connect(m_port, &QSerialPort::bytesWritten, this, &SerialController::bytesWritten);
    // 队列完成必须由 IO 线程的字节完成通知驱动，不能依赖 UI 线程等待。
    connect(m_port, &QSerialPort::bytesWritten, m_port, [this](qint64 count) {
        handleTxBytesWritten(count);
    });
    connect(m_port, &QSerialPort::errorOccurred, [this](QSerialPort::SerialPortError error) {
        if (error == QSerialPort::NoError || error == QSerialPort::NotOpenError
            || error == QSerialPort::TimeoutError || error == QSerialPort::UnsupportedOperationError) {
            return;
        }
        const QString message = m_port->errorString();
        if (!m_open.load()) {
            // 打开阶段的失败统一由 open() 上报，避免重复通知
            return;
        }
        // 对齐 python 版 SerialWorker 读线程异常：设备掉线/句柄失效时 QSerialPort 不会自动关闭，
        // isOpen() 仍为 true，必须先标记为已断开，否则主窗口会把断线误判为「仍已连接」而永不重连。
        // 句柄的实际释放由 close() 完成：此回调仍在 Qt 串口通知处理中，直接 close() 会访问已释放资源。
        m_open.store(false);
        m_readPaused.store(false);
        // 断线/错误后异步队列不再泵送，尚未写完的异步项全部作废（不上报 txCompleted）。
        {
            const std::lock_guard<std::mutex> lock(m_txMutex);
            if (m_txQueue != nullptr) {
                m_txQueue->clear();
            }
        }
        resetActiveTxInPortThread(false);
        emit stateChanged(false, QStringLiteral("读取异常: ") + message);
    });
    m_ioThread.start();
}

SerialController::~SerialController()
{
    m_txShuttingDown.store(true);
    m_open.store(false);
    m_openRequestId.fetch_add(1);
    {
        const std::lock_guard<std::mutex> lock(m_txMutex);
        if (m_txQueue != nullptr) {
            m_txQueue->clear();
        }
    }
    if (m_port != nullptr) {
        if (m_ioThread.isRunning()) {
            QMetaObject::invokeMethod(m_port, [this]() {
                resetActiveTxInPortThread(false);
                if (m_port->isOpen()) {
                    m_port->close();
                }
                delete m_port;
                m_port = nullptr;
            }, Qt::BlockingQueuedConnection);
        } else {
            delete m_port;
            m_port = nullptr;
        }
    }
    m_ioThread.quit();
    m_ioThread.wait();
    delete m_receiveQueue;
    m_receiveQueue = nullptr;
    delete m_txQueue;
    m_txQueue = nullptr;
}

bool SerialController::open(const QString &portName, qint32 baudRate, int dataBits,
                            const QString &parity, const QString &stopBits)
{
    close();
    Settings openingSettings = settings();
    openingSettings.portName = portName;
    openingSettings.baudRate = baudRate;
    openingSettings.dataBits = dataBits;
    openingSettings.parity = parity;
    openingSettings.stopBits = stopBits;
    {
        const std::lock_guard<std::mutex> lock(m_settingsMutex);
        m_settings = openingSettings;
    }
    bool opened = false;
    QString error;
    QMetaObject::invokeMethod(m_port, [this, &opened, &error, openingSettings]() {
        m_port->setPortName(openingSettings.portName);
        m_port->setBaudRate(openingSettings.baudRate);
        m_port->setDataBits(toDataBits(openingSettings.dataBits));
        m_port->setParity(toParity(openingSettings.parity));
        m_port->setStopBits(toStopBits(openingSettings.stopBits));
        m_port->setFlowControl(QSerialPort::NoFlowControl);
        opened = m_port->open(QIODevice::ReadWrite);
        if (!opened) {
            error = m_port->errorString();
        }
    }, Qt::BlockingQueuedConnection);
    m_open.store(opened);
    // 每字节线路时间：起始位 1 + 数据位 + 校验位 + 停止位，除以波特率（对齐 python SerialWorker）
    m_secondsPerByte.store(opened ? secondsPerByteFor(openingSettings) : 0.0);
    if (!opened) {
        emit stateChanged(false, QStringLiteral("打开失败: ") + error);
        return false;
    }
    emit stateChanged(true, QStringLiteral("已连接"));
    return true;
}

quint64 SerialController::beginOpen(const QString &portName, qint32 baudRate, int dataBits,
                                    const QString &parity, const QString &stopBits)
{
    // 先取消并关闭旧连接；close() 会递增请求编号，使尚未执行的异步打开失效。
    close();
    Settings openingSettings = settings();
    openingSettings.portName = portName;
    openingSettings.baudRate = baudRate;
    openingSettings.dataBits = dataBits;
    openingSettings.parity = parity;
    openingSettings.stopBits = stopBits;
    {
        const std::lock_guard<std::mutex> lock(m_settingsMutex);
        m_settings = openingSettings;
    }
    const quint64 requestId = m_openRequestId.fetch_add(1) + 1;
    QMetaObject::invokeMethod(m_port, [this, requestId, openingSettings]() {
        if (m_openRequestId.load() != requestId) {
            return;
        }
        m_port->setPortName(openingSettings.portName);
        m_port->setBaudRate(openingSettings.baudRate);
        m_port->setDataBits(toDataBits(openingSettings.dataBits));
        m_port->setParity(toParity(openingSettings.parity));
        m_port->setStopBits(toStopBits(openingSettings.stopBits));
        m_port->setFlowControl(QSerialPort::NoFlowControl);
        const bool opened = m_port->open(QIODevice::ReadWrite);
        QString error;
        if (!opened) {
            error = m_port->errorString();
        }
        if (m_openRequestId.load() != requestId) {
            // 打开期间收到关闭/取消/新请求：迟到的句柄直接释放，不再上报界面。
            if (opened) {
                m_port->close();
            }
            return;
        }
        if (!opened) {
            m_open.store(false);
            m_secondsPerByte.store(0.0);
            const QString message = QStringLiteral("打开失败: ") + error;
            emit stateChanged(false, message);
            emit openFinished(requestId, false, message);
            return;
        }
        m_open.store(true);
        m_secondsPerByte.store(secondsPerByteFor(openingSettings));
        emit stateChanged(true, QStringLiteral("已连接"));
        emit openFinished(requestId, true, QStringLiteral("已连接"));
    }, Qt::QueuedConnection);
    return requestId;
}

void SerialController::cancelPendingOpen()
{
    // 仅让未完成的异步打开失效；若它已经在 I/O 线程打开成功会在回调内自行关闭。
    m_openRequestId.fetch_add(1);
}

bool SerialController::close()
{
    // 使正在排队/执行的异步打开失效，避免它在本函数返回后覆盖关闭状态。
    m_openRequestId.fetch_add(1);
    if (m_port == nullptr) {
        return true;
    }
    // 即使已被 errorOccurred 标记为断开（m_open=false），句柄也可能仍处于打开状态，
    // 必须真正关闭，否则重连时会因端口被自己占用而一直打开失败。
    const bool wasOpen = m_open.exchange(false);
    m_readPaused.store(false);
    {
        const std::lock_guard<std::mutex> lock(m_txMutex);
        if (m_txQueue != nullptr) {
            m_txQueue->clear();
        }
    }
    const auto closeInPortThread = [this]() {
        if (m_port == nullptr) {
            return;
        }
        resetActiveTxInPortThread(true);
        if (m_port->isOpen()) {
            m_port->close();
        }
    };
    if (inPortThread()) {
        closeInPortThread();
    } else if (m_ioThread.isRunning()) {
        QMetaObject::invokeMethod(m_port, closeInPortThread, Qt::BlockingQueuedConnection);
    }
    if (wasOpen) {
        emit stateChanged(false, QStringLiteral("已断开"));
    }
    // 对齐 python SerialWorker.close：返回「线程/句柄都已停止」，供主窗口决定是否继续关闭
    return m_port == nullptr || !m_port->isOpen();
}

qint64 SerialController::write(const QByteArray &data)
{
    return writeSync(data, 1000);
}

bool SerialController::isOpen() const
{
    return m_open.load();
}

bool SerialController::isOpenThreadSafe() const
{
    return m_open.load();
}

qsizetype SerialController::pendingReceivedBytes() const
{
    return m_receiveQueue != nullptr ? m_receiveQueue->pendingBytes() : 0;
}

bool SerialController::setReadPaused(bool paused)
{
    m_readPaused.store(paused);
    return true;
}

void SerialController::queueReceived(const QByteArray &data, qint64 timestampMs)
{
    if (m_receiveQueue != nullptr
        && m_receiveQueue->enqueue(data, timestampMs, m_secondsPerByte.load())) {
        QTimer::singleShot(ReceiveCoalesceDelayMs, m_port, [this]() {
            emit receiveQueueReady();
        });
    }
}

void SerialController::injectReceivedForTest(const QByteArray &data, qint64 timestampMs,
                                             double secondsPerByte)
{
    if (m_receiveQueue == nullptr || data.isEmpty()) {
        return;
    }
    const qint64 ts = timestampMs > 0 ? timestampMs : QDateTime::currentMSecsSinceEpoch();
    m_receiveQueue->enqueue(data, ts, secondsPerByte > 0.0 ? secondsPerByte : 0.0);
    // 同步派发：回归用例不依赖 5ms 合并定时器，也不必打开真实串口
    dispatchReceived();
}

void SerialController::dispatchReceived()
{
    if (m_receiveQueue == nullptr) {
        return;
    }

    const SerialReceiveQueue::Batch batch = m_receiveQueue->takeNext();
    if (batch.droppedBytes > 0) {
        emit receiveOverflow(batch.droppedBytes);
    }
    if (!batch.data.isEmpty()) {
        emit received(batch.data, batch.stamps);
    }
    if (batch.hasMore) {
        QTimer::singleShot(ReceiveDispatchIntervalMs, this, [this]() {
            emit receiveQueueReady();
        });
    }
}

QByteArray SerialController::readBlocking(int timeoutMs)
{
    if (m_testPeerActive) {
        // 测试对端：边等边轮询脚本，最多等 timeoutMs（XMODEM 的 readControl 依赖它）
        QElapsedTimer timer;
        timer.start();
        while (true) {
            {
                QMutexLocker locker(&m_testPeerMutex);
                if (!m_testPeerRx.isEmpty()) {
                    const QByteArray data = m_testPeerRx;
                    m_testPeerRx.clear();
                    return data;
                }
                if (m_testPeerRead) {
                    const QByteArray pushed = m_testPeerRead();
                    if (!pushed.isEmpty()) {
                        m_testPeerRx.append(pushed);
                        continue;
                    }
                }
            }
            if (timer.elapsed() >= timeoutMs) {
                return QByteArray();
            }
            QThread::msleep(2);
        }
    }
    if (!inPortThread()) {
        QByteArray data;
        QMetaObject::invokeMethod(m_port, [this, timeoutMs, &data]() {
            data = readBlocking(timeoutMs);
        }, Qt::BlockingQueuedConnection);
        return data;
    }
    if (!m_port->isOpen()) {
        return {};
    }
    if (m_port->bytesAvailable() == 0 && timeoutMs > 0) {
        m_port->waitForReadyRead(timeoutMs);
    }
    return m_port->readAll();
}

void SerialController::setTestPeer(TestPeerWriteFn writeFn, TestPeerReadFn readFn)
{
    QMutexLocker locker(&m_testPeerMutex);
    m_testPeerRx.clear();
    m_testPeerWrite = std::move(writeFn);
    m_testPeerRead = std::move(readFn);
    m_testPeerActive = true;
}

void SerialController::clearTestPeer()
{
    QMutexLocker locker(&m_testPeerMutex);
    m_testPeerActive = false;
    m_testPeerWrite = nullptr;
    m_testPeerRead = nullptr;
    m_testPeerRx.clear();
}

qint64 SerialController::writeSync(const QByteArray &data, int timeoutMs)
{
    if (m_testPeerActive) {
        QByteArray response;
        {
            QMutexLocker locker(&m_testPeerMutex);
            if (m_testPeerWrite) {
                response = m_testPeerWrite(data);
            }
        }
        if (!response.isEmpty()) {
            QMutexLocker locker(&m_testPeerMutex);
            m_testPeerRx.append(response);
        }
        return data.size();
    }
    if (m_loopback.load() && !data.isEmpty() && m_receiveQueue != nullptr) {
        // 测试回环：把写出的字节当成刚收到的数据回灌，覆盖发送内容/回显/历史等本地逻辑
        m_receiveQueue->enqueue(data, QDateTime::currentMSecsSinceEpoch(),
                                m_secondsPerByte.load());
        QMetaObject::invokeMethod(this, &SerialController::dispatchReceived,
                                  Qt::QueuedConnection);
        return data.size();
    }
    // 旧的同步/独占写入口：先停止异步队列并清掉尚未写出的异步项（含端口输出缓冲），
    // 执行期间拒绝新的异步入队，结束后才恢复泵送，避免同步数据与异步队列交错。
    beginExclusiveTx();
    const auto exclusive = qScopeGuard([this]() { endExclusiveTx(); });
    if (!inPortThread()) {
        qint64 written = -1;
        if (m_port != nullptr) {
            QMetaObject::invokeMethod(m_port, [this, data, timeoutMs, &written]() {
                written = writeSync(data, timeoutMs);
            }, Qt::BlockingQueuedConnection);
        }
        return written;
    }
    if (!m_port->isOpen()) {
        return -1;
    }
    const qint64 written = m_port->write(data);
    if (written >= 0 && m_port->bytesToWrite() > 0) {
        m_port->waitForBytesWritten(timeoutMs);
    }
    return written;
}

bool SerialController::resetInputBuffer()
{
    if (!inPortThread()) {
        bool result = false;
        QMetaObject::invokeMethod(m_port, [this, &result]() {
            result = resetInputBuffer();
        }, Qt::BlockingQueuedConnection);
        return result;
    }
    if (!m_port->isOpen()) {
        return false;
    }
    m_port->clear(QSerialPort::Input);
    return true;
}

bool SerialController::executeExclusive(const std::function<void(QSerialPort *)> &operation)
{
    if (!m_open.load() || m_port == nullptr || !operation) {
        return false;
    }
    // 独占执行前停止异步队列：清空待写项与在写项的未写出部分，并阻止新的异步入队。
    // 这样 XMODEM/脚本直接操作 QSerialPort 时不会与后台发送队列交错。
    beginExclusiveTx();
    const auto exclusive = qScopeGuard([this]() { endExclusiveTx(); });
    if (inPortThread()) {
        operation(m_port);
        return true;
    }
    QMetaObject::invokeMethod(m_port, [this, &operation]() {
        operation(m_port);
    }, Qt::BlockingQueuedConnection);
    return true;
}

qint64 SerialController::enqueueTx(const QByteArray &data, bool echo, bool forceHex)
{
    if (data.isEmpty() || m_txShuttingDown.load()) {
        return 0;
    }
    {
        const std::lock_guard<std::mutex> lock(m_txMutex);
        if (!m_open.load() || m_txExclusiveDepth > 0 || m_txQueue == nullptr
            || !m_txQueue->enqueue(data, echo, forceHex)) {
            return 0;
        }
    }
    scheduleTxPump();
    return static_cast<qint64>(data.size());
}

bool SerialController::txIdle() const
{
    const std::lock_guard<std::mutex> lock(m_txMutex);
    return m_txQueue == nullptr || m_txQueue->isEmpty();
}

qsizetype SerialController::pendingTxItems() const
{
    const std::lock_guard<std::mutex> lock(m_txMutex);
    return m_txQueue != nullptr ? m_txQueue->itemCount() : 0;
}

qsizetype SerialController::pendingTxBytes() const
{
    const std::lock_guard<std::mutex> lock(m_txMutex);
    return m_txQueue != nullptr ? m_txQueue->pendingBytes() : 0;
}

void SerialController::scheduleTxPump()
{
    if (m_port == nullptr || m_txShuttingDown.load()) {
        return;
    }
    bool expected = false;
    if (!m_txPumpScheduled.compare_exchange_strong(expected, true)) {
        return;
    }
    QMetaObject::invokeMethod(m_port, [this]() {
        m_txPumpScheduled.store(false);
        pumpTx();
    }, Qt::QueuedConnection);
}

void SerialController::pumpTx()
{
    if (m_port == nullptr || !inPortThread()) {
        return;
    }
    while (true) {
        // 无硬件回归模式：模拟打开和测试对端/回环不经过真实 QSerialPort，
        // 仍在 IO 线程按入队顺序消费，并通过正常的 txCompleted 回到 UI 线程。
        bool testPeer = false;
        {
            QMutexLocker locker(&m_testPeerMutex);
            testPeer = m_testPeerActive;
        }
        const bool loopback = m_loopback.load();
        if ((testPeer || loopback) && m_open.load() && !m_txShuttingDown.load()) {
            SerialWriteQueue::Job job;
            bool hasJob = false;
            {
                const std::lock_guard<std::mutex> lock(m_txMutex);
                hasJob = m_txExclusiveDepth == 0 && m_txQueue != nullptr
                    && m_txQueue->head(&job);
            }
            if (!hasJob) {
                return;
            }
            {
                const std::lock_guard<std::mutex> lock(m_txMutex);
                if (m_txQueue == nullptr || !m_txQueue->head(&job)
                    || !m_txQueue->takeHead(job.id)) {
                    return;
                }
            }
            if (testPeer) {
                QByteArray response;
                QMutexLocker locker(&m_testPeerMutex);
                if (m_testPeerWrite) {
                    response = m_testPeerWrite(job.data);
                }
                m_testPeerRx.append(response);
            } else if (m_receiveQueue != nullptr) {
                m_receiveQueue->enqueue(job.data, QDateTime::currentMSecsSinceEpoch(),
                                        m_secondsPerByte.load());
                QMetaObject::invokeMethod(this, &SerialController::dispatchReceived,
                                          Qt::QueuedConnection);
            }
            const qint64 bytes = static_cast<qint64>(job.data.size());
            QMetaObject::invokeMethod(this, [this, bytes, job]() {
                if (!m_txShuttingDown.load()) {
                    emit bytesWritten(bytes);
                    emit txCompleted(bytes, job.echo, job.forceHex);
                }
            }, Qt::QueuedConnection);
            continue;
        }
        if (!m_port->isOpen() || !m_open.load() || m_txShuttingDown.load()) {
            return;
        }
        if (m_txActiveId == 0) {
            // 之前的同步写可能还在端口写缓冲里；等它排空再开始异步项，避免
            // bytesWritten 计数混入不属于当前项的字节。
            if (m_port->bytesToWrite() > 0) {
                return;
            }
            SerialWriteQueue::Job job;
            bool hasJob = false;
            {
                const std::lock_guard<std::mutex> lock(m_txMutex);
                hasJob = m_txExclusiveDepth == 0 && m_txQueue != nullptr
                    && m_txQueue->head(&job);
            }
            if (!hasJob) {
                return;
            }
            m_txActiveId = job.id;
            m_txActiveData = job.data;
            m_txAccepted = 0;
            m_txWritten = 0;
        }
        if (m_txAccepted >= m_txActiveData.size()) {
            // 已全部交给 QSerialPort，等待 bytesWritten；若通知已在 write() 内到达则在此完成。
            if (m_txWritten >= m_txActiveData.size()) {
                completeActiveTx();
                continue;
            }
            return;
        }

        const qsizetype remaining = m_txActiveData.size() - m_txAccepted;
        // 非阻塞：只把数据交给 QSerialPort 的内部写缓冲，不在 UI 线程等待。
        m_txInPortWrite = true;
        const qint64 accepted = m_port->write(m_txActiveData.constData() + m_txAccepted, remaining);
        m_txInPortWrite = false;
        if (accepted < 0) {
            failActiveTx();
            return;
        }
        if (accepted > 0) {
            m_txAccepted += static_cast<qsizetype>(qMin<qint64>(accepted, remaining));
        }
        if (m_txWritten >= m_txActiveData.size()) {
            completeActiveTx();
            continue;
        }
        if (accepted <= 0) {
            // QSerialPort 写缓冲暂时收不下：等 bytesWritten 再泵送；若端口里已无任何
            // 待写字节却仍返回 0，则用 0ms 定时器重试，避免一直停在这里。
            if (m_port->bytesToWrite() == 0) {
                QTimer::singleShot(0, m_port, [this]() {
                    if (m_port != nullptr && m_txActiveId != 0) {
                        pumpTx();
                    }
                });
            }
            return;
        }
        if (m_txAccepted >= m_txActiveData.size()) {
            return;
        }
        // 只接收了部分字节：继续把余下字节交给 QSerialPort，直到全部接收或缓冲满。
    }
}

void SerialController::handleTxBytesWritten(qint64 count)
{
    if (m_port == nullptr) {
        return;
    }
    if (m_txActiveId == 0) {
        // 队列之外（同步写）的字节完成：若端口已排空且异步队列有数据则恢复泵送。
        if (m_port->bytesToWrite() == 0) {
            pumpTx();
        }
        return;
    }
    if (count <= 0) {
        return;
    }
    m_txWritten += static_cast<qsizetype>(count);
    if (m_txInPortWrite) {
        // bytesWritten 在 write() 调用内部同步到达：交给 pumpTx() 返回后判断是否完成。
        return;
    }
    if (m_txWritten >= m_txActiveData.size()) {
        completeActiveTx();
        pumpTx();
    } else if (m_txAccepted < m_txActiveData.size()) {
        pumpTx();
    }
}

void SerialController::completeActiveTx()
{
    SerialWriteQueue::Job completed;
    bool popped = false;
    {
        const std::lock_guard<std::mutex> lock(m_txMutex);
        // 只有队首仍是当前在写项时才算完成；close()/错误清理/独占入口已清空队列时
        // takeHead 失败，该项按取消处理，不上报 txCompleted。
        if (m_txQueue != nullptr && m_txQueue->head(&completed)
            && completed.id == m_txActiveId) {
            popped = m_txQueue->takeHead(m_txActiveId);
        }
    }
    m_txActiveId = 0;
    m_txActiveData.clear();
    m_txAccepted = 0;
    m_txWritten = 0;
    m_txInPortWrite = false;
    if (!popped) {
        return;
    }
    const qint64 bytes = static_cast<qint64>(completed.data.size());
    const QByteArray echoed = completed.echo;
    const bool forceHex = completed.forceHex;
    // 回到控制器所在线程（UI 线程）发信号；退出时该排队调用随对象销毁一起丢弃。
    QMetaObject::invokeMethod(this, [this, bytes, echoed, forceHex]() {
        if (!m_txShuttingDown.load()) {
            emit txCompleted(bytes, echoed, forceHex);
        }
    }, Qt::QueuedConnection);
}

void SerialController::failActiveTx()
{
    {
        const std::lock_guard<std::mutex> lock(m_txMutex);
        if (m_txQueue != nullptr) {
            m_txQueue->clear();
        }
    }
    resetActiveTxInPortThread(false);
}

void SerialController::resetActiveTxInPortThread(bool purgeOutput)
{
    m_txActiveId = 0;
    m_txActiveData.clear();
    m_txAccepted = 0;
    m_txWritten = 0;
    m_txInPortWrite = false;
    if (purgeOutput && m_port != nullptr && m_port->isOpen()) {
        // 丢弃 QSerialPort 内部尚未写出的输出，避免被取消的异步项（或同步写残留）
        // 在独占流程开始后继续发出去。
        m_port->clear(QSerialPort::Output);
    }
}

void SerialController::beginExclusiveTx()
{
    {
        std::unique_lock<std::mutex> lock(m_txMutex);
        while (m_txExclusiveTransition) {
            m_txExclusiveCondition.wait(lock);
        }
        if (m_txExclusiveDepth > 0) {
            // 嵌套独占（例如 executeExclusive 回调内再调用 writeSync）：不重复清理。
            ++m_txExclusiveDepth;
            return;
        }
        m_txExclusiveDepth = 1;
        m_txExclusiveTransition = true;
        if (m_txQueue != nullptr) {
            m_txQueue->clear();
        }
    }
    // 在 IO 线程复位在写状态并清掉端口输出缓冲，确保同步写/独占操作开始前
    // 后台异步发送已经完全停止。
    if (m_port != nullptr) {
        if (inPortThread()) {
            resetActiveTxInPortThread(true);
        } else if (m_ioThread.isRunning()) {
            QMetaObject::invokeMethod(m_port, [this]() {
                resetActiveTxInPortThread(true);
            }, Qt::BlockingQueuedConnection);
        }
    }
    {
        const std::lock_guard<std::mutex> lock(m_txMutex);
        m_txExclusiveTransition = false;
    }
    m_txExclusiveCondition.notify_all();
}

void SerialController::endExclusiveTx()
{
    bool notify = false;
    bool shouldPump = false;
    {
        const std::lock_guard<std::mutex> lock(m_txMutex);
        if (m_txExclusiveDepth > 0) {
            --m_txExclusiveDepth;
        }
        notify = m_txExclusiveDepth == 0;
        shouldPump = notify && m_txQueue != nullptr && !m_txQueue->isEmpty();
    }
    if (notify) {
        m_txExclusiveCondition.notify_all();
    }
    if (shouldPump) {
        scheduleTxPump();
    }
}

void SerialController::setDtr(bool enabled)
{
    {
        const std::lock_guard<std::mutex> lock(m_settingsMutex);
        m_settings.dtr = enabled;
    }
    if (m_open.load()) {
        QMetaObject::invokeMethod(m_port, [this, enabled]() {
            m_port->setDataTerminalReady(enabled);
        }, Qt::BlockingQueuedConnection);
    }
}

void SerialController::setRts(bool enabled)
{
    {
        const std::lock_guard<std::mutex> lock(m_settingsMutex);
        m_settings.rts = enabled;
    }
    if (m_open.load()) {
        QMetaObject::invokeMethod(m_port, [this, enabled]() {
            m_port->setRequestToSend(enabled);
        }, Qt::BlockingQueuedConnection);
    }
}

bool SerialController::setBaudRate(qint32 baudRate)
{
    if (m_port == nullptr || !m_open.load()) {
        return false;
    }
    bool accepted = false;
    const auto apply = [this, baudRate, &accepted]() {
        accepted = m_port->isOpen() && m_port->setBaudRate(baudRate);
    };
    if (inPortThread()) {
        apply();
    } else {
        QMetaObject::invokeMethod(m_port, apply, Qt::BlockingQueuedConnection);
    }
    if (accepted) {
        {
            const std::lock_guard<std::mutex> lock(m_settingsMutex);
            m_settings.baudRate = baudRate;
        }
        // 波特率变了，每字节线路时间必须同步更新，否则按线路时间回推的时间戳会整段偏移
        m_secondsPerByte.store(secondsPerByteFor(settings()));
    }
    return accepted;
}

double SerialController::secondsPerByteFor(const Settings &settings)
{
    if (settings.baudRate <= 0) {
        return 0.0;
    }
    const double parityBits = settings.parity.compare(QStringLiteral("N"), Qt::CaseInsensitive) == 0
        ? 0.0
        : 1.0;
    const double bitsPerChar = 1.0 + double(settings.dataBits) + parityBits
        + stopBitsValue(settings.stopBits);
    return bitsPerChar / double(settings.baudRate);
}

QSerialPort::DataBits SerialController::toDataBits(int value)
{
    switch (value) {
    case 5: return QSerialPort::Data5;
    case 6: return QSerialPort::Data6;
    case 7: return QSerialPort::Data7;
    default: return QSerialPort::Data8;
    }
}

QSerialPort::Parity SerialController::toParity(const QString &value)
{
    if (value == "E") return QSerialPort::EvenParity;
    if (value == "O") return QSerialPort::OddParity;
    if (value == "M") return QSerialPort::MarkParity;
    if (value == "S") return QSerialPort::SpaceParity;
    return QSerialPort::NoParity;
}

QSerialPort::StopBits SerialController::toStopBits(const QString &value)
{
    if (value == "1.5") return QSerialPort::OneAndHalfStop;
    if (value == "2") return QSerialPort::TwoStop;
    return QSerialPort::OneStop;
}

bool SerialController::inPortThread() const
{
    return m_port != nullptr && QThread::currentThread() == m_port->thread();
}

SerialController::Settings SerialController::settings() const
{
    const std::lock_guard<std::mutex> lock(m_settingsMutex);
    return m_settings;
}

bool SerialController::reopenLast()
{
    const Settings lastSettings = settings();
    if (lastSettings.portName.isEmpty()) {
        return false;
    }
    const bool opened = open(lastSettings.portName, lastSettings.baudRate,
                             lastSettings.dataBits, lastSettings.parity, lastSettings.stopBits);
    if (opened) {
        setDtr(lastSettings.dtr);
        setRts(lastSettings.rts);
    }
    return opened;
}
