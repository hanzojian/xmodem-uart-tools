#include "mainwindow.h"
#include "pythonscriptdialog.h"
#include "serialcontroller.h"
#include "terminalview.h"

#include <QApplication>
#include <QComboBox>
#include <QRegularExpression>
#include <QPushButton>
#include <QToolButton>
#include <QAction>
#include <QDialog>
#include <QSpinBox>
#include <QMenu>
#include <QMouseEvent>
#include <QDateTime>
#include <QDir>
#include <QDebug>
#include <QElapsedTimer>
#include <QFile>
#include <QFontDatabase>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QProcess>
#include <QPushButton>
#include <QToolButton>
#include <QAction>
#include <QDialog>
#include <QSpinBox>
#include <QMenu>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QThread>
#include <QTimer>

#include <functional>

#ifdef Q_OS_WIN
#include <windows.h>
#include <psapi.h>
#endif

namespace {

bool check(bool condition, const char *message)
{
    if (!condition) {
        qCritical("[receive-test-failure] %s", message);
    }
    return condition;
}

bool waitUntil(const std::function<bool()> &predicate, int timeoutMs = 5000)
{
    QElapsedTimer timer;
    timer.start();
    do {
        QApplication::processEvents(QEventLoop::AllEvents, 10);
        if (predicate()) {
            return true;
        }
        QThread::msleep(1);
    } while (timer.elapsed() < timeoutMs);
    return false;
}

quint64 privateBytes()
{
#ifdef Q_OS_WIN
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters),
                             sizeof(counters))) {
        return counters.PrivateUsage;
    }
    qFatal("GetProcessMemoryInfo failed: %lu", GetLastError());
#endif
    return 0;
}

QPushButton *buttonWithTip(MainWindow &window, const QString &tip)
{
    for (auto *button : window.findChildren<QPushButton *>()) {
        if (button->toolTip() == tip) {
            return button;
        }
    }
    return nullptr;
}

// 长时间挂测：按指定波特率持续灌入日志，模仿设备不停打印。
// 每 10ms 投递一次「该时间段内到达的字节」，同时用 10ms 心跳测 UI 卡顿，
// 并定期打印内存/文档块数，用来发现"越跑越慢直至卡死"的问题。
int runSoak(int seconds, qint32 baudRate, bool withSearch, bool withChaos, bool fakeOpen,
            bool withLoopback)

