#include "serialcontroller.h"

#include <QDateTime>
#include <QMetaObject>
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
    : QObject(parent), m_port(new QSerialPort), m_receiveQueue(new SerialReceiveQueue)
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
        emit stateChanged(false, QStringLiteral("读取异常: ") + message);
    });
    m_ioThread.start();
}

SerialController::~SerialController()
{
    if (m_port != nullptr && m_ioThread.isRunning()) {
        QMetaObject::invokeMethod(m_port, [this]() {
            if (m_port->isOpen()) {
                m_port->close();
            }
            delete m_port;
            m_port = nullptr;
        }, Qt::BlockingQueuedConnection);
    }
    m_ioThread.quit();
    m_ioThread.wait();
    delete m_receiveQueue;
    m_receiveQueue = nullptr;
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

bool SerialController::close()
{
    if (m_port == nullptr) {
        return true;
    }
    // 即使已被 errorOccurred 标记为断开（m_open=false），句柄也可能仍处于打开状态，
    // 必须真正关闭，否则重连时会因端口被自己占用而一直打开失败。
    const bool wasOpen = m_open.exchange(false);
    m_readPaused.store(false);
    QMetaObject::invokeMethod(m_port, [this]() {
        if (m_port->isOpen()) {
            m_port->close();
        }
    }, Qt::BlockingQueuedConnection);
    if (wasOpen) {
        emit stateChanged(false, QStringLiteral("已断开"));
    }
    // 对齐 python SerialWorker.close：返回「线程/句柄都已停止」，供主窗口决定是否继续关闭
    return !m_port->isOpen();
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
    if (!inPortThread()) {
        qint64 written = -1;
        QMetaObject::invokeMethod(m_port, [this, data, timeoutMs, &written]() {
            written = writeSync(data, timeoutMs);
        }, Qt::BlockingQueuedConnection);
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
    if (inPortThread()) {
        operation(m_port);
        return true;
    }
    QMetaObject::invokeMethod(m_port, [this, &operation]() {
        operation(m_port);
    }, Qt::BlockingQueuedConnection);
    return true;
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
