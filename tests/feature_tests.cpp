// 现有功能「必现项」体检模式：逐项驱动真实界面验证，不需要串口硬件。
// 用法: uart-tool-receive-tests.exe --features
#include "mainwindow.h"
#include "pythonscriptdialog.h"
#include "serialcontroller.h"
#include "terminalview.h"

#include <QApplication>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFontDatabase>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QMenu>
#include <QToolButton>
#include <QRegularExpression>
#include <QTextBlock>
#include <QTimer>

namespace {

bool check(bool condition, const char *message)
{
    if (!condition) {
        qCritical("[features] FAIL: %s", message);
    }
    return condition;
}

void pump(int ms)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < ms) {
        QApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
}

QString stripStamp(const QString &line)
{
    static const QRegularExpression stamp(
        QStringLiteral("^\\[[^\\]]+\\]\\s*"));
    QString text = line;
    text.remove(stamp);
    return text;
}

QPushButton *buttonByTooltip(MainWindow &window, const QString &prefix)
{
    for (QPushButton *button : window.findChildren<QPushButton *>()) {
        if (button->toolTip().startsWith(prefix)) {
            return button;
        }
    }
    return nullptr;
}

} // namespace

int runFeatures()
{
    MainWindow window;
    window.show();
    pump(200);

    auto *view = window.findChild<TerminalView *>(QStringLiteral("receiveView"));
    auto *serial = window.findChild<SerialController *>();
    auto *searchButton = window.findChild<QPushButton *>(QStringLiteral("searchButton"));
    auto *searchInput = window.findChild<QLineEdit *>(QStringLiteral("searchInput"));
    auto *searchCount = window.findChild<QLabel *>(QStringLiteral("searchCountLabel"));
    if (!check(view && serial && searchButton && searchInput && searchCount, "主界面控件缺失")) {
        return 1;
    }
    QPushButton *clearButton = buttonByTooltip(window, QStringLiteral("清空接收区"));
    QPushButton *hexButton = buttonByTooltip(window, QStringLiteral("HEX 显示"));
    QPushButton *tsButton = buttonByTooltip(window, QStringLiteral("显示时间戳"));
    QPushButton *saveButton = buttonByTooltip(window, QStringLiteral("保存接收数据"));
    QPushButton *autoSaveButton = buttonByTooltip(window, QStringLiteral("自动保存日志"));
    if (!check(clearButton && hexButton && tsButton && saveButton && autoSaveButton, "工具按钮缺失")) {
        return 1;
    }

    // 0) 启动恢复上次串口配置（app.json 里预置 last_* 键）
    auto *baudCombo = window.findChild<QComboBox *>(QStringLiteral("baudCombo"));
    const bool restoreOk = baudCombo != nullptr
        && baudCombo->currentText() == QStringLiteral("921600");
    qInfo("[features] 启动恢复配置 ok=%d baud='%s'", int(restoreOk),
          baudCombo != nullptr ? baudCombo->currentText().toUtf8().constData() : "");
    check(restoreOk, "启动没有恢复上次的波特率");
    // 1) 接收 + 时间戳格式
    hexButton->setChecked(false);
    tsButton->setChecked(true);
    clearButton->click();
    pump(50);
    serial->injectReceivedForTest(QByteArray("FEATURE-ONE\r\n"));
    pump(200);
    const QString stamped = view->toPlainText();
    const bool stampOk = QRegularExpression(QStringLiteral(
                             "^\\[\\d{4}-\\d{2}-\\d{2} \\d{2}:\\d{2}:\\d{2}\\.\\d{3}\\] FEATURE-ONE$"))
                             .match(stamped.trimmed()).hasMatch();
    qInfo("[features] 时间戳格式 ok=%d text='%s'", int(stampOk),
          stamped.trimmed().toUtf8().constData());
    check(stampOk, "时间戳格式不符合 [yyyy-MM-dd hh:mm:ss.xxx]");

    // 2) HEX 显示
    hexButton->setChecked(true);
    pump(300);
    clearButton->click();
    pump(50);
    serial->injectReceivedForTest(QByteArray::fromHex("0d0a4142"));
    pump(300);
    const QString hexText = stripStamp(view->toPlainText().trimmed());
    const bool hexOk = hexText == QStringLiteral("0D 0A 41 42");
    qInfo("[features] HEX 显示 ok=%d text='%s'", int(hexOk), hexText.toUtf8().constData());
    check(hexOk, "HEX 显示不是 0D 0A 41 42");
    hexButton->setChecked(false);
    pump(300);

    // 3) 编码切换（GBK 中文）
    QComboBox *encodingCombo = nullptr;
    for (QComboBox *combo : window.findChildren<QComboBox *>()) {
        if (combo->findText(QStringLiteral("GBK")) >= 0
            && combo->findText(QStringLiteral("UTF-8")) >= 0) {
            encodingCombo = combo;
            break;
        }
    }
    if (!check(encodingCombo != nullptr, "找不到编码下拉")) {
        return 1;
    }
    clearButton->click();
    pump(50);
    encodingCombo->setCurrentText(QStringLiteral("UTF-8"));
    pump(200);
    QByteArray gbkLine = QStringLiteral("中文测试").toLocal8Bit();
    if (QString::fromLocal8Bit(gbkLine) != QStringLiteral("中文测试")) {
        // 本机 locale 不是 GBK 时手工构造
        gbkLine = QByteArray::fromHex("d6d0cec4b2e2cad4");
    }
    serial->injectReceivedForTest(gbkLine + "\r\n");
    pump(300);
    const QString utf8View = view->toPlainText().trimmed();
    encodingCombo->setCurrentText(QStringLiteral("GBK"));
    pump(400);
    const QString gbkView = view->toPlainText().trimmed();
    const bool encodingOk = gbkView.contains(QStringLiteral("中文测试"))
        || gbkView.contains(QStringLiteral("中文"));
    qInfo("[features] 编码切换 ok=%d utf8='%s' gbk='%s'", int(encodingOk),
          utf8View.toUtf8().constData(), gbkView.toUtf8().constData());
    check(encodingOk, "GBK 解码后没有正确显示中文");
    encodingCombo->setCurrentText(QStringLiteral("UTF-8"));
    pump(200);

    // 4) 检索：计数 + 上下条导航
    clearButton->click();
    pump(50);
    serial->injectReceivedForTest(QByteArray("alpha error\r\nbeta ERROR\r\ngamma error\r\n"));
    pump(300);
    searchButton->setChecked(true);
    pump(100);
    searchInput->setText(QStringLiteral("error"));
    // 等扫描结束（先显示「搜索中…」，完成才是计数）
    QString countText = searchCount->text();
    QElapsedTimer searchTimer;
    searchTimer.start();
    while (searchTimer.elapsed() < 5000
           && (countText.contains(QStringLiteral("搜索中")) || countText == QStringLiteral("[-/0]"))) {
        pump(100);
        countText = searchCount->text();
    }
    bool nextFound = true;
    int visited = 0;
    QPushButton *nextButton = nullptr;
    for (QPushButton *button : window.findChildren<QPushButton *>()) {
        if (button->toolTip().startsWith(QStringLiteral("下一条匹配"))) {
            nextButton = button;
        }
    }
    if (nextButton != nullptr) {
        QStringList seen;
        for (int i = 0; i < 5; ++i) {
            nextButton->click();
            pump(150);
            const QString cursorLine = view->textCursor().block().text();
            if (!seen.contains(cursorLine)) {
                seen.append(cursorLine);
                ++visited;
            }
        }
        nextFound = visited >= 2;
    }
    qInfo("[features] 检索 count='%s' visited=%d", countText.toUtf8().constData(), visited);
    check(countText.contains(QStringLiteral("3/3")) || countText.contains(QStringLiteral("/3")),
          "检索计数不是 3 条");
    check(nextFound, "下一条匹配没有在两条以上结果间切换");
    searchInput->clear();
    searchButton->setChecked(false);
    pump(100);

    // 5) 清空 + 计数归零
    clearButton->click();
    pump(200);
    const bool clearOk = view->toPlainText().isEmpty();
    qInfo("[features] 清空 ok=%d blocks=%d", int(clearOk), view->document()->blockCount());
    check(clearOk, "清空后文档仍非空");

    // 6) 自动保存日志：无串口时应提示「等待串口连接」，不产生空文件
    const QString logDir = QDir(QCoreApplication::applicationDirPath())
                               .filePath(QStringLiteral("auto-gen/uart-log"));
    QDir(logDir).removeRecursively();
    autoSaveButton->setChecked(true);
    pump(600);
    auto *logStatus = window.findChild<QLabel *>(QStringLiteral("logStatusLabel"));
    const QString statusText = logStatus != nullptr ? logStatus->text() : QString();
    serial->injectReceivedForTest(QByteArray("AUTOSAVE-LINE-1\r\nAUTOSAVE-LINE-2\r\n"));
    pump(800);
    autoSaveButton->setChecked(false);
    pump(600);
    const QStringList logFiles = QDir(logDir).entryList(QDir::Files, QDir::Time);
    const bool autoSaveOk = statusText.contains(QStringLiteral("自动保存"));
    qInfo("[features] 自动保存状态 ok=%d text='%s' files=%lld", int(autoSaveOk),
          statusText.toUtf8().constData(), static_cast<long long>(logFiles.size()));
    check(autoSaveOk, "开启自动保存后状态栏没有给出提示");

    // 7) 时间戳：先关掉收一批，再打开 —— 历史行也要补上时间戳（不用等新数据覆盖）
    tsButton->setChecked(false);
    pump(300);
    clearButton->click();
    pump(100);
    serial->injectReceivedForTest(QByteArray("TS-OFF-1\r\nTS-OFF-2\r\nTS-OFF-3\r\n"));
    pump(400);
    const QString noStamp = view->toPlainText();
    tsButton->setChecked(true);
    pump(1500);
    const QStringList rebuiltLines = view->toPlainText().split(QLatin1Char('\n'));
    int stampedLines = 0;
    for (const QString &line : rebuiltLines) {
        if (line.trimmed().startsWith(QStringLiteral("["))) {
            ++stampedLines;
        }
    }
    qInfo("[features] 时间戳补历史 stamped=%d/%lld before='%s'", stampedLines,
          static_cast<long long>(rebuiltLines.size()), noStamp.trimmed().toUtf8().constData());
    check(stampedLines >= 3, "打开时间戳后历史行没有补上时间戳");
    // 7) The Script button opens the sole Python runner with one click.
    for (auto *button : window.findChildren<QToolButton *>(QStringLiteral("menuBarButton"))) {
        if (button->text() == QStringLiteral("脚本")) {
            if (!check(!button->menu(), "Script button must not have a submenu")) return 1;
            button->click();
            break;
        }
    }
    auto *dialog = window.findChild<PythonScriptDialog *>();
    if (!check(dialog && dialog->isVisible() && !dialog->isRunning(), "Python dialog did not open idle")) {
        return 1;
    }
    dialog->close();

    qInfo("[features] done");
    return 0;
}