{
    MainWindow window;
    window.show();
    QApplication::processEvents();
    auto *view = window.findChild<TerminalView *>("receiveView");
    auto *serial = window.findChild<SerialController *>();
    if (!check(view != nullptr && serial != nullptr, "soak: required widgets missing")) {
        return 1;
    }
    if (fakeOpen) {
        // 让自动保存等依赖 isOpen() 的路径参与压测（不会真的打开设备）
        serial->setSimulatedOpenForTest(true);
    }
    if (withLoopback) {
        // 写出去的字节回灌成接收数据，让发送/回显/发送历史真正跑起来
        serial->setLoopbackForTest(true);
    }
    // 可选的「接收中同时开着检索」组合：最容易暴露检索与裁剪/插入的竞态
    if (withSearch) {
        if (auto *searchButton = window.findChild<QPushButton *>("searchButton")) {
            searchButton->click();
            QApplication::processEvents();
        }
        if (auto *searchInput = window.findChild<QLineEdit *>("searchInput")) {
            searchInput->setText(QStringLiteral("error"));
            QApplication::processEvents();
        }
    }

    // 8N1：每字节线路时间 = 10 bit / 波特率
    const double secondsPerByte = 10.0 / double(qMax(1, baudRate));
    constexpr int tickMs = 10;
    const int bytesPerTick = int(double(baudRate) / 10.0 * double(tickMs) / 1000.0);

    int lineIndex = 0;
    const auto makeLine = [&lineIndex]() {
        const QByteArray flag = (lineIndex % 10 == 0) ? QByteArray("error") : QByteArray("info ");
        QByteArray body = QByteArray("SEQ-") + QByteArray::number(lineIndex).rightJustified(8, '0')
            + ' ' + flag;
        ++lineIndex;
        body = body.leftJustified(62, 'x', true);
        body.append("\r\n");
        return body;
    };

    QElapsedTimer clock;
    clock.start();
    qint64 lastBeatMs = 0;
    qint64 maxGapMs = 0;
    qint64 maxGapAtMs = 0;
    qint64 fedBytes = 0;
    qint64 slowestTickMs = 0;
    qint64 slowestTickAtMs = 0;
    quint64 peakPrivate = 0;

    QTimer heartbeat;
    heartbeat.setInterval(10);
    QObject::connect(&heartbeat, &QTimer::timeout, &window, [&]() {
        const qint64 now = clock.elapsed();
        const qint64 gap = now - lastBeatMs;
        if (gap > maxGapMs) {
            maxGapMs = gap;
            maxGapAtMs = now;
        }
        lastBeatMs = now;
    });
    heartbeat.start();

    QTimer feeder;
    feeder.setInterval(tickMs);
    QObject::connect(&feeder, &QTimer::timeout, &window, [&]() {
        QByteArray chunk;
        chunk.reserve(bytesPerTick + 64);
        while (chunk.size() < bytesPerTick) {
            chunk.append(makeLine());
        }
        const qint64 tickStart = clock.elapsed();
        serial->injectReceivedForTest(chunk, QDateTime::currentMSecsSinceEpoch(), secondsPerByte);
        fedBytes += chunk.size();
        const qint64 tickCost = clock.elapsed() - tickStart;
        if (tickCost > slowestTickMs) {
            slowestTickMs = tickCost;
            slowestTickAtMs = tickStart;
        }
    });
    feeder.start();

    // 混沌交互：按真实用户的方式反复切换 HEX / 时间戳 / 编码 / 终端 / 检索 / 自动滚动，
    // 长时间跑下来最容易暴露「重建视图丢数据、时间戳错乱、模式切换后卡死」。
    const auto byTip = [&window](const QString &tip) -> QPushButton * {
        for (QPushButton *button : window.findChildren<QPushButton *>()) {
            if (button->toolTip().startsWith(tip)) {
                return button;
            }
        }
        return nullptr;
    };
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
    int chaosToggles = 0;
    qint64 seqAtLastReset = 0; // 清空/切终端模式后，完整性基线重新起算
    QTimer chaos;
    if (withChaos) {
        chaos.setInterval(15000);
        QObject::connect(&chaos, &QTimer::timeout, &window, [&]() {
            // 覆盖会重建视图、改变显示通道、写盘、以及清空历史的动作
            switch (chaosToggles % 18) {
            case 0:
                if (auto *button = byTip(QStringLiteral("HEX 显示"))) {
                    button->click();
                }
                break;
            case 1:
                if (auto *button = byTip(QStringLiteral("显示时间戳"))) {
                    button->click();
                }
                break;
            case 2: {
                QComboBox *combo = nullptr;
                for (QComboBox *candidate : window.findChildren<QComboBox *>()) {
                    if (candidate->findText(QStringLiteral("GBK")) >= 0
                        && candidate->findText(QStringLiteral("UTF-8")) >= 0) {
                        combo = candidate;
                        break;
                    }
                }
                if (combo != nullptr) {
                    combo->setCurrentText(combo->currentText() == QStringLiteral("GBK")
                                              ? QStringLiteral("UTF-8")
                                              : QStringLiteral("GBK"));
                }
                break;
            }
            case 3:
                if (auto *button = byTip(QStringLiteral("搜索接收内容"))) {
                    button->click();
                }
                if (auto *input = window.findChild<QLineEdit *>(QStringLiteral("searchInput"))) {
                    input->setText(chaosToggles % 16 == 3 ? QStringLiteral("error")
                                                          : QStringLiteral("SEQ-0000"));
                }
                break;
            case 4:
                if (auto *button = byTip(QStringLiteral("自动滚动"))) {
                    button->click();
                }
                break;
            case 5:
                // 清空接收区：之后完整性只校验「清空之后」新收到的数据
                if (auto *button = byTip(QStringLiteral("清空接收区"))) {
                    button->click();
                }
                seqAtLastReset = lineIndex;
                break;
            case 6:
                // 终端模式来回切：切换会重置接收视图，同样重设基线
                if (auto *button = byTip(QStringLiteral("终端模式"))) {
                    button->click();
                    QTimer::singleShot(3000, &window, [&]() {
                        if (auto *terminal = byTip(QStringLiteral("终端模式"));
                            terminal != nullptr && terminal->isChecked()) {
                            terminal->click();
                        }
                        seqAtLastReset = lineIndex;
                    });
                }
                break;
            case 7:
                if (auto *button = byTip(QStringLiteral("自动保存日志"))) {
                    button->click();
                }
                break;
            case 8: {
                // Exercises the dialog without requiring Python on the soak host.
                for (auto *button : window.findChildren<QToolButton *>(QStringLiteral("menuBarButton"))) {
                    if (button->text() == QStringLiteral("脚本") && !button->menu()) {
                        button->click();
                        break;
                    }
                }
                if (auto *dialog = window.findChild<QDialog *>(QStringLiteral("pythonScriptDialog"))) {
                    dialog->close();
                }
                break;
            }
            case 9: {
                // 发送路径：写输入框 + 点发送（含 CRLF/HEX/回显/计数/发送历史）
                if (auto *input = window.findChild<QPlainTextEdit *>(QStringLiteral("sendInput"))) {
                    input->setPlainText(chaosToggles % 18 == 9
                                            ? QStringLiteral("AT+CHAOS\r\n")
                                            : QStringLiteral("AT"));
                }
                if (auto *sendButton = window.findChild<QPushButton *>(QStringLiteral("sendButton"))) {
                    sendButton->click();
                }
                break;
            }
            case 10:
                if (auto *button = byTip(QStringLiteral("HEX 发送"))) {
                    button->click();
                }
                break;
            case 11:
                if (auto *button = byTip(QStringLiteral("追加 CRLF"))) {
                    button->click();
                }
                break;
            case 12: {
                // 自动发送定时器：1000ms 间隔开关
                if (auto *interval = window.findChild<QLineEdit *>(QStringLiteral("msInput"))) {
                    interval->setText(QStringLiteral("1000"));
                }
                if (auto *button = byTip(QStringLiteral("自动发送"))) {
                    button->click();
                }
                break;
            }
            case 13: {
                // 扩展指令面板：点第一条「发送」
                const QList<QPushButton *> rowSends =
                    window.findChildren<QPushButton *>(QStringLiteral("rowSendButton"));
                if (!rowSends.isEmpty()) {
                    rowSends.first()->click();
                }
                break;
            }
            case 14:
                if (auto *button = byTip(QStringLiteral("双击清空发送历史"))) {
                    doubleClick(button);
                }
                break;
            case 15:
            case 16:
            case 17: {
                // 模态设置对话框：缓冲区 / 字体 / 时间戳格式。
                // 对话框是 exec() 的嵌套事件循环，用单次定时器在循环内部改值并点「应用」。
                const bool bufferDialog = chaosToggles % 18 == 15;
                const bool fontDialog = chaosToggles % 18 == 16;
                const QString title = bufferDialog ? QStringLiteral("缓冲区大小…")
                    : fontDialog              ? QStringLiteral("字体大小…")
                                              : QStringLiteral("时间戳配置…");
                QAction *action = nullptr;
                for (QAction *candidate : window.findChildren<QAction *>()) {
                    if (candidate->text() == title) {
                        action = candidate;
                        break;
                    }
                }
                if (action == nullptr) {
                    break;
                }
                const int variant = chaosToggles / 18;
                QTimer::singleShot(80, &window, [bufferDialog, fontDialog, variant]() {
                    for (QWidget *widget : QApplication::topLevelWidgets()) {
                        auto *dialog = qobject_cast<QDialog *>(widget);
                        if (dialog == nullptr || !dialog->isVisible()) {
                            continue;
                        }
                        if (auto *spin = dialog->findChild<QSpinBox *>()) {
                            if (bufferDialog) {
                                spin->setValue(variant % 2 == 0 ? 1 : 32);
                            } else if (fontDialog) {
                                spin->setValue(variant % 2 == 0 ? 9 : 18);
                            }
                        }
                        if (auto *combo = dialog->findChild<QComboBox *>()) {
                            if (!bufferDialog && !fontDialog && combo->count() > 0) {
                                combo->setCurrentIndex(variant % combo->count());
                            }
                        }
                        for (QPushButton *button : dialog->findChildren<QPushButton *>()) {
                            if (button->text() == QStringLiteral("应用")) {
                                button->click();
                                break;
                            }
                        }
                    }
                });
                action->trigger();
                break;
            }
            }
            ++chaosToggles;
            qInfo("[soak] chaos #%d at t=%llds", chaosToggles,
                  static_cast<long long>(clock.elapsed() / 1000));
        });
        chaos.start();
    }

    int nextReportMs = 5000;
    // 运行中的自检：不再只靠收尾检查。老化过程中每 60 秒确认一次「最新序号没落后太多」，
    // 并记录内存趋势（首小时均值 vs 最后一小时均值），用来发现缓慢泄漏。
    qint64 nextCheckMs = 60000;
    qint64 liveCheckFailures = 0;
    quint64 firstHourRssSum = 0;
    quint64 firstHourSamples = 0;
    quint64 lastHourRssSum = 0;
    quint64 lastHourSamples = 0;
    while (clock.elapsed() < seconds * 1000) {
        QApplication::processEvents(QEventLoop::AllEvents, 20);
        const quint64 priv = privateBytes();
        peakPrivate = qMax(peakPrivate, priv);
        const qint64 elapsed = clock.elapsed();
        if (elapsed >= nextReportMs) {
            qInfo("[soak] t=%llds fed=%lldMB rss=%lldMB blocks=%d maxGap=%lldms slowestTick=%lldms",
                  static_cast<long long>(elapsed / 1000),
                  static_cast<long long>(fedBytes / (1024 * 1024)),
                  static_cast<long long>(priv / (1024 * 1024)), view->document()->blockCount(),
                  static_cast<long long>(maxGapMs), static_cast<long long>(slowestTickMs));
            nextReportMs += 5000;
        }
        // 通宵跑：卡死阈值放宽到 10s（容忍系统级抖动），内存超过 4 GiB 直接判定泄漏
        if (maxGapMs > 10000) {
            qCritical("[soak] UI 卡死：心跳中断 %lld ms（t=%llds, fed=%lldMB）",
                      static_cast<long long>(maxGapMs), static_cast<long long>(elapsed / 1000),
                      static_cast<long long>(fedBytes / (1024 * 1024)));
            feeder.stop();
            heartbeat.stop();
            chaos.stop();
            return 1;
        }
        if (elapsed >= nextCheckMs) {
            nextCheckMs += 60000;
            // 只有在「普通文本显示 + 非终端模式」下才校验序号：
            // HEX / 终端 / 刚清空的窗口里文档本来就看不到 SEQ-，强行判定只会误报。
            const auto isOn = [&byTip](const QString &tip) {
                const QPushButton *button = byTip(tip);
                return button != nullptr && button->isChecked();
            };
            const bool seqVisible = !isOn(QStringLiteral("HEX 显示"))
                && !isOn(QStringLiteral("终端模式"));
            qint64 newestSeq = -1;
            if (seqVisible) {
                // 向后扫最多 200 块：末尾可能夹着 TX 回显、系统消息
                QTextBlock block = view->document()->lastBlock();
                for (int step = 0; step < 200 && block.isValid(); ++step) {
                    const QRegularExpressionMatch match =
                        QRegularExpression(QStringLiteral("SEQ-(\\d{8})")).match(block.text());
                    if (match.hasMatch()) {
                        newestSeq = match.captured(1).toLongLong();
                        break;
                    }
                    block = block.previous();
                }
            }
            const qint64 expectedNow = lineIndex - 1;
            const bool liveOk = newestSeq < 0 || (expectedNow - newestSeq) <= 20000;
            if (!liveOk) {
                ++liveCheckFailures;
                qCritical("[soak] 运行中自检失败 t=%llds newest=%lld expected=%lld",
                          static_cast<long long>(elapsed / 1000),
                          static_cast<long long>(newestSeq),
                          static_cast<long long>(expectedNow));
            }
            const quint64 rssMb = priv / (1024 * 1024);
            if (elapsed < 3600 * 1000) {
                firstHourRssSum += rssMb;
                ++firstHourSamples;
            }
            if (elapsed > (seconds - 3600) * 1000) {
                lastHourRssSum += rssMb;
                ++lastHourSamples;
            }
            qInfo("[soak] 自检 t=%llds newest=%lld liveOk=%d rss=%lldMB%s",
                  static_cast<long long>(elapsed / 1000), static_cast<long long>(newestSeq),
                  int(liveOk), static_cast<long long>(rssMb),
                  newestSeq < 0 ? "(HEX/空窗期，跳过判定)" : "");
        }
        if (priv > 4ull * 1024 * 1024 * 1024) {
            qCritical("[soak] 内存超过 4 GiB：%lld MB（t=%llds）",
                      static_cast<long long>(priv / (1024 * 1024)),
                      static_cast<long long>(elapsed / 1000));
            feeder.stop();
            heartbeat.stop();
            chaos.stop();
            return 1;
        }
    }
    feeder.stop();
    heartbeat.stop();
    chaos.stop();
    const qint64 firstHourAvg = firstHourSamples > 0 ? qint64(firstHourRssSum / firstHourSamples) : 0;
    const qint64 lastHourAvg = lastHourSamples > 0 ? qint64(lastHourRssSum / lastHourSamples) : 0;
    qInfo("[soak] 内存趋势 首小时均值=%lldMB 最后小时均值=%lldMB 运行中自检失败=%lld次",
          static_cast<long long>(firstHourAvg), static_cast<long long>(lastHourAvg),
          static_cast<long long>(liveCheckFailures));
    qInfo("[soak] done: %llds fed=%lldMB peakRss=%lldMB maxGap=%lldms@%llds slowestTick=%lldms@%llds blocks=%d chaos=%d",
          static_cast<long long>(seconds), static_cast<long long>(fedBytes / (1024 * 1024)),
          static_cast<long long>(peakPrivate / (1024 * 1024)),
          static_cast<long long>(maxGapMs), static_cast<long long>(maxGapAtMs / 1000),
          static_cast<long long>(slowestTickMs), static_cast<long long>(slowestTickAtMs / 1000),
          view->document()->blockCount(), chaosToggles);

    // 数据完整性：回到普通 + 文本模式后，最后一行必须是刚注入的序号，
    // 且末尾时间戳必须单调不减（重建视图/裁剪都不许打乱顺序）。
    if (auto *terminal = byTip(QStringLiteral("终端模式")); terminal != nullptr && terminal->isChecked()) {
        terminal->click();
    }
    if (auto *hex = byTip(QStringLiteral("HEX 显示")); hex != nullptr && hex->isChecked()) {
        hex->click();
    }
    if (auto *timestamp = byTip(QStringLiteral("显示时间戳"));
        timestamp != nullptr && !timestamp->isChecked()) {
        timestamp->click();
    }
    if (auto *scroll = byTip(QStringLiteral("自动滚动")); scroll != nullptr && !scroll->isChecked()) {
        scroll->click();
    }
    // 收尾时的切换也会触发分片重建，必须等它稳定后再读文档（否则读到半成品）
    // 另外若最后一次交互是「清空/切终端模式」，文档此刻是空的，要等新数据重新灌进来
    {
        int stableRounds = 0;
        int previousBlocks = -1;
        QElapsedTimer settle;
        settle.start();
        while (settle.elapsed() < 40000) {
            QApplication::processEvents(QEventLoop::AllEvents, 50);
            const int blocks = view->document()->blockCount();
            if (blocks > 10) {
                stableRounds = (blocks == previousBlocks) ? stableRounds + 1 : 0;
            } else {
                stableRounds = 0;
            }
            previousBlocks = blocks;
            if (stableRounds >= 6) {
                break;
            }
            QThread::msleep(20);
        }
    }

    const QStringList tailLines = view->toPlainText().split(QLatin1Char('\n'));
    const QRegularExpression seqPattern(QStringLiteral("SEQ-(\\d{8})"));
    // 时间戳格式可能被混沌用例换成「无日期」的样式，这里只取方括号内容再按多种格式解析
    const QRegularExpression tsPattern(QStringLiteral("^\\[([^\\]]+)\\]"));
    qint64 lastSeq = -1;
    qint64 previousStamp = -1;
    QString previousStampText;
    int stampCount = 0;
    bool stampsMonotonic = true;
    const QStringList stampFormats{
        QStringLiteral("yyyy-MM-dd hh:mm:ss.zzz"), QStringLiteral("yy-MM-dd hh:mm:ss.zzz"),
        QStringLiteral("MM-dd hh:mm:ss.zzz"), QStringLiteral("hh:mm:ss.zzz")};
    const int firstLine = qMax(0, int(tailLines.size()) - 400);
    // 先确定末尾生效的时间戳格式（混沌用例会切格式），只用同一种格式比较单调性，
    // 否则「有日期」和「只有时刻」两种行混在一起会算出假的回退。
    QString activeFormat;
    for (int index = tailLines.size() - 1; index >= firstLine && activeFormat.isEmpty(); --index) {
        const QRegularExpressionMatch match = tsPattern.match(tailLines.at(index));
        if (!match.hasMatch()) {
            continue;
        }
        for (const QString &format : stampFormats) {
            if (QDateTime::fromString(match.captured(1), format).isValid()) {
                activeFormat = format;
                break;
            }
        }
    }
    for (int index = firstLine; index < tailLines.size(); ++index) {
        const QString &line = tailLines.at(index);
        const QRegularExpressionMatch seqMatch = seqPattern.match(line);
        if (seqMatch.hasMatch()) {
            lastSeq = seqMatch.captured(1).toLongLong();
        }
        const QRegularExpressionMatch tsMatch = tsPattern.match(line);
        if (tsMatch.hasMatch() && !activeFormat.isEmpty()) {
            const QDateTime stamp = QDateTime::fromString(tsMatch.captured(1), activeFormat);
            if (stamp.isValid()) {
                ++stampCount;
                if (previousStamp >= 0 && stamp.toMSecsSinceEpoch() < previousStamp) {
                    if (stampsMonotonic) {
                        qCritical("[soak] 时间戳回退 prev='%s' now='%s' format='%s'",
                                  previousStampText.toUtf8().constData(),
                                  tsMatch.captured(1).toUtf8().constData(),
                                  activeFormat.toUtf8().constData());
                    }
                    stampsMonotonic = false;
                }
                previousStampText = tsMatch.captured(1);
                previousStamp = stamp.toMSecsSinceEpoch();
            }
        }
    }
    const qint64 expectedSeq = lineIndex - 1;
    // 清空/切终端模式会重置视图，只校验重置之后新收到的数据是否连续
    const bool seqOk = lastSeq >= 0 && lastSeq <= expectedSeq
        && (expectedSeq - lastSeq) <= 5000 && lastSeq >= seqAtLastReset - 5000;
    qInfo("[soak] integrity: lastSeq=%lld expected=%lld baseline=%lld seqOk=%d stamps=%d monotonic=%d lines=%lld",
          static_cast<long long>(lastSeq), static_cast<long long>(expectedSeq),
          static_cast<long long>(seqAtLastReset), int(seqOk),
          stampCount, int(stampsMonotonic), static_cast<long long>(tailLines.size()));
    if (!check(seqOk, "soak: 末尾数据序号不对（丢行或错序）")) {
        return 1;
    }
    if (!check(stampsMonotonic, "soak: 时间戳出现回退")) {
        return 1;
    }
    // 只有「收尾时时间戳开关是打开的」才要求看得到时间戳；
    // 混沌用例可能刚好把它切走，这种情况下不做判定。
    const bool timestampEnabled = [&]() {
        const QPushButton *button = byTip(QStringLiteral("显示时间戳"));
        return button != nullptr && button->isChecked();
    }();
    if (liveCheckFailures > 0) {
        check(false, "soak: 运行中自检发现序号落后（可能丢数据）");
        return 1;
    }
    if (timestampEnabled
        && !check(stampCount >= 1, "soak: 时间戳已开启但末尾完全没有时间戳")) {
        return 1;
    }
    return 0;
}

