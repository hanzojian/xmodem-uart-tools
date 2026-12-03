// XMODEM 异常路径验证：用脚本模拟对端接收方（不需要串口硬件）。
// 覆盖：正常 CRC 传输、首包 NAK 走校验和、单包重传、持续 NAK 达上限、
//       对端沉默超时、传输中途收到 CAN、用户中途取消、块号回绕（255 -> 0）。
// 用法: uart-tool-receive-tests.exe --xmodem-sim
#include "serialcontroller.h"
#include "xmodemsession.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>
#include <QThread>

#include <atomic>

namespace {

int g_pass = 0;
int g_fail = 0;

void checkCase(bool ok, const char *name, const QString &detail = QString())
{
    if (ok) {
        ++g_pass;
        qInfo("[xmodem] PASS %s", name);
        return;
    }
    ++g_fail;
    qCritical("[xmodem] FAIL %s  %s", name, detail.toUtf8().constData());
}

constexpr char Soh = 0x01;
constexpr char Stx = 0x02;
constexpr char Eot = 0x04;
constexpr char Ack = 0x06;
constexpr char Nak = 0x15;
constexpr char Can = 0x18;
constexpr char CrcRequest = 'C';

quint16 crc16(const QByteArray &data)
{
    quint16 crc = 0;
    for (const char byte : data) {
        crc ^= quint16(static_cast<unsigned char>(byte)) << 8;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000) ? quint16((crc << 1) ^ 0x1021) : quint16(crc << 1);
        }
    }
    return crc;
}

// 模拟设备：按脚本应答 SOH/STX 数据包与 EOT
struct Device {
    enum Handshake { Crc, Checksum, Silent };
    enum Failure { None, NakOnceAt, NakForever, CancelAt, EotNakOnce };

    Handshake handshake = Crc;
    Failure failure = None;
    int failBlock = 0;       // NakOnceAt / CancelAt 触发块号
    bool silentAfterHandshake = false;

    bool handshakeSent = false;
    int currentBlock = 1;    // 期望的下一个块号
    int packetsOk = 0;
    int naksSent = 0;
    int cancelsSent = 0;
    bool finished = false;
    QString error;

    QByteArray pollRead()
    {
        if (finished) {
            return {};
        }
        if (!handshakeSent) {
            if (handshake == Silent) {
                return {}; // 永远不说 C/NAK，触发握手超时
            }
            handshakeSent = true;
            return QByteArray(1, handshake == Crc ? CrcRequest : Nak);
        }
        return {};
    }

