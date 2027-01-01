#include <QApplication>
#include <QAbstractItemView>
#include <QCheckBox>
#include <QElapsedTimer>
#include <QComboBox>
#include <QEvent>
#include <QEventLoop>
#include <QFile>
#include <QDir>
#include <QFont>
#include <QFontDatabase>
#include <QGlyphRun>
#include <QRawFont>
#include <QTextLayout>
#include <QSpinBox>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QProxyStyle>
#include <QPushButton>
#include <QScreen>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QTextBlock>
#include <QStyleFactory>
#include <QStyleOptionButton>
#include <QLineEdit>
#include <QLabel>
#include <QDialog>
#include <QMenu>
#include <QMessageBox>
#include <QTimer>
#include <QToolButton>
#include <QTextStream>
#include <QFontMetrics>
#include <QMargins>
#include <QAbstractButton>
#include <QClipboard>
#include <QKeyEvent>

#include <cstdio>
#include <algorithm>
#include <atomic>
#include <thread>

#include "diagnostics.h"
#include "mainwindow.h"
#include "serialcontroller.h"
#include "startuptiming.h"
#include "terminalview.h"
#include "xmodemsession.h"

#ifdef Q_OS_WIN
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#endif

namespace {

// 统计原生窗口重建事件：置顶切换若走 Qt setWindowFlag 会销毁并重建窗口（即闪屏根源）
class WindowRecreateWatcher final : public QObject
{
public:
    int winIdChanges = 0;
    int hides = 0;
    int shows = 0;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        switch (event->type()) {
        case QEvent::WinIdChange: ++winIdChanges; break;
        case QEvent::Hide: ++hides; break;
        case QEvent::Show: ++shows; break;
        default: break;
        }
        return QObject::eventFilter(watched, event);
    }
};

class FastTooltipStyle final : public QProxyStyle
{
public:
    explicit FastTooltipStyle(QStyle *baseStyle)
        : QProxyStyle(baseStyle)
    {
    }

    int styleHint(StyleHint hint, const QStyleOption *option = nullptr,
                  const QWidget *widget = nullptr,
                  QStyleHintReturn *returnData = nullptr) const override
    {
        if (hint == QStyle::SH_ToolTip_WakeUpDelay) {
            return 120;
        }
        return QProxyStyle::styleHint(hint, option, widget, returnData);
    }
};

int runSerialLoopbackTest(const QString &portName, qint32 baudRate, qsizetype byteCount)
{
    MainWindow window;
    SerialController *serial = window.findChild<SerialController *>();
    if (serial == nullptr) {
        std::fprintf(stderr, "[serial-loopback] SerialController not found\n");
        return 2;
    }
    if (QPushButton *autoSave = window.findChild<QPushButton *>(QStringLiteral("autoSaveButton"))) {
        const QSignalBlocker blocker(autoSave);
        autoSave->setChecked(false);
    }
    QComboBox *portCombo = window.findChild<QComboBox *>(QStringLiteral("portCombo"));
    QComboBox *baudCombo = window.findChild<QComboBox *>(QStringLiteral("baudCombo"));
    QElapsedTimer portWait;
    portWait.start();
    while (portCombo != nullptr && portCombo->findData(portName) < 0 && portWait.elapsed() < 1200) {
        QApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    const int portIndex = portCombo != nullptr ? portCombo->findData(portName) : -1;
    if (portCombo == nullptr || baudCombo == nullptr || portIndex < 0) {
        std::fprintf(stderr, "[serial-loopback] requested port is not listed in the UI\n");
        return 2;
    }
    portCombo->setCurrentIndex(portIndex);
    baudCombo->setCurrentText(QString::number(baudRate));
    if (baudCombo->currentText().trimmed() != QString::number(baudRate)) {
        std::fprintf(stderr, "[serial-loopback] requested baud rate is not available in the UI\n");
        return 2;
    }
    if (QWidget *serialPanel = window.findChild<QWidget *>(QStringLiteral("serialPanel"))) {
        serialPanel->setEnabled(false);
    }
    window.show();
    QApplication::processEvents();
    QEventLoop startupLoop;
    QTimer::singleShot(250, &startupLoop, &QEventLoop::quit);
    startupLoop.exec();

    if (!serial->open(portName, baudRate, 8, "N", "1")) {
        std::fprintf(stderr, "[serial-loopback] unable to open %s\n",
                     portName.toUtf8().constData());
        return 3;
    }
    if (!serial->resetInputBuffer()) {
        std::fprintf(stderr, "[serial-loopback] unable to clear input buffer\n");
        serial->close();
        return 4;
    }

    QByteArray payload;
    payload.reserve(byteCount);
    for (qsizetype lineNumber = 0; lineNumber < byteCount / 128; ++lineNumber) {
        QByteArray line(126, 'A');
        for (int index = 0; index < 126; ++index) {
            line[index] = char('A' + ((lineNumber + index) % 26));
        }
        line.append("\r\n", 2);
        payload.append(line);
    }

    QByteArray received;
    received.reserve(payload.size());
    std::atomic_bool cancelSender{false};
    std::atomic_bool senderDone{false};
    std::atomic_bool writeFailed{false};
    std::atomic<qint64> sentBytes{0};
    bool overflow = false;
    bool timedOut = false;
    bool settlePending = false;
    bool testFinished = false;
    quint64 droppedBytes = 0;
    quint64 receiveBatches = 0;
    qint64 portBytesWritten = 0;
    QString portError;
    QString writeError;
    QEventLoop loop;

    QObject::connect(serial, &SerialController::received, &window,
                     [&received, &receiveBatches](const QByteArray &data) {
        received.append(data);
        ++receiveBatches;
    });
    QObject::connect(serial, &SerialController::receiveOverflow, &window,
                     [&overflow, &droppedBytes](quint64 count) {
        overflow = true;
        droppedBytes += count;
    });
    QObject::connect(serial, &SerialController::bytesWritten, &window,
                     [&portBytesWritten](qint64 count) { portBytesWritten += count; });
    QObject::connect(serial, &SerialController::stateChanged, &window,
                     [&loop, &cancelSender, &portError, &testFinished, serial, &portName]
                     (bool open, const QString &message) {
        const QString activePort = serial->settings().portName;
        std::fprintf(stderr, "[serial-loopback-state] open=%d message=%s\n",
                     int(open), (activePort + QStringLiteral(": ") + message).toUtf8().constData());
        if (testFinished) {
            return;
        }
        if (open && activePort.compare(portName, Qt::CaseInsensitive) != 0) {
            portError = QStringLiteral("unexpected port opened: %1").arg(activePort);
            cancelSender.store(true);
            loop.quit();
        } else if (!open) {
            portError = message == QStringLiteral("已断开")
                ? QStringLiteral("串口在压测期间意外关闭") : message;
            cancelSender.store(true);
            loop.quit();
        }
    });

    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, &loop, [&]() {
        timedOut = true;
        cancelSender.store(true);
        loop.quit();
    });
    QTimer progress;
    progress.setInterval(20);
    QObject::connect(&progress, &QTimer::timeout, &loop, [&]() {
        if (writeFailed.load() || overflow || !portError.isEmpty()) {
            cancelSender.store(true);
            loop.quit();
            return;
        }
        if (senderDone.load() && received.size() >= payload.size() && !settlePending) {
            settlePending = true;
            QTimer::singleShot(200, &loop, &QEventLoop::quit);
        }
    });

    QElapsedTimer elapsed;
    elapsed.start();
    std::thread sender;
    QTimer::singleShot(0, &loop, [&]() {
        sender = std::thread([&]() {
            constexpr qsizetype WriteChunkBytes = 32;
            qsizetype offset = 0;
            while (offset < payload.size() && !cancelSender.load()) {
                const qsizetype chunkSize = qMin(WriteChunkBytes, payload.size() - offset);
                const QByteArray chunk = payload.mid(offset, chunkSize);
                qsizetype chunkOffset = 0;
                while (chunkOffset < chunk.size() && !cancelSender.load()) {
                    const qint64 written = serial->writeSync(chunk.mid(chunkOffset), 1000);
                    if (written < 0) {
                        if (!serial->executeExclusive([&writeError](QSerialPort *port) {
                                writeError = port->errorString();
                            })) {
                            writeError = QStringLiteral("serial port is no longer open");
                        }
                        writeFailed.store(true);
                        break;
                    }
                    if (written == 0) {
                        std::this_thread::yield();
                        continue;
                    }
                    chunkOffset += written;
                    sentBytes.fetch_add(written);
                }
                offset += chunkOffset;
                if (chunkOffset != chunk.size()) {
                    break;
                }
            }
            senderDone.store(true);
        });
    });
    const qint64 estimatedTransmissionMs =
        (qint64(byteCount) * 10000 + baudRate - 1) / baudRate;
    const int timeoutMs = int(qBound(qint64(5000), estimatedTransmissionMs * 3 + 5000,
                                     qint64(180000)));
    timeout.start(timeoutMs);
    progress.start();
    loop.exec();
    cancelSender.store(true);
    timeout.stop();
    progress.stop();
    if (sender.joinable()) {
        sender.join();
    }
    testFinished = true;
    serial->close();

    const qint64 elapsedMs = elapsed.elapsed();
    const bool passed = !timedOut && !writeFailed.load() && !overflow
        && portError.isEmpty() && received == payload;
    const QByteArray portErrorUtf8 = portError.toUtf8();
    const QByteArray writeErrorUtf8 = writeError.toUtf8();
    std::fprintf(stderr,
                 "[serial-loopback] port=%s baud=%d accepted=%lld written=%lld"
                 " received=%lld batches=%llu dropped=%llu elapsed=%lldms"
                 " senderDone=%d timedOut=%d writeFailed=%d portError=%s writeError=%s result=%s\n",
                 portName.toUtf8().constData(), baudRate,
                 static_cast<long long>(sentBytes.load()),
                 static_cast<long long>(portBytesWritten),
                 static_cast<long long>(received.size()),
                 static_cast<unsigned long long>(receiveBatches),
                 static_cast<unsigned long long>(droppedBytes),
                 static_cast<long long>(elapsedMs), int(senderDone.load()), int(timedOut),
                 int(writeFailed.load()), portErrorUtf8.constData(), writeErrorUtf8.constData(),
                 passed ? "PASS" : "FAIL");
    window.close();
    return passed ? 0 : 5;
}

}

#ifdef Q_OS_WIN
namespace {

// 对齐 easycom main.py：任务栏图标分组使用显式 AppUserModelID；
// 启动时加载并激活一次英文（US）键盘布局，避免中文输入法直接进入串口命令输入框。
void applyWindowsStartupDefaults()
{
    SetCurrentProcessExplicitAppUserModelID(L"XMODEM UART Tools");
    const HKL englishLayout = LoadKeyboardLayoutW(L"00000409", KLF_ACTIVATE);
    if (englishLayout != nullptr) {
        ActivateKeyboardLayout(englishLayout, 0);
    }
}

} // namespace
#endif