int runTests()
{
    MainWindow window;
    window.show();
    QApplication::processEvents();
    auto *view = window.findChild<TerminalView *>("receiveView");
    auto *serial = window.findChild<SerialController *>();
    auto *input = window.findChild<QLineEdit *>("searchInput");
    auto *count = window.findChild<QLabel *>("searchCountLabel");
    auto *search = window.findChild<QPushButton *>("searchButton");
    auto *partial = window.findChild<QTimer *>("partialReceiveTimer");
    auto *clear = buttonWithTip(window, QStringLiteral("清空接收区"));
    auto *caseButton = buttonWithTip(window, QStringLiteral("区分大小写"));
    auto *wordButton = buttonWithTip(window, QStringLiteral("全字匹配"));
    auto *regexButton = buttonWithTip(window, QStringLiteral("正则表达式"));
    auto *next = buttonWithTip(window, QStringLiteral("下一条匹配"));
    auto *hex = buttonWithTip(window, QStringLiteral("HEX 显示"));
    auto *terminal = buttonWithTip(window, QStringLiteral("终端模式"));
    if (!check(view && serial && input && count && search && partial && clear && caseButton
                   && wordButton && regexButton && next && hex && terminal,
               "required widgets were not created")) {
        return 1;
    }

    // 半行超时必须按最后一次收到数据重新计时；持续流中不能每 100ms 把一行拆成两段。
    {
        clear->click();
        QApplication::processEvents();
        const QString fullLine = QStringLiteral("PARTIAL-") + QString(120, QLatin1Char('x'))
            + QStringLiteral("-END");
        const QByteArray wire = (fullLine + QStringLiteral("\r\n")).toUtf8();
        for (int offset = 0; offset < wire.size(); offset += 16) {
            serial->injectReceivedForTest(wire.mid(offset, 16));
            QElapsedTimer wait;
            wait.start();
            while (wait.elapsed() < 50) {
                QApplication::processEvents(QEventLoop::AllEvents, 10);
                QThread::msleep(1);
            }
        }
        QApplication::processEvents();
        const QStringList lines = view->toPlainText().split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        if (!check(lines.size() == 1 && lines.first() == fullLine,
                   "continuous partial input was split by a stale flush timer")) {
            return 1;
        }
        clear->click();
        QApplication::processEvents();
    }

    // The isolated fixture has no saved send_crlf setting.
    auto *crlf = buttonWithTip(window, QStringLiteral("追加 CRLF"));
    auto *sendInput = window.findChild<QPlainTextEdit *>("sendInput");
    auto *send = window.findChild<QPushButton *>("sendButton");
    if (!check(crlf && crlf->isChecked() && sendInput && send, "CRLF must default to enabled")) {
        return 1;
    }
    QByteArray wire;
    serial->setSimulatedOpenForTest(true);
    serial->setTestPeer([&wire](const QByteArray &bytes) {
        wire = bytes;
        return QByteArray();
    }, {});
    sendInput->setPlainText(QStringLiteral("AT"));
    send->click();
    auto waitForWire = [&wire](const QByteArray &expected) {
        QElapsedTimer elapsed;
        elapsed.start();
        while (wire != expected && elapsed.elapsed() < 1000) {
            QApplication::processEvents(QEventLoop::AllEvents, 10);
            QThread::msleep(1);
        }
        return wire == expected;
    };
    const bool appendsCrlf = waitForWire(QByteArray("AT\r\n"));
    crlf->setChecked(false);
    wire.clear();
    send->click();
    const bool noCrlf = waitForWire(QByteArray("AT"));
    const bool rememberedOptOut = !AppConfig().value("send_crlf", true).toBool();
    serial->clearTestPeer();
    serial->setSimulatedOpenForTest(false);
    crlf->setChecked(true);
    sendInput->clear();
    clear->click();
    if (!check(appendsCrlf && noCrlf && rememberedOptOut, "CRLF send bytes or saved opt-out mismatch")) {
        return 1;
    }

    search->setChecked(true);
    const QString sample = QStringLiteral(
        "Hello World\nhello world\nHELLO WORLD\nThis is a test\nhello");
    struct SearchCase {
        bool sensitive;
        bool word;
        bool regex;
        const char *query;
        int expected;
    };
    const SearchCase cases[] = {
        {true, false, false, "hello", 2}, {false, false, false, "hello", 4},
        {false, true, false, "is", 1}, {false, false, false, "is", 2},
        {true, false, true, "Hello", 1}, {false, false, true, "Hello", 4},
        {false, true, true, "h\\w+", 4}, {true, true, true, "h\\w+", 2}
    };
    for (const auto &test : cases) {
        view->setPlainText(sample);
        caseButton->setChecked(test.sensitive);
        wordButton->setChecked(test.word);
        regexButton->setChecked(test.regex);
        input->setText(QString::fromLatin1(test.query));
        if (!check(waitUntil([&]() {
                return count->text() == QStringLiteral("[-/%1]").arg(test.expected);
            }), "Python-compatible search option combination failed")) {
            return 1;
        }
    }
    regexButton->setChecked(true);
    input->setText(QStringLiteral("("));
    // 对齐 python _update_search_count_label：非法正则显示「[正则错误]」，详细原因在 tooltip
    if (!check(waitUntil([&]() { return count->text() == QStringLiteral("[正则错误]"); }),
               "invalid regex was not reported")) {
        return 1;
    }
    input->setText(QStringLiteral("^|$"));
    auto *refresh = window.findChild<QTimer *>("searchRefreshTimer");
    if (!check(waitUntil([&]() {
            return !refresh->isActive() && count->text() == QStringLiteral("[-/0]");
        }),
               "zero-width regex did not finish")) {
        return 1;
    }
    regexButton->setChecked(false);
    wordButton->setChecked(false);
    caseButton->setChecked(false);
    view->setPlainText(QStringLiteral("alpha error\nbeta\ngamma ERROR"));
    input->setText(QStringLiteral("error"));
    if (!check(waitUntil([&]() { return count->text() == QStringLiteral("[-/2]"); }),
               "navigation matches did not appear")) {
        return 1;
    }
    next->click();
    if (!check(count->text() == QStringLiteral("[2/2]")
                   && view->textCursor().selectedText() == QStringLiteral("ERROR"),
               "first navigation did not jump to the newest match")) {
        return 1;
    }
    next->click();
    if (!check(count->text() == QStringLiteral("[1/2]"),
               "cursor movement restarted the search")) {
        return 1;
    }

    QString manyLines;
    for (int index = 0; index < 12000; ++index) {
        manyLines += QStringLiteral("entry-%1 error\n").arg(index, 5, 10, QLatin1Char('0'));
    }
    view->setPlainText(manyLines);
    QElapsedTimer searchTime;
    searchTime.start();
    QElapsedTimer searchGap;
    searchGap.start();
    qint64 maxSearchGapMs = 0;
    int searchHeartbeats = 0;
    QTimer searchHeartbeat;
    QObject::connect(&searchHeartbeat, &QTimer::timeout, &window, [&]() {
        maxSearchGapMs = qMax(maxSearchGapMs, searchGap.restart());
        ++searchHeartbeats;
    });
    searchHeartbeat.start(1);
    // 对齐 python：结果被上限截断时计数带「+」后缀（仅保留最近 9999 条）
    if (!check(waitUntil([&]() { return count->text() == QStringLiteral("[-/9999+]"); }),
               "search did not cap at the newest 9999 matches")) {
        return 1;
    }
    searchHeartbeat.stop();
    if (!check(searchHeartbeats > 5 && maxSearchGapMs < 250,
               "search did not yield to the UI event loop")) {
        return 1;
    }
    next->click();
    const int lastMatch = view->textCursor().selectionStart();
    next->click();
    const int firstMatch = view->textCursor().selectionStart();
    if (!check(firstMatch == manyLines.indexOf("error", manyLines.indexOf("entry-02001"))
                   && lastMatch == manyLines.lastIndexOf("error")
                   && view->extraSelections().size() < 1000,
               "match cap kept old matches instead of the newest matches")) {
        return 1;
    }
    qInfo("[receive-test] 12000-line search: %lld ms, maxUiGap=%lld ms, heartbeats=%d",
          static_cast<long long>(searchTime.elapsed()),
          static_cast<long long>(maxSearchGapMs), searchHeartbeats);

    clear->click();
    search->setChecked(false);
    serial->injectReceivedForTest("one\r");
    serial->injectReceivedForTest("\ntwo\rthree\n");
    if (!check(view->toPlainText() == QStringLiteral("one\ntwo\nthree"),
               "split CRLF, bare CR or LF changed")) {
        return 1;
    }

    // 时间戳精度回归：显示的时间必须是「数据到达串口的时刻」，
    // 不能是界面渲染时刻。做法是把 4 段数据在几乎同一瞬间投递进去，
    // 但给它们标注相差 50ms 的到达时刻（模拟 UI 被占用后集中处理积压）。
    {
        auto *timestampButton = buttonWithTip(window, QStringLiteral("显示时间戳"));
        if (!check(timestampButton != nullptr, "timestamp toggle was not created")) {
            return 1;
        }
        timestampButton->setChecked(true);
        clear->click();
        // 921600 8N1 ≈ 10.85µs/byte；每行固定 13 字节
        const double spb = 10.0 / 921600.0;
        constexpr qsizetype lineBytes = 13;
        constexpr int linesPerChunk = 100;
        constexpr int chunkCount = 4;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        const qint64 firstChunkMs = now - 400;
        QByteArray burst;
        QVector<qint64> chunkTimes;
        for (int chunk = 0; chunk < chunkCount; ++chunk) {
            for (int line = 0; line < linesPerChunk; ++line) {
                const int index = chunk * linesPerChunk + line;
                burst.append(QStringLiteral("ts-%1\r\n")
                                 .arg(index, 8, 10, QChar('0'))
                                 .toUtf8());
            }
            chunkTimes.append(firstChunkMs + chunk * 50);
        }
        const qint64 injectStart = QDateTime::currentMSecsSinceEpoch();
        for (int chunk = 0; chunk < chunkCount; ++chunk) {
            serial->injectReceivedForTest(
                burst.mid(chunk * linesPerChunk * lineBytes, linesPerChunk * lineBytes),
                chunkTimes.at(chunk), spb);
        }
        const qint64 injectElapsed = QDateTime::currentMSecsSinceEpoch() - injectStart;

        const QRegularExpression stampRe(QStringLiteral("^\\[([^\\]]+)\\] (.*)$"));
        const QString format = QStringLiteral("yyyy-MM-dd hh:mm:ss.zzz");
        QVector<qint64> stamps;
        QVector<int> lineIndexes;
        const QStringList rows = view->toPlainText().split(QLatin1Char('\n'));
        for (const QString &row : rows) {
            const QRegularExpressionMatch match = stampRe.match(row);
            if (!match.hasMatch()) {
                continue;
            }
            const QDateTime stamp = QDateTime::fromString(match.captured(1), format);
            if (!stamp.isValid()) {
                continue;
            }
            stamps.append(stamp.toMSecsSinceEpoch());
            lineIndexes.append(match.captured(2).mid(3).toInt());
        }
        bool monotonic = true;
        for (int index = 1; index < stamps.size(); ++index) {
            if (stamps.at(index) < stamps.at(index - 1)) {
                monotonic = false;
                break;
            }
        }
        // 每行都应由「段尾时刻 - 剩余字节数 × 每字节时间」推出，而不是共用段尾时刻
        int distinct = 0;
        for (int index = 0; index < stamps.size(); ++index) {
            if (index == 0 || stamps.at(index) != stamps.at(index - 1)) {
                ++distinct;
            }
        }
        const qint64 span = stamps.isEmpty() ? 0 : stamps.last() - stamps.first();
        // 期望：末行 ≈ 最后一段的到达时刻；首行 ≈ 首段到达时刻 - 99 行 × 13 字节的线路时间
        const qint64 expectedLast = chunkTimes.last();
        const qint64 expectedFirst = firstChunkMs
            - qRound64(double((linesPerChunk - 1) * lineBytes) * spb * 1000.0);
        const qint64 firstError = stamps.isEmpty() ? 0 : qAbs(stamps.first() - expectedFirst);
        const qint64 lastError = stamps.isEmpty() ? 0 : qAbs(stamps.last() - expectedLast);
        // 首段 100 行必须落在自己的到达窗口里（±20ms 容差覆盖毫秒取整）
        bool firstChunkInWindow = true;
        for (int index = 0; index < qMin<int>(linesPerChunk, stamps.size()); ++index) {
            if (lineIndexes.at(index) >= linesPerChunk) {
                break;
            }
            if (stamps.at(index) < expectedFirst - 20 || stamps.at(index) > firstChunkMs + 5) {
                firstChunkInWindow = false;
                break;
            }
        }
        qInfo("[receive-test] timestamp: lines=%lld distinct=%d span=%lldms "
              "injectElapsed=%lldms firstErr=%lldms lastErr=%lldms",
              static_cast<long long>(stamps.size()), distinct, static_cast<long long>(span),
              static_cast<long long>(injectElapsed), static_cast<long long>(firstError),
              static_cast<long long>(lastError));
        if (!check(stamps.size() == qsizetype(chunkCount) * linesPerChunk,
                   "timestamp lines were lost while rendering a burst")) {
            return 1;
        }
        if (!check(monotonic, "displayed timestamps went backwards")) {
            return 1;
        }
        if (!check(distinct >= 60,
                   "timestamps were not resolved per line (all lines shared a render instant)")) {
            return 1;
        }
        if (!check(span >= 120 && span <= 220,
                   "timestamp span did not follow the injected arrival times")) {
            return 1;
        }
        if (!check(span > injectElapsed * 2,
                   "timestamps followed render time instead of serial arrival time")) {
            return 1;
        }
        if (!check(firstError <= 25 && lastError <= 25,
                   "line timestamp did not match the injected arrival time")) {
            return 1;
        }
        if (!check(firstChunkInWindow,
                   "per-line timestamps were not interpolated inside their chunk")) {
            return 1;
        }

        // 单行墙钟精度：立即投递的一行必须≈现在
        clear->click();
        const qint64 before = QDateTime::currentMSecsSinceEpoch();
        serial->injectReceivedForTest("wall-clock\r\n", 0, spb);
        const qint64 after = QDateTime::currentMSecsSinceEpoch();
        qint64 lineMs = 0;
        const QStringList singleRows = view->toPlainText().split(QLatin1Char('\n'));
        for (const QString &row : singleRows) {
            const QRegularExpressionMatch match = stampRe.match(row);
            if (match.hasMatch()) {
                const QDateTime stamp = QDateTime::fromString(match.captured(1), format);
                if (stamp.isValid()) {
                    lineMs = stamp.toMSecsSinceEpoch();
                }
            }
        }
        if (!check(lineMs >= before - 5 && lineMs <= after + 5,
                   "single-line timestamp did not match wall clock")) {
            return 1;
        }

        // 复现日志里的真实场景：一次 readAll 拿到整段启动日志（几千行），
        // 旧实现会让这些行共用渲染那一刻的时间戳，跨度显示为 0ms。
        clear->click();
        constexpr int dumpLines = 3000;
        constexpr qsizetype dumpLineBytes = 15; // "boot-" + 8 位序号 + CRLF
        QByteArray dump;
        dump.reserve(dumpLines * dumpLineBytes);
        for (int index = 0; index < dumpLines; ++index) {
            dump.append(QStringLiteral("boot-%1\r\n").arg(index, 8, 10, QChar('0')).toUtf8());
        }
        const qint64 dumpEndMs = QDateTime::currentMSecsSinceEpoch() - 20;
        serial->injectReceivedForTest(dump, dumpEndMs, spb);
        const auto readStamps = [&](const QString &text) {
            QVector<qint64> result;
            const QStringList dumpRows = text.split(QLatin1Char('\n'));
            for (const QString &row : dumpRows) {
                const QRegularExpressionMatch match = stampRe.match(row);
                if (!match.hasMatch()) {
                    continue;
                }
                const QDateTime stamp = QDateTime::fromString(match.captured(1), format);
                if (stamp.isValid()) {
                    result.append(stamp.toMSecsSinceEpoch());
                }
            }
            return result;
        };
        const QVector<qint64> dumpStamps = readStamps(view->toPlainText());
        int dumpDistinct = 0;
        for (int index = 0; index < dumpStamps.size(); ++index) {
            if (index == 0 || dumpStamps.at(index) != dumpStamps.at(index - 1)) {
                ++dumpDistinct;
            }
        }
        const qint64 dumpSpan = dumpStamps.isEmpty() ? 0
                                                     : dumpStamps.last() - dumpStamps.first();
        const qint64 dumpExpectedSpan = qRound64(double((dumpLines - 1) * dumpLineBytes)
                                                 * spb * 1000.0);
        qInfo("[receive-test] burst dump: lines=%lld distinct=%d span=%lldms expected=%lldms",
              static_cast<long long>(dumpStamps.size()), dumpDistinct,
              static_cast<long long>(dumpSpan), static_cast<long long>(dumpExpectedSpan));
        if (!check(dumpStamps.size() == dumpLines,
                   "burst dump lines were lost while rendering")) {
            return 1;
        }
        if (!check(qAbs(dumpSpan - dumpExpectedSpan) <= 40,
                   "burst dump timestamps did not span the serial line time")) {
            return 1;
        }
        if (!check(dumpDistinct >= 200,
                   "burst dump timestamps collapsed to a single render instant")) {
            return 1;
        }

        // 长行场景：行长 200 字节（13 字节的 15 倍），总数据 100 KB，
        // 会被 64 KiB 切成两批，同时验证「批次切分后时间戳重锚定」。
        clear->click();
        // 清空前一刻已入队的数据可能紧接着到达，等它落地后再清一次，保证从空文档开始
        {
            QElapsedTimer wait;
            wait.start();
            while (wait.elapsed() < 150) {
                QApplication::processEvents(QEventLoop::AllEvents, 10);
                QThread::msleep(5);
            }
        }
        clear->click();
        constexpr int longLines = 500;
        constexpr qsizetype longLineBytes = 200;
        QByteArray longBurst;
        longBurst.reserve(longLines * longLineBytes);
        for (int index = 0; index < longLines; ++index) {
            QByteArray piece = QByteArray("L") + QByteArray::number(index).rightJustified(197, '0');
            piece.append("\r\n");
            longBurst.append(piece);
        }
        const qint64 longEndMs = QDateTime::currentMSecsSinceEpoch() - 30;
        serial->injectReceivedForTest(longBurst, longEndMs, spb);
        const bool longDone = waitUntil([&]() {
            return view->document()->blockCount() >= longLines;
        }, 8000);
        const QVector<qint64> longStamps = readStamps(view->toPlainText());
        const qint64 longSpan = longStamps.isEmpty() ? 0
                                                     : longStamps.last() - longStamps.first();
        const qint64 longExpectedSpan = qRound64(
            double((longLines - 1) * longLineBytes) * spb * 1000.0);
        int longDistinct = 0;
        for (int index = 0; index < longStamps.size(); ++index) {
            if (index == 0 || longStamps.at(index) != longStamps.at(index - 1)) {
                ++longDistinct;
            }
        }
        qInfo("[receive-test] long lines: bytes=%lld lines=%lld distinct=%d span=%lldms expected=%lldms",
              static_cast<long long>(longBurst.size()), static_cast<long long>(longStamps.size()),
              longDistinct, static_cast<long long>(longSpan),
              static_cast<long long>(longExpectedSpan));
        if (!check(longDone && longStamps.size() == longLines,
                   "long-line burst was not fully rendered")) {
            const QStringList dbg = view->toPlainText().split(QLatin1Char('\n'));
            for (int i = 0; i < qMin(3, dbg.size()); ++i) {
                qCritical("[receive-test] line%d='%s'", i, dbg.at(i).left(60).toUtf8().constData());
            }
            return 1;
        }
        if (!check(qAbs(longSpan - longExpectedSpan) <= 40,
                   "long-line timestamps did not span the serial line time")) {
            return 1;
        }
        if (!check(longDistinct >= longStamps.size() * 3 / 4,
                   "long-line timestamps were not resolved per line")) {
            return 1;
        }
        // 时钟粒度探针：Windows 上若系统时间只有 ~15.6ms 粒度，时间戳分辨率会被拉低，
        // 表现为相邻段共用同一毫秒。这里只报告，不参与判定。
        int probeDistinct = 0;
        {
            QElapsedTimer probe;
            probe.start();
            qint64 previous = QDateTime::currentMSecsSinceEpoch();
            while (probe.elapsed() < 40) {
                const qint64 value = QDateTime::currentMSecsSinceEpoch();
                if (value != previous) {
                    ++probeDistinct;
                    previous = value;
                }
            }
        }
        qInfo("[receive-test] wall clock granularity: %d ticks in 40ms", probeDistinct);
        timestampButton->setChecked(false);
        clear->click();
    }
    clear->click();
    hex->setChecked(true);
    serial->injectReceivedForTest(QByteArray::fromHex("000d0a4142ff"));
    if (!check(waitUntil([&]() { return !view->toPlainText().isEmpty(); })
                   && view->toPlainText() == QStringLiteral("00 0D 0A 41 42 FF"),
               "HEX data was split or changed by CR/LF bytes")) {
        return 1;
    }
    hex->setChecked(false);
    clear->click();

    const QByteArray unicode = QStringLiteral("中文😀").toUtf8();
    serial->injectReceivedForTest(unicode.left(2));
    if (!check(waitUntil([&]() { return !partial->isActive(); })
                   && view->toPlainText().isEmpty(),
               "partial-line timeout decoded an incomplete UTF-8 character")) {
        return 1;
    }
    serial->injectReceivedForTest(unicode.mid(2) + "\n");
    if (!check(view->toPlainText() == QString::fromUtf8(unicode),
               "UTF-8 character was corrupted across a partial-line timeout")) {
        return 1;
    }
    clear->click();
    QByteArray longLine;
    while (longLine.size() < 128 * 1024) {
        longLine.append(unicode);
    }
    for (qsizetype offset = 0; offset < longLine.size(); offset += 997) {
        serial->injectReceivedForTest(longLine.mid(offset, 997));
    }
    if (partial->isActive()) {
        QMetaObject::invokeMethod(partial, "timeout", Qt::DirectConnection);
    }
    QString joined = view->toPlainText();
    joined.remove(QLatin1Char('\n'));
    if (!check(joined.toUtf8() == longLine,
               "long-line segmentation split UTF-8 characters or dropped bytes")) {
        return 1;
    }
    clear->click();
    serial->injectReceivedForTest(QByteArray(64 * 1024, 'x'));
    if (!check(view->document()->blockCount() >= 16,
               "continuous input without line endings was not bounded")) {
        return 1;
    }
    clear->click();
    QTimer continuous;
    QObject::connect(&continuous, &QTimer::timeout, &window, [&]() { serial->injectReceivedForTest("x"); });
    continuous.start(5);
    if (!check(waitUntil([&]() { return !view->toPlainText().isEmpty(); }, 500),
               "continuous input kept restarting the partial-line timer")) {
        return 1;
    }
    continuous.stop();
    clear->click();

    input->setText(QStringLiteral("error"));
    search->setChecked(true);
    QByteArray batch;
    const QByteArray line = QStringLiteral("中文😀 error 0123456789ABCDEF\n").toUtf8();
    while (batch.size() + line.size() <= 64 * 1024) {
        batch.append(line);
    }
    int batches = 0;
    quint64 warmMemory = 0;
    qint64 maxReceiveMs = 0;
    int heartbeatCount = 0;
    QTimer heartbeat;
    QObject::connect(&heartbeat, &QTimer::timeout, &window, [&]() { ++heartbeatCount; });
    heartbeat.start(1);
    QTimer producer;
    QObject::connect(&producer, &QTimer::timeout, &window, [&]() {
        QElapsedTimer elapsed;
        elapsed.start();
        serial->injectReceivedForTest(batch);
        maxReceiveMs = qMax(maxReceiveMs, elapsed.elapsed());
        if (++batches == 128) {
            warmMemory = privateBytes();
        }
        if (batches == 1024) {
            producer.stop();
        }
    });
    producer.start(1);
    if (!check(waitUntil([&]() { return !producer.isActive(); }, 90000),
               "64 MiB receive stress did not finish")) {
        qCritical("batches=%d maxBatchMs=%lld", batches, static_cast<long long>(maxReceiveMs));
        return 1;
    }
    heartbeat.stop();
    const quint64 finalMemory = privateBytes();
    const quint64 growth = finalMemory > warmMemory ? finalMemory - warmMemory : 0;
    const qsizetype retainedBytes = view->toPlainText().toUtf8().size();
    qInfo("[receive-test] retained=%lld limit=%d count='%s'", static_cast<long long>(retainedBytes),
          1024 * 1024, qPrintable(count->text()));
    if (!check(retainedBytes <= 1024 * 1024 && retainedBytes >= 800 * 1024,
               "UTF-8 buffer accounting exceeded its limit or discarded too much")
        || !check(maxReceiveMs < 500 && heartbeatCount >= 100,
                  "receive processing blocked the event loop")
        || !check(growth < 16 * 1024 * 1024,
                  "private memory kept growing after the receive buffer filled")
        || !check(waitUntil([&]() { return count->text() == QStringLiteral("[-/9999+]"); }),
                  "search did not recover after continuous receive and trimming")) {
        return 1;
    }
    qInfo("[receive-test] bytes=%lld retained=%lld maxBatchMs=%lld heartbeats=%d "
                 "privateGrowth=%llu",
                 static_cast<long long>(batch.size() * batches),
                 static_cast<long long>(retainedBytes), static_cast<long long>(maxReceiveMs),
                 heartbeatCount, static_cast<unsigned long long>(growth));

    search->setChecked(false);
    terminal->setChecked(true);
    serial->injectReceivedForTest("prompt> \x1b[31");
    serial->injectReceivedForTest("mERROR\x1b[0m\r\n");
    if (!check(waitUntil([&]() { return view->toPlainText() == QStringLiteral("prompt> ERROR\n"); }),
               "terminal mode split ANSI/CRLF handling regressed")) {
        return 1;
    }
    input->setText(QStringLiteral("error"));
    search->setChecked(true);
    if (!check(waitUntil([&]() { return count->text() == QStringLiteral("[-/1]"); }),
               "terminal mode search did not refresh")) {
        return 1;
    }
    terminal->setChecked(false);
    if (!check(waitUntil([&]() { return count->text() == QStringLiteral("[-/0]"); }),
               "mode switch retained stale matches")) {
        return 1;
    }
    window.close();
    qInfo("[receive-test] all checks passed (no serial hardware used)");
    return 0;
}