    QByteArray onWrite(const QByteArray &data)
    {
        if (finished) {
            return {};
        }
        if (data.size() == 1 && data.at(0) == static_cast<char>(Eot)) {
            if (failure == EotNakOnce && naksSent == 0) {
                ++naksSent;
                return QByteArray(1, Nak);
            }
            finished = true;
            return QByteArray(1, Ack);
        }
        if (data.size() == 1 && data.at(0) == static_cast<char>(Can)) {
            finished = true;
            return {};
        }
        if (data.size() < 3) {
            return {};
        }
        const char header = data.at(0);
        const int block = static_cast<unsigned char>(data.at(1));
        const int inverse = static_cast<unsigned char>(data.at(2));
        const int payloadSize = (header == Stx) ? 1024 : 128;
        if (header != Soh && header != Stx) {
            error = QStringLiteral("bad header 0x%1").arg(int(header), 0, 16);
            finished = true;
            return QByteArray(1, Can);
        }
        if ((block ^ inverse) != 0xff) {
            error = QStringLiteral("bad block header %1/%2").arg(block).arg(inverse);
            finished = true;
            return QByteArray(1, Can);
        }
        if (block != currentBlock) {
            error = QStringLiteral("unexpected block %1 (want %2)").arg(block).arg(currentBlock);
            finished = true;
            return QByteArray(1, Can);
        }
        const int expectedSize = 3 + payloadSize + ((handshake == Crc) ? 2 : 1);
        if (data.size() != expectedSize) {
            error = QStringLiteral("bad packet size %1 (want %2)")
                        .arg(data.size())
                        .arg(expectedSize);
            finished = true;
            return QByteArray(1, Can);
        }
        const QByteArray body = data.mid(3, payloadSize);
        if (handshake == Crc) {
            const quint16 sent = quint16((static_cast<unsigned char>(data.at(3 + payloadSize)) << 8)
                                         | static_cast<unsigned char>(data.at(4 + payloadSize)));
            if (sent != crc16(body)) {
                error = QStringLiteral("crc mismatch on block %1").arg(block);
                finished = true;
                return QByteArray(1, Can);
            }
        } else {
            unsigned char sum = 0;
            for (const char byte : body) {
                sum = static_cast<unsigned char>(sum + static_cast<unsigned char>(byte));
            }
            if (sum != static_cast<unsigned char>(data.at(3 + payloadSize))) {
                error = QStringLiteral("checksum mismatch on block %1").arg(block);
                finished = true;
                return QByteArray(1, Can);
            }
        }
        if (failure == CancelAt && block == failBlock) {
            finished = true;
            ++cancelsSent;
            return QByteArray(2, Can) + QByteArray(1, Can);
        }
        if (failure == NakOnceAt && block == failBlock) {
            failure = NakForever == failure ? failure : None; // 只 NAK 一次
            ++naksSent;
            return QByteArray(1, Nak);
        }
        if (failure == NakForever) {
            ++naksSent;
            return QByteArray(1, Nak);
        }
        ++packetsOk;
        currentBlock = (currentBlock + 1) & 0xff; // 与 xmodem 库一致：(seq+1) % 256，255 之后是 0
        return QByteArray(1, Ack);
    }
};

QString makeFirmware(QTemporaryDir &dir, int bytes)
{
    const QString path = QDir(dir.path()).filePath(QStringLiteral("firmware.bin"));
    QFile file(path);
    file.open(QIODevice::WriteOnly);
    QByteArray content;
    content.reserve(bytes);
    for (int index = 0; index < bytes; ++index) {
        content.append(char((index * 7 + 13) & 0xff));
    }
    file.write(content);
    file.close();
    return path;
}

struct Result {
    bool ok = false;
    QStringList logs;
    int percent = -1;
    qint64 elapsedMs = 0;
};

Result runTransfer(SerialController &serial, XmodemSession &session, Device &device,
                   const QString &filePath, int blockSize)
{
    Result result;
    QElapsedTimer timer;
    timer.start();
    // 注意：连接必须断开，否则下一轮脚本触发信号时会调用已销毁的 result
    const QMetaObject::Connection logConnection =
        QObject::connect(&session, &XmodemSession::logMessage, &session,
                         [&result](const QString &message) { result.logs.append(message); });
    const QMetaObject::Connection progressConnection =
        QObject::connect(&session, &XmodemSession::progressChanged, &session,
                         [&result](int percent, qint64, qint64) { result.percent = percent; });
    serial.setTestPeer([&device](const QByteArray &written) { return device.onWrite(written); },
                       [&device]() { return device.pollRead(); });
    result.ok = session.runXmodemForTest(filePath, blockSize);
    result.elapsedMs = timer.elapsed();
    serial.clearTestPeer();
    QObject::disconnect(logConnection);
    QObject::disconnect(progressConnection);
    return result;
}

} // namespace

