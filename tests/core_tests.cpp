#include "encodingutils.h"
#include "asynclogwriter.h"
#include "receivetextexport.h"
#include "sendinputedit.h"
#include "serialreceivequeue.h"
#include "serialcontroller.h"
#include "terminalview.h"
#include "xmodemsession.h"

#include <QApplication>
#include <QCoreApplication>
#include <QDebug>
#include <QDateTime>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMouseEvent>
#include <QScrollBar>
#include <QStringList>
#include <QTimer>
#include <QTextBlock>
#include <QTemporaryDir>
#include <QFile>
#include <QTextLayout>
#include <QJsonArray>
#include <QJsonObject>

#include <cstdio>

namespace {

bool check(bool condition, const char *message)
{
    if (!condition) {
        qCritical() << message;
        std::fprintf(stderr, "[test-failure] %s\n", message);
    }
    return condition;
}

}

int main(int argc, char *argv[])
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication application(argc, argv);
    {
        QTemporaryDir directory;
        if (!check(directory.isValid(), "cannot create log test directory")) {
            return 1;
        }
        const QString path = directory.filePath("receive.log");
        AsyncLogWriter writer(path);
        writer.start();
        QByteArray expected;
        for (int index = 0; index < 1000; ++index) {
            const QByteArray line = QStringLiteral("中文😀 %1\r\n").arg(index).toUtf8();
            expected.append(line);
            if (!check(writer.write(line), "async log rejected a small write")) {
                writer.closeAndWait();
                return 1;
            }
        }
        if (!check(writer.closeAndWait() && writer.errorMessage().isEmpty(),
                   "async log did not drain before closing")) {
            return 1;
        }
        QFile saved(path);
        if (!check(saved.open(QIODevice::ReadOnly) && saved.readAll() == expected,
                   "async log changed UTF-8/CRLF bytes or lost queued data")) {
            return 1;
        }
        AsyncLogWriter overflow(directory.filePath("overflow.log"));
        if (!check(!overflow.write(QByteArray(AsyncLogWriter::MaxPendingBytes + 1, 'x'))
                       && !overflow.errorMessage().isEmpty(),
                   "async log queue overflow was not bounded and reported")) {
            return 1;
        }
        AsyncLogWriter invalid(path + "\\not-a-directory.log");
        invalid.start();
        if (!check(invalid.wait(5000) && !invalid.errorMessage().isEmpty(),
                   "async log did not report an invalid destination")) {
            return 1;
        }
    }
    bool valid = false;
    const QByteArray evenHex = EncodingUtils::parseHex("01 ab FF", &valid);
    if (!check(valid && evenHex == QByteArray::fromHex("01abff"), "even HEX parsing failed")) {
        return 1;
    }

    const QByteArray oddHex = EncodingUtils::parseHex("ABC", &valid);
    if (!check(valid && oddHex == QByteArray::fromHex("ab0c"), "odd HEX normalization failed")) {
        return 1;
    }

    EncodingUtils::parseHex("01-GG", &valid);
    if (!check(!valid, "invalid HEX was accepted")) {
        return 1;
    }

    const QString utf8Text = QStringLiteral("Quectel 串口");
    if (!check(EncodingUtils::decode(EncodingUtils::encode(utf8Text, "UTF-8"), "UTF-8") == utf8Text,
               "UTF-8 round trip failed")) {
        return 1;
    }

    const QString gbkText = QStringLiteral("串口测试");
    if (!check(EncodingUtils::decode(EncodingUtils::encode(gbkText, "GBK"), "GBK") == gbkText,
               "GBK round trip failed")) {
        return 1;
    }

    if (!check(EncodingUtils::normalizeLineEndings("a\nb\r\nc\r", "\r\n") == "a\r\nb\r\nc\r\n",
               "line ending normalization failed")) {
        return 1;
    }

    if (!check(XmodemSession::crc16ForTest("123456789") == 0x31C3,
               "XMODEM CRC16 validation failed")) {
        return 1;
    }

    // 分包保护：尾部不完整的多字节序列要留给下一批
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("abc"), "UTF-8") == 3,
               "ASCII length should be complete")) {
        return 1;
    }
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("\xe4\xb8\xb2"), "UTF-8") == 3,
               "complete UTF-8 length rejected")) {
        return 1;
    }
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("\xe4\xb8"), "UTF-8") == 0,
               "partial 3-byte UTF-8 should keep both bytes")) {
        return 1;
    }
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("a\xe4\xb8\xb2\xe4\xb8"), "UTF-8") == 4,
               "trailing partial UTF-8 after text not detected")) {
        return 1;
    }
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("\xf0\x9f\x98"), "UTF-8") == 0,
               "partial 4-byte UTF-8 should keep 3 bytes")) {
        return 1;
    }
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("\xb4\xae\x41"), "GBK") == 3,
               "GBK complete pair with ASCII rejected")) {
        return 1;
    }
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("\xb4\xae"), "GBK") == 2,
               "GBK high-valued trail byte was incorrectly retained as a lead byte")) {
        return 1;
    }
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("\xb4\xae\xb4"), "GBK") == 2,
               "trailing GBK lead byte not held back")) {
        return 1;
    }

    // 转义序列分包：只有 ESC / ESC[ 片段算没写完
    if (!check(EncodingUtils::incompleteCsiStart(QByteArray("abc\x1b")) == 3,
               "bare ESC tail not detected")) {
        return 1;
    }
    if (!check(EncodingUtils::incompleteCsiStart(QByteArray("abc\x1b[")) == 3,
               "ESC-bracket tail not detected")) {
        return 1;
    }
    if (!check(EncodingUtils::incompleteCsiStart(QByteArray("abc\x1b[12")) == 3,
               "partial CSI tail not detected")) {
        return 1;
    }
    if (!check(EncodingUtils::incompleteCsiStart(QByteArray("abc\x1b[31m")) == -1,
               "complete CSI reported as partial")) {
        return 1;
    }
    if (!check(EncodingUtils::incompleteCsiStart(QByteArray("abc[12")) == -1,
               "digits without ESC reported as partial")) {
        return 1;
    }

    {
        SerialReceiveQueue queue;
        bool scheduled = false;
        QByteArray expected;
        expected.reserve(10000);
        for (int index = 0; index < 10000; ++index) {
            const QByteArray byte(1, char(index & 0x7f));
            const bool shouldSchedule = queue.enqueue(byte, index, 0.0);
            if (index == 0) {
                scheduled = shouldSchedule;
            } else if (!check(!shouldSchedule,
                              "receive queue scheduled more than one dispatch for a burst")) {
                return 1;
            }
            expected.append(byte);
        }
        if (!check(scheduled, "receive queue did not schedule its first dispatch")) {
            return 1;
        }

        QByteArray received;
        int batchCount = 0;
        SerialReceiveQueue::Batch batch;
        do {
            batch = queue.takeNext();
            received.append(batch.data);
            ++batchCount;
        } while (batch.hasMore);
        if (!check(received == expected && batchCount == 1,
                   "receive queue did not coalesce a small burst in order")) {
            return 1;
        }
    }

    {
        // 到达时刻分段：批次被 64 KiB 切开后，每一批的时间戳仍必须落在「该批最后一个字节」上，
        // 与 python take_chunks 的 prefix_ts 一致，否则后面几批的时间戳会整段偏晚。
        SerialReceiveQueue queue;
        constexpr qsizetype total = SerialReceiveQueue::MaxBatchBytes * 2;        const double secondsPerByte = 0.001; // 1ms/byte，便于按字节数直接核对
        const qint64 endTimestampMs = 1000000;
        if (!check(queue.enqueue(QByteArray(total, 'a'), endTimestampMs, secondsPerByte),
                   "timestamped burst was not enqueued")) {
            return 1;
        }
        const SerialReceiveQueue::Batch first = queue.takeNext();
        const SerialReceiveQueue::Batch second = queue.takeNext();
        const qint64 expectedFirstMs = endTimestampMs
            - qRound64(double(SerialReceiveQueue::MaxBatchBytes) * secondsPerByte * 1000.0);
        if (!check(first.data.size() == SerialReceiveQueue::MaxBatchBytes
                       && first.stamps.size() == 1 && first.stamps.first().offset == 0
                       && first.stamps.first().timestampMs == expectedFirstMs,
                   "split batch did not rebase its arrival timestamp")) {
            return 1;
        }
        if (!check(second.data.size() == SerialReceiveQueue::MaxBatchBytes
                       && second.stamps.size() == 1 && second.stamps.first().offset == 0
                       && second.stamps.first().timestampMs == endTimestampMs,
                   "second batch lost the original arrival timestamp")) {
            return 1;
        }
        if (!check(first.hasMore && !second.hasMore,
                   "timestamped burst reported wrong hasMore flags")) {
            return 1;
        }
    }

    {
        SerialReceiveQueue queue;

        const QByteArray oversized(SerialReceiveQueue::MaxPendingBytes + 512, 'x');
        if (!check(queue.enqueue(oversized, 10000, 0.0),
                   "receive queue did not schedule after the previous burst drained")) {
            return 1;
        }
        QByteArray receivedOversized;
        quint64 droppedBytes = 0;
        SerialReceiveQueue::Batch oversizedBatch;
        do {
            oversizedBatch = queue.takeNext();
            receivedOversized.append(oversizedBatch.data);
            droppedBytes += oversizedBatch.droppedBytes;
        } while (oversizedBatch.hasMore);
        if (!check(receivedOversized == oversized.right(SerialReceiveQueue::MaxPendingBytes)
                       && droppedBytes == 512,
                   "receive queue did not cap memory and report dropped oldest bytes")) {
            return 1;
        }
    }

    {
        TerminalView view;
        view.setDisplayLimit(2 * 1024 * 1024);
        const QString stream(1024 * 1024, QLatin1Char('x'));
        QElapsedTimer timer;
        timer.start();
        view.appendTerminalText(stream);
        const qint64 elapsedMs = timer.elapsed();
        if (!check(view.toPlainText() == stream,
                   "terminal batch insert changed a large plain-text stream")) {
            return 1;
        }
        if (!check(elapsedMs < 5000,
                   "terminal batch insert took more than 5 seconds for 1 Mi-character input")) {
            return 1;
        }
        qInfo() << "terminal 1 Mi-character batch:" << elapsedMs << "ms";

        view.resetTerminal();
        view.appendTerminalText(QStringLiteral("prompt> \x1b[31"));
        view.appendTerminalText(QStringLiteral("mERROR\x1b[0m error\r\n"));
        if (!check(view.toPlainText() == QStringLiteral("prompt> ERROR error\n"),
                   "terminal batching changed split ANSI/CRLF handling")) {
            return 1;
        }
        view.setKeywordGroups(QJsonArray{QJsonObject{
            {"enabled", true}, {"case_sensitive", false}, {"whole_word", true},
            {"color", "#123456"}, {"texts", QJsonArray{"error"}}
        }});
        // 语义：带 ANSI 颜色的片段保留设备颜色，只有未着色的正文才叠加关键字颜色。
        bool ansiKeptColor = false;
        bool keywordColored = false;
        for (const auto &range : view.document()->firstBlock().layout()->formats()) {
            if (range.start == 8 && range.length == 5
                && range.format.foreground().color() == QColor("#C50F1F")) {
                ansiKeptColor = true;
            }
            if (range.start == 14 && range.length == 5
                && range.format.foreground().color() == QColor("#123456")) {
                keywordColored = true;
            }
        }
        {
            // 设备颜色是字符级格式；关键字着色是 layout 级叠加格式，两者分开校验
            QTextCursor cursor(view.document());
            cursor.setPosition(8);
            cursor.setPosition(13, QTextCursor::KeepAnchor);
            ansiKeptColor =
                cursor.charFormat().foreground().color() == QColor("#C50F1F");
        }
        if (!check(ansiKeptColor && keywordColored && view.extraSelections().isEmpty(),
                   "ansi segment should keep device color while plain text gets keyword color")) {
            return 1;
        }

        view.resetTerminal();
        view.setDisplayLimit(128);
        view.appendTerminalText(QString(256, QLatin1Char('y')));
        if (!check(view.toPlainText() == QString(128, QLatin1Char('y')),
                   "terminal display did not enforce its configured size limit")) {
            return 1;
        }

        view.resetTerminal();
        view.setDisplayLimit(64 * 1024);
        view.resize(480, 180);
        view.show();
        QApplication::processEvents();
        QString initialLines;
        for (int index = 0; index < 100; ++index) {
            initialLines += QStringLiteral("line-%1\r\n").arg(index, 3, 10, QLatin1Char('0'));
        }
        view.setFollowOutput(true);
        view.appendTerminalText(initialLines);
        QApplication::processEvents();
        QScrollBar *scrollBar = view.verticalScrollBar();
        scrollBar->setValue(qMin(20, scrollBar->maximum()));
        QApplication::processEvents();
        const QString anchorLine = view.cursorForPosition(QPoint(1, 1)).block().text();
        const int savedScrollValue = scrollBar->value();
        view.setFollowOutput(false);
        QString newLines;
        for (int index = 100; index < 120; ++index) {
            newLines += QStringLiteral("line-%1\r\n").arg(index, 3, 10, QLatin1Char('0'));
        }
        view.appendTerminalText(newLines);
        QApplication::processEvents();
        const QString restoredAnchorLine = view.cursorForPosition(QPoint(1, 1)).block().text();
        if (!check(restoredAnchorLine == anchorLine
                       && qAbs(scrollBar->value() - savedScrollValue) <= 1,
                   "terminal output followed the bottom while follow mode was disabled")) {
            return 1;
        }

        view.resetTerminal();
        view.setMaximumBlockCount(50);
        QString cappedInitialLines;
        for (int index = 0; index < 40; ++index) {
            cappedInitialLines += QStringLiteral("row-%1\r\n").arg(index, 2, 10, QLatin1Char('0'));
        }
        view.setFollowOutput(true);
        view.appendTerminalText(cappedInitialLines);
        QApplication::processEvents();
        scrollBar->setValue(scrollBar->maximum());
        QApplication::processEvents();
        const QString cappedAnchorLine = view.cursorForPosition(QPoint(1, 1)).block().text();
        const int cappedSavedScroll = scrollBar->value();
        const int blocksBeforeAppend = view.blockCount();
        view.setFollowOutput(false);
        QString cappedNewLines;
        for (int index = 40; index < 60; ++index) {
            cappedNewLines += QStringLiteral("row-%1\r\n").arg(index, 2, 10, QLatin1Char('0'));
        }
        view.appendTerminalText(cappedNewLines);
        QApplication::processEvents();
        const int expectedDroppedBlocks = qMax(0, blocksBeforeAppend + 20 - view.blockCount());
        if (!check(view.cursorForPosition(QPoint(1, 1)).block().text() == cappedAnchorLine
                       && scrollBar->value()
                           == qMax(0, cappedSavedScroll - expectedDroppedBlocks),
                   "terminal manual scroll followed output after maximum block trimming")) {
            return 1;
        }
        view.close();
    }

    {
        SerialController serial;
        if (!check(!serial.setBaudRate(4000000),
                   "baud-rate change should fail while the serial port is closed")) {
            return 1;
        }
    }

    // ---- Easycom V1.1 接收导出 / 发送历史 / 撤销栈 / 双击保护回归 ----
    {
        QString raw = QStringLiteral("a");
        raw.append(QChar(0x2029));
        raw.append(QLatin1Char('b'));
        raw.append(QChar(0x2028));
        raw.append(QLatin1Char('c'));
        raw.append(QChar(0x00A0));
        raw.append(QLatin1Char('d'));
        raw.append(QChar(0xFDD0));
        raw.append(QLatin1Char('e'));
        raw.append(QChar(0xFDD1));
        if (!check(ReceiveTextExport::plainTextFromRaw(raw) == QStringLiteral("a\nb\nc d\ne\n"),
                   "raw Qt text was not restored like toPlainText/export")) {
            return 1;
        }
        const QDateTime fixed(QDate(2026, 12, 30), QTime(15, 4, 5));
        if (!check(ReceiveTextExport::suggestedFileName(
                           QStringLiteral("COM3"), QStringLiteral("dev/note"), fixed)
                       == QStringLiteral("COM3_dev_note_20261230150405.txt"),
                   "export default filename did not follow port_note_timestamp")) {
            return 1;
        }
        if (!check(ReceiveTextExport::suggestedFileName(QString(), QString(), fixed)
                       == QStringLiteral("COM_20261230150405.txt"),
                   "export default filename did not fall back to COM")) {
            return 1;
        }
    }
    {
        QTemporaryDir directory;
        if (!check(directory.isValid(), "cannot create export test directory")) {
            return 1;
        }
        const QString target = directory.filePath(QStringLiteral("snapshot.txt"));
        ReceiveTextExporter exporter;
        QVector<int> busyEvents;
        bool finishedCalled = false;
        QString finishedError = QStringLiteral("sentinel");
        exporter.setBusyHandler([&busyEvents](bool busy) { busyEvents.append(busy ? 1 : 0); });
        exporter.setFinishedHandler([&](const QString &error) {
            finishedCalled = true;
            finishedError = error;
        });
        QString snapshot = QStringLiteral("第一行\n第二行");
        if (!check(exporter.start(snapshot, target), "export did not start")) {
            return 1;
        }
        if (!check(exporter.isBusy(), "export did not report busy while writing")) {
            return 1;
        }
        snapshot = QStringLiteral("mutated after snapshot");
        exporter.waitForFinished();
        if (!check(!exporter.isBusy(), "export stayed busy after waitForFinished")) {
            return 1;
        }
        if (!check(finishedCalled && finishedError.isEmpty(),
                   "successful export reported an error")) {
            return 1;
        }
        if (!check(busyEvents.size() == 2 && busyEvents.at(0) == 1 && busyEvents.at(1) == 0,
                   "export busy handler did not toggle around background write")) {
            return 1;
        }
        QFile saved(target);
        const QByteArray expected =
            ReceiveTextExport::toExportBytes(QStringLiteral("第一行\n第二行"));
        if (!check(saved.open(QIODevice::ReadOnly) && saved.readAll() == expected,
                   "export did not write the pre-dialog snapshot with platform newlines")) {
            return 1;
        }
        finishedCalled = false;
        finishedError.clear();
        if (!check(exporter.start(QStringLiteral("data"),
                                  directory.filePath(QStringLiteral("missing/sub/file.txt"))),
                   "failing export did not start")) {
            return 1;
        }
        exporter.waitForFinished();
        if (!check(finishedCalled && !finishedError.isEmpty() && !exporter.isBusy(),
                   "export failure was not reported with an error message")) {
            return 1;
        }
    }
    {
        // 历史索引状态机：↑ 向旧、↓ 向新或草稿；首项等于草稿时只占一步。
        if (!check(HistoryNavigation::nextIndex(2, -1, 1, false) == 0,
                   "history up did not select newest")) {
            return 1;
        }
        if (!check(HistoryNavigation::nextIndex(2, -1, 1, true) == 1,
                   "history did not skip duplicate draft/first entry")) {
            return 1;
        }
        if (!check(HistoryNavigation::nextIndex(1, -1, 1, true) == -1,
                   "single duplicate history entry should stay on draft")) {
            return 1;
        }
        if (!check(HistoryNavigation::nextIndex(2, 1, 1, false) == 1,
                   "history up went past oldest entry")) {
            return 1;
        }
        if (!check(HistoryNavigation::nextIndex(2, 0, -1, false) == -1,
                   "history down did not return to draft")) {
            return 1;
        }
        if (!check(HistoryNavigation::nextIndex(0, -1, 1, false) == -1,
                   "empty history produced an index")) {
            return 1;
        }

        QJsonArray history;
        const QJsonObject older{{QStringLiteral("text"), QStringLiteral("older")},
                                {QStringLiteral("hex"), false},
                                {QStringLiteral("crlf"), true}};
        const QJsonObject newer{{QStringLiteral("text"), QStringLiteral("newer")},
                                {QStringLiteral("hex"), true},
                                {QStringLiteral("crlf"), false}};
        history.append(older);
        history.append(newer);
        SendHistoryNavigator navigator;
        navigator.setHistory(&history);
        const QJsonObject draft{{QStringLiteral("text"), QStringLiteral("my draft")},
                                {QStringLiteral("hex"), false},
                                {QStringLiteral("crlf"), false}};
        QJsonObject applied;
        if (!check(navigator.active() && navigator.navigate(1, draft, &applied)
                       && applied == older,
                   "send history up did not restore newest entry")) {
            return 1;
        }
        if (!check(navigator.navigate(1, draft, &applied) && applied == newer,
                   "send history up did not restore older entry")) {
            return 1;
        }
        if (!check(!navigator.navigate(1, draft, &applied) && navigator.index() == 1,
                   "send history up did not stop at oldest entry")) {
            return 1;
        }
        if (!check(navigator.navigate(-1, draft, &applied) && applied == older,
                   "send history down did not move to newer entry")) {
            return 1;
        }
        if (!check(navigator.navigate(-1, draft, &applied) && applied == draft,
                   "send history down did not restore draft with HEX/CRLF")) {
            return 1;
        }
        if (!check(!navigator.navigate(-1, draft, &applied) && navigator.index() == -1,
                   "send history down did not stop at draft")) {
            return 1;
        }

        QJsonArray duplicateFirst;
        duplicateFirst.append(draft);
        duplicateFirst.append(newer);
        SendHistoryNavigator duplicateNavigator;
        duplicateNavigator.setHistory(&duplicateFirst);
        if (!check(duplicateNavigator.navigate(1, draft, &applied) && applied == newer,
                   "duplicate draft/first send history entry was not collapsed")) {
            return 1;
        }

        navigator.reset();
        history = QJsonArray();
        if (!check(!navigator.navigate(-1, draft, &applied) && navigator.index() == -1,
                   "reverse navigation after clearing history wrote back the old draft")) {
            return 1;
        }
        if (!check(!navigator.active(), "cleared and reset history navigator remained active")) {
            return 1;
        }
    }
    {
        // 发送输入框方向键边界：多行中间行优先光标移动，单行/首末行才交给历史回调。
        SendInputEdit editor;
        int historyCalls = 0;
        bool lastHistoryUp = false;
        editor.setHistoryHandler([&](bool up) {
            ++historyCalls;
            lastHistoryUp = up;
            return true;
        });
        editor.setPlainText(QStringLiteral("only line"));
        QKeyEvent singleUp(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
        QApplication::sendEvent(&editor, &singleUp);
        if (!check(historyCalls == 1 && lastHistoryUp && singleUp.isAccepted()
                       && editor.toPlainText() == QStringLiteral("only line"),
                   "single-line up did not switch history")) {
            return 1;
        }
        QKeyEvent singleDown(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
        QApplication::sendEvent(&editor, &singleDown);
        if (!check(historyCalls == 2 && !lastHistoryUp && singleDown.isAccepted(),
                   "single-line down did not switch history")) {
            return 1;
        }

        editor.setPlainText(QStringLiteral("first\nsecond\nthird"));
        QTextCursor cursor = editor.textCursor();
        cursor.setPosition(editor.document()->findBlockByNumber(1).position());
        editor.setTextCursor(cursor);
        historyCalls = 0;
        QKeyEvent middleUp(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
        QApplication::sendEvent(&editor, &middleUp);
        if (!check(historyCalls == 0 && editor.textCursor().blockNumber() == 0,
                   "multi-line up in the middle did not move the cursor first")) {
            return 1;
        }
        cursor = editor.textCursor();
        cursor.setPosition(editor.document()->findBlockByNumber(1).position());
        editor.setTextCursor(cursor);
        QKeyEvent middleDown(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
        QApplication::sendEvent(&editor, &middleDown);
        if (!check(historyCalls == 0 && editor.textCursor().blockNumber() == 2,
                   "multi-line down in the middle did not move the cursor first")) {
            return 1;
        }
        QKeyEvent lastDown(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
        QApplication::sendEvent(&editor, &lastDown);
        if (!check(historyCalls == 1 && !lastHistoryUp
                       && editor.textCursor().blockNumber() == 2,
                   "last-line down did not hand over to history")) {
            return 1;
        }
        cursor = editor.textCursor();
        cursor.movePosition(QTextCursor::Start);
        editor.setTextCursor(cursor);
        QKeyEvent firstUp(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
        QApplication::sendEvent(&editor, &firstUp);
        if (!check(historyCalls == 2 && lastHistoryUp,
                   "first-line up did not hand over to history")) {
            return 1;
        }
    }
    {
        // 程序性替换保留撤销栈：发送文本框与检索单行框都不能把撤销历史清掉。
        SendInputEdit editor;
        editor.setPlainText(QStringLiteral("draft"));
        QTextCursor undoBaselineCursor = editor.textCursor();
        undoBaselineCursor.movePosition(QTextCursor::End);
        editor.setTextCursor(undoBaselineCursor);
        editor.insertPlainText(QStringLiteral(" typed"));
        if (!check(editor.document()->isUndoAvailable(),
                   "cannot create send undo baseline")) {
            return 1;
        }
        replacePlainTextPreservingUndo(&editor, QStringLiteral("history entry"));
        if (!check(editor.toPlainText() == QStringLiteral("history entry")
                       && editor.document()->isUndoAvailable(),
                   "send history replacement cleared the undo stack")) {
            return 1;
        }
        editor.undo();
        if (!check(editor.toPlainText() == QStringLiteral("draft typed"),
                   "send undo did not restore pre-navigation text")) {
            return 1;
        }

        QLineEdit searchEdit;
        searchEdit.setText(QStringLiteral("draft"));
        searchEdit.setCursorPosition(searchEdit.text().size());
        searchEdit.insert(QStringLiteral(" typed"));
        if (!check(searchEdit.isUndoAvailable(), "cannot create search undo baseline")) {
            return 1;
        }
        replaceLineEditTextPreservingUndo(&searchEdit, QStringLiteral("history entry"));
        if (!check(searchEdit.text() == QStringLiteral("history entry")
                       && searchEdit.isUndoAvailable(),
                   "search history replacement cleared the undo stack")) {
            return 1;
        }
        searchEdit.undo();
        if (!check(searchEdit.text() == QStringLiteral("draft typed"),
                   "search undo did not restore pre-navigation text")) {
            return 1;
        }
    }
    {
        // 清空历史按钮只响应鼠标左键双击，单击/程序化 click 不触发。
        DoubleClickButton button;
        int actions = 0;
        button.setDoubleClickHandler([&actions]() { ++actions; });
        const QPointF local(1, 1);
        QMouseEvent press(QEvent::MouseButtonPress, local, local, Qt::LeftButton,
                          Qt::LeftButton, Qt::NoModifier);
        QMouseEvent release(QEvent::MouseButtonRelease, local, local, Qt::LeftButton,
                            Qt::NoButton, Qt::NoModifier);
        QMouseEvent doubleClick(QEvent::MouseButtonDblClick, local, local, Qt::LeftButton,
                                Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&button, &press);
        QApplication::sendEvent(&button, &release);
        button.click();
        if (!check(actions == 0, "single/programmatic click triggered destructive history clear")) {
            return 1;
        }
        QApplication::sendEvent(&button, &press);
        QApplication::sendEvent(&button, &release);
        QApplication::sendEvent(&button, &doubleClick);
        QApplication::sendEvent(&button, &release);
        if (!check(actions == 1, "left double click did not trigger history clear once")) {
            return 1;
        }
        QApplication::sendEvent(&button, &doubleClick);
        if (!check(actions == 1,
                   "double click without a fresh first press triggered history clear")) {
            return 1;
        }
    }

    qInfo() << "core encoding tests passed";
    return 0;
}