int runPythonScriptTest(const QString &python)
{
    QTemporaryDir scripts;
    if (!check(scripts.isValid(), "cannot create Python fixture directory")) return 1;
    const QString folder = QDir(scripts.path()).filePath(QStringLiteral("带空格 & symbols"));
    if (!QDir().mkpath(folder)) return 1;
    const auto fixture = [&](const QString &name, const QByteArray &body) {
        QFile file(QDir(folder).filePath(name));
        if (!file.open(QIODevice::WriteOnly) || file.write(body) != body.size()) return QString();
        return file.fileName();
    };
    const QString script = fixture(QStringLiteral("测试 & run.py"), R"PY(import sys, time
with open('workdir.txt', 'w', encoding='utf-8') as f:
    f.write('ok')
encoded = '\u4e32\u53e3'.encode('utf-8')
sys.stdout.buffer.write(encoded[:1])
time.sleep(0.08)
sys.stdout.buffer.write(encoded[1:] + b'\n')
print('stderr-visible', file=sys.stderr)
raise SystemExit(7)
)PY");
    const QString busy = fixture(QStringLiteral("loop.py"), R"PY(import sys, subprocess, time
if sys.platform == 'win32':
    child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(120)'])
    with open('child.txt', 'w', encoding='ascii') as f:
        f.write(str(child.pid))
print('loop-ready')
while True:
    time.sleep(1)
)PY");
    if (!check(!script.isEmpty() && !busy.isEmpty(), "cannot write Python fixtures")) return 1;

    MainWindow window;
    window.show();
    auto *serial = window.findChild<SerialController *>();
    for (auto *button : window.findChildren<QToolButton *>(QStringLiteral("menuBarButton"))) {
        if (button->text() == QStringLiteral("脚本") && !button->menu()) {
            button->click();
            break;
        }
    }
    auto *dialog = window.findChild<PythonScriptDialog *>();
    if (!check(dialog && dialog->isVisible() && serial, "Python dialog did not open")) return 1;
    auto *exe = dialog->findChild<QLineEdit *>("pythonStressInterpreter");
    auto *path = dialog->findChild<QLineEdit *>("pythonStressScript");
    auto *start = dialog->findChild<QPushButton *>("pythonStressStart");
    auto *stop = dialog->findChild<QPushButton *>("pythonStressStop");
    auto *status = dialog->findChild<QLabel *>("pythonStressStatus");
    auto *output = dialog->findChild<QPlainTextEdit *>("pythonStressConsole");
    if (!check(exe && path && start && stop && status && output, "Python runner controls missing")) return 1;
    auto *candidates = dialog->findChild<QComboBox *>("pythonStressInterpreters");
    auto *discover = dialog->findChild<QPushButton *>("pythonStressDiscover");
    if (!check(candidates && discover, "Python discovery controls missing")) return 1;
    const QString expected = QDir::toNativeSeparators(QDir::cleanPath(python));
    // The test launcher advertises its interpreter on PATH / VIRTUAL_ENV.
    if (!check(candidates->findText(expected, Qt::MatchFixedString) >= 0,
               "installed Python was not discovered")) return 1;
    exe->setText(expected);
    discover->click();
    if (!check(exe->text().compare(expected, Qt::CaseInsensitive) == 0,
               "refresh discarded a valid selected interpreter")) return 1;
    path->setText(script);
    // A separate debug UART should stay connected and continue receiving while Python runs.
    serial->setSimulatedOpenForTest(true);
    start->click();
    serial->injectReceivedForTest(QByteArray("debug-port-live\r\n"));
    if (!check(waitUntil([&]() { return !dialog->isRunning(); }, 10000)
                   && status->text().contains(QStringLiteral("退出码 7"))
                   && output->toPlainText().contains(QStringLiteral("串口"))
                   && output->toPlainText().contains(QStringLiteral("stderr-visible"))
                   && QFile::exists(QDir(folder).filePath(QStringLiteral("workdir.txt"))),
               "Python output, UTF-8, exit status or working directory mismatch")) return 1;
    auto *debugView = window.findChild<QPlainTextEdit *>("receiveView");
    if (!check(debugView && serial->isOpen() && waitUntil([&]() {
            return debugView->toPlainText().contains(QStringLiteral("debug-port-live"));
        }), "Python interrupted the simulated debug port")) return 1;
    serial->setSimulatedOpenForTest(false);
    path->setText(busy);
    start->click();
    if (!check(waitUntil([&]() { return output->toPlainText().contains(QStringLiteral("loop-ready")); }, 10000),
               "Python loop did not start")) return 1;
#ifdef Q_OS_WIN
    QFile childPid(QDir(folder).filePath(QStringLiteral("child.txt")));
    if (!childPid.open(QIODevice::ReadOnly)) return 1;
    HANDLE child = OpenProcess(SYNCHRONIZE, FALSE, childPid.readAll().toULong());
    if (!check(child != nullptr, "Python descendant was not running before Stop")) return 1;
#endif
    dialog->close();
    const bool heldOpen = dialog->isVisible() && dialog->isRunning();
    stop->click();
    const bool stopped = waitUntil([&]() { return !dialog->isRunning(); }, 6000)
        && status->text() == QStringLiteral("已停止");
#ifdef Q_OS_WIN
    const bool childStopped = WaitForSingleObject(child, 2000) == WAIT_OBJECT_0;
    CloseHandle(child);
    if (!check(childStopped, "Stop did not terminate Python descendant")) return 1;
#endif
    if (!check(heldOpen && stopped, "Python Stop or close guard failed")) return 1;
    path->setText(script);
    start->click();
    if (!check(waitUntil([&]() { return !dialog->isRunning(); }, 10000)
                   && status->text().contains(QStringLiteral("退出码 7")),
               "Python runner could not restart after Stop")) return 1;
    dialog->close();
    window.close();
    qInfo("[python-script-test] passed: concurrent debug RX, paths, output, exit, Stop, restart");
    return 0;
}

} // namespace