int main(int argc, char *argv[])
{
    StartupTiming::begin();
#ifdef Q_OS_WIN
    applyWindowsStartupDefaults();
#endif
    QApplication application(argc, argv);
    StartupTiming::mark("qapplication_ready");
    QApplication::setApplicationName("XMODEM UART Tools");
    // 对齐 python main.py：启动即开启诊断日志（auto-gen/diagnostics/runtime.log），
    // 只记录启动/退出、连接状态、串口异常、接收积压等关键事件，不记录收发载荷。
    Diagnostics::initialize(QDir(QCoreApplication::applicationDirPath())
                                .filePath(QStringLiteral("auto-gen/diagnostics")));
    Diagnostics::event(QStringLiteral("INFO"),
                       QStringLiteral("启动 v%1; Qt=%2")
                           .arg(QStringLiteral(APP_VERSION), QString::fromLatin1(qVersion())));
    StartupTiming::mark("diagnostics_ready");
    QApplication::setStyle(new FastTooltipStyle(QStyleFactory::create("Fusion")));
    StartupTiming::mark("style_ready");
    const QStringList arguments = application.arguments();
    const int loopbackTestIndex = arguments.indexOf("--serial-loopback-test");
    if (loopbackTestIndex >= 0) {
        if (loopbackTestIndex + 1 >= arguments.size()) {
            std::fprintf(stderr,
                         "Usage: uart-tool-cpp --serial-loopback-test COMx [baud] [bytes]\n");
            return 2;
        }
        const QString portName = arguments.at(loopbackTestIndex + 1);
        qint32 baudRate = 921600;
        qsizetype byteCount = 2 * 1024 * 1024;
        if (loopbackTestIndex + 2 < arguments.size()) {
            bool baudOk = false;
            baudRate = arguments.at(loopbackTestIndex + 2).toInt(&baudOk);
            if (!baudOk || baudRate <= 0) {
                std::fprintf(stderr, "Invalid loopback baud rate\n");
                return 2;
            }
        }
        if (loopbackTestIndex + 3 < arguments.size()) {
            bool byteCountOk = false;
            const qlonglong requestedBytes =
                arguments.at(loopbackTestIndex + 3).toLongLong(&byteCountOk);
            if (!byteCountOk || requestedBytes < 128
                || requestedBytes > 16LL * 1024 * 1024 || requestedBytes % 128 != 0) {
                std::fprintf(stderr,
                             "Invalid byte count (expected a multiple of 128, up to 16 MiB)\n");
                return 2;
            }
            byteCount = qsizetype(requestedBytes);
        }
        return runSerialLoopbackTest(portName, baudRate, byteCount);
    }

    const int hardwareTestIndex = arguments.indexOf("--xmodem-hardware-test");
    if (hardwareTestIndex >= 0 && hardwareTestIndex + 5 < arguments.size()) {
        bool baudOk = false;
        bool addressOk = false;
        bool eraseOk = false;
        const QString portName = arguments.at(hardwareTestIndex + 1);
        const qint32 baudRate = arguments.at(hardwareTestIndex + 2).toInt(&baudOk);
        const QString filePath = arguments.at(hardwareTestIndex + 3);
        const quint32 startAddress = arguments.at(hardwareTestIndex + 4).toUInt(&addressOk, 0);
        const quint32 eraseLength = arguments.at(hardwareTestIndex + 5).toUInt(&eraseOk, 0);
        // 可选第 7 个参数：块大小（128 或 1024），默认与界面一致使用 1K
        int blockSize = 1024;
        if (hardwareTestIndex + 6 < arguments.size()) {
            blockSize = arguments.at(hardwareTestIndex + 6).toInt();
            if (blockSize != 128 && blockSize != 1024) {
                qCritical() << "Invalid block size (expected 128 or 1024):" << blockSize;
                return 2;
            }
        }
        if (!baudOk || !addressOk || !eraseOk) {
            qCritical() << "Invalid hardware test arguments";
            return 2;
        }
        SerialController controller;
        if (!controller.open(portName, baudRate, 8, "N", "1")) {
            qCritical() << "Unable to open" << portName;
            return 3;
        }
        XmodemSession session(&controller);
        QEventLoop loop;
        QElapsedTimer elapsed;
        int exitCode = 4;
        QFile hardwareLog(QCoreApplication::applicationDirPath() + "/xmodem-hardware-test.log");
        hardwareLog.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate);
        QTextStream hardwareLogStream(&hardwareLog);
        hardwareLogStream.setEncoding(QStringConverter::Utf8);
        QObject::connect(&session, &XmodemSession::logMessage,
                         [&hardwareLogStream](const QString &message) {
            hardwareLogStream << message << '\n';
            hardwareLogStream.flush();
        });
        QObject::connect(&session, &XmodemSession::progressChanged,
                         [&hardwareLogStream](int percent, qint64 sent, qint64 total) {
            hardwareLogStream << QStringLiteral("[PROGRESS] %1% %2/%3").arg(percent).arg(sent).arg(total) << '\n';
            hardwareLogStream.flush();
        });
        QObject::connect(&session, &XmodemSession::burnFinished,
                         [&loop, &elapsed, &exitCode, &hardwareLogStream](bool ok, const QString &message) {
            hardwareLogStream << QStringLiteral("[RESULT] %1 elapsed=%2s %3")
                                     .arg(ok ? "OK" : "FAIL")
                                     .arg(elapsed.elapsed() / 1000.0, 0, 'f', 3)
                                     .arg(message) << '\n';
            hardwareLogStream.flush();
            exitCode = ok ? 0 : 5;
            loop.quit();
        });
        elapsed.start();
        if (!session.startBurn(filePath, startAddress, eraseLength, blockSize)) {
            qCritical() << "Unable to start hardware XMODEM test";
            return 4;
        }
        loop.exec();
        controller.close();
        return exitCode;
    }

    StartupTiming::mark("before_mainwindow");
    MainWindow window;
    StartupTiming::mark("after_mainwindow");
    window.show();
    StartupTiming::mark("window_shown");
    QTimer::singleShot(0, &window, []() { StartupTiming::mark("first_event_loop_turn"); });
    QTimer::singleShot(50, &window, []() { StartupTiming::mark("after_50ms"); });
    QTimer::singleShot(150, &window, []() {
        StartupTiming::mark("after_150ms");
        StartupTiming::flush();
    });

    // 对齐 python main.py 的 check_diagnostics：写盘失败只提示一次，串口仍可使用
    {
        auto *diagnosticTimer = new QTimer(&window);
        diagnosticTimer->setInterval(1000);
        QObject::connect(diagnosticTimer, &QTimer::timeout, &window, [&window]() {
            const QString failure = Diagnostics::takeFailure();
            if (!failure.isEmpty()) {
                QMessageBox::warning(&window, QStringLiteral("诊断日志不可用"),
                                     QStringLiteral("无法写入诊断日志，串口仍可使用。\n%1")
                                         .arg(failure));
            }
        });
        diagnosticTimer->start();
    }

    const int screenshotIndex = arguments.indexOf("--screenshot");
    if (arguments.contains("--ui-self-test")) {
        QTimer::singleShot(0, &application, [&application, &window]() {
            auto *receiveView = window.findChild<QPlainTextEdit *>("receiveView");
            auto *searchButton = window.findChild<QPushButton *>("searchButton");
            auto *searchInput = window.findChild<QLineEdit *>("searchInput");
            auto *searchCount = window.findChild<QLabel *>("searchCountLabel");
            auto *logStatus = window.findChild<QLabel *>("logStatusLabel");
            auto *autoSaveButton = window.findChild<QPushButton *>("autoSaveButton");
            auto *xmodemButton = window.findChild<QPushButton *>("xmodemButton");
            if (!receiveView || !searchButton || !searchInput || !searchCount
                || !logStatus || !autoSaveButton || !xmodemButton) {
                application.exit(2);
                return;
            }
            receiveView->setPlainText("alpha error\nbeta\ngamma ERROR");
            searchButton->click();
            searchInput->setText("error");
            {
                QEventLoop searchLoop;
                QTimer::singleShot(150, &searchLoop, &QEventLoop::quit);
                searchLoop.exec();
            }
            // 回归防护：标题栏置顶按钮必须是 📌 图标按钮（原为「置顶」文字），且位于最小化按钮左侧
            auto *pinButton = window.findChild<QPushButton *>("windowPinButton");
            auto *minButton = window.findChild<QPushButton *>("windowMinButton");
            const bool pinOk = pinButton != nullptr && !pinButton->icon().isNull()
                && pinButton->text().isEmpty() && minButton != nullptr
                && pinButton->mapTo(&window, QPoint(0, 0)).x() < minButton->mapTo(&window, QPoint(0, 0)).x();
            // 回归防护：切换置顶不得重建原生窗口（曾用 setWindowFlag + show 导致闪屏卡顿）
            bool pinToggleOk = pinButton != nullptr;
            if (pinToggleOk) {
                const auto isTopmost = [](QWidget *widget) {
#ifdef Q_OS_WIN
                    const LONG_PTR exStyle = ::GetWindowLongPtrW(
                        reinterpret_cast<HWND>(widget->winId()), GWL_EXSTYLE);
                    return (exStyle & WS_EX_TOPMOST) != 0;
#else
                    return widget->windowFlags().testFlag(Qt::WindowStaysOnTopHint);
#endif
                };
                // 启动时按配置恢复的置顶状态同样必须与真实 WS_EX_TOPMOST 位一致
                const bool startupPinOk = isTopmost(&window) == pinButton->isChecked();
                WindowRecreateWatcher watcher;
                window.installEventFilter(&watcher);
                // 预热一次：首次切换还包含窗口首次置顶的重绘和配置首次落盘等一次性开销，
                // 只测稳态开销才反映用户连续点击时的体感。
                pinButton->click();
                QApplication::processEvents();
                pinButton->click();
                QApplication::processEvents();
                QElapsedTimer pinTimer;
                pinTimer.start();
                pinButton->click();
                QApplication::processEvents();
                const qint64 pinOnMs = pinTimer.elapsed();
                const bool checkedOn = pinButton->isChecked();
                const bool topmostOn = isTopmost(&window);
                pinButton->click();
                QApplication::processEvents();
                const bool checkedOff = pinButton->isChecked();
                const qint64 pinOffMs = pinTimer.elapsed() - pinOnMs;
                const bool topmostOff = isTopmost(&window);
                window.removeEventFilter(&watcher);
                // 勾选态必须与真实 WS_EX_TOPMOST 一致，且全程不得出现窗口重建事件
                pinToggleOk = startupPinOk && topmostOn == checkedOn && topmostOff == checkedOff
                    && watcher.winIdChanges == 0 && watcher.hides == 0 && watcher.shows == 0;
                std::fprintf(stderr,
                    "[selftest] pinToggleOk=%d checked=%d/%d topmost=%d/%d recreate=%d/%d/%d"
                    " onMs=%lld offMs=%lld startupPin=%d\n",
                    int(pinToggleOk), int(checkedOn), int(checkedOff), int(topmostOn),
                    int(topmostOff), watcher.winIdChanges, watcher.hides, watcher.shows,
                    static_cast<long long>(pinOnMs), static_cast<long long>(pinOffMs),
                    int(startupPinOk));
                std::fflush(stderr);
            }
            bool passed = receiveView->extraSelections().size() == 2
                && searchCount->text() == QStringLiteral("[-/2]")
                && window.findChild<QWidget *>("windowTitleBar") != nullptr
                && window.findChild<QAbstractButton *>("windowSettingsButton") != nullptr
                && pinOk
                && pinToggleOk
                && bool(window.windowFlags() & Qt::FramelessWindowHint)
                && application.style()->styleHint(QStyle::SH_ToolTip_WakeUpDelay) <= 120;
            // 回归防护：下拉框必须画出向下箭头。曾把 QComboBox::drop-down 覆盖为仅设边框/宽度、
            // 却不提供 down-arrow 图像，导致 Qt 不再绘制默认箭头（用户反馈「没有向下的提示」）。
            // 箭头笔画用文字色（亮），drop-down 区背景暗，故按亮度阈值统计笔画像素。
            {
                const auto arrowPixels = [](QComboBox *combo) {
                    if (combo == nullptr) {
                        return -1;
                    }
                    const QImage image = combo->grab().toImage();
                    if (image.isNull()) {
                        return -1;
                    }
                    int count = 0;
                    for (int y = 3; y < image.height() - 3; ++y) {
                        for (int x = qMax(0, image.width() - 26); x < image.width() - 2; ++x) {
                            const QColor px = image.pixelColor(x, y);
                            const int luminance = qRound(0.299 * px.red() + 0.587 * px.green()
                                                         + 0.114 * px.blue());
                            if (luminance >= 140) {
                                ++count;
                            }
                        }
                    }
                    return count;
                };
                const int portArrow = arrowPixels(window.findChild<QComboBox *>("portCombo"));
                const int baudArrow = arrowPixels(window.findChild<QComboBox *>("baudCombo"));
                const bool comboArrowOk = portArrow >= 5 && baudArrow >= 5;
                std::fprintf(stderr, "[selftest] comboArrowOk=%d portArrow=%d baudArrow=%d\n",
                             int(comboArrowOk), portArrow, baudArrow);
                std::fflush(stderr);
                passed = passed && comboArrowOk;
            }
            auto *terminalView = qobject_cast<TerminalView *>(receiveView);
            if (terminalView) {
                terminalView->resetTerminal();
                terminalView->appendTerminalText("ready\rbusy\n\x1b[31mERROR\x1b[0m");
                passed = passed
                    && terminalView->toPlainText().contains("busy")
                    && terminalView->toPlainText().contains("ERROR")
                    && !terminalView->toPlainText().contains(QChar(0x1b));
            } else {
                passed = false;
            }
            // 回归防护：「打开串口」未连接时不得是绿色，绿色只代表已连接
            auto *openButton = window.findChild<QPushButton *>("connectButton");
            if (openButton != nullptr) {
                const auto greenRatio = [](const QImage &image) {
                    if (image.isNull()) {
                        return 1.0;
                    }
                    int green = 0;
                    for (int y = 0; y < image.height(); ++y) {
                        for (int x = 0; x < image.width(); ++x) {
                            const QColor px = image.pixelColor(x, y);
                            if (px.green() - qMax(px.red(), px.blue()) > 20) {
                                ++green;
                            }
                        }
                    }
                    return double(green) / double(image.width() * image.height());
                };
                openButton->setChecked(false);
                QApplication::processEvents();
                const double idleGreen = greenRatio(openButton->grab().toImage());
                openButton->setChecked(true);
                QApplication::processEvents();
                const double checkedGreen = greenRatio(openButton->grab().toImage());
                openButton->setChecked(false);
                QApplication::processEvents();
                std::fprintf(stderr, "[selftest] connectButton idleGreen=%.3f checkedGreen=%.3f\n",
                             idleGreen, checkedGreen);
                std::fflush(stderr);
                passed = passed && idleGreen < 0.05 && checkedGreen > 0.3;
            } else {
                passed = false;
            }
            // 回归防护：发送区「追加 CRLF」等按钮必须使用 emoji 图标（原为 ↵ 文本，字体回退后渲染异常）
            bool crlfIconOk = false;
            bool reconnectCheckOk = false;
            QPushButton *reconnectButton = nullptr;
            QPushButton *echoButton = nullptr;
            QPushButton *expandButton = nullptr;
            QPushButton *dtrButton = nullptr;
            QPushButton *rtsButton = nullptr;
            for (QPushButton *button : window.findChildren<QPushButton *>()) {
                const QString label = button->text();
                if (button->toolTip() == QStringLiteral("追加 CRLF")) {
                    crlfIconOk = !button->icon().isNull();
                } else if (label == QStringLiteral("自动重连")) {
                    reconnectButton = button;
                } else if (label == QStringLiteral("发送回显")) {
                    echoButton = button;
                } else if (label == QStringLiteral("DTR")) {
                    dtrButton = button;
                } else if (label == QStringLiteral("RTS")) {
                    rtsButton = button;
                }
            }
            // 展开按钮已改为 PNG 图标按钮（文本为空），按 objectName 查找
            expandButton = window.findChild<QPushButton *>(QStringLiteral("expandButton"));
            // 高级参数行默认折叠，需先展开才能测量真实几何尺寸
            if (expandButton != nullptr) {
                expandButton->setChecked(true);
                QApplication::processEvents();
            }
            reconnectCheckOk = reconnectButton != nullptr && reconnectButton->isCheckable()
                && reconnectButton->height() == 28;
            if (reconnectButton != nullptr) {
                QWidget *panel = reconnectButton->parentWidget();
                std::fprintf(stderr,
                    "[selftest] debug h=%d minH=%d maxH=%d hint=%d panelH=%d panelVisible=%d\n",
                    reconnectButton->height(), reconnectButton->minimumHeight(),
                    reconnectButton->maximumHeight(), reconnectButton->sizeHint().height(),
                    panel != nullptr ? panel->height() : -1,
                    int(panel != nullptr && panel->isVisible()));
            }
            const int toggleWidth = reconnectButton != nullptr ? reconnectButton->width() : -1;
            const bool widthsOk = echoButton != nullptr && dtrButton != nullptr && rtsButton != nullptr
                && toggleWidth > 0
                && echoButton->width() == toggleWidth
                && openButton->width() == toggleWidth
                && toggleWidth == dtrButton->width() + 6 + rtsButton->width();
            if (expandButton != nullptr) {
                expandButton->setChecked(false);
                QApplication::processEvents();
            }
            std::fprintf(stderr, "[selftest] crlfIcon=%d reconnectButton=%d widthsOk=%d toggleWidth=%d\n",
                         int(crlfIconOk), int(reconnectCheckOk), int(widthsOk), toggleWidth);
            std::fflush(stderr);
            passed = passed && crlfIconOk && reconnectCheckOk && widthsOk;
            // 回归防护：标题栏「设置」菜单结构需与 python 版 _build_menus 一致
            {
                auto *settingsButton = qobject_cast<QToolButton *>(
                    window.findChild<QWidget *>("windowSettingsButton"));
                // 回归防护：QToolButton 靠内部 pressed 连接弹出菜单（Qt 源码
                // QToolButtonPrivate::init/onButtonPressed）。若对按钮整体 disconnect
                // （曾出现在 WindowTitleBar::setMenuForButton 里），按下将毫无反应。
                const bool menuSignalOk = settingsButton != nullptr
                    && settingsButton->popupMode() == QToolButton::InstantPopup
                    && settingsButton->menu() != nullptr;
                QStringList topLevel;
                QStringList subMenus;
                if (settingsButton != nullptr && settingsButton->menu() != nullptr) {
                    for (QAction *action : settingsButton->menu()->actions()) {
                        if (action->isSeparator()) {
                            topLevel.append(QStringLiteral("---"));
                        } else if (action->menu() != nullptr) {
                            topLevel.append(action->text());
                            QStringList children;
                            for (QAction *child : action->menu()->actions()) {
                                children.append(child->text());
                            }
                            subMenus.append(children.join(QLatin1Char('|')));
                        } else {
                            topLevel.append(action->text());
                        }
                    }
                }
                const QStringList expectedTop{
                    QStringLiteral("自动保存日志…"), QStringLiteral("字体大小…"),
                    QStringLiteral("缓冲区大小…"), QStringLiteral("时间戳配置…"),
                    QStringLiteral("关键字配置…"),
                    QStringLiteral("接收编码"), QStringLiteral("发送编码"),
                    QStringLiteral("发送换行符"), QStringLiteral("接收区滚动"),
                    QStringLiteral("屏幕常亮"), QStringLiteral("---"),
                    QStringLiteral("恢复默认…"),
                };
                // 标记符 ● / ○ 与子菜单项必须与 python 版逐项一致。
                // 这里只校验「选项集合 + 每项菜单恰好一个选中标记」，
                // 不绑定当前选中项：用户改过编码/换行符后自检不应误报。
                const auto markedCount = [](const QString &list) {
                    return list.count(QStringLiteral("●"));
                };
                const auto optionsEqual = [](const QString &list, const QStringList &expected) {
                    QStringList stripped;
                    for (const QString &item : list.split(QLatin1Char('|'))) {
                        QString name = item;
                        name.remove(QStringLiteral("● "));
                        name.remove(QStringLiteral("○ "));
                        stripped.append(name);
                    }
                    return stripped == expected;
                };
                const bool markersOk = subMenus.size() == 5
                    && markedCount(subMenus.at(0)) == 1
                    && markedCount(subMenus.at(1)) == 1
                    && markedCount(subMenus.at(2)) == 1
                    && markedCount(subMenus.at(3)) == 1
                    && markedCount(subMenus.at(4)) == 1
                    && optionsEqual(subMenus.at(0), {QStringLiteral("UTF-8"), QStringLiteral("GBK")})
                    && optionsEqual(subMenus.at(1), {QStringLiteral("UTF-8"), QStringLiteral("GBK")})
                    && optionsEqual(subMenus.at(2), {QStringLiteral("\\r\\n"), QStringLiteral("\\r"),
                                                    QStringLiteral("\\n")})
                    && optionsEqual(subMenus.at(3), {QStringLiteral("手动模式"),
                                                    QStringLiteral("半自动模式")})
                    && optionsEqual(subMenus.at(4), {QStringLiteral("关闭"), QStringLiteral("开启")});
                const bool menuOk = topLevel == expectedTop && markersOk && menuSignalOk;
                std::fprintf(stderr, "[selftest] menuOk=%d markersOk=%d popupWired=%d top='%s'\n",
                             int(menuOk), int(markersOk), int(menuSignalOk),
                             topLevel.join(QStringLiteral(", ")).toUtf8().constData());
                for (const QString &sub : subMenus) {
                    std::fprintf(stderr, "[selftest]   sub='%s'\n", sub.toUtf8().constData());
                }
                std::fflush(stderr);
                passed = passed && menuOk;
            }
            // 回归防护：检索栏需含 上一条/下一条/清除历史/区分大小写/全字匹配/正则表达式
            {
                QStringList searchTips;
                for (QPushButton *button : window.findChildren<QPushButton *>()) {
                    const QString tip = button->toolTip();
                    if (tip == QStringLiteral("上一条匹配") || tip == QStringLiteral("下一条匹配")
                        || tip == QStringLiteral("双击清空检索历史") || tip == QStringLiteral("区分大小写")
                        || tip == QStringLiteral("全字匹配") || tip == QStringLiteral("正则表达式")) {
                        searchTips.append(tip);
                    }
                }
                searchTips.sort();
                QStringList expectedSearch{
                    QStringLiteral("上一条匹配"), QStringLiteral("下一条匹配"),
                    QStringLiteral("全字匹配"), QStringLiteral("区分大小写"),
                    QStringLiteral("正则表达式"), QStringLiteral("双击清空检索历史"),
                };
                expectedSearch.sort();
                const bool searchBarOk = searchTips == expectedSearch;
                // 首次跳转应定位到最后一条匹配
                QPushButton *nextButton = nullptr;
                for (QPushButton *button : window.findChildren<QPushButton *>()) {
                    if (button->toolTip() == QStringLiteral("下一条匹配")) {
                        nextButton = button;
                    }
                }
                bool jumpOk = false;
                if (nextButton != nullptr && receiveView != nullptr) {
                    // 前面的终端用例已重置过文档；先清空检索词，确保重新输入一定触发一次完整检索，
                    // 再等到匹配数落定（旧写法固定等 150ms，检索被跳过时会误判为 0 条匹配）。
                    searchInput->clear();
                    QApplication::processEvents();
                    receiveView->setPlainText(QStringLiteral("alpha error\nbeta\ngamma ERROR"));
                    searchInput->setText(QStringLiteral("error"));
                    QElapsedTimer jumpWait;
                    jumpWait.start();
                    while (jumpWait.elapsed() < 2000
                           && !searchCount->text().endsWith(QStringLiteral("/2]"))) {
                        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
                    }
                    // 首次跳转统一定位到最后一条匹配。
                    nextButton->click();
                    jumpOk = searchCount->text() == QStringLiteral("[2/2]");
                    searchInput->clear();
                }
                // 回归防护：检索栏结构对齐 python（色块 + 6 个 EmojiButton 方形按钮 + 禁用自动补全）
                auto *searchBar = window.findChild<QWidget *>(QStringLiteral("searchBar"));
                auto *swatch = window.findChild<QPushButton *>(QStringLiteral("searchColorButton"));
                bool searchRowOk = searchBar != nullptr && swatch != nullptr;
                if (searchRowOk) {
                    searchRowOk = swatch->width() == swatch->height() && swatch->width() > 0
                        && swatch->styleSheet().contains(QStringLiteral("rgba("));
                    int rowButtons = 0;
                    int rowSide = 0;
                    for (QPushButton *button : searchBar->findChildren<QPushButton *>()) {
                        if (button == swatch) {
                            continue;
                        }
                        ++rowButtons;
                        if (rowSide == 0) {
                            rowSide = button->width();
                        }
                        searchRowOk = searchRowOk && button->width() == button->height()
                            && button->width() == rowSide && button->width() > 0;
                    }
                    // python：色块 = int(search_h * 0.9)，其余 6 个按钮均为 search_h 见方
                    searchRowOk = searchRowOk && rowButtons == 6 && rowSide > swatch->width();
                    auto *searchCombo = qobject_cast<QComboBox *>(searchInput->parentWidget());
                    searchRowOk = searchRowOk && searchCombo != nullptr
                        && searchCombo->completer() == nullptr;
                    // 回归防护：检索历史防抖保存器必须存在且为 500ms 单次（对齐 python
                    // _history_save_timer），否则「只输入不回车」的关键词不会进历史下拉
                    auto *historyTimer =
                        window.findChild<QTimer *>(QStringLiteral("searchHistorySaveTimer"));
                    searchRowOk = searchRowOk && historyTimer != nullptr
                        && historyTimer->isSingleShot() && historyTimer->interval() == 500;
                    // 检索防抖后分片查找，关键词由文档高亮器增量处理，不再定时全文重扫。
                    auto *refreshTimer =
                        window.findChild<QTimer *>(QStringLiteral("searchRefreshTimer"));
                    searchRowOk = searchRowOk && refreshTimer != nullptr
                        && refreshTimer->isSingleShot() && refreshTimer->interval() == 100;
                    auto *scanTimer =
                        window.findChild<QTimer *>(QStringLiteral("searchScanTimer"));
                    searchRowOk = searchRowOk && scanTimer != nullptr
                        && scanTimer->isSingleShot() && scanTimer->interval() == 1;
                }
                std::fprintf(stderr, "[selftest] searchBarOk=%d jumpOk=%d count='%s' searchRowOk=%d\n",
                             int(searchBarOk), int(jumpOk),
                             searchCount->text().toUtf8().constData(), int(searchRowOk));
                std::fflush(stderr);
                passed = passed && searchBarOk && jumpOk && searchRowOk;
            }
            // 回归防护：发送区悬浮控件（▼ 历史、🗑 清除历史、发送/选中字节数）
            {
                QPushButton *historyOverlay = nullptr;
                QPushButton *clearOverlay = nullptr;
                for (QPushButton *button : window.findChildren<QPushButton *>()) {
                    if (button->toolTip() == QStringLiteral("发送历史")) {
                        historyOverlay = button;
                    } else if (button->toolTip() == QStringLiteral("双击清空发送历史")) {
                        clearOverlay = button;
                    }
                }
                auto *selLabel = window.findChild<QLabel *>("selBytesLabel");
                auto *sendInput = window.findChild<QPlainTextEdit *>("sendInput");
                bool sendOverlayOk = historyOverlay != nullptr && clearOverlay != nullptr
                    && selLabel != nullptr && sendInput != nullptr;
                // 断言基于文本模式（HEX 模式下输入会被归一为 "AA BB"，选中字节数语义不同）
                QPushButton *hexForOverlay = nullptr;
                for (QPushButton *button : window.findChildren<QPushButton *>()) {
                    if (button->isCheckable() && button->toolTip().startsWith(QStringLiteral("HEX"))) {
                        hexForOverlay = button;
                    }
                }
                const bool hexWasChecked = hexForOverlay != nullptr && hexForOverlay->isChecked();
                if (hexWasChecked) {
                    hexForOverlay->setChecked(false);
                    QApplication::processEvents();
                }
                if (sendOverlayOk) {
                    sendInput->setPlainText(QStringLiteral("ABCDEF"));
                    QTextCursor cursor = sendInput->textCursor();
                    cursor.setPosition(0);
                    cursor.setPosition(3, QTextCursor::KeepAnchor);
                    sendInput->setTextCursor(cursor);
                    QApplication::processEvents();
                    sendOverlayOk = selLabel->isVisible()
                        && selLabel->text() == QStringLiteral("选中: 3 Byte")
                        && historyOverlay->x() == sendInput->width() - 36
                        && clearOverlay->x() == sendInput->width() - 72;
                    sendInput->clear();
                    QApplication::processEvents();
                }
                if (hexWasChecked) {
                    hexForOverlay->setChecked(true);
                    QApplication::processEvents();
                }
                std::fprintf(stderr,
                             "[selftest] sendOverlayOk=%d sel=%s histX=%d clearX=%d inputW=%d\n",
                             int(sendOverlayOk),
                             selLabel != nullptr ? selLabel->text().toUtf8().constData() : "-",
                             historyOverlay != nullptr ? historyOverlay->x() : -1,
                             clearOverlay != nullptr ? clearOverlay->x() : -1,
                             sendInput != nullptr ? sendInput->width() : -1);
                std::fflush(stderr);
                passed = passed && sendOverlayOk;
            }
            // 回归防护：发送框内必须有换行符幽灵提示（对齐 python send_panel._crlf_ghost_label）：
            // 挂在输入框 viewport、字体与正文一致、可见性跟随 CRLF 勾选
            {
                auto *sendInput = window.findChild<QPlainTextEdit *>("sendInput");
                QLabel *ghost = nullptr;
                if (sendInput != nullptr) {
                    // 发送框 viewport 下唯一的 QLabel 就是行尾幽灵提示（HEX 模式文本会变成 " 0D 0A"）
                    for (QLabel *label : sendInput->viewport()->findChildren<QLabel *>()) {
                        if (!label->text().trimmed().isEmpty()) {
                            ghost = label;
                        }
                    }
                }
                QPushButton *crlfToggle = nullptr;
                auto *commandPanel = window.findChild<QWidget *>("commandPanel");
                for (QPushButton *button : window.findChildren<QPushButton *>()) {
                    // 扩展指令面板每行也有「追加\r\n」按钮，必须排除
                    if (!button->isCheckable()
                        || !button->toolTip().startsWith(QStringLiteral("追加"))
                        || (commandPanel != nullptr && commandPanel->isAncestorOf(button))) {
                        continue;
                    }
                    crlfToggle = button;
                    break;
                }
                bool crlfGhostOk = ghost != nullptr && crlfToggle != nullptr && sendInput != nullptr
                    && ghost->parentWidget() == sendInput->viewport()
                    && ghost->font().family() == sendInput->font().family()
                    && ghost->font().pointSize() == sendInput->font().pointSize();
                if (crlfGhostOk) {
                    const bool wasChecked = crlfToggle->isChecked();
                    crlfToggle->setChecked(true);
                    QApplication::processEvents();
                    crlfGhostOk = ghost->isVisible()
                        && (ghost->text() == QStringLiteral("\\r\\n")
                            || ghost->text().contains(QStringLiteral("0D")));
                    crlfToggle->setChecked(false);
                    QApplication::processEvents();
                    crlfGhostOk = crlfGhostOk && !ghost->isVisible();
                    crlfToggle->setChecked(wasChecked);
                    QApplication::processEvents();
                }
                std::fprintf(stderr,
                             "[selftest] crlfGhostOk=%d ghost=%d toggle=%d parentOk=%d font=%s/%d vs %s/%d\n",
                             int(crlfGhostOk), ghost != nullptr, crlfToggle != nullptr,
                             ghost != nullptr && sendInput != nullptr
                                 && ghost->parentWidget() == sendInput->viewport(),
                             ghost != nullptr ? qPrintable(ghost->font().family()) : "-",
                             ghost != nullptr ? ghost->font().pointSize() : 0,
                             sendInput != nullptr ? qPrintable(sendInput->font().family()) : "-",
                             sendInput != nullptr ? sendInput->font().pointSize() : 0);
                std::fflush(stderr);
                passed = passed && crlfGhostOk;
            }
            // 回归防护：自动发送间隔输入框必须显示「ms」单位（由 IntervalEdit 自绘）。
            // python 只在空输入时用 placeholder「 ms 」，填了数字就看不到单位（用户反馈过）：
            // 数字非空且放得下时必须显示，且紧跟数字右侧；空输入由 placeholder 提示，不再绘制。
            {
                auto *intervalEdit = window.findChild<QLineEdit *>(QStringLiteral("msInput"));
                const QString originalInterval = intervalEdit != nullptr ? intervalEdit->text() : QString();
                bool intervalUnitOk = intervalEdit != nullptr;
                int unitX = -1;
                if (intervalUnitOk) {
                    intervalEdit->setText(QStringLiteral("1000"));
                    QApplication::processEvents();
                    const QFontMetrics metrics(intervalEdit->font());
                    const int textWidth = metrics.horizontalAdvance(intervalEdit->text());
                    const int unitWidth = metrics.horizontalAdvance(QStringLiteral("ms"));
                    unitX = intervalEdit->property("unitOffset").toInt();
                    intervalUnitOk = intervalEdit->property("unitVisible").toBool()
                        && unitX == 6 + textWidth + 4
                        && unitX + unitWidth <= intervalEdit->width() - 1;
                    intervalEdit->setText(QStringLiteral("10"));
                    QApplication::processEvents();
                    const int shortTextWidth = metrics.horizontalAdvance(intervalEdit->text());
                    unitX = intervalEdit->property("unitOffset").toInt();
                    intervalUnitOk = intervalUnitOk
                        && intervalEdit->property("unitVisible").toBool()
                        && unitX == 6 + shortTextWidth + 4
                        && unitX + unitWidth <= intervalEdit->width() - 1;
                    // 不同 UI 字体的六位数字宽度不同；单位仅在数字右侧放得下时绘制。
                    intervalEdit->setText(QStringLiteral("600000"));
                    QApplication::processEvents();
                    const int longUnitX = 6 + metrics.horizontalAdvance(intervalEdit->text()) + 4;
                    const bool longUnitFits = longUnitX + unitWidth <= intervalEdit->width() - 6;
                    intervalUnitOk = intervalUnitOk
                        && intervalEdit->property("unitVisible").toBool() == longUnitFits;
                    intervalEdit->clear();
                    QApplication::processEvents();
                    intervalUnitOk = intervalUnitOk
                        && !intervalEdit->property("unitVisible").toBool()
                        && !intervalEdit->placeholderText().trimmed().isEmpty();
                    intervalEdit->setText(originalInterval);
                    QApplication::processEvents();
                    intervalUnitOk = intervalUnitOk
                        && intervalEdit->property("unitVisible").toBool();
                }
                std::fprintf(stderr,
                             "[selftest] intervalUnitOk=%d edit=%d x=%d editW=%d textMargins=%d val='%s'\n",
                             int(intervalUnitOk), intervalEdit != nullptr, unitX,
                             intervalEdit != nullptr ? intervalEdit->width() : -1,
                             intervalEdit != nullptr ? intervalEdit->textMargins().left() : -1,
                             intervalEdit != nullptr ? qPrintable(intervalEdit->text()) : "-");
                std::fflush(stderr);
                passed = passed && intervalUnitOk;
                // 回归防护：勾选「自动发送」（会 start 定时器）以及在定时器运行中修改间隔都不能崩。
                // 曾因缺少 m_autoSendTimer 的创建语句（指针为空）直接 0xC0000005。
                bool autoSendOk = false;
                QPushButton *autoSendToggle = nullptr;
                for (QPushButton *button : window.findChildren<QPushButton *>()) {
                    if (button->isCheckable()
                        && button->toolTip().startsWith(QStringLiteral("自动发送"))) {
                        autoSendToggle = button;
                    }
                }
                if (autoSendToggle != nullptr && intervalEdit != nullptr) {
                    const bool wasChecked = autoSendToggle->isChecked();
                    autoSendToggle->setChecked(true);
                    QApplication::processEvents();
                    intervalEdit->setText(QStringLiteral("1500"));
                    QApplication::processEvents();
                    autoSendOk = autoSendToggle->isChecked()
                        && intervalEdit->text() == QStringLiteral("1500");
                    autoSendToggle->setChecked(false);
                    QApplication::processEvents();
                    autoSendOk = autoSendOk && !autoSendToggle->isChecked();
                    autoSendToggle->setChecked(wasChecked);
                    intervalEdit->setText(originalInterval);
                    QApplication::processEvents();
                }
                std::fprintf(stderr, "[selftest] intervalTimerOk=%d\n", int(autoSendOk));
                std::fflush(stderr);
                passed = passed && autoSendOk;
            }
            // 回归防护：HEX 开关必须转换输入内容（python _on_hex_mode_toggled），取消勾选时还原文本，
            // 且 HEX 模式下输入实时归一为 "AA BB" 形式
            {
                auto *sendInput = window.findChild<QPlainTextEdit *>("sendInput");
                QPushButton *hexToggle = nullptr;
                for (QPushButton *button : window.findChildren<QPushButton *>()) {
                    if (button->isCheckable()
                        && button->toolTip().startsWith(QStringLiteral("HEX"))) {
                        hexToggle = button;
                    }
                }
                bool sendHexOk = sendInput != nullptr && hexToggle != nullptr;
                if (sendHexOk) {
                    const QString originalText = sendInput->toPlainText();
                    const bool wasChecked = hexToggle->isChecked();
                    if (wasChecked) {
                        hexToggle->setChecked(false);
                        QApplication::processEvents();
                    }
                    sendInput->setPlainText(QStringLiteral("h"));
                    QApplication::processEvents();
                    hexToggle->setChecked(true);
                    QApplication::processEvents();
                    sendHexOk = sendInput->toPlainText() == QStringLiteral("68");
                    hexToggle->setChecked(false);
                    QApplication::processEvents();
                    sendHexOk = sendHexOk && sendInput->toPlainText() == QStringLiteral("h");
                    // 还原现场（含配置）
                    hexToggle->setChecked(wasChecked);
                    sendInput->setPlainText(originalText);
                    QApplication::processEvents();
                }
                std::fprintf(stderr, "[selftest] sendHexOk=%d\n", int(sendHexOk));
                std::fflush(stderr);
                passed = passed && sendHexOk;
            }
            // 回归防护：发送输入框必须有行号装订线（对齐 python LineNumberGutter(max_digits=6)），
            // 宽度 = 6 + advance("999999") + 6，且紧贴在输入框左侧
            {
                auto *sendInput = window.findChild<QPlainTextEdit *>("sendInput");
                auto *gutter = window.findChild<QWidget *>(QStringLiteral("sendLineNumberGutter"));
                bool sendGutterOk = sendInput != nullptr && gutter != nullptr && gutter->isVisible();
                auto *receiveView = window.findChild<TerminalView *>(QStringLiteral("receiveView"));
                if (sendGutterOk) {
                    const int expected = 6
                        + QFontMetrics(sendInput->font()).horizontalAdvance(QStringLiteral("999999"))
                        + 6;
                    sendGutterOk = gutter->width() == expected
                        && sendInput->mapTo(&window, QPoint(0, 0)).x()
                            == gutter->mapTo(&window, QPoint(0, 0)).x() + gutter->width();
                    // 接收区装订线必须与发送框装订线同宽，否则两条分隔线在视觉上错开
                    sendGutterOk = sendGutterOk && receiveView != nullptr
                        && receiveView->gutterWidth() == gutter->width();
                    // 且装订线控件本身与 viewport 边距都要用最新宽度（字体变化后曾残留旧值）
                    if (auto *recvGutter =
                            receiveView->findChild<QWidget *>(QStringLiteral("lineNumberGutter"))) {
                        // 两条分隔线（装订线右边界）必须在同一 x；正文起始列也要一致
                        const int recvLineX =
                            recvGutter->mapTo(&window, QPoint(0, 0)).x() + recvGutter->width();
                        const int sendLineX =
                            gutter->mapTo(&window, QPoint(0, 0)).x() + gutter->width();
                        const int recvTextX = receiveView->mapTo(&window, QPoint(0, 0)).x()
                            + receiveView->viewport()->mapTo(receiveView, QPoint(0, 0)).x();
                        const int sendTextX = sendInput->mapTo(&window, QPoint(0, 0)).x()
                            + sendInput->viewport()->mapTo(sendInput, QPoint(0, 0)).x();
                        sendGutterOk = sendGutterOk && recvGutter->width() == gutter->width()
                            && recvLineX == sendLineX && recvTextX == sendTextX;
                    } else {
                        sendGutterOk = false;
                    }
                }
                auto *recvGutterWidget =
                    receiveView != nullptr
                        ? receiveView->findChild<QWidget *>(QStringLiteral("lineNumberGutter"))
                        : nullptr;
                std::fprintf(stderr,
                             "[selftest] sendGutterOk=%d w=%d recvGutter=%d recvWidget=%d recvViewportX=%d recvFont=%d/%d sendFont=%d/%d\n",
                             int(sendGutterOk), gutter != nullptr ? gutter->width() : -1,
                             receiveView != nullptr ? receiveView->gutterWidth() : -1,
                             recvGutterWidget != nullptr ? recvGutterWidget->width() : -1,
                             receiveView != nullptr
                                 ? receiveView->viewport()->mapTo(receiveView, QPoint(0, 0)).x()
                                 : -1,
                             receiveView != nullptr ? receiveView->font().pointSize() : 0,
                             receiveView != nullptr
                                 ? QFontMetrics(receiveView->font())
                                       .horizontalAdvance(QStringLiteral("999999"))
                                 : 0,
                             sendInput != nullptr ? sendInput->font().pointSize() : 0,
                             sendInput != nullptr
                                 ? QFontMetrics(sendInput->font())
                                       .horizontalAdvance(QStringLiteral("999999"))
                                 : 0);
                std::fflush(stderr);
                passed = passed && sendGutterOk;
            }
            // 回归防护：半行刷新定时器必须是 50ms 单次（对齐 python FLUSH_TIMEOUT_MS）；
            // 默认的 0ms 重复定时器会把跨帧的半行立刻刷成独立行，日志显示断断续续
            {
                auto *partialTimer =
                    window.findChild<QTimer *>(QStringLiteral("partialReceiveTimer"));
                const bool partialTimerOk = partialTimer != nullptr
                    && partialTimer->isSingleShot()
                    && (partialTimer->interval() == 50 || partialTimer->interval() == 100);
                std::fprintf(stderr, "[selftest] partialTimerOk=%d interval=%d singleShot=%d\n",
                             int(partialTimerOk),
                             partialTimer != nullptr ? partialTimer->interval() : -1,
                             partialTimer != nullptr && partialTimer->isSingleShot() ? 1 : 0);
                std::fflush(stderr);
                passed = passed && partialTimerOk;
            }
            // 回归防护：接收区工具列按钮顺序需与 python 版 receive_panel 控制列一致
            {
                QStringList railTips;
                bool railIconOk = true;
                bool railAlignmentOk = true;
                bool sendRailOk = true;
                auto *sendInputView = window.findChild<QPlainTextEdit *>(QStringLiteral("sendInput"));
                for (QWidget *rail : window.findChildren<QWidget *>(QStringLiteral("toolRail"))) {
                    // 接收区工具列宽 42，发送区同宽；用按钮数量区分
                    const auto railButtons = rail->findChildren<QPushButton *>();
                    // python EmojiButton(size=38)：按钮 38x38，图标 = max(12, 38 - 8) = 30
                    for (QPushButton *button : railButtons) {
                        railIconOk = railIconOk && button->size() == QSize(38, 38)
                            && !button->icon().isNull() && button->iconSize() == QSize(30, 30);
                        railAlignmentOk = railAlignmentOk
                            && button->geometry().right() == rail->rect().right();
                    }
                    if (railButtons.size() == 3) {
                        // 发送区选项列：对齐 python opts_col（无边距、spacing 4、宽 38），
                        // 总高 38×3 + 4×2 = 122，与发送输入框等高且首按钮顶边齐平
                        sendRailOk = sendRailOk && sendInputView != nullptr
                            && railButtons.size() == 3
                            && rail->height() == sendInputView->height()
                            && rail->width() == 38
                            && railButtons.first()->mapTo(&window, QPoint(0, 0)).y()
                                == sendInputView->mapTo(&window, QPoint(0, 0)).y();
                        continue;
                    }
                    for (QPushButton *button : railButtons) {
                        railTips.append(button->toolTip());
                    }
                }
                const QStringList expectedRail{
                    QStringLiteral("清空接收区"),
                    QStringLiteral("保存接收数据到文件 (Ctrl+S)，右键设置自动保存日志"),
                    QStringLiteral("自动保存日志"), QStringLiteral("XMODEM 烧录"),
                    QStringLiteral("终端模式"), QStringLiteral("显示时间戳"),
                    QStringLiteral("HEX 显示"), QStringLiteral("自动滚动"),
                    QStringLiteral("扩展指令"), QStringLiteral("搜索接收内容"),
                };
                const bool railOk = railTips == expectedRail && railIconOk && railAlignmentOk
                    && sendRailOk;
                std::fprintf(stderr, "[selftest] railOk=%d count=%d icon=%d align=%d sendRail=%d\n",
                             int(railOk), railTips.size(), int(railIconOk), int(railAlignmentOk),
                             int(sendRailOk));
                std::fflush(stderr);
                passed = passed && railOk;
            }
            // 回归防护：设置菜单每一项都必须能弹出对应对话框（曾出现菜单项无实现）
            {
                auto *settingsButton = qobject_cast<QToolButton *>(
                    window.findChild<QWidget *>("windowSettingsButton"));
                const QStringList expected{
                    QStringLiteral("自动保存日志…"), QStringLiteral("字体大小…"),
                    QStringLiteral("缓冲区大小…"), QStringLiteral("时间戳配置…"),
                    QStringLiteral("关键字配置…"),
                };
                QStringList missing;
                bool themedOk = true;
                bool onScreenOk = true;
                bool keywordLayoutOk = true;
                for (const QString &text : expected) {
                    QAction *target = nullptr;
                    if (settingsButton != nullptr && settingsButton->menu() != nullptr) {
                        for (QAction *action : settingsButton->menu()->actions()) {
                            if (action->text() == text) {
                                target = action;
                            }
                        }
                    }
                    bool dialogSeen = false;
                    bool dialogThemed = false;
                    if (target != nullptr) {
                        QTimer::singleShot(80, &window,
                                           [&dialogSeen, &dialogThemed, &onScreenOk, &keywordLayoutOk]() {
                            auto *dlg = qobject_cast<QDialog *>(QApplication::activeModalWidget());
                            if (dlg != nullptr) {
                                dialogSeen = !dlg->windowTitle().isEmpty();
                                // 对齐 python ThemedDialog：无边框 + 36px 标题栏 + 20px 红色关闭圆点
                                auto *titleBar =
                                    dlg->findChild<QWidget *>(QStringLiteral("themedDialogTitleBar"));
                                auto *closeDot =
                                    dlg->findChild<QPushButton *>(QStringLiteral("windowCloseButton"));
                                dialogThemed = dlg->windowFlags().testFlag(Qt::FramelessWindowHint)
                                    && titleBar != nullptr && titleBar->height() == 36
                                    && closeDot != nullptr && closeDot->size() == QSize(20, 20);
                                // 弹窗必须落在屏幕可见区域内，否则用户点菜单项会「像没反应」
                                QScreen *screen = QGuiApplication::screenAt(dlg->frameGeometry().center());
                                if (screen == nullptr) {
                                    screen = dlg->screen();
                                }
                                const QRect available =
                                    screen != nullptr ? screen->availableGeometry() : QRect();
                                const QRect frame = dlg->frameGeometry();
                                const bool onScreen = available.isEmpty() || available.intersects(frame);
                                if (!onScreen) {
                                    onScreenOk = false;
                                }
                                std::fprintf(stderr,
                                             "[selftest]   dialog '%s' geom=%d,%d %dx%d onScreen=%d\n",
                                             dlg->windowTitle().toUtf8().constData(), frame.x(),
                                             frame.y(), frame.width(), frame.height(),
                                             int(onScreen));

                                if (dlg->windowTitle() == QStringLiteral("关键字配置")) {
                                    // 回归防护：关键词输入框必须带行号装订线，外表 wrap 高度 = 行距 × 3
                                    //（对齐 python HIGHLIGHT_TEXT_LINES + LineNumberGutter(max_digits=3)）
                                    auto *wrap =
                                        dlg->findChild<QWidget *>(QStringLiteral("keywordInputWrap"));
                                    auto *gutter = dlg->findChild<QWidget *>(
                                        QStringLiteral("keywordLineNumberGutter"));
                                    auto *edit = dlg->findChild<QPlainTextEdit *>(
                                        QStringLiteral("keywordInput"));
                                    const int expectedHeight = edit != nullptr
                                        ? edit->fontMetrics().lineSpacing() * 3 : -1;
                                    keywordLayoutOk = wrap != nullptr && gutter != nullptr
                                        && edit != nullptr && gutter->width() > 0
                                        && edit->frameShape() == QFrame::NoFrame
                                        && wrap->height() == expectedHeight;
                                    std::fprintf(stderr,
                                                 "[selftest] keywordInputOk=%d gutterW=%d wrapH=%d expectedH=%d\n",
                                                 int(keywordLayoutOk),
                                                 gutter != nullptr ? gutter->width() : -1,
                                                 wrap != nullptr ? wrap->height() : -1,
                                                 expectedHeight);
                                    std::fflush(stderr);
                                }
                                dlg->reject();
                            }
                        });
                        target->trigger();
                    }
                    if (!dialogSeen) {
                        missing.append(text);
                    }
                    themedOk = themedOk && dialogThemed;
                }
                const bool settingsOk = missing.isEmpty() && themedOk && onScreenOk
                    && keywordLayoutOk;
                std::fprintf(stderr, "[selftest] settingsOk=%d themed=%d onScreen=%d missing='%s'\n",
                             int(settingsOk), int(themedOk), int(onScreenOk),
                             missing.join(QStringLiteral(", ")).toUtf8().constData());
                std::fflush(stderr);
                passed = passed && settingsOk;
            }
            // 回归防护：脚本压测对话框的编辑区/日志区必须与主界面同一套显示字体
            {
                QToolButton *scriptButton = nullptr;
                for (QToolButton *button :
                     window.findChildren<QToolButton *>(QStringLiteral("menuBarButton"))) {
                    // 带菜单的按钮文案末尾有 ▾，脚本按钮没有；用前缀匹配避免依赖后缀。
                    if (button->toolTip() == QStringLiteral("脚本")
                        || button->text().startsWith(QStringLiteral("脚本"))) {
                        scriptButton = button;
                        break;
                    }
                }
                const bool directScriptButton = scriptButton && scriptButton->isEnabled() && !scriptButton->menu();
                if (directScriptButton) {
                    scriptButton->click();
                    QApplication::processEvents();
                }
                auto *scriptDialog = window.findChild<QDialog *>(QStringLiteral("pythonScriptDialog"));
                // 对话框是界面文字，跟随固定 12pt 的界面字体。
                const QFontInfo baseInfo(window.font());
                bool scriptFontOk = directScriptButton && scriptDialog && scriptDialog->isVisible();
                QStringList scriptFonts;
                if (scriptDialog != nullptr) {
                    for (QPlainTextEdit *edit : scriptDialog->findChildren<QPlainTextEdit *>()) {
                        const QFontInfo info(edit->font());
                        scriptFonts.append(QStringLiteral("%1/%2").arg(info.family()).arg(info.pointSize()));
                        scriptFontOk = scriptFontOk && info.family() == baseInfo.family()
                            && info.pointSize() == baseInfo.pointSize();
                    }
                    scriptFontOk = scriptFontOk && scriptFonts.size() == 1;
                    scriptDialog->close();
                }
                std::fprintf(stderr, "[selftest] scriptFontOk=%d edits='%s' base=%s/%d\n",
                             int(scriptFontOk), scriptFonts.join(QStringLiteral(", ")).toUtf8().constData(),
                             baseInfo.family().toUtf8().constData(), baseInfo.pointSize());
                std::fflush(stderr);
                passed = passed && scriptFontOk;
            }
            // 回归防护：检查实际标题栏 pixmap 和窗口图标，不能只验证 EXE 的原生图标。
            {
                const auto hasEasycomBlue = [](const QImage &image) {
                    int bluePixels = 0;
                    for (int y = 0; y < image.height(); ++y) {
                        for (int x = 0; x < image.width(); ++x) {
                            const QColor c = image.pixelColor(x, y);
                            bluePixels += c.alpha() > 220 && c.red() < 70
                                && c.green() > 90 && c.green() < 175 && c.blue() > 210;
                        }
                    }
                    return !image.isNull() && bluePixels > image.width() * image.height() / 4;
                };
                auto *titleIcon = window.findChild<QLabel *>(QStringLiteral("windowTitleIcon"));
                const bool appIconOk = titleIcon && hasEasycomBlue(titleIcon->pixmap().toImage())
                    && hasEasycomBlue(window.windowIcon().pixmap(32, 32).toImage());
                std::fprintf(stderr, "[selftest] appIconOk=%d\n", int(appIconOk));
                passed = passed && appIconOk;
            }
            // 回归防护：波特率下拉必须可编辑，且七位数字实际完整显示。
            {
                auto *baudCombo = window.findChild<QComboBox *>("baudCombo");
                bool baudOk = baudCombo != nullptr && baudCombo->isEditable()
                    && baudCombo->lineEdit() != nullptr
                    && baudCombo->lineEdit()->validator() != nullptr
                    && baudCombo->insertPolicy() == QComboBox::NoInsert
                    // 备选列表必须含 1500000（python BAUD_RATES）
                    && baudCombo->findText(QStringLiteral("1500000")) >= 0;
                if (baudOk) {
                    const QString original = baudCombo->currentText();
                    auto *edit = baudCombo->lineEdit();
                    for (const QString &value : {QStringLiteral("1500000"), QStringLiteral("9999999")}) {
                        baudCombo->setCurrentText(value);
                        edit->setCursorPosition(0);
                        QApplication::processEvents();
                        const int startX = edit->inputMethodQuery(Qt::ImCursorRectangle).toRect().x();
                        edit->setCursorPosition(value.size());
                        QApplication::processEvents();
                        const int endX = edit->inputMethodQuery(Qt::ImCursorRectangle).toRect().x();
                        const int advance = edit->fontMetrics().horizontalAdvance(value);
                        // Qt 的输入法光标矩形在插入点左右各多留几像素，左端可以是负数。
                        baudOk = baudOk && baudCombo->currentText() == value
                            && edit->width() >= advance + 14 && endX < edit->width()
                            && qAbs(endX - startX - advance) <= 2;
                        std::fprintf(stderr, "[selftest] baudDisplay=%s editW=%d start=%d end=%d advance=%d\n",
                                     qPrintable(value), edit->width(), startX, endX, advance);
                    }
                    baudCombo->setCurrentText(original);
                    QApplication::processEvents();
                }
                std::fprintf(stderr, "[selftest] baudOk=%d editable=%d\n", int(baudOk),
                             baudCombo != nullptr ? int(baudCombo->isEditable()) : -1);
                std::fflush(stderr);
                passed = passed && baudOk;
            }
            // 回归防护：展开/发送历史/清除历史按钮须与 python EmojiButton 一致
            // （PNG 图标 + 空文本；icon_side = max(12, 按钮宽 - 8) → 28px 为 20，34px 为 26）
            {
                const auto emojiButtonOk = [&window](const char *name, int expectedIcon) {
                    auto *button = window.findChild<QPushButton *>(QString::fromLatin1(name));
                    return button != nullptr && !button->icon().isNull() && button->text().isEmpty()
                        && button->iconSize().width() == expectedIcon;
                };
                bool emojiButtonsOk = emojiButtonOk("expandButton", 20);
                int historyEmojiCount = 0;
                for (QPushButton *button :
                     window.findChildren<QPushButton *>(QStringLiteral("historyOverlayButton"))) {
                    if (!button->icon().isNull() && button->text().isEmpty()
                        && button->iconSize().width() == 26) {
                        ++historyEmojiCount;
                    }
                }
                emojiButtonsOk = emojiButtonsOk && historyEmojiCount == 2;
                std::fprintf(stderr, "[selftest] emojiButtonsOk=%d historyEmoji=%d\n",
                             int(emojiButtonsOk), historyEmojiCount);
                std::fflush(stderr);
                passed = passed && emojiButtonsOk;
            }
            // 回归防护：字段仍保持等宽对齐，且不得窄于 Easycom 的 8 个 W 基准。
            {
                auto *portCombo = window.findChild<QComboBox *>(QStringLiteral("portCombo"));
                auto *noteEdit = window.findChild<QLineEdit *>(QStringLiteral("noteEdit"));
                auto *baudCombo = window.findChild<QComboBox *>(QStringLiteral("baudCombo"));
                // 与 mainwindow.cpp 同一基准：python 的 ctrl_w 用 apply_theme 之前的系统默认
                // UI 字体（Microsoft YaHei UI 9pt）算出 8 个 "W" 的宽度
                const auto pythonBasisWidth = [](QWidget *) {
                    QFont basisFont;
                    basisFont.setFamily(QStringLiteral("Microsoft YaHei UI"));
                    basisFont.setPointSize(9);
                    return QFontMetrics(basisFont).horizontalAdvance(QLatin1Char('W')) * 8;
                };
                const int serialExpectedWidth = pythonBasisWidth(portCombo);
                const bool serialWidthOk = portCombo != nullptr && baudCombo != nullptr
                    && noteEdit != nullptr && serialExpectedWidth > 0
                    && portCombo->width() >= serialExpectedWidth
                    && baudCombo->width() == portCombo->width()
                    && noteEdit->width() == portCombo->width();
                std::fprintf(stderr,
                             "[selftest] serialWidthOk=%d port=%d baud=%d note=%d expected=%d\n",
                             int(serialWidthOk), portCombo ? portCombo->width() : -1,
                             baudCombo ? baudCombo->width() : -1,
                             noteEdit ? noteEdit->width() : -1, serialExpectedWidth);
                std::fflush(stderr);
                passed = passed && serialWidthOk;
            }
            // 常用界面控件与串口正文使用 Easycom 的同一套字体与字号。
            {
                const QFontInfo interfaceInfo(window.font());
                const int pointSize = interfaceInfo.pointSize();
                QStringList mismatches;
                const auto checkFont = [&](const QString &name, QWidget *widget, const QFontInfo &expected) {
                    if (widget == nullptr) {
                        mismatches.append(name + QStringLiteral(" missing"));
                        return;
                    }
                    const QFontInfo info(widget->font());
                    if (info.family() != expected.family() || info.pointSize() != expected.pointSize()
                        || info.weight() != expected.weight()) {
                        mismatches.append(QStringLiteral("%1=%2/%3").arg(
                            name, info.family()).arg(info.pointSize()));
                    }
                };
                QLabel *serialLabel = nullptr;
                for (QLabel *label : window.findChildren<QLabel *>()) {
                    if (label->text() == QStringLiteral("串口号:")) {
                        serialLabel = label;
                        break;
                    }
                }
                auto *portCombo = window.findChild<QComboBox *>(QStringLiteral("portCombo"));
                auto *noteEdit = window.findChild<QLineEdit *>(QStringLiteral("noteEdit"));
                auto *openButton = window.findChild<QPushButton *>(QStringLiteral("connectButton"));
                auto *receiveView = window.findChild<QPlainTextEdit *>(QStringLiteral("receiveView"));
                auto *sendInput = window.findChild<QPlainTextEdit *>(QStringLiteral("sendInput"));
                auto *baudCombo = window.findChild<QComboBox *>(QStringLiteral("baudCombo"));
                auto *title = window.findChild<QLabel *>(QStringLiteral("windowTitleText"));
                auto *txBytes = window.findChild<QLabel *>(QStringLiteral("txBytesLabel"));
                auto *rxBytes = window.findChild<QLabel *>(QStringLiteral("receiveSelBytesLabel"));
                checkFont(QStringLiteral("serialLabel"), serialLabel, interfaceInfo);
                // 标题按 Easycom 的 titleBarTitle 规则有意加粗，字重单独判定，不参与统一性比较。
                if (title == nullptr || QFontInfo(title->font()).family() != interfaceInfo.family()
                    || title->font().weight() <= QFont::Normal) {
                    mismatches.append(QStringLiteral("title"));
                }
                checkFont(QStringLiteral("txBytes"), txBytes, interfaceInfo);
                checkFont(QStringLiteral("rxBytes"), rxBytes, interfaceInfo);
                checkFont(QStringLiteral("portEdit"), portCombo ? portCombo->lineEdit() : nullptr, interfaceInfo);
                checkFont(QStringLiteral("baudEdit"), baudCombo ? baudCombo->lineEdit() : nullptr, interfaceInfo);
                checkFont(QStringLiteral("noteEdit"), noteEdit, interfaceInfo);
                checkFont(QStringLiteral("openButton"), openButton, interfaceInfo);
                const QFontInfo terminalInfo(receiveView ? receiveView->font() : window.font());
                checkFont(QStringLiteral("sendInput"), sendInput, terminalInfo);
                auto *fontSizeSpin = window.findChild<QSpinBox *>(QStringLiteral("displayFontSize"));
                const int displaySize = fontSizeSpin != nullptr ? fontSizeSpin->value() : pointSize;
                const QString hack = QStringLiteral("Hack");
                const QString wenYuan = QStringLiteral("WenYuan Serif SC");
                const bool simSunInstalled = QFontDatabase::hasFamily(QStringLiteral("SimSun"));
                // Easycom 的回退链是 Hack -> SimSun -> WenYuan Serif SC；
                // Windows 有 SimSun 时中文就用宋体，WenYuan 只是兜底。
                const QString cjkFace = simSunInstalled ? QStringLiteral("SimSun") : wenYuan;
                QStringList expectedFamilies{hack};
                if (simSunInstalled) {
                    expectedFamilies.append(QStringLiteral("SimSun"));
                } else {
                    expectedFamilies.append(wenYuan);
                }
                const bool fontUniformOk = mismatches.isEmpty() && receiveView
                    && interfaceInfo.family() == hack && terminalInfo.family() == hack
                    && terminalInfo.fixedPitch() && terminalInfo.pointSize() == displaySize
                    && window.font().families() == expectedFamilies
                    && receiveView->font().families() == expectedFamilies
                    && QFile::exists(QStringLiteral(":/fonts/LICENSE-Hack.md"))
                    && QFile::exists(QStringLiteral(":/fonts/LICENSE-WenYuanFonts.md"));
                std::fprintf(stderr, "[selftest] fontUniformOk=%d ui=%s/%d terminal=%s/%d display=%d mismatches='%s'\n",
                             int(fontUniformOk), qPrintable(interfaceInfo.family()), pointSize,
                             qPrintable(terminalInfo.family()), terminalInfo.pointSize(), displaySize,
                             mismatches.join(QStringLiteral(", ")).toUtf8().constData());
                std::fflush(stderr);
                passed = passed && fontUniformOk;
                // Verify the faces Qt actually selects for mixed Latin/Han, not just QFont metadata.
                QStringList cjkMismatches;
                const auto checkGlyphRuns = [&](const QString &name, const QFont &font,
                                                const QString &hanFace) {
                    const QString sample = QStringLiteral("A串口号Z");
                    QTextLayout layout(sample, font);
                    layout.beginLayout();
                    layout.createLine().setLineWidth(1000);
                    layout.endLayout();
                    QStringList actualFamilies(sample.size(), QStringLiteral("missing"));
                    for (const QGlyphRun &run : layout.glyphRuns(
                             0, sample.size(), QTextLayout::RetrieveGlyphIndexes
                                 | QTextLayout::RetrieveStringIndexes)) {
                        const auto glyphs = run.glyphIndexes();
                        const auto indexes = run.stringIndexes();
                        for (qsizetype i = 0; i < qMin(glyphs.size(), indexes.size()); ++i) {
                            if (glyphs.at(i) != 0 && indexes.at(i) >= 0 && indexes.at(i) < sample.size()) {
                                actualFamilies[indexes.at(i)] = run.rawFont().familyName();
                            }
                        }
                    }
                    if (actualFamilies != QStringList{hack, hanFace, hanFace, hanFace, hack}) {
                        cjkMismatches.append(QStringLiteral("%1=%2").arg(
                            name, actualFamilies.join(QLatin1Char('/'))));
                    }
                };
                const auto checkCjk = [&](const QString &name, QWidget *widget) {
                    if (widget == nullptr) {
                        cjkMismatches.append(name + QStringLiteral(" missing"));
                        return;
                    }
                    checkGlyphRuns(name, widget->font(), cjkFace);
                };
                checkCjk(QStringLiteral("window"), &window);
                checkCjk(QStringLiteral("serialLabel"), serialLabel);
                checkCjk(QStringLiteral("openButton"), openButton);
                checkCjk(QStringLiteral("title"), title);
                checkCjk(QStringLiteral("txBytes"), txBytes);
                checkCjk(QStringLiteral("rxBytes"), rxBytes);
                checkCjk(QStringLiteral("receiveView"), receiveView);
                checkCjk(QStringLiteral("sendInput"), sendInput);
                for (QPushButton *button : window.findChildren<QPushButton *>()) {
                    const QString text = button->text();
                    if (text == QStringLiteral("DTR") || text == QStringLiteral("RTS")
                        || text == QStringLiteral("发送回显")
                        || text == QStringLiteral("自动重连")) {
                        checkCjk(text, button);
                    }
                }
                // 系统缺少 SimSun 时由注册的 WenYuan 兜底；已有 SimSun 时无需加载 15 MB 的 WenYuan。
                if (!simSunInstalled) {
                    QFont primaryOnly = window.font();
                    primaryOnly.setFamilies({hack});
                    checkGlyphRuns(QStringLiteral("applicationFallback"), primaryOnly, wenYuan);
                }
                const bool cjkFontOk = cjkMismatches.isEmpty()
                    && (simSunInstalled
                        || QFontDatabase::applicationFallbackFontFamilies(QChar::Script_Han).contains(wenYuan));
                std::fprintf(stderr, "[selftest] cjkFontOk=%d mismatches='%s'\n", int(cjkFontOk),
                             cjkMismatches.join(QStringLiteral(", ")).toUtf8().constData());
                std::fflush(stderr);
                passed = passed && cjkFontOk;

                auto *fontSize = window.findChild<QSpinBox *>(QStringLiteral("displayFontSize"));
                bool fontResizeOk = fontSize && title && txBytes && rxBytes && openButton
                    && receiveView && sendInput && noteEdit;
                if (fontResizeOk) {
                    const int previousSize = fontSize->value();
                    const int chromeSize = title->font().pointSize();
                    fontSize->setValue(24);
                    QApplication::processEvents();
                    // 「字体大小」只作用于收发正文（Easycom 的 config.font_size）；
                    // 界面控件固定 12pt，不能被牵连放大。
                    for (QWidget *widget : {static_cast<QWidget *>(receiveView),
                                            static_cast<QWidget *>(sendInput)}) {
                        fontResizeOk = fontResizeOk && widget->font().pointSize() == 24;
                    }
                    for (QWidget *widget : {static_cast<QWidget *>(title), static_cast<QWidget *>(txBytes),
                                            static_cast<QWidget *>(noteEdit), static_cast<QWidget *>(title),
                                            static_cast<QWidget *>(openButton)}) {
                        fontResizeOk = fontResizeOk && widget->font().pointSize() == chromeSize;
                    }
                    fontResizeOk = fontResizeOk && chromeSize == 12
                        && openButton->height() >= openButton->fontMetrics().height()
                        && openButton->width() >= openButton->fontMetrics().horizontalAdvance(openButton->text())
                        && noteEdit->height() >= noteEdit->fontMetrics().height();
                    fontSize->setValue(previousSize);
                    QApplication::processEvents();
                }
                std::fprintf(stderr, "[selftest] fontResizeOk=%d\n", int(fontResizeOk));
                passed = passed && fontResizeOk;
            }
            // 回归防护：串口配置历史（uart-history/history.json）需按端口记忆备注与参数
            {
                auto *portCombo = window.findChild<QComboBox *>(QStringLiteral("portCombo"));
                auto *baudCombo = window.findChild<QComboBox *>(QStringLiteral("baudCombo"));
                auto *noteEdit = window.findChild<QLineEdit *>(QStringLiteral("noteEdit"));
                auto *openBtn = window.findChild<QPushButton *>(QStringLiteral("connectButton"));
                bool historyOk = portCombo != nullptr && baudCombo != nullptr
                    && noteEdit != nullptr && openBtn != nullptr;
                if (historyOk) {
                    const QString dirPath = QCoreApplication::applicationDirPath()
                        + QStringLiteral("/auto-gen/uart-history");
                    const QString filePath = dirPath + QStringLiteral("/history.json");
                    QFile existing(filePath);
                    const bool existed = existing.exists();
                    QByteArray backup;
                    if (existed && existing.open(QIODevice::ReadOnly)) {
                        backup = existing.readAll();
                        existing.close();
                    }
                    QDir().mkpath(dirPath);
                    const QString testPort = QStringLiteral("SELFTEST_PORT");
                    QJsonObject entry{{"note", "selftest"},
                                      {"baudrate", 1500000},
                                      {"bytesize", 8},
                                      {"stopbits", 1},
                                      {"parity", "N"}};
                    const auto writeHistory = [&filePath](const QJsonObject &object) {
                        QFile file(filePath);
                        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                            file.write(QJsonDocument(object).toJson(QJsonDocument::Indented));
                        }
                    };
                    writeHistory(QJsonObject{{testPort, entry}});

                    portCombo->addItem(testPort, testPort);
                    portCombo->setCurrentIndex(portCombo->count() - 1);
                    QApplication::processEvents();
                    // 切换端口后应恢复该端口保存的自定义波特率与备注
                    historyOk = baudCombo->currentText() == QStringLiteral("1500000")
                        && noteEdit->text() == QStringLiteral("selftest");
                    // 点「打开串口」应把当前参数写回历史（端口不存在，打开失败不影响断言）
                    openBtn->click();
                    QApplication::processEvents();
                    QFile written(filePath);
                    QJsonObject saved;
                    if (written.open(QIODevice::ReadOnly)) {
                        saved = QJsonDocument::fromJson(written.readAll()).object()
                                    .value(testPort).toObject();
                    }
                    historyOk = historyOk && saved.value("baudrate").toInt() == 1500000
                        && saved.value("bytesize").toInt() == 8
                        && saved.value("parity").toString() == QStringLiteral("N")
                        && saved.contains("stopbits");
                    std::fprintf(stderr, "[selftest]   history baud='%s' note='%s' saved=%s\n",
                                 baudCombo->currentText().toUtf8().constData(),
                                 noteEdit->text().toUtf8().constData(),
                                 QJsonDocument(saved).toJson(QJsonDocument::Compact).constData());
                    openBtn->setChecked(false);
                    QApplication::processEvents();

                    // 清理：移除测试条目并还原现场
                    portCombo->removeItem(portCombo->count() - 1);
                    if (existed) {
                        QFile file(filePath);
                        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                            file.write(backup);
                        }
                    } else {
                        QFile::remove(filePath);
                    }
                }
                std::fprintf(stderr, "[selftest] portHistoryOk=%d\n", int(historyOk));
                std::fflush(stderr);
                passed = passed && historyOk;
            }
            // 回归防护：扩展命令面板结构需与当前交互一致
            // （无标题、配置按钮 ＋/✕ 28px、每行 输入框+行号+📄+🔚+✖+➕ 均 38px）
            {
                auto *panel = window.findChild<QWidget *>("commandPanel");
                bool structureOk = panel != nullptr;
                bool hasTitle = false;
                const auto doubleClick = [](QPushButton *button) {
                    const QPointF local = button->rect().center();
                    QMouseEvent press(QEvent::MouseButtonPress, local, local, Qt::LeftButton,
                                      Qt::LeftButton, Qt::NoModifier);
                    QMouseEvent release(QEvent::MouseButtonRelease, local, local, Qt::LeftButton,
                                        Qt::NoButton, Qt::NoModifier);
                    QMouseEvent dblclick(QEvent::MouseButtonDblClick, local, local, Qt::LeftButton,
                                         Qt::LeftButton, Qt::NoModifier);
                    QApplication::sendEvent(button, &press);
                    QApplication::sendEvent(button, &release);
                    QApplication::sendEvent(button, &dblclick);
                    QApplication::sendEvent(button, &release);
                };
                // 面板默认隐藏（与原版一致），测量前先展开
                QPushButton *extCmdToggle = nullptr;
                for (QPushButton *button : window.findChildren<QPushButton *>()) {
                    if (button->toolTip() == QStringLiteral("扩展指令")) {
                        extCmdToggle = button;
                    }
                }
                const bool wasEnabled = extCmdToggle != nullptr && extCmdToggle->isChecked();
                if (extCmdToggle != nullptr && !wasEnabled) {
                    extCmdToggle->setChecked(true);
                    QApplication::processEvents();
                }
                // 全新配置下命令列表为空（python 也允许空列表），行级断言会全部落空：
                // 先补足 3 行，断言结束后删除，保证自检在任何配置下都有效
                int seededRows = 0;
                if (panel != nullptr) {
                    const auto rowCount = [panel]() {
                        int count = 0;
                        for (QPushButton *button : panel->findChildren<QPushButton *>()) {
                            if (button->objectName() == QStringLiteral("rowSendButton")) {
                                ++count;
                            }
                        }
                        return count;
                    };
                    // 行级断言需要至少 2~3 行：用最后一行的行内 ➕ 补足（底部 ➕ 已删除，
                    // 面板本身保证空配置也有一行，见 ExtCommandPanel::loadCommands）
                    while (rowCount() < 3) {
                        QPushButton *insertButton = nullptr;
                        int lowestY = -1;
                        for (QPushButton *button : panel->findChildren<QPushButton *>()) {
                            if (button->toolTip() != QStringLiteral("在下方插入命令行")) {
                                continue;
                            }
                            const int y = button->mapTo(panel, QPoint(0, 0)).y();
                            if (y > lowestY) {
                                lowestY = y;
                                insertButton = button;
                            }
                        }
                        if (insertButton == nullptr) {
                            break;
                        }
                        insertButton->click();
                        QApplication::processEvents();
                        ++seededRows;
                    }
                }
                if (panel != nullptr) {
                    for (QLabel *label : panel->findChildren<QLabel *>()) {
                        if (label->text() == QStringLiteral("扩展指令")) {
                            hasTitle = true;
                        }
                    }
                    int sendButtons = 0;
                    int emojiButtons = 0;
                    int insertRowButtons = 0;
                    int iconButtons = 0;
                    for (QPushButton *button : panel->findChildren<QPushButton *>()) {
                        if (button->objectName() == QStringLiteral("rowSendButton")) {
                            ++sendButtons;
                            structureOk = structureOk && button->width() == 44 && button->height() == 32;
                        } else if (button->objectName() == QStringLiteral("emojiButton")) {
                            ++emojiButtons;
                            if (!button->icon().isNull()) {
                                ++iconButtons;
                            }
                            if (button->toolTip() == QStringLiteral("在下方插入命令行")) {
                                ++insertRowButtons;
                            }
                        }
                    }
                    // 每行 4 个 emoji 按钮（📄/🔚/✖ + 行内 ➕），另有 2 个配置按钮（底部 ➕ 已删除）
                    structureOk = structureOk && !hasTitle && sendButtons >= 1
                        && emojiButtons == sendButtons * 4 + 2
                        && insertRowButtons == sendButtons;
                    // 回归防护：所有 emoji 按钮都必须是 PNG 图标。曾出现两种不一致：
                    // 🔚 用文本会渲染成蓝色 "END" 方块；配置按钮用 ＋/✕ 文本字形与行内图标风格不符
                    structureOk = structureOk && iconButtons == emojiButtons;
                    // 回归防护：配置文件行的 ✕/＋ 必须与行内同名按钮同尺寸、同顺序（都是删除在前、
                    // 添加在后），否则同一对图标在两处的大小和左右位置都不同
                    {
                        QPushButton *cfgDelete = nullptr;
                        QPushButton *cfgAdd = nullptr;
                        QPushButton *rowDelete = nullptr;
                        QPushButton *rowAdd = nullptr;
                        for (QPushButton *button : panel->findChildren<QPushButton *>()) {
                            const QString tip = button->toolTip();
                            if (tip == QStringLiteral("双击删除当前配置文件")
                                || tip == QStringLiteral("双击重置当前配置文件")) {
                                cfgDelete = button;
                            } else if (tip == QStringLiteral("新建配置文件")) {
                                cfgAdd = button;
                            } else if (tip == QStringLiteral("双击删除命令行")) {
                                rowDelete = button;
                            } else if (tip == QStringLiteral("在下方插入命令行")) {
                                rowAdd = button;
                            }
                        }
                        const bool headerExists = cfgDelete != nullptr && cfgAdd != nullptr
                            && rowDelete != nullptr && rowAdd != nullptr;
                        bool headerOk = headerExists;
                        if (headerExists) {
                            // 与行内按钮同尺寸、同图标尺寸
                            headerOk = cfgDelete->size() == rowDelete->size()
                                && cfgAdd->size() == rowAdd->size()
                                && cfgDelete->iconSize() == rowDelete->iconSize()
                                && cfgAdd->iconSize() == rowAdd->iconSize();
                            // 两处的「删除 ✕ → 添加 ＋」左右顺序一致
                            const int cfgOrder =
                                cfgDelete->mapTo(panel, QPoint(0, 0)).x()
                                - cfgAdd->mapTo(panel, QPoint(0, 0)).x();
                            const int rowOrder =
                                rowDelete->mapTo(panel, QPoint(0, 0)).x()
                                - rowAdd->mapTo(panel, QPoint(0, 0)).x();
                            headerOk = headerOk && cfgOrder < 0 && rowOrder < 0;
                        }
                        std::fprintf(stderr,
                                     "[selftest] extHeaderOk=%d cfg=%dx%d/%dx%d row=%dx%d/%dx%d icon=%dx%d\n",
                                     int(headerOk),
                                     cfgAdd != nullptr ? cfgAdd->width() : -1,
                                     cfgAdd != nullptr ? cfgAdd->height() : -1,
                                     cfgDelete != nullptr ? cfgDelete->width() : -1,
                                     cfgDelete != nullptr ? cfgDelete->height() : -1,
                                     rowAdd != nullptr ? rowAdd->width() : -1,
                                     rowAdd != nullptr ? rowAdd->height() : -1,
                                     rowDelete != nullptr ? rowDelete->width() : -1,
                                     rowDelete != nullptr ? rowDelete->height() : -1,
                                     cfgAdd != nullptr ? cfgAdd->iconSize().width() : -1,
                                     cfgAdd != nullptr ? cfgAdd->iconSize().height() : -1);
                        std::fflush(stderr);
                        structureOk = structureOk && headerOk;
                    }
                    // 回归防护：每行输入框内需有换行符幽灵提示（python ghost_lbl）,
                    // 且「可见」必须与「放得下」一致、可见时其左边缘必须落在正文右侧
                    // （曾因 QSS padding 未计入起点，导致 \r\n 压在指令末尾文字上）
                    int ghosts = 0;
                    int ghostOverlap = 0;
                    int ghostOffsetBad = 0;
                    for (QLabel *label : panel->findChildren<QLabel *>()) {
                        auto *rowInput = qobject_cast<QLineEdit *>(label->parentWidget());
                        if (rowInput == nullptr || label->text().isEmpty()) {
                            continue;
                        }
                        ++ghosts;
                        const QFontMetrics metrics(rowInput->font());
                        const int textWidth = metrics.horizontalAdvance(rowInput->displayText());
                        // 与 ExtCommandPanel 保持同样的保守内边距（QSS QLineEdit padding 6px）
                        const int available = rowInput->width() - 2 * 6 - 2;
                        const bool fits = textWidth + label->sizeHint().width() + 8 <= available;
                        if (label->isVisible() != fits) {
                            ++ghostOverlap;
                        } else if (fits
                                   && (label->x() < textWidth + 4
                                       || label->x() + label->width() > rowInput->width() - 1)) {
                            ++ghostOffsetBad;
                        }
                    }
                    structureOk = structureOk && ghosts == sendButtons && ghostOverlap == 0
                        && ghostOffsetBad == 0;
                    // 回归防护：幽灵提示 \r\n 的字体必须与同行输入框一致。全局 QSS 给 QLabel
                    // 指定了 UI 字体（Microsoft YaHei UI 10pt），会盖掉控件上的 setFont，曾导致
                    // 提示文字与输入框的显示字体（11pt）不一致
                    int ghostFontOk = 0;
                    int ghostFontBad = 0;
                    for (QLabel *label : panel->findChildren<QLabel *>()) {
                        auto *rowInput = qobject_cast<QLineEdit *>(label->parentWidget());
                        if (rowInput == nullptr || label->text().isEmpty()) {
                            continue;
                        }
                        if (label->font().family() == rowInput->font().family()
                            && label->font().pointSize() == rowInput->font().pointSize()) {
                            ++ghostFontOk;
                        } else {
                            ++ghostFontBad;
                        }
                    }
                    structureOk = structureOk && ghostFontOk == ghosts && ghostFontBad == 0;
                    // 功能回归：行内 ➕ 必须在其所在行的正下方插入一条空命令行（python 版没有此按钮）
                    const auto rowInputs = [panel]() {
                        QVector<QLineEdit *> result;
                        for (QLineEdit *edit : panel->findChildren<QLineEdit *>()) {
                            if (qobject_cast<QComboBox *>(edit->parentWidget()) == nullptr) {
                                result.append(edit);
                            }
                        }
                        return result;
                    };
                    const QVector<QLineEdit *> inputsBefore = rowInputs();
                    // 回归防护：磁盘上存在但索引里没有的 cmd_N.json 必须被采用，且启动时
                    // 写回的索引要与实际加载的配置一致。loadIndex() 曾把 index.json 的读句柄
                    // 留到 saveIndex() 之后，Windows 上 QSaveFile 覆盖失败 → 索引永远不更新。
                    {
                        auto *configCombo = panel->findChild<QComboBox *>("configCombo");
                        int indexed = -1;
                        QFile indexFile(QDir(QCoreApplication::applicationDirPath())
                                            .filePath("auto-gen/cmd/index.json"));
                        if (indexFile.open(QIODevice::ReadOnly)) {
                            indexed = QJsonDocument::fromJson(indexFile.readAll())
                                          .object().value("files").toArray().size();
                        }
                        const bool indexOk = configCombo != nullptr && indexed == configCombo->count();
                        std::fprintf(stderr, "[selftest] configIndexOk=%d combo=%d indexed=%d\n",
                                     int(indexOk),
                                     configCombo != nullptr ? configCombo->count() : -1, indexed);
                        std::fflush(stderr);
                        structureOk = structureOk && indexOk;
                    }
                    // 回归防护：各行高度一致、纵向间距均匀（用户反馈快捷指令「有的高有的低」）
                    {
                        QString rowGeom;
                        bool rowsEven = true;
                        int firstHeight = 0;
                        int firstPitch = 0;
                        int previousY = 0;
                        for (int index = 0; index < inputsBefore.size(); ++index) {
                            QWidget *row = inputsBefore.at(index)->parentWidget();
                            const int rowY = row->mapTo(panel, QPoint(0, 0)).y();
                            const int rowHeight = row->height();
                            QLabel *rowGhost = nullptr;
                            for (QLabel *label : inputsBefore.at(index)->findChildren<QLabel *>()) {
                                if (!label->text().isEmpty()) {
                                    rowGhost = label;
                                }
                            }
                            int rowButtonFontSize = 0;
                            for (QPushButton *button : row->findChildren<QPushButton *>()) {
                                if (button->objectName() == QStringLiteral("rowSendButton")) {
                                    rowButtonFontSize = button->font().pointSize();
                                }
                            }
                            rowGeom += QStringLiteral("[y=%1 h=%2 in=%3 ghost=%4 btnFont=%5]")
                                           .arg(rowY)
                                           .arg(rowHeight)
                                           .arg(inputsBefore.at(index)->height())
                                           .arg(rowGhost != nullptr ? rowGhost->height() : -1)
                                           .arg(rowButtonFontSize);
                            // 同一行内输入框与行号按钮字号必须一致（曾因控件字号不同而「有的高有的低」）
                            rowsEven = rowsEven
                                && rowButtonFontSize == inputsBefore.at(index)->font().pointSize();
                            if (index == 0) {
                                firstHeight = rowHeight;
                            } else {
                                rowsEven = rowsEven && rowHeight == firstHeight;
                                const int pitch = rowY - previousY;
                                if (index == 1) {
                                    firstPitch = pitch;
                                } else {
                                    rowsEven = rowsEven && pitch == firstPitch;
                                }
                            }
                            previousY = rowY;
                        }
                        std::fprintf(stderr, "[selftest] extRowGeom %s even=%d\n", qPrintable(rowGeom),
                                     int(rowsEven));
                        std::fflush(stderr);
                        structureOk = structureOk && rowsEven;
                    }
                    // 回归防护：当前行号和最大两位数行号都必须完整落在按钮内容区里。
                    {
                        QString numberGeom;
                        bool numberFits = true;
                        for (QPushButton *button : panel->findChildren<QPushButton *>()) {
                            if (button->objectName() != QStringLiteral("rowSendButton")) {
                                continue;
                            }
                            QStyleOptionButton option;
                            option.initFrom(button);
                            const QRect contents = button->style()->subElementRect(
                                QStyle::SE_PushButtonContents, &option, button);
                            const int textWidth =
                                button->fontMetrics().horizontalAdvance(button->text());
                            numberGeom += QStringLiteral("[%1 %2>%3]")
                                              .arg(button->text())
                                              .arg(textWidth)
                                              .arg(contents.width());
                            const int maxNumberWidth =
                                button->fontMetrics().horizontalAdvance(QStringLiteral("99"));
                            numberFits = numberFits && textWidth <= contents.width()
                                && maxNumberWidth <= contents.width();
                        }
                        std::fprintf(stderr, "[selftest] extRowNumber %s fits=%d\n",
                                     qPrintable(numberGeom), int(numberFits));
                        std::fflush(stderr);
                        structureOk = structureOk && numberFits;
                    }
                    // 回归防护（反向）：短文本时幽灵提示必须可见，避免「一律隐藏」式回归
                    bool ghostShownOk = false;
                    if (!inputsBefore.isEmpty()) {
                        const int originalPanelWidth = panel->width();
                        if (panel->width() < 420) {
                            panel->resize(480, panel->height());
                            QApplication::processEvents();
                        }
                        QLineEdit *probeInput = inputsBefore.first();
                        const QString probeOriginal = probeInput->text();
                        probeInput->setText(QStringLiteral("AT"));
                        QApplication::processEvents();
                        for (QLabel *label : probeInput->findChildren<QLabel *>()) {
                            if (!label->text().isEmpty()) {
                                ghostShownOk = label->isVisible();
                            }
                        }
                        probeInput->setText(probeOriginal);
                        QApplication::processEvents();
                        panel->resize(originalPanelWidth, panel->height());
                        QApplication::processEvents();
                    }
                    structureOk = structureOk && ghostShownOk;
                    QPushButton *insertButton = nullptr;
                    for (QPushButton *button : panel->findChildren<QPushButton *>()) {
                        if (button->toolTip() == QStringLiteral("在下方插入命令行")) {
                            insertButton = button;
                            break;
                        }
                    }
                    bool insertOk = insertButton != nullptr && inputsBefore.size() == sendButtons
                        && sendButtons >= 2;
                    if (insertOk) {
                        QWidget *rowContainer = insertButton->parentWidget();
                        const int rowY = rowContainer->mapTo(panel, QPoint(0, 0)).y();
                        insertButton->click();
                        QApplication::processEvents();
                        const QVector<QLineEdit *> inputsAfter = rowInputs();
                        QLineEdit *inserted = nullptr;
                        for (QLineEdit *edit : inputsAfter) {
                            if (!inputsBefore.contains(edit)) {
                                inserted = edit;
                                break;
                            }
                        }
                        insertOk = inserted != nullptr && inputsAfter.size() == inputsBefore.size() + 1
                            && inserted->text().isEmpty();
                        if (insertOk) {
                            // 新行必须落在点击行的下方、且在原第二行（插入后被挤下去）的上方
                            const int insertedY = inserted->mapTo(panel, QPoint(0, 0)).y();
                            insertOk = insertedY > rowY
                                && insertedY < inputsBefore.at(1)->mapTo(panel, QPoint(0, 0)).y();
                            // 还原现场：删掉刚插入的行；saveCommands 有 200ms 防抖，此处不会落盘
                            QWidget *insertedRow = inserted->parentWidget();
                            for (QPushButton *button : insertedRow->findChildren<QPushButton *>()) {
                                if (button->toolTip() == QStringLiteral("双击删除命令行")) {
                                    doubleClick(button);
                                    QApplication::processEvents();
                                    break;
                                }
                            }
                        }
                    }
                    structureOk = structureOk && insertOk;
                    const int panelWidth = panel->width();
                    const int windowWidth = window.width();
                    structureOk = structureOk && panelWidth > windowWidth / 5
                        && panelWidth < windowWidth / 2;
                    std::fprintf(stderr,
                        "[selftest] extPanelOk=%d rows=%d emoji=%d icons=%d insert=%d ghosts=%d ghostOverlap=%d"
                        " insertOk=%d panelW=%d winW=%d title=%d ghostFont=%d/%d\n",
                        int(structureOk), sendButtons, emojiButtons, iconButtons, insertRowButtons,
                        ghosts, ghostOverlap, int(insertOk), panelWidth, windowWidth, int(hasTitle),
                        ghostFontOk, ghostFontBad);
                } else {
                    std::fprintf(stderr, "[selftest] extPanelOk=0 (panel not found)\n");
                }
                // 还原现场：删掉为断言补的空行。补的行都在末尾，必须从末尾删，否则会误删
                // 用户已有指令（saveCommands 有 200ms 防抖，此处不会落盘）
                for (int i = 0; i < seededRows && panel != nullptr; ++i) {
                    QPushButton *lastDelete = nullptr;
                    int lowestY = -1;
                    for (QPushButton *button : panel->findChildren<QPushButton *>()) {
                        if (button->toolTip() != QStringLiteral("双击删除命令行")) {
                            continue;
                        }
                        const int y = button->mapTo(panel, QPoint(0, 0)).y();
                        if (y > lowestY) {
                            lowestY = y;
                            lastDelete = button;
                        }
                    }
                    if (lastDelete == nullptr) {
                        break;
                    }
                    doubleClick(lastDelete);
                    QApplication::processEvents();
                }
                if (extCmdToggle != nullptr && !wasEnabled) {
                    extCmdToggle->setChecked(false);
                    QApplication::processEvents();
                }
                std::fflush(stderr);
                passed = passed && structureOk;
            }
                        // 回归防护：发送列对齐 python SendPanel._sync_right_col_sizes
            // （发送按钮 80x80 正方形、间隔输入 80x38 同宽同 x，两者左右边缘必须对齐）
            {
                auto *sendButton = window.findChild<QPushButton *>("sendButton");
                auto *msInput = window.findChild<QLineEdit *>("msInput");
                bool sendColOk = sendButton != nullptr && msInput != nullptr;
                if (sendColOk) {
                    const int sendSide = 38 + 4 + 38;
                    sendColOk = sendButton->width() == sendSide && sendButton->height() == sendSide
                        && msInput->width() == sendSide && msInput->height() == 38
                        && msInput->validator() != nullptr
                        && msInput->placeholderText() == QStringLiteral(" ms ")
                        && sendButton->mapTo(&window, QPoint(0, 0)).x()
                            == msInput->mapTo(&window, QPoint(0, 0)).x()
                        && sendButton->mapTo(&window, QPoint(0, 0)).y() < msInput->mapTo(&window, QPoint(0, 0)).y()
                        && msInput->text().toInt() == 1000;
                }
                std::fprintf(stderr,
                    "[selftest] sendColOk=%d btn=%dx%d min=%dx%d max=%dx%d hint=%dx%d ms=%dx%d sameX=%d\n",
                    int(sendColOk), sendButton ? sendButton->width() : -1,
                    sendButton ? sendButton->height() : -1,
                    sendButton ? sendButton->minimumWidth() : -1,
                    sendButton ? sendButton->minimumHeight() : -1,
                    sendButton ? sendButton->maximumWidth() : -1,
                    sendButton ? sendButton->maximumHeight() : -1,
                    sendButton ? sendButton->sizeHint().width() : -1,
                    sendButton ? sendButton->sizeHint().height() : -1,
                    msInput ? msInput->width() : -1,
                    msInput ? msInput->height() : -1,
                    int(sendButton != nullptr && msInput != nullptr
                        && sendButton->mapTo(&window, QPoint(0, 0)).x()
                            == msInput->mapTo(&window, QPoint(0, 0)).x()));
                std::fflush(stderr);
                passed = passed && sendColOk;
            }

            const bool autoSaveWasEnabled = autoSaveButton->isChecked();
            if (autoSaveWasEnabled) {
                autoSaveButton->click();
            }
            const bool autoSaveIdleOk = logStatus->text().isEmpty();
            autoSaveButton->click();
            const bool autoSaveWaitOk =
                logStatus->text().contains(QStringLiteral("等待串口连接"));
            const QString waitText = logStatus->text();
            autoSaveButton->click();
            const bool autoSaveClearedOk = logStatus->text().isEmpty();
            std::fprintf(stderr, "[selftest] autoSaveStatus idle=%d wait=%d cleared=%d text='%s'\n",
                         int(autoSaveIdleOk), int(autoSaveWaitOk), int(autoSaveClearedOk),
                         waitText.toUtf8().constData());
            std::fflush(stderr);
            passed = passed && autoSaveIdleOk && autoSaveWaitOk && autoSaveClearedOk;
            if (autoSaveWasEnabled) {
                autoSaveButton->click();
            }
            xmodemButton->click();
            auto *xmodemDialog = window.findChild<QDialog *>("xmodemDialog");
            const bool dialogShown = xmodemDialog != nullptr && xmodemDialog->isVisible();
            if (dialogShown) {
                auto *fastBaudCombo =
                    xmodemDialog->findChild<QComboBox *>("aicFastBaudCombo");
                auto *fastBaudCheck =
                    xmodemDialog->findChild<QCheckBox *>("aicFastBaudCheck");
                const bool fastBaudOptionsOk = fastBaudCombo != nullptr
                    && fastBaudCheck != nullptr && fastBaudCombo->count() == 3
                    && fastBaudCombo->itemData(0).toInt() == 2000000
                    && fastBaudCombo->itemData(1).toInt() == 4000000
                    && fastBaudCombo->itemData(2).toInt() == 5000000
                    && fastBaudCombo->isEnabled() == fastBaudCheck->isChecked();
                std::fprintf(stderr, "[selftest] fastBaudOptionsOk=%d\n",
                             int(fastBaudOptionsOk));
                std::fflush(stderr);
                passed = passed && fastBaudOptionsOk;
                // 回归防护：下拉弹窗曾有原生浅色白边（缺深色 QPalette）
                auto *historyCombo = xmodemDialog->findChild<QComboBox *>("historyCombo");
                if (historyCombo != nullptr) {
                    // 临时追加条目以触发滚动条路径（原生白边最易出现在滚动条底）
                    const QSignalBlocker blocker(historyCombo);
                    const int originalCount = historyCombo->count();
                    const int originalIndex = historyCombo->currentIndex();
                    for (int i = 0; i < 15; ++i) {
                        historyCombo->addItem(QStringLiteral(
                            "selftest-filler-%1 (Z:/workspace/very/long/path/firmware_image).bin").arg(i));
                    }
                    historyCombo->showPopup();
                    QApplication::processEvents();
                    const QImage popup = historyCombo->view()->window()->grab().toImage();
                    int pureWhite = 0;
                    for (int y = 0; y < popup.height(); ++y) {
                        for (int x = 0; x < popup.width(); ++x) {
                            const QColor px = popup.pixelColor(x, y);
                            if (qMin(px.red(), qMin(px.green(), px.blue())) > 250) {
                                ++pureWhite;
                            }
                        }
                    }
                    historyCombo->hidePopup();
                    QApplication::processEvents();
                    while (historyCombo->count() > originalCount) {
                        historyCombo->removeItem(historyCombo->count() - 1);
                    }
                    historyCombo->setCurrentIndex(originalIndex);
                    std::fprintf(stderr, "[selftest] popup %dx%d pureWhite=%d\n",
                                 popup.width(), popup.height(), pureWhite);
                    std::fflush(stderr);
                    passed = passed && pureWhite == 0;
                } else {
                    passed = false;
                }
                // 回归防护：XMODEM 对话框的关闭按钮必须与主窗口标题栏一致（20x20 圆点），
                // 且控件字体与主窗口一致（对话框自身样式表曾把按钮撑成 42x38、字号/配色跑偏）
                auto *dialogClose =
                    xmodemDialog->findChild<QPushButton *>(QStringLiteral("windowCloseButton"));
                auto *mainClose =
                    window.findChild<QPushButton *>(QStringLiteral("windowCloseButton"));
                auto *dialogEdit = xmodemDialog->findChild<QLineEdit *>();
                auto *mainEdit = window.findChild<QLineEdit *>(QStringLiteral("noteEdit"));
                QPushButton *bootButton = nullptr;
                QPushButton *startButton = nullptr;
                QPushButton *transferButton = nullptr;
                QPushButton *flashButton = nullptr;
                QPushButton *stopButton = nullptr;
                for (QPushButton *button : xmodemDialog->findChildren<QPushButton *>()) {
                    if (button->text() == QStringLiteral("BOOT")) {
                        bootButton = button;
                    } else if (button->text() == QStringLiteral("开始烧录")) {
                        startButton = button;
                    } else if (button->text() == QStringLiteral("开始传输文件")) {
                        transferButton = button;
                    } else if (button->text() == QStringLiteral("导出整片Flash")) {
                        flashButton = button;
                    } else if (button->text() == QStringLiteral("停止")) {
                        stopButton = button;
                    }
                }
                const auto gap = [](QPushButton *left, QPushButton *right) {
                    return left != nullptr && right != nullptr
                        && right->mapToGlobal(QPoint(0, 0)).x()
                            - (left->mapToGlobal(QPoint(0, 0)).x() + left->width()) == 6;
                };
                const bool xmodemButtonsOk = bootButton != nullptr && startButton != nullptr
                    && transferButton != nullptr && flashButton != nullptr && stopButton != nullptr
                    && bootButton->height() == 28 && startButton->height() == 28
                    && transferButton->height() == 28 && flashButton->height() == 28
                    && stopButton->height() == 28
                    && bootButton->y() == startButton->y()
                    && startButton->y() == transferButton->y()
                    && transferButton->y() == flashButton->y()
                    && flashButton->y() == stopButton->y()
                    && gap(bootButton, startButton) && gap(startButton, transferButton)
                    && gap(transferButton, flashButton) && gap(flashButton, stopButton);
                const bool dialogChromeOk = dialogClose != nullptr && mainClose != nullptr
                    && dialogClose->size() == mainClose->size()
                    && dialogEdit != nullptr && mainEdit != nullptr
                    && dialogEdit->font().family() == mainEdit->font().family()
                    && dialogEdit->font().pointSize() == mainEdit->font().pointSize()
                    && dialogEdit->height() == mainEdit->height() && xmodemButtonsOk;
                std::fprintf(stderr,
                             "[selftest] xmodemChromeOk=%d buttons=%d close=%dx%d mainClose=%dx%d editH=%d/%d\n",
                             int(dialogChromeOk),
                             int(xmodemButtonsOk),
                             dialogClose != nullptr ? dialogClose->width() : -1,
                             dialogClose != nullptr ? dialogClose->height() : -1,
                             mainClose != nullptr ? mainClose->width() : -1,
                             mainClose != nullptr ? mainClose->height() : -1,
                             dialogEdit != nullptr ? dialogEdit->height() : -1,
                             mainEdit != nullptr ? mainEdit->height() : -1);
                std::fflush(stderr);
                passed = passed && dialogChromeOk;
                // 回归防护：选择固件后擦除长度自动按文件大小向上对齐到 64KB。
                // 实测擦除耗时与长度成正比（写入态约 0.6MB/s），多擦的区间是纯等待。
                auto *fileEdit = xmodemDialog->findChild<QLineEdit *>(QStringLiteral("firmwarePathEdit"));
                auto *eraseEdit = xmodemDialog->findChild<QLineEdit *>(QStringLiteral("eraseLengthEdit"));
                bool eraseSuggestionOk = false;
                if (fileEdit != nullptr && eraseEdit != nullptr) {
                    const QString tempPath =
                        QDir::temp().filePath(QStringLiteral("selftest_fw_1152544.bin"));
                    const QByteArray payload(1152544, '\0');
                    QFile tempFile(tempPath);
                    if (tempFile.open(QIODevice::WriteOnly)) {
                        tempFile.write(payload);
                        tempFile.close();
                    }
                    fileEdit->setText(tempPath);
                    QApplication::processEvents();
                    bool eraseParsed = false;
                    const quint32 suggested = eraseEdit->text().trimmed().toUInt(&eraseParsed, 0);
                    eraseSuggestionOk = eraseParsed && suggested == 0x120000;
                    std::fprintf(stderr,
                                 "[selftest] eraseSuggestionOk=%d value=0x%X expected=0x120000\n",
                                 int(eraseSuggestionOk), suggested);
                    std::fflush(stderr);
                    fileEdit->clear();
                    QFile::remove(tempPath);
                }
                passed = passed && eraseSuggestionOk;
                xmodemDialog->hide();
            }
            // 回归防护：Ctrl+A / Ctrl+C 必须拿到完整纯文本（对齐 python _normalized_selection_text）。
            // QPlainTextEdit 默认复制会把段落分隔符留成 U+2029 并原样带上 \x00 等控制符，
            // 外部应用粘贴时会提前截断，表现为「全选复制只得到一部分」。
            {
                const QString originalText = receiveView->toPlainText();
                receiveView->setPlainText(QStringLiteral("clip1\nclip2\nclip3\nclip4")
                                          + QChar(0x0000) + QStringLiteral("clip5"));
                receiveView->selectAll();
                QKeyEvent copyEvent(QEvent::KeyPress, Qt::Key_C, Qt::ControlModifier);
                QApplication::sendEvent(receiveView, &copyEvent);
                const QString copied = QApplication::clipboard()->text();
                // 期望值 = 文档文本按同一规则归一（CRLF→LF、去掉 C0 控制符）
                QString expected;
                for (const QChar character : receiveView->toPlainText()) {
                    if (character != QLatin1Char('\r')
                        && (character == QLatin1Char('\n') || character == QLatin1Char('\t')
                            || character.unicode() >= 0x20)) {
                        expected.append(character);
                    }
                }
                const bool clipboardOk = !copied.isEmpty() && copied == expected
                    && !copied.contains(QChar(0x2029)) && !copied.contains(QChar(0x0000));
                std::fprintf(stderr,
                             "[selftest] clipboardOk=%d len=%d expected=%d ctrl=%d lines=%d\n",
                             int(clipboardOk), copied.size(), expected.size(),
                             int(copied.contains(QChar(0x2029))),
                             int(copied.split(QLatin1Char('\n')).size()));
                std::fflush(stderr);
                passed = passed && clipboardOk;
                receiveView->setPlainText(originalText);
            }
            // 回归防护：接收区选中内容时必须显示「选中: N Byte」浮层，且贴右下角
            // （对齐 python receive_panel._sel_label；曾整体缺失）
            {
                auto *selLabel = window.findChild<QLabel *>(QStringLiteral("receiveSelBytesLabel"));
                const QString originalText = receiveView->toPlainText();
                receiveView->setPlainText(QStringLiteral("sel1\nsel2"));
                receiveView->selectAll();
                QApplication::processEvents();
                bool labelOk = selLabel != nullptr && selLabel->isVisible()
                    && selLabel->text() == QStringLiteral("选中: 10 Byte");
                bool geometryOk = false;
                if (labelOk) {
                    const QRect rect = selLabel->geometry();
                    geometryOk = rect.right() == receiveView->width() - 21
                        && rect.bottom() == receiveView->height() - 7;
                }
                QTextCursor cursor = receiveView->textCursor();
                cursor.movePosition(QTextCursor::End);
                receiveView->setTextCursor(cursor);
                QApplication::processEvents();
                const bool hiddenOk = selLabel != nullptr && !selLabel->isVisible();
                std::fprintf(stderr,
                             "[selftest] receiveSelOk=%d text='%s' geo=%d rect=%d,%d %dx%d view=%dx%d hidden=%d\n",
                             int(labelOk && geometryOk && hiddenOk),
                             selLabel != nullptr ? qPrintable(selLabel->text()) : "-",
                             int(geometryOk),
                             selLabel != nullptr ? selLabel->x() : -1,
                             selLabel != nullptr ? selLabel->y() : -1,
                             selLabel != nullptr ? selLabel->width() : -1,
                             selLabel != nullptr ? selLabel->height() : -1,
                             receiveView->width(), receiveView->height(), int(hiddenOk));
                std::fflush(stderr);
                passed = passed && labelOk && geometryOk && hiddenOk;
                receiveView->setPlainText(originalText);
            }
            // 回归防护：窗口不能有可见的非客户区边框（DWM 扩展边框必须等于窗口矩形）。
            // 带 WS_THICKFRAME 的窗口 Windows 会留出约 6px 边框，静止时是顶部白边、
            // 激活/去激活时还会被系统重绘，靠 nativeEvent 的 WM_NCCALCSIZE 抵消。
            // 同时校验窗口仍带 WS_THICKFRAME（去掉它 DefWindowProc 就不执行边缘拖拽缩放了）。
#ifdef Q_OS_WIN
            {
                const HWND hwnd = reinterpret_cast<HWND>(window.winId());
                RECT windowRect{};
                RECT extendedFrame{};
                ::GetWindowRect(hwnd, &windowRect);
                ::DwmGetWindowAttribute(hwnd, 9 /*DWMWA_EXTENDED_FRAME_BOUNDS*/,
                                        &extendedFrame, sizeof(extendedFrame));
                const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
                const bool noFrame = extendedFrame.left == windowRect.left
                    && extendedFrame.top == windowRect.top
                    && extendedFrame.right == windowRect.right
                    && extendedFrame.bottom == windowRect.bottom;
                const bool thickFrame = (style & WS_THICKFRAME) != 0;
                // 边缘缩放命中（WM_NCHITTEST 的 lParam 是屏幕坐标，需要先换算）
                const auto hitTestAt = [&window](const QPoint &clientPosition) {
                    const QPoint global = window.mapToGlobal(clientPosition);
                    return int(::SendMessageW(reinterpret_cast<HWND>(window.winId()),
                                              WM_NCHITTEST, 0,
                                              MAKELPARAM(global.x(), global.y())));
                };
                const int left = hitTestAt(QPoint(2, window.height() / 2));
                const int bottom = hitTestAt(QPoint(window.width() / 2, window.height() - 3));
                const bool resizeHits = left == HTLEFT && bottom == HTBOTTOM;
                const bool frameOk = noFrame && thickFrame && resizeHits;
                std::fprintf(stderr,
                             "[selftest] noNativeFrameOk=%d sameFrame=%d thickFrame=%d hits=%d/%d style=0x%08lX\n",
                             int(frameOk), int(noFrame), int(thickFrame), left, bottom,
                             static_cast<unsigned long>(style));
                std::fflush(stderr);
                passed = passed && frameOk;
            }
#endif
            // 回归防护：最大化/还原不得让扩展指令面板变窄。曾按「当前像素 × 窗口宽度比例」
            // 缩放面板，与 clampExtCmdWidth 叠加成两次收窄（1286 宽下 436 → 最大化 576 →
            // 还原 292），每最大化一次就窄一截；现在改为按保存的区间位置重算，必须幂等。
            {
                auto *panel = window.findChild<QWidget *>("commandPanel");
                QPushButton *extCmdToggle = nullptr;
                for (QPushButton *button : window.findChildren<QPushButton *>()) {
                    if (button->toolTip() == QStringLiteral("扩展指令")) {
                        extCmdToggle = button;
                        break;
                    }
                }
                const bool wasEnabled = extCmdToggle != nullptr && extCmdToggle->isChecked();
                if (extCmdToggle != nullptr && !wasEnabled) {
                    extCmdToggle->setChecked(true);
                    QApplication::processEvents();
                }
                bool resizeOk = panel != nullptr && panel->isVisible();
                int normalWidth = 0;
                int maximizedWidth = 0;
                if (resizeOk) {
                    const auto pump = [&window](bool maximized) {
                        window.setWindowState(maximized ? Qt::WindowMaximized : Qt::WindowNoState);
                        for (int i = 0; i < 50 && window.isMaximized() != maximized; ++i) {
                            QApplication::processEvents(QEventLoop::AllEvents, 20);
                        }
                        for (int i = 0; i < 3; ++i) {
                            QApplication::processEvents(QEventLoop::AllEvents, 20);
                        }
                    };
                    normalWidth = panel->width();
                    const int normalWindowWidth = window.width();
                    pump(true);
                    const bool windowGrew = window.width() > normalWindowWidth;
                    const int maximizedWindowWidth = window.width();
                    maximizedWidth = panel->width();
                    pump(false);
                    if (qEnvironmentVariableIsSet("UART_DEBUG_RESIZE")) {
                        std::fprintf(stderr,
                                     "[selftest] resizeDiag normalWinW=%d maxWinW=%d grew=%d "
                                     "normal=%d max=%d restoredWinW=%d\n",
                                     normalWindowWidth, maximizedWindowWidth, int(windowGrew),
                                     normalWidth, maximizedWidth, window.width());
                    }
                    resizeOk = (!windowGrew || maximizedWidth > normalWidth)
                        && panel->width() == normalWidth;
                }                std::fprintf(stderr,
                             "[selftest] extPanelResizeOk=%d normal=%d maximized=%d restored=%d\n",
                             int(resizeOk), normalWidth, maximizedWidth,
                             panel != nullptr ? panel->width() : -1);
                std::fflush(stderr);
                if (extCmdToggle != nullptr && !wasEnabled) {
                    extCmdToggle->setChecked(false);
                    QApplication::processEvents();
                }
                passed = passed && resizeOk;
            }

            {
                QPushButton *clearReceiveButton = nullptr;
                QPushButton *autoScrollButton = nullptr;
                QPushButton *terminalModeButton = nullptr;
                for (QPushButton *button : window.findChildren<QPushButton *>()) {
                    if (button->toolTip() == QStringLiteral("清空接收区")) {
                        clearReceiveButton = button;
                    } else if (button->toolTip() == QStringLiteral("自动滚动")) {
                        autoScrollButton = button;
                    } else if (button->toolTip() == QStringLiteral("终端模式")) {
                        terminalModeButton = button;
                    }
                }
                auto *serial = window.findChild<SerialController *>();
                auto *terminalView = qobject_cast<TerminalView *>(receiveView);
                bool manualAutoScrollOk = clearReceiveButton != nullptr
                    && autoScrollButton != nullptr && terminalModeButton != nullptr
                    && serial != nullptr && terminalView != nullptr;
                if (manualAutoScrollOk) {
                    const bool wasTerminal = terminalModeButton->isChecked();
                    const bool wasAutoScroll = autoScrollButton->isChecked();
                    if (wasTerminal) {
                        terminalModeButton->setChecked(false);
                    }
                    autoScrollButton->setChecked(true);
                    clearReceiveButton->click();
                    QByteArray initialLines;
                    for (int index = 0; index < 100; ++index) {
                        initialLines.append("manual-");
                        initialLines.append(QByteArray::number(index).rightJustified(3, '0'));
                        initialLines.append("\r\n");
                    }
                    serial->injectReceivedForTest(initialLines);
                    QApplication::processEvents(QEventLoop::AllEvents, 50);
                    QScrollBar *bar = receiveView->verticalScrollBar();
                    bar->setValue(qMin(20, bar->maximum()));
                    QApplication::processEvents();
                    const int savedScroll = bar->value();
                    const QString anchorLine =
                        receiveView->cursorForPosition(QPoint(1, 1)).block().text();
                    autoScrollButton->setChecked(false);
                    serial->injectReceivedForTest(QByteArray("manual-scroll-check\r\n"));
                    // 等注入的行真正落地再取样：固定 50ms 在慢机器上会读到旧文档而误判
                    {
                        QElapsedTimer waitTimer;
                        waitTimer.start();
                        while (waitTimer.elapsed() < 1500) {
                            QApplication::processEvents(QEventLoop::AllEvents, 20);
                            const QTextBlock last = receiveView->document()->lastBlock();
                            if (last.text().contains(QStringLiteral("manual"))
                                || (last.previous().isValid()
                                    && last.previous().text().contains(
                                        QStringLiteral("manual")))) {
                                break;
                            }
                            QThread::msleep(5);
                        }
                    }
                    const QString restoredLine =
                        receiveView->cursorForPosition(QPoint(1, 1)).block().text();
                    manualAutoScrollOk = anchorLine == restoredLine
                        && qAbs(bar->value() - savedScroll) <= 1;
                    clearReceiveButton->click();
                    terminalModeButton->setChecked(wasTerminal);
                    autoScrollButton->setChecked(wasAutoScroll);
                    QApplication::processEvents();
                }
                passed = passed && manualAutoScrollOk;
            }
            passed = passed && dialogShown;
            application.exit(passed ? 0 : 3);
        });
    } else if (screenshotIndex >= 0 && screenshotIndex + 1 < arguments.size()) {
        const QString screenshotPath = arguments.at(screenshotIndex + 1);
        QTimer::singleShot(250, &application, [&application, &window, screenshotPath]() {
            window.grab().save(screenshotPath);
            application.quit();
        });
    } else if (arguments.contains("--smoke-test")) {
        QTimer::singleShot(150, &application, &QApplication::quit);
    }

    const int exitCode = application.exec();
    Diagnostics::event(QStringLiteral("INFO"),
                       QStringLiteral("正常退出 code=%1").arg(exitCode));
    Diagnostics::shutdown();
    return exitCode;
}