int runXmodemTests()
{
    QTemporaryDir dir;
    if (!dir.isValid()) {
        qCritical("[xmodem] 临时目录创建失败");
        return 1;
    }
    SerialController serial;
    serial.setSimulatedOpenForTest(true);
    XmodemSession session(&serial);

    // 1) 正常 CRC 传输：5 块（128 字节）+ 尾巴
    {
        const int bytes = 128 * 4 + 37;
        const QString filePath = makeFirmware(dir, bytes);
        Device device;
        Device script;
        script.handshake = Device::Crc;
        const Result r = runTransfer(serial, session, script, filePath, 128);
        checkCase(r.ok && script.packetsOk == 5 && script.finished,
                  "CRC 正常传输 5 块", QStringLiteral("ok=%1 blocks=%2 err=%3")
                      .arg(r.ok).arg(script.packetsOk).arg(script.error));
        checkCase(r.percent == 100, "进度到 100%",
                  QString::number(r.percent));
        checkCase(r.elapsedMs < 5000, "传输耗时可接受",
                  QStringLiteral("%1ms").arg(r.elapsedMs));
    }

    // 2) 握手是 NAK → 走校验和模式
    {
        const int bytes = 128 * 2 + 10;
        const QString filePath = makeFirmware(dir, bytes);
        Device script;
        script.handshake = Device::Checksum;
        const Result r = runTransfer(serial, session, script, filePath, 128);
        const bool checksumLogged = r.logs.join(QLatin1Char('\n')).contains(
            QStringLiteral("校验和模式"));
        checkCase(r.ok && checksumLogged && script.packetsOk == 3,
                  "NAK 握手切换到校验和模式",
                  QStringLiteral("ok=%1 blocks=%2 logs=%3")
                      .arg(r.ok).arg(script.packetsOk).arg(r.logs.join(QLatin1Char('|'))));
    }

    // 3) 第 3 块被 NAK 一次 → 重传后成功
    {
        const int bytes = 128 * 5;
        const QString filePath = makeFirmware(dir, bytes);
        Device script;
        script.failure = Device::NakOnceAt;
        script.failBlock = 3;
        const Result r = runTransfer(serial, session, script, filePath, 128);
        checkCase(r.ok && script.naksSent == 1 && script.packetsOk == 5,
                  "单块 NAK 重传一次后成功",
                  QStringLiteral("ok=%1 naks=%2 blocks=%3")
                      .arg(r.ok).arg(script.naksSent).arg(script.packetsOk));
    }

    // 4) 持续 NAK → 达到重传上限后失败
    {
        const int bytes = 128 * 3;
        const QString filePath = makeFirmware(dir, bytes);
        Device script;
        script.failure = Device::NakForever;
        const Result r = runTransfer(serial, session, script, filePath, 128);
        checkCase(!r.ok, "持续 NAK 达上限后失败", QStringLiteral("ok=%1").arg(r.ok));
        checkCase(r.elapsedMs < 20000, "重传上限不会无限拉长",
                  QStringLiteral("%1ms").arg(r.elapsedMs));
    }

    // 5) 对端沉默 → 握手超时失败
    {
        const int bytes = 128;
        const QString filePath = makeFirmware(dir, bytes);
        Device script;
        script.handshake = Device::Silent;
        const Result r = runTransfer(serial, session, script, filePath, 128);
        checkCase(!r.ok, "对端沉默时握手超时失败", QStringLiteral("ok=%1").arg(r.ok));
        checkCase(r.logs.join(QLatin1Char('\n')).contains(QStringLiteral("未收到 C/NAK")),
                  "超时有明确日志",
                  r.logs.join(QLatin1Char('|')));
    }

    // 6) 传输中途收到 CAN → 立即失败
    {
        const int bytes = 128 * 4;
        const QString filePath = makeFirmware(dir, bytes);
        Device script;
        script.failure = Device::CancelAt;
        script.failBlock = 2;
        const Result r = runTransfer(serial, session, script, filePath, 128);
        checkCase(!r.ok && script.cancelsSent == 1,
                  "设备发 CAN 时传输失败",
                  QStringLiteral("ok=%1 cancels=%2").arg(r.ok).arg(script.cancelsSent));
    }

    // 7) 1024 字节块（STX）正常传输
    {
        const int bytes = 1024 * 3 + 256;
        const QString filePath = makeFirmware(dir, bytes);
        Device script;
        script.handshake = Device::Crc;
        const Result r = runTransfer(serial, session, script, filePath, 1024);
        checkCase(r.ok && script.packetsOk == 4, "1024 字节块（STX）传输",
                  QStringLiteral("ok=%1 blocks=%2 err=%3")
                      .arg(r.ok).arg(script.packetsOk).arg(script.error));
    }

    // 8) 块号回绕：300 个 128 字节块（超过 255）
    {
        const int bytes = 128 * 300;
        const QString filePath = makeFirmware(dir, bytes);
        Device script;
        script.handshake = Device::Crc;
        const Result r = runTransfer(serial, session, script, filePath, 128);
        checkCase(r.ok && script.packetsOk == 300, "块号 255->1 回绕正常",
                  QStringLiteral("ok=%1 blocks=%2 err=%3")
                      .arg(r.ok).arg(script.packetsOk).arg(script.error));
    }

    // 9) 传输中用户取消：另起线程跑传输，若干块后 stop()
    {
        const int bytes = 128 * 200;
        const QString filePath = makeFirmware(dir, bytes);
        Device script;
        script.handshake = Device::Crc;
        std::atomic_bool stopRequested{false};
        const auto stopConnection =
            QObject::connect(&session, &XmodemSession::progressChanged, &session,
                         [&](int percent, qint64, qint64) {
                             if (percent > 5 && !stopRequested.exchange(true)) {
                                 session.stop();
                             }
                         });
        serial.setTestPeer([&script](const QByteArray &written) { return script.onWrite(written); },
                           [&script]() { return script.pollRead(); });
        const bool ok = session.runXmodemForTest(filePath, 128);
        QObject::disconnect(stopConnection);
        serial.clearTestPeer();
        checkCase(!ok && stopRequested.load(), "中途 stop() 能中断传输",
                  QStringLiteral("ok=%1 stopped=%2").arg(ok).arg(int(stopRequested.load())));
    }

    // 10) 设备已自行进入 XMODEM 接收态：「开始传输文件」路径只传文件、不发地址命令
    {
        const int bytes = 1024 * 2 + 100;
        const QString filePath = makeFirmware(dir, bytes);
        Device script;
        script.handshake = Device::Crc;
        QByteArray firstWrite;
        bool sawTextCommand = false;
        bool sawEot = false;
        int packetWrites = 0;
        QByteArray postEotWrites;
        serial.setTestPeer(
            [&](const QByteArray &written) {
                if (firstWrite.isEmpty()) {
                    firstWrite = written;
                }
                if (written.startsWith("x ")) {
                    sawTextCommand = true;
                }
                if (written.startsWith(Stx)) {
                    ++packetWrites;
                }
                if (sawEot) {
                    postEotWrites.append(written);
                }
                if (written == QByteArray(1, Eot)) {
                    sawEot = true;
                }
                return script.onWrite(written);
            },
            [&]() {
                if (script.pollRead().isEmpty()) return QByteArray();
                return QByteArray("Receiving XModem\r\nCCC");
            });
        bool finished = false;
        bool ok = false;
        const QMetaObject::Connection finishedConnection =
            QObject::connect(&session, &XmodemSession::burnFinished, &session,
                             [&](bool success, const QString &) {
                                 finished = true;
                                 ok = success;
                             });
        const bool started = session.startTransferOnly(filePath, 1024, QByteArray("g 8000000"));
        QElapsedTimer wait;
        wait.start();
        while (!finished && wait.elapsed() < 20000) {
            QApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(5);
        }
        if (started && !finished) {
            qFatal("Transfer-only worker timed out before simulator teardown");
        }
        QObject::disconnect(finishedConnection);
        serial.clearTestPeer();
        checkCase(sawEot && postEotWrites == QByteArray("g 8000000\r\n"),
                  "仅传输模式传完后发送运行命令 g 地址", postEotWrites.toHex());
        checkCase(started && finished && ok && script.packetsOk == 3
                      && packetWrites == 3 && !sawTextCommand,
                  "仅传输模式不发地址命令且传输成功",
                  QStringLiteral("started=%1 finished=%2 ok=%3 blocks=%4 textCmd=%5 err=%6")
                      .arg(started).arg(finished).arg(ok).arg(script.packetsOk)
                      .arg(int(sawTextCommand)).arg(script.error));
        checkCase(!firstWrite.isEmpty() && firstWrite.at(0) == static_cast<char>(Stx),
                  "仅传输模式首个写出的是 XMODEM 数据包",
                  QStringLiteral("first='%1'").arg(QString(firstWrite.left(8).toHex())));
    }
    qInfo("[xmodem] done: pass=%d fail=%d", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