int runFeatures();
int runAnsiTests();
int runXmodemTests();

int main(int argc, char *argv[])
{
    bool nativePlatform = false;
    for (int i = 1; i < argc; ++i) {
        if (QString::fromLocal8Bit(argv[i]) == QStringLiteral("--native")) {
            nativePlatform = true;
        }
    }
    if (!nativePlatform) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    QApplication application(argc, argv);
    const int pythonTest = application.arguments().indexOf(QStringLiteral("--python-script-sim"));
    if (pythonTest >= 0) {
        const QString interpreter = application.arguments().value(pythonTest + 1);
        if (!check(!interpreter.isEmpty(), "--python-script-sim requires python.exe path")) return 1;
        return runPythonScriptTest(interpreter);
    }
    if (application.arguments().contains(QStringLiteral("--xmodem-sim"))) {
        return runXmodemTests();
    }
    if (application.arguments().contains(QStringLiteral("--ansi"))) {
        return runAnsiTests();
    }
    if (application.arguments().contains(QStringLiteral("--features"))) {
        return runFeatures();
    }
    if (application.arguments().contains("--soak")) {
        const QStringList args = application.arguments();
        const int index = args.indexOf("--soak");
        const int seconds = (index + 1 < args.size()) ? args.at(index + 1).toInt() : 60;
        const qint32 baud = (index + 2 < args.size()) ? args.at(index + 2).toInt() : 4000000;
        const bool withSearch = args.contains(QStringLiteral("--search"));
        const bool withChaos = args.contains(QStringLiteral("--chaos"));
        const bool fakeOpen = args.contains(QStringLiteral("--fake-open"));
        const bool withLoopback = args.contains(QStringLiteral("--loopback"));
        qInfo("[soak] start: %d s @ %d bps search=%d", seconds, baud, int(withSearch));
        return runSoak(qMax(5, seconds), baud, withSearch, withChaos, fakeOpen, withLoopback);
    }
    if (application.arguments().contains("--isolated")) {
        return runTests();
    }

    QTemporaryDir temporary;
    if (!check(temporary.isValid(), "cannot create isolated test directory")) {
        return 1;
    }
    const QString executable = QDir(temporary.path()).filePath("receive-tests.exe");
    if (!check(QFile::copy(application.applicationFilePath(), executable),
               "cannot copy test executable")) {
        return 1;
    }
    const QString configDirectory = QDir(temporary.path()).filePath("auto-gen");
    QDir().mkpath(configDirectory);
    QFile config(QDir(configDirectory).filePath("app.json"));
    if (!check(config.open(QIODevice::WriteOnly), "cannot create isolated config")) {
        return 1;
    }
    const QJsonObject values{
        {"buffer_size_mb", 1}, {"first_use_notice_shown", true}, {"ts_enabled", false},
        {"rx_color_groups", QJsonArray{QJsonObject{
            {"enabled", true}, {"color", "#ff0000"}, {"texts", QJsonArray{"error"}}
        }}}
    };
    config.write(QJsonDocument(values).toJson());
    config.close();
    QProcess child;
    child.setProcessChannelMode(QProcess::MergedChannels);
    child.start(executable, {"--isolated"});
    if (!check(child.waitForStarted(), "cannot launch isolated tests")) {
        return 1;
    }
    if (!child.waitForFinished(110000)) {
        child.kill();
        child.waitForFinished();
        check(false, "isolated tests timed out");
        return 1;
    }
    const QByteArray output = child.readAll();
    qInfo().noquote() << QString::fromUtf8(output);
    return child.exitStatus() == QProcess::NormalExit ? child.exitCode() : 1;
}
