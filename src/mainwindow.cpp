#include "mainwindow.h"

#include "diagnostics.h"
#include "docsearch.h"
#include "encodingutils.h"
#include "asynclogwriter.h"
#include "extcommandpanel.h"
#include "keywordconfigdialog.h"
#include "keywordstore.h"
#include "rxtextformat.h"
#include "receivetextexport.h"
#include "sendinputedit.h"
#include "shareddata.h"
#include "startuptiming.h"
#include "terminalview.h"
#include "themeddialog.h"
#include "uartstore.h"
#include "windowtitlebar.h"
#include "xmodemdialog.h"
#include "xmodemsession.h"
#include "pythonscriptdialog.h"

#include <QCheckBox>
#include <QCloseEvent>
#include <QColorDialog>
#include <QComboBox>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QCursor>
#include <QCryptographicHash>
#include <QGuiApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QEvent>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QIcon>
#include <QAction>
#include <algorithm>
#include <QAbstractItemView>
#include <QInputDialog>
#include <QIntValidator>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPalette>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QRegularExpression>
#include <QRunnable>
#include <QSaveFile>
#include <QScreen>
#include <QScrollBar>
#include <QScrollArea>
#include <QSerialPortInfo>
#include <QSet>
#include <QShortcut>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QStatusBar>
#include <QStringList>
#include <QStringListModel>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextEdit>
#include <QTextStream>
#include <QTimer>
#include <QThreadPool>
#include <QToolButton>
#include <QUrl>
#include <QWidgetAction>

#include <algorithm>
#include <functional>
#include <QVBoxLayout>

#ifdef Q_OS_WIN
#include <windows.h>
#include <windowsx.h>
#endif

namespace {
constexpr int DefaultBufferSizeMb = 64;
// 对齐 python config/layout.py：WINDOW_DEFAULT_WIDTH / WINDOW_DEFAULT_HEIGHT
constexpr int StartupDefaultWindowWidth = 1000;
constexpr int StartupDefaultWindowHeight = 620;
// 对齐 python _resolve_startup_normal_size：未配置时按屏幕可用区 60% x 70% 自适应
constexpr double StartupWindowWidthRatio = 0.6;
constexpr double StartupWindowHeightRatio = 0.7;
// 发送列宽度：对齐 python SendPanel._sync_right_col_sizes（38 + spacing4 + 38 = 80）
constexpr int SendColumnWidth = 38 + 4 + 38;
// 全局 QSS 给 QLineEdit 设的左右 padding（见 applyTheme），间隔单位浮层定位依赖此值
constexpr int IntervalPaddingX = 6;
// 间隔输入框里数字与「ms」之间的间距
constexpr int UnitGap = 4;
constexpr int SnapMaximizeEdgePx = 8;

QString sanitizeFileNamePart(QString value)
{
    value = value.trimmed();
    const QString invalid = QStringLiteral("<>:\"/\\|?*");
    for (const QChar character : invalid) {
        value.replace(character, QLatin1Char('_'));
    }
    return value;
}

// QComboBox 走 Fusion 的按钮底色（#353535 灰），于是出现「波特率底色是黑的、其它几项是灰的」。
void makeLockedCombo(QComboBox *combo)
{
    combo->setEditable(true);
    combo->setInsertPolicy(QComboBox::NoInsert);
    if (QLineEdit *edit = combo->lineEdit()) {
        edit->setReadOnly(true);
    }
}

// python ReceivePanel.ECHO_NEWLINE_ICON（U+2936，⤶）
const QString EchoNewlineIcon = QString(QChar(0x2936));

// 对齐 Easycom config/ui.py DEFAULT_UI_FONT_SIZE_PT：标签、按钮、标题栏等界面控件固定 12pt；
// 「字体大小」只影响收发正文与扩展指令输入（Easycom 的 config.font_size）。
constexpr int UiFontSizePt = 12;

QString loadFontFamily(const QString &resource, const QString &preferredFamily)
{
    const int id = QFontDatabase::addApplicationFont(resource);
    if (id >= 0) {
        const QStringList families = QFontDatabase::applicationFontFamilies(id);
        for (const QString &family : families) {
            if (family.compare(preferredFamily, Qt::CaseInsensitive) == 0) {
                return family;
            }
        }
        if (!families.isEmpty()) {
            return families.first();
        }
    }
    // Allow an installed copy to substitute for an unreadable bundled face.
    return QFontDatabase::hasFamily(preferredFamily) ? preferredFamily : QString();
}

// Easycom config/ui.py 的回退链：Hack -> SimSun -> WenYuan Serif SC。
// Windows 上中文实际落在 SimSun（宋体），WenYuan 只是没有 SimSun 时的兜底。
const QString cjkFallbackFamily()
{
    if (QFontDatabase::hasFamily(QStringLiteral("SimSun"))) {
        return QStringLiteral("SimSun");
    }
    return QStringLiteral("WenYuan Serif SC");
}

const QStringList &easycomFontFamilies()
{
    static const QStringList families = [] {
        StartupTiming::mark("fonts_begin");
        const bool hasSimSun = QFontDatabase::hasFamily(QStringLiteral("SimSun"));
        const QString hack = loadFontFamily(QStringLiteral(":/fonts/Hack-Regular.ttf"),
                                            QStringLiteral("Hack"));
        StartupTiming::mark("hack_loaded");
        // WenYuan 是 15 MB 的内置兜底字体。Windows 已有 SimSun 时实际不会使用它，
        // 此时跳过注册，避免启动时初始化整份字体数据库和后续字体匹配开销。
        QString wenYuan;
        if (!hasSimSun) {
            wenYuan = loadFontFamily(QStringLiteral(":/fonts/WenYuanSerifSC-Regular.ttf"),
                                     QStringLiteral("WenYuan Serif SC"));
        }
        StartupTiming::mark("wenyuan_loaded");
        if (!wenYuan.isEmpty() && !hasSimSun) {
            // Keep Han fallback consistent even on Qt paths that carry only the primary family.
            QFontDatabase::addApplicationFallbackFontFamily(QChar::Script_Han, wenYuan);
        }
        QStringList result;
        if (!hack.isEmpty()) {
            result.append(hack);
        }
        if (hasSimSun) {
            result.append(QStringLiteral("SimSun"));
        } else if (!wenYuan.isEmpty()) {
            result.append(wenYuan);
        }
        return result;
    }();
    return families;
}

QFont makeEasycomFont(int pointSize, bool terminal)
{
    const QStringList &easycom = easycomFontFamilies();
    QFont font;
    QStringList families;
    if (!easycom.isEmpty() && !easycom.first().isEmpty()) {
        families.append(easycom.first());
    } else {
        font = QFontDatabase::systemFont(terminal ? QFontDatabase::FixedFont
                                                  : QFontDatabase::GeneralFont);
#ifdef Q_OS_WIN
        const QString platformFamily = terminal ? QStringLiteral("Consolas")
                                                : QStringLiteral("Microsoft YaHei UI");
        if (QFontDatabase::hasFamily(platformFamily)) {
            font.setFamily(platformFamily);
        }
#endif
        families = font.families();
    }
    for (int index = 1; index < easycom.size(); ++index) {
        const QString &family = easycom.at(index);
        if (!family.isEmpty() && !families.contains(family)) {
            families.append(family);
        }
    }
    if (!families.isEmpty()) {
        font.setFamilies(families);
    }
    font.setPointSize(pointSize);
    if (!easycom.isEmpty() && !easycom.first().isEmpty() || terminal) {
        font.setStyleHint(QFont::Monospace);
    }
    return font;
}

QFont makeInterfaceFont(int pointSize)
{
    return makeEasycomFont(pointSize, false);
}

QFont makeDisplayFont(int pointSize)
{
    return makeEasycomFont(pointSize, true);
}

// 检索栏统一高度：python search_h = int(1.8 * QFontMetrics(显示字体 11pt).lineSpacing())，
// 检索色块 = search_h * 0.9
int searchControlHeight()
{
    static const int height = [] {
        QFont font = makeDisplayFont(11);
        const QStringList families = font.families();
        if (!families.isEmpty()) {
            // 主字体 Hack 的字高决定行距；查询西文行高无需让 Qt 再解析中文回退族。
            font.setFamilies({families.first()});
        }
        return int(1.8 * QFontMetrics(font).lineSpacing());
    }();
    return height;
}

// python SendPanel._hex_clean/_hex_format_pairs/_map_hex_cursor_pos/_hex_to_bytes_lenient
QString hexClean(const QString &text)
{
    QString cleaned;
    for (const QChar character : text.toUpper()) {
        if (QStringLiteral("0123456789ABCDEF").contains(character)) {
            cleaned.append(character);
        }
    }
    return cleaned;
}

QString hexFormatPairs(const QString &text)
{
    const QString cleaned = hexClean(text);
    QStringList pairs;
    for (int index = 0; index < cleaned.size(); index += 2) {
        pairs.append(cleaned.mid(index, 2));
    }
    return pairs.join(QLatin1Char(' '));
}

int mapHexCursorPos(const QString &rawText, const QString &normalizedText, int oldPos)
{
    oldPos = qBound(0, oldPos, rawText.size());
    int nibbleCount = hexClean(rawText.left(oldPos)).size();
    const int totalNibbles = hexClean(normalizedText).size();
    nibbleCount = qMin(nibbleCount, totalNibbles);
    if (nibbleCount <= 0) {
        return 0;
    }
    return nibbleCount + (nibbleCount - 1) / 2;
}

QByteArray hexToBytesLenient(const QString &text)
{
    QString cleaned = hexClean(text);
    if (cleaned.isEmpty()) {
        return {};
    }
    if (cleaned.size() % 2 != 0) {
        cleaned.prepend(QLatin1Char('0'));
    }
    return QByteArray::fromHex(cleaned.toLatin1());
}

int searchSwatchSide()
{
    return int(searchControlHeight() * 0.9);
}

// 自动发送间隔输入框：数字右侧补一个「ms」单位。python 只在空输入时由 placeholder「 ms 」
// 提示单位，填了数字就看不到单位。单位由输入框自己绘制（不挂子控件），因此不需要额外的
// 浮层定位、也不会和输入框的文本/光标相互遮挡。
class IntervalEdit final : public QLineEdit
{
public:
    explicit IntervalEdit(QWidget *parent = nullptr) : QLineEdit(parent) {}

    void setUnitText(const QString &text)
    {
        if (m_unitText != text) {
            m_unitText = text;
            update();
        }
    }

    void setUnitOffset(int offset)
    {
        if (m_unitOffset != offset) {
            m_unitOffset = offset;
            update();
        }
    }

    void setUnitVisible(bool visible)
    {
        if (m_unitVisible != visible) {
            m_unitVisible = visible;
            update();
        }
    }

protected:
    void paintEvent(QPaintEvent *event) override
    {
        QLineEdit::paintEvent(event);
        if (!m_unitVisible || m_unitText.isEmpty()) {
            return;
        }
        // 颜色与 placeholder 一致；字体跟随输入框（字号由全局 QSS 统一）
        QPainter painter(this);
        painter.setFont(font());
        painter.setPen(QColor("#828282"));
        painter.drawText(QRect(m_unitOffset, 0, width() - m_unitOffset, height()),
                         Qt::AlignLeft | Qt::AlignVCenter, m_unitText);
    }

private:
    QString m_unitText = QStringLiteral("ms");
    int m_unitOffset = 0;
    bool m_unitVisible = false;
};

// QLabel 没有 clicked 信号：用事件过滤器等价替换 python 覆写 mousePressEvent 的写法
class ClickableLabelFilter final : public QObject
{
public:
    ClickableLabelFilter(QLabel *label, std::function<void()> handler)
        : QObject(label), m_handler(std::move(handler))
    {
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() == QEvent::MouseButtonPress) {
            m_handler();
            return true;
        }
        return QObject::eventFilter(watched, event);
    }

private:
    std::function<void()> m_handler;
};

// 把 QFont 转成可用于控件级样式表的字体声明。全局 QSS 给 QLabel/QComboBox 指定了 UI 字体，
// 会盖掉控件上的 setFont，需要沿用显示字体的控件（如发送历史菜单文本）必须用样式表钉住。
QString displayFontCss(const QFont &font)
{
    QStringList families;
    for (const QString &family : font.families()) {
        families.append(QStringLiteral("\"%1\"").arg(family));
    }
    QString css;
    if (!families.isEmpty()) {
        css += QStringLiteral("font-family: %1; ").arg(families.join(QStringLiteral(", ")));
    }
    if (font.pointSize() > 0) {
        css += QStringLiteral("font-size: %1pt; ").arg(font.pointSize());
    }
    return css;
}

// 发送历史菜单：QWidgetAction 尺寸在 popup 前不可靠，需在 showEvent 里按真实尺寸对齐并 clamp
class HistoryAnchorMenu final : public QMenu
{
public:
    HistoryAnchorMenu(QWidget *anchor, QWidget *parent) : QMenu(parent), m_anchor(anchor) {}

protected:
    void showEvent(QShowEvent *event) override
    {
        QMenu::showEvent(event);
        if (m_anchor == nullptr) {
            return;
        }
        QScreen *screen = QGuiApplication::screenAt(m_anchor->mapToGlobal(m_anchor->rect().center()));
        if (screen == nullptr) {
            screen = QGuiApplication::primaryScreen();
        }
        const QRect available = screen != nullptr ? screen->availableGeometry() : QRect();
        // 对齐 python _AnchorMenu：水平居中于历史按钮，整体贴在按钮上方
        const QPoint anchorTopLeft = m_anchor->mapToGlobal(m_anchor->rect().topLeft());
        const QPoint anchorCenter = m_anchor->mapToGlobal(m_anchor->rect().center());
        QPoint position(anchorCenter.x() - width() / 2, anchorTopLeft.y() - height());
        if (available.isValid()) {
            if (position.x() < available.x()) {
                position.setX(available.x());
            }
            if (position.y() < available.y()) {
                position.setY(available.y());
            }
            if (position.x() + width() > available.right() + 1) {
                position.setX(available.right() + 1 - width());
            }
        }
        move(position);
        if (minimumWidth() > 0 && width() < minimumWidth()) {
            resize(minimumWidth(), height());
        }
    }

private:
    QWidget *m_anchor = nullptr;
};

// 与原版一致：对话框底部统一为 取消 / 应用
QHBoxLayout *createDialogButtonRow(QDialog *dialog)
{
    auto *row = new QHBoxLayout;
    row->addStretch();
    auto *cancelButton = new QPushButton(QStringLiteral("取消"), dialog);
    QObject::connect(cancelButton, &QPushButton::clicked, dialog, &QDialog::reject);
    row->addWidget(cancelButton);
    auto *applyButton = new QPushButton(QStringLiteral("应用"), dialog);
    QObject::connect(applyButton, &QPushButton::clicked, dialog, &QDialog::accept);
    row->addWidget(applyButton);
    return row;
}

QString canonicalTimestampFormat(QString value)
{
    value = value.trimmed();
    if (value.startsWith(QLatin1Char('[')) && value.endsWith(QLatin1Char(']'))) {
        value = value.mid(1, value.size() - 2).trimmed();
    }
    const QString key = value.toLower();
    if (key == QStringLiteral("yyyy-mm-dd hh:mm:ss.xxx")
        || key == QStringLiteral("yyyy-mm-dd hh:mm:ss.sss")
        || key == QStringLiteral("yyyy-mm-dd hh:mm:ss.zzz")) {
        return QStringLiteral("yyyy-MM-dd hh:mm:ss.xxx");
    }
    if (key == QStringLiteral("yy-mm-dd hh:mm:ss.xxx")
        || key == QStringLiteral("yy-mm-dd hh:mm:ss.sss")
        || key == QStringLiteral("yy-mm-dd hh:mm:ss.zzz")) {
        return QStringLiteral("yy-MM-dd hh:mm:ss.xxx");
    }
    if (key == QStringLiteral("mm-dd hh:mm:ss.xxx")
        || key == QStringLiteral("mm-dd hh:mm:ss.sss")
        || key == QStringLiteral("mm-dd hh:mm:ss.zzz")) {
        return QStringLiteral("MM-dd hh:mm:ss.xxx");
    }
    if (key == QStringLiteral("hh:mm:ss.xxx")
        || key == QStringLiteral("hh:mm:ss.sss")
        || key == QStringLiteral("hh:mm:ss.zzz")) {
        return QStringLiteral("hh:mm:ss.xxx");
    }
    if (key == QStringLiteral("hh:mm:ss")) {
        return QStringLiteral("hh:mm:ss");
    }
    return QStringLiteral("yyyy-MM-dd hh:mm:ss.xxx");
}

QString qtTimestampFormat(const QString &value)
{
    return canonicalTimestampFormat(value).replace(QStringLiteral(".xxx"), QStringLiteral(".zzz"));
}

// 对齐 python receive_panel.DISPLAY_TAB_SIZE = 8 的 expandtabs：制表位按字符列推进
QString expandDisplayTabs(const QString &text, int tabSize = 8)
{
    if (!text.contains(QLatin1Char('\t'))) {
        return text;
    }
    QString output;
    output.reserve(text.size());
    int column = 0;
    for (const QChar character : text) {
        if (character == QLatin1Char('\t')) {
            const int spaces = tabSize - (column % tabSize);
            output.append(QString(spaces, QLatin1Char(' ')));
            column += spaces;
        } else {
            output.append(character);
            ++column;
        }
    }
    return output;
}
} // namespace

QString MainWindow::resolveAutoSaveDir(const QString &pathText) const
{
    // 对齐 python 版：相对路径按运行目录解析，auto-gen/ 不应重复拼接。
    QString text = pathText.trimmed().isEmpty() ? QStringLiteral("auto-gen/uart-log") : pathText.trimmed();
    QDir dir(text);
    if (dir.isRelative()) {
        return QDir(QFileInfo(m_config.configRoot()).dir()).filePath(text);
    }
    return QDir::cleanPath(text);
}

QString MainWindow::keywordGroupsFilePath() const
{
    return QDir(m_config.configRoot()).filePath("color-text/color_text.json");
}

QJsonArray MainWindow::loadKeywordGroups() const
{
    QFile file(keywordGroupsFilePath());
    if (file.open(QIODevice::ReadOnly)) {
        const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
        if (document.isArray()) {
            return document.array();
        }
    }
    // 兼容早期 C++ 版本写入 app.json 的旧位置。
    return m_config.value("rx_color_groups").toJsonArray();
}

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent), m_serial(this)
{
    StartupTiming::mark("mainwindow_ctor_enter");
    // 端口枚举使用独立单线程池：析构前 waitForDone，保证没有扫描任务在窗口销毁后投递结果。
    m_portScanPool = new QThreadPool(this);
    m_portScanPool->setMaxThreadCount(1);
    m_sendHistoryNavigator.setHistory(&m_sendHistory);
    // 在创建子控件之前应用界面字体，让所有控件直接继承，避免窗口建好后再向整棵控件树传播字体。
    const QFont startupInterfaceFont = makeInterfaceFont(UiFontSizePt);
    if (QApplication::font() != startupInterfaceFont) {
        QApplication::setFont(startupInterfaceFont);
    }
    if (this->font() != startupInterfaceFont) {
        setFont(startupInterfaceFont);
    }
    StartupTiming::mark("startup_interface_font_applied");
    buildUi();
    StartupTiming::mark("buildui_done");
    m_receiveTextExporter = new ReceiveTextExporter(this);
    m_receiveTextExporter->setBusyHandler([this](bool busy) {
        if (m_saveButton != nullptr) {
            m_saveButton->setEnabled(!busy && !m_saveDialogOpen);
        }
    });
    m_receiveTextExporter->setFinishedHandler([this](const QString &error) {
        if (!error.isEmpty() && !m_shuttingDown) {
            QMessageBox::warning(this, QStringLiteral("保存失败"), error);
        }
    });
    restoreSettings();
    StartupTiming::mark("restore_settings_done");
    m_receiveView->setDisplayLimit(
        qMax(1, m_config.value("buffer_size_mb", DefaultBufferSizeMb).toInt()) * 1024 * 1024);
    // 串口枚举可能耗时近百毫秒；等首帧显示后再刷新，避免阻塞窗口首次呈现。
    QTimer::singleShot(200, this, [this]() {
        StartupTiming::mark("deferred_refresh_ports_begin");
        refreshPorts();
        StartupTiming::mark("deferred_refresh_ports_end");
    });
    QTimer::singleShot(0, this, &MainWindow::showFirstUseNoticeIfNeeded);

    connect(&m_serial, &SerialController::received, this, &MainWindow::consumeReceived);
    connect(&m_serial, &SerialController::receiveOverflow, this, [this](quint64 droppedBytes) {
        m_rxBytes += droppedBytes;
        m_pendingRxDroppedBytes += droppedBytes;
        scheduleCounterLabelUpdate();
        if (m_rxDropReportScheduled) {
            return;
        }
        m_rxDropReportScheduled = true;
        QTimer::singleShot(1000, this, [this]() {
            const quint64 droppedBytes = m_pendingRxDroppedBytes;
            m_pendingRxDroppedBytes = 0;
            m_rxDropReportScheduled = false;
            if (droppedBytes == 0) {
                return;
            }
            updateCounterLabel();
            appendSystemMessage(
                QStringLiteral("⚠接收队列过载：待处理数据已丢弃 %1 字节").arg(droppedBytes));
        });
    });
    connect(&m_serial, &SerialController::bytesWritten, this, [this](qint64 count) {
        m_txBytes += static_cast<quint64>(qMax<qint64>(0, count));
        updateCounterLabel();
    });
    connect(&m_serial, &SerialController::txCompleted, this,
            [this](qint64, const QByteArray &echoed, bool forceHex) {
        if (echoed.isEmpty()) {
            return;
        }
        const QString text = QStringLiteral("TX->>> %1").arg(formatEchoBody(echoed, forceHex));
        if (m_terminalMode) {
            m_receiveView->appendSystemText(text);
        } else {
            appendDisplayLine(text, QColor("#FF5100"));
        }
    });
    connect(&m_serial, &SerialController::stateChanged, this, [this](bool open, const QString &message) {
        // 分支与顺序严格对齐 python 版 MainWindow._on_state_changed
        const bool wasConnected = m_lastConnected;
        m_lastConnected = open;
        if (!open && m_xmodemSession->isBusy()) {
            m_xmodemSession->stop();
        }
        // 等价于 config_panel.set_connected(connected)：按钮外观只跟随真实连接状态，
        // 清掉上一轮的重连橙色/未打开红色，绿色由 :checked 规则给出
        m_openButton->setStyleSheet(QString());
        m_openButton->setChecked(open);
        m_openButton->setText(open ? QStringLiteral("关闭串口") : QStringLiteral("打开串口"));
        // 对齐 python 版 status_bar.set_connected：左下角只留固定短文案的异常提示，
        // 「已连接/已断开」这类正常状态只由按钮外观体现，详细信息放 tooltip。
        if (open) {
            m_connectionLabel->clear();
            m_connectionLabel->setToolTip(QString());
        } else if (message.startsWith(QStringLiteral("打开失败"))) {
            m_connectionLabel->setText(QStringLiteral("⚠串口打开失败"));
            m_connectionLabel->setToolTip(message);
        } else if (!message.isEmpty() && message != QStringLiteral("已断开")) {
            m_connectionLabel->setText(QStringLiteral("❌串口丢失"));
            m_connectionLabel->setToolTip(message);
        }
        m_portCombo->setEnabled(true);
        m_baudCombo->setEnabled(true);
        if (open && m_autoSaveButton->isChecked()) {
            startAutoSave();
        } else if (!open && !m_reconfigInProgress) {
            stopAutoSave();
        }

        if (!open && message.startsWith(QStringLiteral("打开失败"))) {
            // 重连期间继续尝试：保持重连中外观，不再重复提示（对齐 python 版分支顺序）
            if (m_reconnectTimer->isActive()) {
                setReconnecting(true);
            } else {
                flashPortButton();
            }
        } else if (wasConnected && !open && !message.isEmpty()
                   && message != QStringLiteral("已断开")) {
            // python 版由读线程异常分支关闭串口；Qt 出错后不会自动关闭，这里显式释放失效句柄
            const QString droppedPort = m_serial.settings().portName;
            m_serial.close();
            if (m_reconnectCheck->isChecked() && !m_reconfigInProgress) {
                // 自动重连模式：输出断开原因并进入扫描阶段
                appendSystemMessage(QStringLiteral("[自动重连] 串口断开: %1").arg(message));
                refreshPortStatus();
                setReconnecting(true);
                startAutoReconnect(droppedPort);
            }
        }
        if (open) {
            // 重连成功时停止定时器
            m_reconnectTimer->stop();
            m_reconnectScanning = true;
            setReconnecting(false);
            m_reconfigInProgress = false;
            // refreshPorts() 可能在重连期间改写过选中项，这里让下拉框与实际连接端口保持一致
            const int activeIndex = m_portCombo->findData(m_serial.settings().portName);
            if (activeIndex >= 0) {
                m_portCombo->setCurrentIndex(activeIndex);
            }
            if (m_reconnectAttempts > 0) {
                appendSystemMessage(QStringLiteral("[自动重连] 重连成功 (共尝试 %1 次)").arg(m_reconnectAttempts));
                m_reconnectAttempts = 0;
            }
            m_reconnectPort.clear();
        }
    });
    connect(&m_serial, &SerialController::openFinished, this,
            &MainWindow::onSerialOpenFinished);
    StartupTiming::mark("ctor_end");
}

void MainWindow::setAlwaysOnTop(bool on)
{
    // 对齐 python MainWindow._on_pin_top_requested：用 Win32 SetWindowPos 直接改窗口扩展样式。
    // Qt 的 setWindowFlag(Qt::WindowStaysOnTopHint) 会销毁并重建原生窗口（实测每次切换触发
    // WinIdChange x2 + Hide/Show），用户看到的就是「点一下置顶闪屏卡一下」，故绕开 Qt 走原生接口。
#ifdef Q_OS_WIN
    ::SetWindowPos(reinterpret_cast<HWND>(winId()), on ? HWND_TOPMOST : HWND_NOTOPMOST,
                   0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
#else
    // 其它平台没有等价原生接口，只能退回 Qt（会重建一次窗口）
    setWindowFlag(Qt::WindowStaysOnTopHint, on);
    show();
#endif
    m_config.setValue("window_pin_top", on);
}

void MainWindow::buildUi()
{
    StartupTiming::mark("buildui_enter");
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
    setWindowTitle(QStringLiteral("串口调试工具"));
    setWindowIcon(QIcon(":/icon/app-easycom.ico"));
    setMinimumSize(900, 560);
    enableNativeResizeFrame();

    auto *central = new QWidget(this);
    central->setObjectName("appShell");
    m_mainRootLayout = new QVBoxLayout(central);
    m_mainRootLayout->setContentsMargins(1, 1, 1, 1);
    m_mainRootLayout->setSpacing(0);
    // 对齐 python：外壳内再套一层 1px 边框的 QFrame#mainWindowSurface
    m_mainSurface = new QFrame(central);
    m_mainSurface->setObjectName("mainWindowSurface");
    m_mainRootLayout->addWidget(m_mainSurface);
    auto *rootLayout = new QVBoxLayout(m_mainSurface);
    rootLayout->setContentsMargins(0, 0, 0, 0);
    rootLayout->setSpacing(0);
    m_titleBar = new WindowTitleBar(this, QStringLiteral("串口调试工具"));
    rootLayout->addWidget(m_titleBar);
    // 对齐 python EditorFocusFilter：监听会冒泡到窗口的空白点击与可拖动的标题栏。
    installEventFilter(this);
    m_titleBar->installEventFilter(this);
    connect(m_titleBar, &WindowTitleBar::pinTopChanged, this, [this](bool pinned) {
        setAlwaysOnTop(pinned);
    });
    connect(m_titleBar, &WindowTitleBar::settingsRequested, this, [](const QPoint &) {
        // 菜单已由 WindowTitleBar::setMenuForButton 常驻挂载，见 buildMenus()
    });

    auto *content = new QWidget(m_mainSurface);
    content->setObjectName("windowContent");
    auto *contentLayout = new QVBoxLayout(content);
    contentLayout->setContentsMargins(0, 0, 0, 0);
    contentLayout->setSpacing(0);
    rootLayout->addWidget(content, 1);

    const auto createToolButton = [](QWidget *parent, const QString &iconPath,
                                     const QString &text, const QString &toolTip,
                                     bool checkable = false) {
        auto *button = new QPushButton(parent);
        button->setObjectName("toolButton");
        button->setCheckable(checkable);
        button->setToolTip(toolTip);
        button->setFixedSize(38, 38);
        const QIcon icon(iconPath);
        if (!icon.isNull()) {
            button->setIcon(icon);
            // 对齐 python EmojiButton(size=38)：icon_side = max(12, 按钮宽 - 8)
            button->setIconSize(QSize(30, 30));
        } else {
            button->setText(text);
        }
        return button;
    };
    const auto createDoubleClickToolButton = [](QWidget *parent, const QString &iconPath,
                                                const QString &text, const QString &toolTip) {
        auto *button = new DoubleClickButton(parent);
        button->setObjectName("toolButton");
        button->setToolTip(toolTip);
        button->setFixedSize(38, 38);
        const QIcon icon(iconPath);
        if (!icon.isNull()) {
            button->setIcon(icon);
            button->setIconSize(QSize(30, 30));
        } else {
            button->setText(text);
        }
        return button;
    };

    StartupTiming::mark("before_serial_panel");
    auto *serialPanel = new QFrame(content);
    serialPanel->setObjectName("serialPanel");
    auto *serialLayout = new QVBoxLayout(serialPanel);
    serialLayout->setContentsMargins(8, 4, 8, 4);
    serialLayout->setSpacing(0);
    auto *primarySerialLayout = new QHBoxLayout;
    // 与 python 版 row1 一致用 6，保证第二行按钮与 DTR/RTS/打开串口逐列对齐
    primarySerialLayout->setSpacing(6);

    m_portCombo = new QComboBox(serialPanel);
    m_portCombo->setObjectName("portCombo");
    m_portCombo->setFixedHeight(28);
    StartupTiming::mark("serial_port_combo_created");
    makeLockedCombo(m_portCombo);
    StartupTiming::mark("serial_port_combo_editable");
    m_baudCombo = new QComboBox(serialPanel);
    StartupTiming::mark("serial_baud_combo_created");
    m_baudCombo->setObjectName("baudCombo");
    m_baudCombo->setFixedHeight(28);
    // 对齐 python 版 BAUD_RATES（含 1500000）+ 允许手动输入任意值
    const QList<int> baudRates{1200, 2400, 4800, 9600, 14400, 19200, 38400, 56000,
                               75000, 115200, 128000, 230400, 256000, 460800, 512000,
                               921600, 1000000, 1500000, 2000000};
    for (int baudRate : baudRates) {
        m_baudCombo->addItem(QString::number(baudRate), baudRate);
    }
    m_baudCombo->setEditable(true);
    m_baudCombo->setInsertPolicy(QComboBox::NoInsert);
    m_baudCombo->lineEdit()->setValidator(new QIntValidator(1, 9999999, m_baudCombo));
    m_baudCombo->setCurrentText(QStringLiteral("115200"));
    m_noteEdit = new QLineEdit(serialPanel);
    m_noteEdit->setObjectName("noteEdit");
    m_noteEdit->setPlaceholderText(QStringLiteral("NULL"));
    m_noteEdit->setFixedHeight(28);
    m_dataBitsCombo = new QComboBox(serialPanel);
    m_dataBitsCombo->addItems({"5", "6", "7", "8"});
    m_dataBitsCombo->setFixedHeight(28);
    makeLockedCombo(m_dataBitsCombo);
    m_parityCombo = new QComboBox(serialPanel);
    m_parityCombo->addItem(QStringLiteral("None"), "N");
    m_parityCombo->addItem(QStringLiteral("Even"), "E");
    m_parityCombo->addItem(QStringLiteral("Odd"), "O");
    m_parityCombo->addItem(QStringLiteral("Mark"), "M");
    m_parityCombo->addItem(QStringLiteral("Space"), "S");
    m_parityCombo->setFixedHeight(28);
    makeLockedCombo(m_parityCombo);
    m_stopBitsCombo = new QComboBox(serialPanel);
    m_stopBitsCombo->addItems({"1", "1.5", "2"});
    m_stopBitsCombo->setFixedHeight(28);
    makeLockedCombo(m_stopBitsCombo);
    StartupTiming::mark("serial_combos_created");
    // 对齐 python SerialConfigPanel._build_ui：串口行控件统一宽度 = 8 个 "W" 的宽度。
    // python 的 ctrl_w 是在 apply_theme 之前用 Qt 默认 UI 字体（本机 Microsoft YaHei UI 9pt）
    // 算出的 96px；主题换成 Hack 后该宽度不变，故这里固定用同一基准复现。
    QFont serialWidthFont;
    serialWidthFont.setFamily(QStringLiteral("Microsoft YaHei UI"));
    serialWidthFont.setPointSize(9);
    StartupTiming::mark("before_serial_width_metrics");
    const int serialControlWidth =
        QFontMetrics(serialWidthFont).horizontalAdvance(QLatin1Char('W')) * 8;
    StartupTiming::mark("after_serial_width_metrics");
    for (QWidget *control : {static_cast<QWidget *>(m_portCombo),
                             static_cast<QWidget *>(m_baudCombo),
                             static_cast<QWidget *>(m_noteEdit),
                             static_cast<QWidget *>(m_dataBitsCombo),
                             static_cast<QWidget *>(m_parityCombo),
                             static_cast<QWidget *>(m_stopBitsCombo)}) {
        control->setProperty("baseSerialWidth", serialControlWidth);
    }
    m_dtrButton = new QPushButton("DTR", serialPanel);
    m_dtrButton->setCheckable(true);
    m_dtrButton->setObjectName("modeButton");
    m_dtrButton->setFixedHeight(28);
    m_rtsButton = new QPushButton("RTS", serialPanel);
    m_rtsButton->setCheckable(true);
    m_rtsButton->setObjectName("modeButton");
    m_rtsButton->setFixedHeight(28);
    // 与 python 版一致：DTR/RTS/发送回显/打开串口/自动重连 共用同一套宽度（QSS 生效后重算，见 applyTheme）
    m_dtrButton->setFixedHeight(28);
    m_rtsButton->setFixedHeight(28);
    // 对齐 python EmojiButton(EMOJI_BUTTON_TEXTS[config_expand], checkable, size=28)：
    // PNG 图标 + 空文本，图标尺寸 = max(12, 28 - 8) = 20
    auto *expandButton = new QPushButton(serialPanel);
    expandButton->setObjectName("expandButton");
    expandButton->setCheckable(true);
    expandButton->setIcon(QIcon(QStringLiteral(":/icons/expand.png")));
    expandButton->setIconSize(QSize(20, 20));
    expandButton->setToolTip(QStringLiteral("展开高级参数"));
    expandButton->setFixedSize(28, 28);
    m_openButton = new QPushButton(QStringLiteral("打开串口"), serialPanel);
    m_openButton->setObjectName("connectButton");
    m_openButton->setCheckable(true);
    m_openButton->setFixedHeight(28);

    m_portLabel = new QLabel(QStringLiteral("串口号:"), serialPanel);
    primarySerialLayout->addWidget(m_portLabel);
    primarySerialLayout->addWidget(m_portCombo);
    primarySerialLayout->addSpacing(8);
    m_baudLabel = new QLabel(QStringLiteral("波特率:"), serialPanel);
    primarySerialLayout->addWidget(m_baudLabel);
    primarySerialLayout->addWidget(m_baudCombo);
    primarySerialLayout->addSpacing(8);
    m_noteLabel = new QLabel(QStringLiteral("设备名:"), serialPanel);
    primarySerialLayout->addWidget(m_noteLabel);
    primarySerialLayout->addWidget(m_noteEdit);
    primarySerialLayout->addSpacing(8);
    primarySerialLayout->addWidget(m_dtrButton);
    primarySerialLayout->addWidget(m_rtsButton);
    primarySerialLayout->addWidget(m_openButton);
    primarySerialLayout->addWidget(expandButton);
    primarySerialLayout->addStretch();
    serialLayout->addLayout(primarySerialLayout);
    connect(m_portCombo, &QComboBox::currentTextChanged, this, [this](const QString &text) {
        const QString portToolTip = m_portCombo->currentData(Qt::ToolTipRole).toString();
        m_portCombo->setToolTip(portToolTip.isEmpty() ? text : portToolTip);
        // 先把上一个端口尚未落盘的备注写到它自己的条目，避免延迟期间切换端口后写错对象。
        flushPendingPortNote();
        // 对齐 python 版 _on_port_changed：切换端口时载入该端口保存的备注与参数
        applyPortHistory(text);
        onConfigChanged();
    });
    m_noteSaveTimer = new QTimer(this);
    m_noteSaveTimer->setSingleShot(true);
    m_noteSaveTimer->setInterval(200);
    connect(m_noteSaveTimer, &QTimer::timeout, this, [this]() { flushPendingPortNote(); });
    connect(m_noteEdit, &QLineEdit::textChanged, this, [this](const QString &) {
        m_pendingPortName = m_portCombo->currentData().toString();
        m_pendingPortNote = m_noteEdit->text().trimmed();
        m_hasPendingPortNote = !m_pendingPortName.isEmpty();
        m_noteSaveTimer->start();
    });
    // 连接状态下改参数：对齐 python 版 _on_config_changed，先保存再延迟热重配
    connect(m_baudCombo, &QComboBox::currentTextChanged, this, [this](const QString &) {
        onConfigChanged();
    });
    connect(m_dataBitsCombo, &QComboBox::currentTextChanged, this, [this](const QString &) {
        onConfigChanged();
    });
    connect(m_stopBitsCombo, &QComboBox::currentTextChanged, this, [this](const QString &) {
        onConfigChanged();
    });
    connect(m_parityCombo, &QComboBox::currentTextChanged, this, [this](const QString &) {
        onConfigChanged();
    });

    auto *advancedPanel = new QWidget(serialPanel);
    auto *advancedLayout = new QHBoxLayout(advancedPanel);
    advancedLayout->setContentsMargins(0, 6, 0, 0);
    advancedLayout->setSpacing(6);
    m_dataBitsLabel = new QLabel(QStringLiteral("数据位:"), advancedPanel);
    advancedLayout->addWidget(m_dataBitsLabel);
    advancedLayout->addWidget(m_dataBitsCombo);
    advancedLayout->addSpacing(8);
    m_stopBitsLabel = new QLabel(QStringLiteral("停止位:"), advancedPanel);
    advancedLayout->addWidget(m_stopBitsLabel);
    advancedLayout->addWidget(m_stopBitsCombo);
    advancedLayout->addSpacing(8);
    m_parityLabel = new QLabel(QStringLiteral("校验位:"), advancedPanel);
    advancedLayout->addWidget(m_parityLabel);
    advancedLayout->addWidget(m_parityCombo);
    advancedLayout->addSpacing(8);
    m_echoCheck = new QPushButton(QStringLiteral("发送回显"), advancedPanel);
    m_echoCheck->setObjectName("optionButton");
    m_echoCheck->setCheckable(true);
    m_echoCheck->setFixedHeight(28);
    advancedLayout->addWidget(m_echoCheck);
    m_reconnectCheck = new QPushButton(QStringLiteral("自动重连"), advancedPanel);
    m_reconnectCheck->setObjectName("optionButton");
    m_reconnectCheck->setCheckable(true);
    m_reconnectCheck->setFixedHeight(28);
    advancedLayout->addWidget(m_reconnectCheck);
    advancedLayout->addStretch();
    advancedPanel->hide();
    serialLayout->addWidget(advancedPanel);
    connect(expandButton, &QPushButton::toggled, this, [advancedPanel, expandButton](bool expanded) {
        expandButton->setToolTip(expanded ? QStringLiteral("折叠高级参数")
                                             : QStringLiteral("展开高级参数"));
        advancedPanel->setVisible(expanded);
    });
    contentLayout->addWidget(serialPanel);
    StartupTiming::mark("after_serial_panel");

    auto *leftPanel = new QWidget(content);
    leftPanel->setObjectName("leftPanel");
    auto *leftLayout = new QVBoxLayout(leftPanel);
    leftLayout->setContentsMargins(0, 0, 0, 0);
    leftLayout->setSpacing(0);
    auto *receiveFrame = new QFrame(leftPanel);
    receiveFrame->setObjectName("workPanel");
    auto *receiveLayout = new QVBoxLayout(receiveFrame);
    receiveLayout->setContentsMargins(8, 0, 9, 0);
    receiveLayout->setSpacing(4);
    // 编码与字号按原版放在标题栏「设置」菜单中，接收区不再占用一行标题
    m_encodingCombo = new QComboBox(receiveFrame);
    m_encodingCombo->addItems({"UTF-8", "GBK", "ASCII"});
    m_encodingCombo->hide();
    m_fontSizeSpin = new QSpinBox(receiveFrame);
    m_fontSizeSpin->setObjectName("displayFontSize");
    m_fontSizeSpin->setRange(8, 48);
    m_fontSizeSpin->hide();

    auto *receiveBody = new QHBoxLayout;
    receiveBody->setSpacing(0);
    StartupTiming::mark("before_terminal_view");
    m_receiveView = new TerminalView(receiveFrame);
    StartupTiming::mark("after_terminal_view");
    m_receiveView->setObjectName("receiveView");
    m_receiveView->setReadOnly(true);
    // 对齐 python RX_DISPLAY_MAX_LINES = 999999：上限过小（曾为 100000）时 Qt 会静默丢弃旧块，
    // 表现为「全选复制拿不到全部内容」
    m_receiveView->setMaximumBlockCount(999999);
    m_receiveView->setLineNumbersVisible(true);
    // 对齐 python receive_panel._sel_label：接收区右下角的「选中: N Byte」浮层
    m_receiveSelLabel = new QLabel(m_receiveView);
    m_receiveSelLabel->setObjectName("receiveSelBytesLabel");
    m_receiveSelLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_receiveSelLabel->hide();
    receiveBody->addWidget(m_receiveView, 1);
    StartupTiming::mark("after_receive_view_setup");

    auto *receiveTools = new QWidget(receiveFrame);
    receiveTools->setObjectName("toolRail");
    receiveTools->setFixedWidth(44);
    auto *receiveToolLayout = new QVBoxLayout(receiveTools);
    receiveToolLayout->setContentsMargins(0, 2, 0, 2);
    receiveToolLayout->setSpacing(6);
    auto *clearButton = createToolButton(receiveTools, ":/icons/clear.png", "C", QStringLiteral("清空接收区"));
    m_saveButton = createToolButton(receiveTools, ":/icons/save.png", "S",
                                    QStringLiteral("保存接收数据到文件 (Ctrl+S)，右键设置自动保存日志"));
    m_saveButton->setContextMenuPolicy(Qt::CustomContextMenu);
    m_autoSaveButton = createToolButton(receiveTools, ":/icons/auto-save.png", "L", QStringLiteral("自动保存日志"), true);
    m_autoSaveButton->setObjectName("autoSaveButton");
    m_xmodemButton = createToolButton(receiveTools, ":/icons/xmodem.png", "X", QStringLiteral("XMODEM 烧录"));
    m_xmodemButton->setObjectName("xmodemButton");
    m_terminalButton = createToolButton(receiveTools, ":/icons/terminal.png", "T", QStringLiteral("终端模式"), true);
    m_timestampCheck = createToolButton(receiveTools, ":/icons/timestamp.png", "T", QStringLiteral("显示时间戳"), true);
    m_timestampCheck->setContextMenuPolicy(Qt::CustomContextMenu);
    m_receiveHexCheck = createToolButton(receiveTools, ":/icons/hex-mode.png", "H", QStringLiteral("HEX 显示"), true);
    m_autoScrollButton = createToolButton(receiveTools, ":/icons/auto-scroll.png", "A", QStringLiteral("自动滚动"), true);
    m_autoScrollButton->setChecked(true);
    m_commandCheck = createToolButton(receiveTools, ":/icons/extended-commands.png", "E", QStringLiteral("扩展指令"), true);
    m_searchButton = createToolButton(receiveTools, ":/icons/search.png", "F", QStringLiteral("搜索接收内容"), true);
    m_searchButton->setObjectName("searchButton");
    // 与原版 receive_panel 控制列顺序一致
    for (QPushButton *button : {clearButton, m_saveButton, m_autoSaveButton, m_xmodemButton,
                               m_terminalButton, m_timestampCheck, m_receiveHexCheck,
                               m_autoScrollButton, m_commandCheck, m_searchButton}) {
        receiveToolLayout->addWidget(button, 0, Qt::AlignRight);
    }
    receiveToolLayout->addStretch();
    receiveBody->addWidget(receiveTools);
    receiveLayout->addLayout(receiveBody, 1);
    StartupTiming::mark("after_receive_tools");

    m_searchBar = new QFrame(receiveFrame);
    StartupTiming::mark("before_search_metrics");
    m_searchBar->setObjectName("searchBar");
    auto *searchLayout = new QHBoxLayout(m_searchBar);
    // 对齐 python receive_panel：行 margin 0 / 顶部 5px、spacing 4
    searchLayout->setContentsMargins(0, 5, 0, 0);
    searchLayout->setSpacing(4);
    // python search_h = int(1.8 * QFontMetrics(显示字体 11pt).lineSpacing())，色块 = search_h * 0.9
    const int searchHeight = searchControlHeight();
    const int searchSwatchSize = searchSwatchSide();
    StartupTiming::mark("after_search_metrics");
    // 检索色块：点击选择高亮颜色（python _search_color_btn，位于整行最左）
    m_searchColorButton = new QPushButton(m_searchBar);
    m_searchColorButton->setObjectName("searchColorButton");
    m_searchColorButton->setFixedSize(searchSwatchSize, searchSwatchSize);
    m_searchColorButton->setCursor(Qt::PointingHandCursor);
    m_searchColorButton->setToolTip(QStringLiteral("点击选择高亮颜色"));
    updateSearchColorButton();
    searchLayout->addWidget(m_searchColorButton, 0, Qt::AlignVCenter);
    // 与原版一致：可编辑组合框承载检索历史
    m_searchCombo = new QComboBox(m_searchBar);
    m_searchCombo->setEditable(true);
    m_searchCombo->setInsertPolicy(QComboBox::NoInsert);
    m_searchCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_searchCombo->setMinimumContentsLength(1);
    m_searchCombo->setFixedHeight(searchHeight);
    // 禁用自动补全，避免输入 "1" 被补成 "12"（python setCompleter(None)）
    m_searchCombo->setCompleter(nullptr);
    m_searchInput = m_searchCombo->lineEdit();
    m_searchInput->setObjectName("searchInput");
    m_searchInput->setPlaceholderText(QStringLiteral("检索接收区文本…"));
    m_searchInput->setClearButtonEnabled(true);
    searchLayout->addWidget(m_searchCombo, 4);
    StartupTiming::mark("after_search_combo");

    auto *searchPreviousButton = createToolButton(m_searchBar, ":/icons/search-prev.png", QString(),
                                                  QStringLiteral("上一条匹配"));
    auto *searchNextButton = createToolButton(m_searchBar, ":/icons/search-next.png", QString(),
                                              QStringLiteral("下一条匹配"));
    // python 该按钮用 EMOJI_BUTTON_TEXTS["clear"] = 🗑（清空接收区那个 🧹 是 clear_rx）
    auto *clearHistoryButton = createDoubleClickToolButton(
        m_searchBar, ":/icons/delete.png", QString(), QStringLiteral("双击清空检索历史"));
    clearHistoryButton->setDoubleClickHandler([this]() { clearSearchHistory(); });
    m_searchCaseButton = createToolButton(m_searchBar, ":/icons/search-case.png", "Aa",
                                          QStringLiteral("区分大小写"), true);
    m_searchWordButton = createToolButton(m_searchBar, ":/icons/search-word.png", "W",
                                          QStringLiteral("全字匹配"), true);
    m_searchRegexButton = createToolButton(m_searchBar, ":/icons/search-regex.png", ".*",
                                           QStringLiteral("正则表达式"), true);
    for (QPushButton *button : {searchPreviousButton, searchNextButton,
                                static_cast<QPushButton *>(clearHistoryButton),
                                m_searchCaseButton, m_searchWordButton, m_searchRegexButton}) {
        // python 这些按钮是 EmojiButton（样式与扩展指令面板一致），而不是接收区工具列的
        // #toolButton（那套 QSS 用 min/max-width 把尺寸钉成 38，无法按 search_h 缩小）
        button->setObjectName("emojiButton");
        button->setCursor(Qt::PointingHandCursor);
        button->setFixedSize(searchHeight, searchHeight);
        button->setIconSize(QSize(qMax(12, searchHeight - 8), qMax(12, searchHeight - 8)));
        searchLayout->addWidget(button, 0, Qt::AlignVCenter);
    }
    searchLayout->addStretch();
    m_searchCountLabel = new QLabel(QStringLiteral("[-/0]"), m_searchBar);
    m_searchCountLabel->setObjectName("searchCountLabel");
    m_searchCountLabel->setFixedWidth(92);
    m_searchCountLabel->setAlignment(Qt::AlignHCenter | Qt::AlignVCenter);
    searchLayout->addWidget(m_searchCountLabel);
    StartupTiming::mark("after_search_tools");
    m_searchBar->hide();
    receiveLayout->addWidget(m_searchBar);
    leftLayout->addWidget(receiveFrame, 1);

    StartupTiming::mark("before_send_panel");
    auto *sendPanel = new QFrame(leftPanel);
    sendPanel->setObjectName("workPanel");
    auto *sendPanelLayout = new QVBoxLayout(sendPanel);
    sendPanelLayout->setContentsMargins(8, 5, 9, 2);
    sendPanelLayout->setSpacing(6);

    auto *sendBody = new QHBoxLayout;
    sendBody->setSpacing(6);
    m_sendInput = new SendInputEdit(sendPanel);
    StartupTiming::mark("after_send_input");
    // 回车直接发送，避免用户按回车把换行写进 payload（bootrom 的 x 命令会因此失效）
    m_sendInput->setSendHandler([this]() { sendCurrent(); });
    m_sendInput->setHistoryHandler([this](bool up) { return cycleSendHistory(up); });
    m_sendInput->setObjectName("sendInput");
    // python 发送框没有 placeholder（否则会与行尾幽灵提示 \r\n 重叠）
    m_sendInput->setFixedHeight(122);
    // 换行符幽灵提示（对齐 python send_panel._crlf_ghost_label）：挂在 viewport 上，
    // 光标末尾处显示将要追加的 \r\n（HEX 模式显示 0D 0A）
    m_sendCrlfGhost = new QLabel(QString::fromUtf8("\\r\\n"), m_sendInput->viewport());
    m_sendCrlfGhost->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    m_sendCrlfGhost->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    syncSendCrlfGhostFont();
    m_sendCrlfGhost->hide();
    // 对齐 python SendPanel：_input_wrap = [行号装订线][输入框]
    auto *sendInputRow = new QHBoxLayout;
    sendInputRow->setContentsMargins(0, 0, 0, 0);
    sendInputRow->setSpacing(0);
    auto *sendGutter = new SendLineGutter(static_cast<SendInputEdit *>(m_sendInput), sendPanel);
    sendInputRow->addWidget(sendGutter);
    sendInputRow->addWidget(m_sendInput, 1);
    sendBody->addLayout(sendInputRow, 1);
    m_sendButton = new QPushButton(QStringLiteral("发送"), sendPanel);
    m_sendButton->setObjectName("sendButton");
    // 对齐 python SendPanel._sync_right_col_sizes：发送按钮为正方形，边长 = 38 + 4 + 38 = 80,
    // 下方的间隔输入同宽（80×38），两者左右边缘因此完全对齐
    m_sendButton->setFixedSize(SendColumnWidth, SendColumnWidth);
    auto *sendColumn = new QVBoxLayout;
    sendColumn->setSpacing(4);
    // 不传对齐标志：对齐标志会让布局只给 sizeHint 高度，固定尺寸会被 QSS 的最小高度拉低
    sendColumn->addWidget(m_sendButton);
    // 与原版一致用 QLineEdit：QSpinBox 的上下箭头会占掉约 16px 可视宽度,
    // 在 80px 宽里 "600000 ms" 会被裁切，外观也与 python 不一致
    m_intervalEdit = new IntervalEdit(sendPanel);
    m_intervalEdit->setObjectName("msInput");
    m_intervalEdit->setText(QString::number(1000));
    m_intervalEdit->setValidator(new QIntValidator(10, 600000, m_intervalEdit));
    m_intervalEdit->setPlaceholderText(QStringLiteral(" ms "));
    // 与 python 一致：数字左对齐（python 的 alignment 是 AlignLeft|AlignVCenter）
    m_intervalEdit->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_intervalEdit->setFixedSize(SendColumnWidth, 38);
    m_intervalEdit->setToolTip(QStringLiteral("自动发送间隔"));
    m_intervalEdit->installEventFilter(this);
    updateIntervalUnitLabel();
    sendColumn->addWidget(m_intervalEdit);
    sendColumn->addStretch();
    sendBody->addLayout(sendColumn);
    auto *sendTools = new QWidget(sendPanel);
    sendTools->setObjectName("toolRail");
    // 对齐 python SendPanel.opts_col：选项列无边距、spacing 4、宽 38，
    // 总高 38×3 + 4×2 = 122 正好等于输入框高度，三个按钮与输入框上下边缘齐平。
    // （接收区 ctrl_col 才是 margin(0,2,0,2) + spacing 6 + 宽 44）
    sendTools->setFixedWidth(38);
    auto *sendToolLayout = new QVBoxLayout(sendTools);
    sendToolLayout->setContentsMargins(0, 0, 0, 0);
    sendToolLayout->setSpacing(4);
    m_sendHexCheck = createToolButton(sendTools, ":/icons/hex-mode.png", "H", QStringLiteral("HEX 发送"), true);
    m_crlfCheck = createToolButton(sendTools, ":/icons/crlf.png", QString(), QStringLiteral("追加 CRLF"), true);
    m_autoSendCheck = createToolButton(sendTools, ":/icons/auto-send.png", "A", QStringLiteral("自动发送"), true);
    sendToolLayout->addWidget(m_sendHexCheck, 0, Qt::AlignRight);
    sendToolLayout->addWidget(m_crlfCheck, 0, Qt::AlignRight);
    sendToolLayout->addWidget(m_autoSendCheck, 0, Qt::AlignRight);
    sendToolLayout->addStretch();
    sendBody->addWidget(sendTools);
    sendPanelLayout->addLayout(sendBody);
    leftLayout->addWidget(sendPanel);

    // 悬浮在发送输入框右下角的「发送: N Byte」计数与「选中: N Byte」
    StartupTiming::mark("after_send_panel");
    m_txBytesLabel = new QLabel(m_sendInput);
    m_txBytesLabel->setObjectName("txBytesLabel");
    m_txBytesLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_txBytesLabel->hide();
    m_selBytesLabel = new QLabel(m_sendInput);
    m_selBytesLabel->setObjectName("selBytesLabel");
    m_selBytesLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    m_selBytesLabel->hide();

    // 发送历史按钮（原版为输入框内的悬浮「▼」）
    // 对齐 python EmojiButton(EMOJI_BUTTON_TEXTS["send_history"]=🔺, size=34)：
    // 原为文本 ▼（黑下三角），python 用的是 🔺（红上三角）的 PNG
    m_historyButton = new QPushButton(m_sendInput);
    m_historyButton->setObjectName("historyOverlayButton");
    m_historyButton->setIcon(QIcon(QStringLiteral(":/icons/history.png")));
    m_historyButton->setIconSize(QSize(26, 26));
    m_historyButton->setToolTip(QStringLiteral("发送历史"));
    m_historyButton->setFixedSize(34, 34);
    m_historyButton->raise();
    // 对齐 python EmojiButton(EMOJI_BUTTON_TEXTS["clear"]=🗑, size=34)：改用 PNG 图标
    auto *clearSendHistoryButton = new DoubleClickButton(m_sendInput);
    m_clearHistoryButton = clearSendHistoryButton;
    m_clearHistoryButton->setObjectName("historyOverlayButton");
    m_clearHistoryButton->setIcon(QIcon(QStringLiteral(":/icons/delete.png")));
    m_clearHistoryButton->setIconSize(QSize(26, 26));
    m_clearHistoryButton->setToolTip(QStringLiteral("双击清空发送历史"));
    m_clearHistoryButton->setFixedSize(34, 34);
    m_clearHistoryButton->raise();
    clearSendHistoryButton->setDoubleClickHandler([this]() { clearSendHistory(); });

    StartupTiming::mark("before_command_panel");
    m_commandPanel = new ExtCommandPanel(&m_config, content);
    StartupTiming::mark("after_command_panel");
    m_commandPanel->setObjectName("commandPanel");
    m_xmodemSession = new XmodemSession(&m_serial, this);
    m_xmodemDialog = new XmodemDialog(&m_config, this);
    StartupTiming::mark("after_xmodem_dialog");
    m_xmodemDialog->setObjectName("xmodemDialog");
    m_splitter = new QSplitter(Qt::Horizontal, content);
    m_splitter->addWidget(leftPanel);
    m_splitter->addWidget(m_commandPanel);
    m_splitter->setStretchFactor(0, 1);
    m_splitter->setStretchFactor(1, 0);
    m_splitter->setHandleWidth(0);
    m_splitter->setCollapsible(0, false);
    m_splitter->setCollapsible(1, false);
    // 与原版一致：初始隐藏扩展命令面板，宽度由 restoreExtCmdWidth 决定
    m_extCmdRangeRatio = qBound(
        0.0, m_config.value("ext_cmd_splitter_range_ratio", 1.0).toDouble(), 1.0);
    m_splitter->setSizes({1100, 0});
    m_splitter->installEventFilter(this);
    m_commandPanel->hide();
    contentLayout->addWidget(m_splitter, 1);
    setCentralWidget(central);

    // 连接状态提示与原版一致放在状态栏左侧，接收配置行不再显示
    m_connectionLabel = new QLabel(this);
    m_connectionLabel->setObjectName("connectionLabel");
    m_logStatusLabel = new QLabel(this);
    m_logStatusLabel->setObjectName("logStatusLabel");
    m_logStatusLabel->installEventFilter(this);
    m_counterLabel = new QLabel("RX: 0 B  TX: 0 B", this);
    m_counterLabel->setObjectName("counterLabel");
    m_counterLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    auto *resetCountersButton = new QPushButton(QStringLiteral(" 清除 "), this);
    resetCountersButton->setObjectName("resetCountersButton");
    resetCountersButton->setFixedHeight(20);
    connect(resetCountersButton, &QPushButton::clicked, this, [this]() {
        m_rxBytes = 0;
        m_txBytes = 0;
        updateCounterLabel();
    });
    statusBar()->addWidget(m_connectionLabel);
    statusBar()->addWidget(m_logStatusLabel, 1);
    statusBar()->addPermanentWidget(m_counterLabel);
    statusBar()->addPermanentWidget(resetCountersButton);
    statusBar()->setFixedHeight(24);

    m_portRefreshTimer = new QTimer(this);
    m_portRefreshTimer->setInterval(2000);
    m_portRefreshTimer->start();
    // 自动发送定时器：间隔由「间隔输入框」在勾选「自动发送」时设定（timeout 连接见下方信号区）。
    // 少了这行创建语句时指针为空，点「自动发送」或改间隔会直接崩溃（0xC0000005）。
    m_autoSendTimer = new QTimer(this);
    m_reconnectTimer = new QTimer(this);
    m_reconnectTimer->setInterval(1000);
    connect(m_reconnectTimer, &QTimer::timeout, this, &MainWindow::onReconnectTick);
    m_reconfigTimer = new QTimer(this);
    m_reconfigTimer->setSingleShot(true);
    m_reconfigTimer->setInterval(200);
    connect(m_reconfigTimer, &QTimer::timeout, this, &MainWindow::doReconfigure);
    // 半行刷新定时器：对齐 python receive_panel（单次；HEX 50ms / 文本 100ms，start() 时按模式给值）。
    // 少了这两行会退化成 0ms 重复触发，串口每读到一个半行就立刻刷成一行 → 日志断断续续。
    m_partialReceiveTimer = new QTimer(this);
    m_partialReceiveTimer->setObjectName("partialReceiveTimer");
    m_partialReceiveTimer->setSingleShot(true);
    m_partialReceiveTimer->setInterval(100);
    // 终端模式刷新区：对齐 python terminal_receive_panel 的 TERMINAL_RX_FLUSH_TIMEOUT_MS = 30（单次）
    m_terminalFlushTimer = new QTimer(this);
    m_terminalFlushTimer->setObjectName("terminalFlushTimer");
    m_terminalFlushTimer->setSingleShot(true);
    m_terminalFlushTimer->setInterval(30);
    connect(m_terminalFlushTimer, &QTimer::timeout, this, &MainWindow::flushTerminalBuffer);
    // 检索历史防抖保存（对齐 python _history_save_timer：500ms/单次）
    m_searchHistorySaveTimer = new QTimer(this);
    m_searchHistorySaveTimer->setObjectName("searchHistorySaveTimer");
    m_searchHistorySaveTimer->setSingleShot(true);
    m_searchHistorySaveTimer->setInterval(500);
    connect(m_searchHistorySaveTimer, &QTimer::timeout, this,
            [this]() { flushSearchHistorySave(); });
    // 检索刷新防抖：对齐 python receive_panel SEARCH_DEBOUNCE_INTERVAL_MS = 100（单次）
    m_searchRefreshTimer = new QTimer(this);
    m_searchRefreshTimer->setObjectName("searchRefreshTimer");
    m_searchRefreshTimer->setSingleShot(true);
    m_searchRefreshTimer->setInterval(100);
    connect(m_searchRefreshTimer, &QTimer::timeout, this, &MainWindow::updateSearchHighlights);
    m_searchScanTimer = new QTimer(this);
    m_searchScanTimer->setObjectName("searchScanTimer");
    m_searchScanTimer->setSingleShot(true);
    m_searchScanTimer->setInterval(1);
    connect(m_searchScanTimer, &QTimer::timeout, this, &MainWindow::advanceSearch);

    // 可预算的增量检索（对齐 python gui/document_search.py）：
    // 查询/选项变化由 updateSearch 触发，内容变化由 contentsChange 标脏，
    // 防抖与分片分别复用 searchRefreshTimer(100ms) 和 searchScanTimer(1ms)。
    m_search = new DocumentSearch(m_receiveView, this);
    connect(m_search, &DocumentSearch::updated, this, [this]() {
        m_searchMatches = m_search->matches();
        // 匹配项变化时钳位已有导航索引，不重置导航状态（对齐 python _on_search_results）
        if (m_searchMatches.isEmpty()) {
            resetSearchNavState();
        } else if (m_searchNavActivated && m_searchIndex >= m_searchMatches.size()) {
            m_searchIndex = m_searchMatches.size() - 1;
        }
        updateSearchCountLabel();
        applyAllReceiveHighlights();
    });
    connect(m_search, &DocumentSearch::repaintRequested, this,
            &MainWindow::applyAllReceiveHighlights);
    connect(m_search, &DocumentSearch::refreshNeeded, this, [this]() {
        // 对齐 python DocumentSearch.schedule()：检索栏可见、有查询且无正则错误时排一轮防抖
        if (m_searchBar != nullptr && m_searchBar->isVisible() && !m_searchInput->text().trimmed().isEmpty()
            && !m_searchRefreshTimer->isActive()) {
            m_searchRefreshTimer->start();
        }
    });
    connect(m_search, &DocumentSearch::stepNeeded, m_searchScanTimer,
            [this]() { m_searchScanTimer->start(); });
    m_search->setMultiLine(m_terminalMode);

    connect(m_portRefreshTimer, &QTimer::timeout, this, &MainWindow::refreshPorts);
    connect(m_openButton, &QPushButton::clicked, this, &MainWindow::togglePort);
    connect(m_xmodemButton, &QPushButton::clicked, this, &MainWindow::showXmodemDialog);
    connect(m_xmodemDialog, &XmodemDialog::bootRequested, this, &MainWindow::startXmodemBoot);
    connect(m_xmodemDialog, &XmodemDialog::burnRequested, this, &MainWindow::startXmodemBurn);
    connect(m_xmodemDialog, &XmodemDialog::transferRequested, this, &MainWindow::startXmodemTransfer);
    connect(m_xmodemDialog, &XmodemDialog::flashExportRequested, this, &MainWindow::startFlashRead);
    connect(m_xmodemDialog, &XmodemDialog::stopRequested, this, &MainWindow::stopXmodem);
    connect(m_xmodemSession, &XmodemSession::logMessage, this, &MainWindow::appendXmodemLog);
    connect(m_xmodemSession, &XmodemSession::progressChanged, m_xmodemDialog, &XmodemDialog::setProgress);
    connect(m_xmodemSession, &XmodemSession::burnFinished, this, &MainWindow::finishXmodem);
    connect(m_xmodemSession, &XmodemSession::flashReadFinished, this, &MainWindow::finishFlashRead);
    connect(m_xmodemSession, &XmodemSession::bootFinished, this, &MainWindow::finishBoot);
    connect(m_dtrButton, &QPushButton::toggled, this, [this](bool enabled) {
        if (m_xmodemSession->isBusy()) {
            const QSignalBlocker blocker(m_dtrButton);
            m_dtrButton->setChecked(!enabled);
            return;
        }
        m_serial.setDtr(enabled);
    });
    connect(m_rtsButton, &QPushButton::toggled, this, [this](bool enabled) {
        if (m_xmodemSession->isBusy()) {
            const QSignalBlocker blocker(m_rtsButton);
            m_rtsButton->setChecked(!enabled);
            return;
        }
        m_serial.setRts(enabled);
    });
    connect(clearButton, &QPushButton::clicked, this, [this]() {
        m_receiveView->clear();
        m_lastDisplayTimestampMs = 0;
        // 清空文档后检索结果同样失效，必须一起作废
        if (m_search != nullptr) {
            m_search->clear();
        }
        m_searchMatches.clear();
        resetSearchNavState();
        updateSearchCountLabel();
        applyAllReceiveHighlights();
        m_receiveBuffer.clear();
        m_receiveBufferStamps.clear();
        m_lastRxTimestampMs = 0;
        m_displayEntries.clear();
        m_receiveTotalBytes = 0;
        // 清空必须同时取消进行中的分片重建和它的补放队列，
        // 否则重建/补放会把手动清掉的历史又贴回来。
        m_rebuildEntries.clear();
        m_rebuildIndex = 0;
        m_rebuildingDisplay = false;
        m_rebuildPendingRestart = false;
        m_pendingReceiveBatches.clear();
        m_pendingReceiveBytes = 0;
        // 取消重建的同时必须恢复重绘，否则清空后整个接收区都不再刷新
        m_receiveView->setUpdatesEnabled(true);
        m_receiveView->viewport()->update();
        m_rxBytes = 0;
        m_txBytes = 0;
        updateCounterLabel();
    });
    connect(m_saveButton, &QPushButton::clicked, this, &MainWindow::saveReceiveText);
    connect(m_saveButton, &QPushButton::customContextMenuRequested, this,
            [this](const QPoint &) { onAutoSaveSettings(); });
    // 普通接收区快捷键：仅在接收区拥有焦点时触发（终端模式共用同一个接收视图）。
    auto *saveShortcut = new QShortcut(QKeySequence::Save, m_receiveView);
    saveShortcut->setContext(Qt::WidgetShortcut);
    saveShortcut->setAutoRepeat(false);
    connect(saveShortcut, &QShortcut::activated, this, [this]() {
        if (m_saveButton != nullptr) {
            m_saveButton->click();
        }
    });
    connect(m_autoSaveButton, &QPushButton::toggled, this, &MainWindow::toggleAutoSave);
    connect(m_autoScrollButton, &QPushButton::toggled, this,
            [this](bool enabled) {
                m_autoScroll = enabled;
                m_receiveView->setFollowOutput(enabled);
                if (enabled) {
                    m_receiveView->verticalScrollBar()->setValue(
                        m_receiveView->verticalScrollBar()->maximum());
                }
            });
    connect(m_searchButton, &QPushButton::toggled, this, [this](bool visible) {
        m_searchBar->setVisible(visible);
        if (visible) {
            m_searchInput->setFocus();
            updateSearch();
        } else {
            // 对齐 python _toggle_search_bar：收起检索栏时丢弃结果，保留查询
            m_searchRefreshTimer->stop();
            m_searchScanTimer->stop();
            if (m_search != nullptr) {
                m_search->clear();
            }
            m_searchMatches.clear();
            resetSearchNavState();
            applyAllReceiveHighlights();
        }
    });
    connect(m_searchInput, &QLineEdit::textChanged, this, &MainWindow::updateSearch);
    connect(m_searchInput, &QLineEdit::textChanged, this, &MainWindow::scheduleSearchHistorySave);
    connect(m_searchInput, &QLineEdit::returnPressed, this, &MainWindow::commitSearchHistory);
    connect(m_searchInput, &QLineEdit::editingFinished, this, &MainWindow::commitSearchHistory);
    connect(m_searchCombo, &QComboBox::activated, this, [this](int index) {
        const QString text = index >= 0 ? m_searchCombo->itemText(index)
                                        : m_searchCombo->currentText();
        m_searchHistoryNavigating = true;
        replaceLineEditTextPreservingUndo(m_searchInput, text);
        m_searchHistoryNavigating = false;
        commitSearchHistory();
    });
    // ↑↓ 在检索框内切换检索历史（下拉未展开时）
    m_searchInput->installEventFilter(this);
    connect(m_searchCaseButton, &QPushButton::toggled, this, [this](bool) { updateSearch(); });
    connect(m_searchWordButton, &QPushButton::toggled, this, [this](bool) { updateSearch(); });
    connect(m_searchRegexButton, &QPushButton::toggled, this, [this](bool) { updateSearch(); });
    connect(searchPreviousButton, &QPushButton::clicked, this, [this]() { jumpSearchMatch(-1); });
    connect(searchNextButton, &QPushButton::clicked, this, [this]() { jumpSearchMatch(1); });
    connect(m_searchColorButton, &QPushButton::clicked, this, &MainWindow::pickSearchColor);
    connect(m_receiveView, &QPlainTextEdit::cursorPositionChanged, this,
            &MainWindow::updateCursorLineHighlight);
    connect(m_receiveView->verticalScrollBar(), &QScrollBar::valueChanged, this,
            &MainWindow::applyAllReceiveHighlights);
    // 内容变化由 DocumentSearch 自己的 contentsChange 处理（只重扫被修改段落及其后内容）；
    // 这里只负责让检索高亮随接收区更新
    connect(m_receiveView, &QPlainTextEdit::textChanged, this, [this]() {
        scheduleSearchRefresh();
    });
    // 接收区选中内容时显示字节数（对齐 python receive_panel 的 selectionChanged 连接）
    connect(m_receiveView, &QPlainTextEdit::selectionChanged, this,
            &MainWindow::updateReceiveSelectionByteCount);
    m_receiveView->installEventFilter(this);
    connect(m_terminalButton, &QPushButton::toggled, this, [this](bool enabled) {
        // 模式切换边界：点击前已进入本窗口行缓冲/终端缓冲/重建补放队列的数据，
        // 先按旧模式处理（并写入自动保存），不能留给新模式解码。
        m_partialReceiveTimer->stop();
        m_terminalFlushTimer->stop();
        if (m_rebuildingDisplay) {
            m_rebuildEntries.clear();
            m_rebuildIndex = 0;
            m_rebuildingDisplay = false;
            m_rebuildPendingRestart = false;
            m_receiveView->setUpdatesEnabled(true);
            m_receiveView->viewport()->update();
        }
        while (!m_pendingReceiveBatches.isEmpty()) {
            const PendingReceive batch = m_pendingReceiveBatches.takeFirst();
            m_pendingReceiveBytes -= qMin<quint64>(
                m_pendingReceiveBytes, quint64(batch.data.size()));
            processReceivedBatch(batch.data, batch.stamps);
        }
        m_pendingReceiveBytes = 0;
        if (m_terminalMode) {
            flushTerminalBuffer();
        } else {
            flushPartialReceive();
        }
        m_partialReceiveTimer->stop();
        m_terminalFlushTimer->stop();
        m_terminalMode = enabled;
        m_receiveBuffer.clear();
        m_receiveBufferStamps.clear();
        m_lastRxTimestampMs = 0;
        m_terminalByteBuf.clear();
        m_displayEntries.clear();
        m_receiveTotalBytes = 0;
        m_receiveView->setTerminalMode(enabled);
        m_receiveView->resetTerminal();
        m_timestampCheck->setEnabled(!enabled);
        m_receiveHexCheck->setEnabled(!enabled);
        m_config.setValue("serial_mode", enabled ? "terminal" : "normal");
        // 终端模式使用跨段落匹配（对齐 python DocumentSearch(qt=False)）
        if (m_search != nullptr) {
            m_search->setMultiLine(enabled);
            m_search->clear();
        }
        m_searchMatches.clear();
        resetSearchNavState();
        updateSearchCountLabel();
        applyAllReceiveHighlights();
        if (enabled) {
            m_receiveView->setFocus();
        } else {
            // 切回普通模式后按当前查询重新扫描
            scheduleSearchRefresh();
        }
    });
    connect(m_receiveView, &TerminalView::controlInputRequested, this,
            [this](const QByteArray &data) { sendBytes(data); });
    connect(m_receiveView, &TerminalView::textInputRequested, this, [this](const QString &text) {
        sendBytes(EncodingUtils::encode(text, m_config.value("tx_encoding", "UTF-8").toString()));
    });
    connect(m_receiveView, &TerminalView::autoScrollSuspended, this, [this](bool suspended) {
        if (m_autoScrollButton->isChecked() == suspended) {
            m_autoScrollButton->setChecked(!suspended);
        }
    });
    connect(m_receiveView, &TerminalView::zoomStepsRequested, this, [this](int steps) {
        // 复用「字体大小」菜单的持久化与应用链路（config.font_size → applyDisplayFont）
        const int size = qBound(8, m_fontSizeSpin->value() + steps, 48);
        m_fontSizeSpin->setValue(size);
    });
    connect(m_receiveView, &TerminalView::returnRequested, this,
            [this]() { sendBytes(currentLineEnding().toLatin1()); });
    connect(m_receiveView, &TerminalView::searchRequested, this,
            [this]() { m_searchButton->setChecked(true); });
    connect(m_receiveView, &TerminalView::inputRejected, this,
            [this]() { flashPortButton(); });
    connect(m_sendButton, &QPushButton::clicked, this, &MainWindow::sendCurrent);
    connect(m_historyButton, &QPushButton::clicked, this, &MainWindow::showSendHistory);
    connect(m_sendInput, &QPlainTextEdit::selectionChanged, this, [this]() {
        if (m_selBytesLabel != nullptr) {
            updateSendByteCount();
        }
    });
    connect(m_sendInput, &QPlainTextEdit::textChanged, this, &MainWindow::onSendTextChanged);
    connect(m_sendHexCheck, &QPushButton::toggled, this, &MainWindow::onSendHexToggled);
    connect(m_crlfCheck, &QPushButton::toggled, this, [this](bool) {
        if (!m_applyingSendHistory) {
            resetSendHistoryNavigation();
        }
        updateSendByteCount();
        updateSendCrlfGhost();
    });
    m_sendInput->installEventFilter(this);
    updateSendByteCount();
    updateSendCrlfGhost();
    connect(m_commandPanel, &ExtCommandPanel::sendRequested, this, &MainWindow::sendBytes);
    connect(m_partialReceiveTimer, &QTimer::timeout, this, &MainWindow::flushPartialReceive);
    // 与原版一致：Ctrl+F 打开/关闭检索栏，有选中文本时直接用选中内容检索
    auto *findShortcut = new QShortcut(QKeySequence::Find, this);
    connect(findShortcut, &QShortcut::activated, this, &MainWindow::onFindShortcut);
    loadSearchHistory();
    setupSharedDataSync();
    connect(m_autoSendCheck, &QPushButton::toggled, this, [this](bool enabled) {
        if (!enabled) {
            m_autoSendTimer->stop();
            return;
        }
        // 对齐 python SendPanel._on_auto_toggled：空/非法/超范围时红闪并取消勾选
        const int interval = intervalMs();
        if (interval <= 0) {
            flashIntervalInput();
            if (m_autoSendCheck->isChecked()) {
                m_autoSendCheck->setChecked(false);
            }
            return;
        }
        m_autoSendTimer->start(interval);
    });
    connect(m_intervalEdit, &QLineEdit::textChanged, this, [this](const QString &) {
        updateIntervalUnitLabel();
        if (!m_autoSendCheck->isChecked()) {
            return;
        }
        const int interval = intervalMs();
        if (interval <= 0) {
            m_autoSendTimer->stop();
            return;
        }
        m_autoSendTimer->start(interval);
    });
    connect(m_autoSendTimer, &QTimer::timeout, this, [this]() {
        if (m_serial.txIdle()) {
            sendCurrent();
        }
    });
    connect(m_timestampCheck, &QPushButton::toggled, this,
            [this](bool enabled) {
                m_config.setValue("ts_enabled", enabled);
                if (!m_terminalMode) {
                    rebuildReceiveView();
                }
            });
    // 右键时钟按钮只打开时间戳配置，不切换启用状态。
    connect(m_timestampCheck, &QPushButton::customContextMenuRequested, this,
            [this](const QPoint &) { onTsColorSettings(); });
    connect(m_receiveHexCheck, &QPushButton::toggled, this,
            [this](bool enabled) {
                Q_UNUSED(enabled)
                if (!m_terminalMode) {
                    rebuildReceiveView();
                }
            });
    connect(m_sendHexCheck, &QPushButton::toggled, this,
            [this](bool enabled) { m_config.setValue("send_hex", enabled); });
    connect(m_crlfCheck, &QPushButton::toggled, this,
            [this](bool enabled) { m_config.setValue("send_crlf", enabled); });
    connect(m_echoCheck, &QPushButton::toggled, this,
            [this](bool enabled) { m_config.setValue("tx_echo_enabled", enabled); });
    connect(m_reconnectCheck, &QPushButton::toggled, this, [this](bool enabled) {
        m_config.setValue("auto_reconnect", enabled);
        if (!enabled) {
            stopAutoReconnect();
        }
    });
    connect(m_encodingCombo, &QComboBox::currentTextChanged, this, [this](const QString &encoding) {
        // 接收编码与发送编码在 python 版是独立配置项
        m_config.setValue("encoding", encoding);
        syncEncodingMenuMarker(encoding);
        if (!m_terminalMode && (m_timestampCheck->isChecked() || m_receiveHexCheck->isChecked())) {
            rebuildReceiveView();
        }
    });
    connect(m_commandCheck, &QPushButton::toggled, this, [this](bool visible) {
        onExtCmdToggled(visible);
    });
    connect(m_splitter, &QSplitter::splitterMoved, this, &MainWindow::onSplitterMoved);
    m_splitterSaveTimer = new QTimer(this);
    m_splitterSaveTimer->setSingleShot(true);
    m_splitterSaveTimer->setInterval(500);
    connect(m_splitterSaveTimer, &QTimer::timeout, this, &MainWindow::saveSplitterRatio);
    connect(m_fontSizeSpin, &QSpinBox::valueChanged, this, [this](int pointSize) {
        m_config.setValue("font_size", pointSize);
        applyDisplayFont(pointSize);
    });
    StartupTiming::mark("before_build_menus");
    buildMenus();
    StartupTiming::mark("after_build_menus");
    StartupTiming::mark("buildui_end");
}

void MainWindow::buildMenus()
{
    // 菜单结构与文案严格对齐 python 版 MainWindow._build_menus（本工具只保留深色主题，故无「主题」菜单）
    auto *settingsMenu = new QMenu(this);
    settingsMenu->addAction(QStringLiteral("自动保存日志…"), this, &MainWindow::onAutoSaveSettings);
    settingsMenu->addAction(QStringLiteral("字体大小…"), this, &MainWindow::onFontSize);
    settingsMenu->addAction(QStringLiteral("缓冲区大小…"), this, &MainWindow::onBufferSizeSettings);
    settingsMenu->addAction(QStringLiteral("时间戳配置…"), this, &MainWindow::onTsColorSettings);
    settingsMenu->addAction(QStringLiteral("关键字配置…"), this, &MainWindow::onKeywordSettings);

    auto *encMenu = settingsMenu->addMenu(QStringLiteral("接收编码"));
    m_utf8Action = encMenu->addAction(QString());
    m_gbkAction = encMenu->addAction(QString());
    const auto setReceiveEncoding = [this](const QString &encoding) {
        m_encodingCombo->setCurrentText(encoding);
        m_config.setValue("encoding", encoding);
        syncEncodingMenuMarker(encoding);
    };
    connect(m_utf8Action, &QAction::triggered, this, [setReceiveEncoding]() {
        setReceiveEncoding("UTF-8");
    });
    connect(m_gbkAction, &QAction::triggered, this, [setReceiveEncoding]() {
        setReceiveEncoding("GBK");
    });
    syncEncodingMenuMarker(m_config.value("encoding", "UTF-8").toString());

    auto *txEncMenu = settingsMenu->addMenu(QStringLiteral("发送编码"));
    m_txUtf8Action = txEncMenu->addAction(QString());
    m_txGbkAction = txEncMenu->addAction(QString());
    connect(m_txUtf8Action, &QAction::triggered, this, [this]() {
        m_config.setValue("tx_encoding", "UTF-8");
        syncTxEncodingMenuMarker("UTF-8");
    });
    connect(m_txGbkAction, &QAction::triggered, this, [this]() {
        m_config.setValue("tx_encoding", "GBK");
        syncTxEncodingMenuMarker("GBK");
    });
    syncTxEncodingMenuMarker(m_config.value("tx_encoding", "UTF-8").toString());

    auto *lineEndingMenu = settingsMenu->addMenu(QStringLiteral("发送换行符"));
    m_leCrlfAction = lineEndingMenu->addAction(QString());
    m_leCrAction = lineEndingMenu->addAction(QString());
    m_leLfAction = lineEndingMenu->addAction(QString());
    connect(m_leCrlfAction, &QAction::triggered, this, [this]() { onLineEndingChanged("\r\n"); });
    connect(m_leCrAction, &QAction::triggered, this, [this]() { onLineEndingChanged("\r"); });
    connect(m_leLfAction, &QAction::triggered, this, [this]() { onLineEndingChanged("\n"); });
    syncLineEndingMenuMarker(currentLineEnding());

    auto *scrollMenu = settingsMenu->addMenu(QStringLiteral("接收区滚动"));
    m_scrollManualAction = scrollMenu->addAction(QString());
    m_scrollSemiAction = scrollMenu->addAction(QString());
    connect(m_scrollManualAction, &QAction::triggered, this, [this]() { onScrollModeChanged("manual"); });
    connect(m_scrollSemiAction, &QAction::triggered, this, [this]() { onScrollModeChanged("semi_auto"); });
    syncScrollModeMenuMarker(m_config.value("scroll_mode", "manual").toString());

    auto *keepAwakeMenu = settingsMenu->addMenu(QStringLiteral("屏幕常亮"));
    m_keepAwakeOffAction = keepAwakeMenu->addAction(QString());
    m_keepAwakeOnAction = keepAwakeMenu->addAction(QString());
    connect(m_keepAwakeOffAction, &QAction::triggered, this, [this]() { setKeepAwake(false); });
    connect(m_keepAwakeOnAction, &QAction::triggered, this, [this]() { setKeepAwake(true); });
    syncKeepAwakeMenuMarker(m_config.value("keep_awake", false).toBool());

    settingsMenu->addSeparator();
    settingsMenu->addAction(QStringLiteral("恢复默认…"), this, &MainWindow::onResetDefaults);
    m_titleBar->setMenuForButton(QStringLiteral("设置"), settingsMenu);

    auto *aboutMenu = new QMenu(this);
    aboutMenu->addAction(QStringLiteral("关于"), this, &MainWindow::onAbout);
    m_titleBar->setMenuForButton(QStringLiteral("关于"), aboutMenu);

    connect(m_titleBar, &WindowTitleBar::scriptRequested, this, &MainWindow::openPythonScriptDialog);
}

void MainWindow::syncEncodingMenuMarker(const QString &encoding)
{
    const bool utf8 = encoding.compare("UTF-8", Qt::CaseInsensitive) == 0;
    m_utf8Action->setText((utf8 ? QStringLiteral("●") : QStringLiteral("○")) + QStringLiteral(" UTF-8"));
    m_gbkAction->setText((utf8 ? QStringLiteral("○") : QStringLiteral("●")) + QStringLiteral(" GBK"));
}

void MainWindow::syncTxEncodingMenuMarker(const QString &encoding)
{
    const bool utf8 = encoding.compare("UTF-8", Qt::CaseInsensitive) == 0;
    m_txUtf8Action->setText((utf8 ? QStringLiteral("●") : QStringLiteral("○")) + QStringLiteral(" UTF-8"));
    m_txGbkAction->setText((utf8 ? QStringLiteral("○") : QStringLiteral("●")) + QStringLiteral(" GBK"));
}

void MainWindow::syncLineEndingMenuMarker(const QString &lineEnding)
{
    m_leCrlfAction->setText((lineEnding == QStringLiteral("\r\n") ? QStringLiteral("●") : QStringLiteral("○"))
                            + QStringLiteral(" \\r\\n"));
    m_leCrAction->setText((lineEnding == QStringLiteral("\r") ? QStringLiteral("●") : QStringLiteral("○"))
                          + QStringLiteral(" \\r"));
    m_leLfAction->setText((lineEnding == QStringLiteral("\n") ? QStringLiteral("●") : QStringLiteral("○"))
                          + QStringLiteral(" \\n"));
}

void MainWindow::syncScrollModeMenuMarker(const QString &mode)
{
    const bool semiAuto = mode == QStringLiteral("semi_auto");
    m_scrollManualAction->setText((semiAuto ? QStringLiteral("○") : QStringLiteral("●"))
                                  + QStringLiteral(" 手动模式"));
    m_scrollSemiAction->setText((semiAuto ? QStringLiteral("●") : QStringLiteral("○"))
                                + QStringLiteral(" 半自动模式"));
}

void MainWindow::syncKeepAwakeMenuMarker(bool enabled)
{
    m_keepAwakeOnAction->setText((enabled ? QStringLiteral("●") : QStringLiteral("○")) + QStringLiteral(" 开启"));
    m_keepAwakeOffAction->setText((enabled ? QStringLiteral("○") : QStringLiteral("●")) + QStringLiteral(" 关闭"));
}

void MainWindow::onLineEndingChanged(const QString &lineEnding)
{
    m_config.setValue("tx_line_ending", lineEnding);
    syncLineEndingMenuMarker(lineEnding);
    updateSendByteCount();
    updateSendCrlfGhost();
    // 对齐 python 版 _on_line_ending_changed：扩展命令面板的行尾提示同步刷新
    m_commandPanel->refreshLineEnding();
}

void MainWindow::onScrollModeChanged(const QString &mode)
{
    m_config.setValue("scroll_mode", mode);
    syncScrollModeMenuMarker(mode);
    m_receiveView->setScrollMode(mode == QStringLiteral("semi_auto")
                                     ? TerminalView::ScrollMode::SemiAuto
                                     : TerminalView::ScrollMode::Manual);
}

void MainWindow::setKeepAwake(bool enabled)
{
    m_config.setValue("keep_awake", enabled);
    m_keepAwake = enabled;
    syncKeepAwakeMenuMarker(enabled);
#ifdef Q_OS_WIN
    // 对齐 python 版 _set_keep_awake：ES_CONTINUOUS + 可选 ES_SYSTEM_REQUIRED|ES_DISPLAY_REQUIRED
    EXECUTION_STATE state = ES_CONTINUOUS;
    if (enabled) {
        state = static_cast<EXECUTION_STATE>(state | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
    }
    SetThreadExecutionState(state);
#endif
}

QString MainWindow::timestampColor() const
{
    return m_config.value("theme", "dark").toString() == QStringLiteral("light")
        ? m_config.value("ts_color_light", "#008C00").toString()
        : m_config.value("ts_color_dark", "#00CC00").toString();
}

void MainWindow::applyTimestampStyle()
{
    if (!m_terminalMode) {
        rebuildReceiveView();
    }
}

void MainWindow::applyKeywordHighlight()
{
    m_receiveView->setKeywordGroups(loadKeywordGroups());
}

void MainWindow::trimReceiveBuffer()
{
    const quint64 limitBytes = quint64(qMax(1, m_config.value("buffer_size_mb", 64).toInt()))
        * 1024 * 1024;
    QTextDocument *document = m_receiveView->document();
    // 块数上限：QTextDocument 每个文本块有固定开销（实测短行日志约 1 KB/块），
    // 只按字节裁剪时，64 MB 的短行日志能堆到上百万块，内存涨到 GB 级、
    // 布局与查找越来越慢，最终表现为长时间挂测后卡死。这里按块数再兜一层。
    constexpr int MaxDisplayBlocks = 150000;
    quint64 remainingBytes = m_receiveTotalBytes;
    int blocksToRemove = 0;
    if (m_receiveTotalBytes > limitBytes) {
        // 批量腾出余量，避免缓冲满后每收一批就搬移整个历史数组。
        const quint64 targetBytes = limitBytes - limitBytes / 10;
        while (remainingBytes > targetBytes
               && blocksToRemove < m_displayEntries.size() - 1) {
            const quint64 removeBytes = m_displayEntries.at(blocksToRemove).byteSize;
            remainingBytes -= qMin(removeBytes, remainingBytes);
            ++blocksToRemove;
        }
    }
    const int blocksOverCap = document->blockCount() - MaxDisplayBlocks;
    if (blocksOverCap > 0) {
        // 每次只多删一小段（约 4000 行）：一次删掉十几万块会让当帧耗时飙升到 70ms+
        const int cappedRemoval = qMin(blocksOverCap + 4000,
                                       int(m_displayEntries.size()) - 1);
        if (cappedRemoval > blocksToRemove) {
            for (int index = blocksToRemove; index < cappedRemoval; ++index) {
                remainingBytes -= qMin(m_displayEntries.at(index).byteSize, remainingBytes);
            }
            blocksToRemove = cappedRemoval;
        }
    }
    if (blocksToRemove > 0) {
        const int removeBlocks = qMin(blocksToRemove, document->blockCount());
        const QTextBlock firstKeptBlock = document->findBlockByNumber(removeBlocks);
        QTextCursor cursor(document);
        cursor.setPosition(0);
        cursor.setPosition(firstKeptBlock.position(), QTextCursor::KeepAnchor);
        cursor.removeSelectedText();
        if (!m_displayEntries.isEmpty()) {
            m_displayEntries.remove(0, qMin(blocksToRemove, m_displayEntries.size()));
        }
        m_receiveTotalBytes = remainingBytes;
    }
}

void MainWindow::onExtCmdToggled(bool visible)
{
    // 对齐 python 版 _on_ext_cmd_toggled：显示时恢复上次宽度比例，隐藏时收起拖动条
    m_config.setValue("ext_cmd_enabled", visible);
    const QPair<int, int> bounds = extCmdWidthBounds();
    if (visible) {
        m_commandPanel->show();
        m_commandPanel->setMaximumWidth(QWIDGETSIZE_MAX);
        m_splitter->setHandleWidth(4);
        applySplitterSizes(restoreExtCmdWidth(bounds.first, bounds.second));
    } else {
        saveSplitterRatio();
        m_splitter->setHandleWidth(0);
        m_commandPanel->hide();
    }
}

QPair<int, int> MainWindow::extCmdWidthBounds() const
{
    // 最小宽度分数 1/3 → 1/7，最大宽度分数 4/10 → 3/10（随窗口宽度线性过渡）
    const int windowWidth = width();
    const int screenWidth = screen() != nullptr ? screen()->availableGeometry().width() : windowWidth;
    const int maxWindowWidth = qMax(windowWidth, screenWidth);
    const double t = qBound(0.0, double(windowWidth - 320) / double(qMax(1, maxWindowWidth - 320)), 1.0);
    const double minFraction = 1.0 / 3.0 - t * (1.0 / 3.0 - 1.0 / 7.0);
    const double maxFraction = 4.0 / 10.0 - t * (4.0 / 10.0 - 3.0 / 10.0);
    return {int(windowWidth * minFraction), int(windowWidth * maxFraction)};
}

int MainWindow::restoreExtCmdWidth(int minWidth, int maxWidth) const
{
    // 对齐 python _restore_target_width：保存的是区间内位置，不是窗口宽度比例
    return qRound(minWidth + (maxWidth - minWidth) * m_extCmdRangeRatio);
}

void MainWindow::applySplitterSizes(int panelWidth)
{
    const int handleWidth = m_splitter->handleWidth();
    m_splitter->setSizes({qMax(0, m_splitter->width() - panelWidth - handleWidth), panelWidth});
}

void MainWindow::saveSplitterRatio()
{
    if (m_commandPanel == nullptr || !m_commandPanel->isVisible()) {
        return;
    }
    syncExtCmdRangeRatio();
    m_config.setValue("ext_cmd_splitter_range_ratio", qRound(m_extCmdRangeRatio * 10000.0) / 10000.0);
}

void MainWindow::syncExtCmdRangeRatio()
{
    // 对齐 python _on_splitter_moved：拖动后立即换算区间位置，不等 500ms 防抖保存
    const QList<int> sizes = m_splitter->sizes();
    if (sizes.size() < 2) {
        return;
    }
    const QPair<int, int> bounds = extCmdWidthBounds();
    const double span = qMax(1, bounds.second - bounds.first);
    m_extCmdRangeRatio = qBound(0.0, (sizes.at(1) - bounds.first) / span, 1.0);
}

void MainWindow::clampExtCmdWidth()
{
    if (m_commandPanel == nullptr || !m_commandPanel->isVisible()) {
        return;
    }
    const QList<int> sizes = m_splitter->sizes();
    if (sizes.size() < 2) {
        return;
    }
    // 与原版一致：拖拽/缩放窗口时强制动态最小/最大宽度约束
    const QPair<int, int> bounds = extCmdWidthBounds();
    const int handleWidth = m_splitter->handleWidth();
    if (sizes.at(1) < bounds.first) {
        const QSignalBlocker blocker(m_splitter);
        m_splitter->setSizes({width() - bounds.first - handleWidth, bounds.first});
    } else if (sizes.at(1) > bounds.second) {
        const QSignalBlocker blocker(m_splitter);
        m_splitter->setSizes({width() - bounds.second - handleWidth, bounds.second});
    }
}

void MainWindow::resizeExtCmdToRatio()
{
    if (m_commandPanel == nullptr || !m_commandPanel->isVisible()) {
        return;
    }
    // 对齐 python eventFilter(splitter, Resize)：窗口变宽/变窄后按保存的区间位置
    // 重算右侧目标宽度；只有目标与实际不一致时才重新分配，避免每像素重复布局。
    const QPair<int, int> bounds = extCmdWidthBounds();
    const int target = restoreExtCmdWidth(bounds.first, bounds.second);
    if (m_commandPanel->width() != target) {
        applySplitterSizes(target);
    }
}

void MainWindow::onSplitterMoved(int position, int index)
{
    Q_UNUSED(position)
    Q_UNUSED(index)
    clampExtCmdWidth();
    syncExtCmdRangeRatio();
    m_splitterSaveTimer->start();
}

void MainWindow::resizeEvent(QResizeEvent *event)
{
    QMainWindow::resizeEvent(event);
    clampExtCmdWidth();
}

void MainWindow::changeEvent(QEvent *event)
{
    QMainWindow::changeEvent(event);
    if (event->type() == QEvent::WindowStateChange) {
        updateMainWindowSurface();
        if (m_titleBar != nullptr) {
            m_titleBar->syncMaximizeState();
        }
    }
}

void MainWindow::enableNativeResizeFrame()
{
#ifdef Q_OS_WIN
    // 无边框窗口必须保留 WS_THICKFRAME：实测去掉后 DefWindowProc 不再进入缩放模态循环，
    // 边缘拖拽缩放直接失效（WM_NCHITTEST 仍返回 10/11/12/15，但 Windows 不执行缩放）。
    // 代价是 Windows 会为非客户区留出约 6px 边框（顶部表现为白边），由 nativeEvent 里
    // 的 WM_NCCALCSIZE 返回「客户区 = 整个窗口」抵消。
    const HWND handle = reinterpret_cast<HWND>(winId());
    const LONG_PTR style = GetWindowLongPtrW(handle, GWL_STYLE);
    if ((style & WS_THICKFRAME) != 0) {
        return;
    }
    SetWindowLongPtrW(handle, GWL_STYLE, style | WS_THICKFRAME);
    SetWindowPos(handle, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
#endif
}

void MainWindow::showEvent(QShowEvent *event)
{
    QMainWindow::showEvent(event);
    // Qt 会在 show 时重新套用自己的样式位，必须在这之后再对齐一次
    enableNativeResizeFrame();
}

void MainWindow::updateMainWindowSurface()
{
    if (m_mainRootLayout == nullptr) {
        return;
    }
    // 贴边/最大化时外侧不留缝，非最大化时保留 1px 让边框可见
    const int margin = isMaximized() ? 0 : 1;
    m_mainRootLayout->setContentsMargins(margin, margin, margin, margin);
}

void MainWindow::onFontSize()
{
    // 对齐 python choose_font_size：ThemedDialog「字体大小」+ 字号 8~48 pt + 取消/应用
    ThemedDialog dialog(this, QStringLiteral("字体大小"));
    dialog.setMinimumWidth(280);
    auto *row = new QHBoxLayout;
    row->addWidget(new QLabel(QStringLiteral("字号:"), &dialog));
    auto *spin = new QSpinBox(&dialog);
    spin->setRange(8, 48);
    spin->setValue(m_fontSizeSpin->value());
    spin->setSuffix(QStringLiteral(" pt"));
    row->addWidget(spin);
    dialog.contentLayout()->addLayout(row);
    dialog.contentLayout()->addLayout(createDialogButtonRow(&dialog));
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    m_fontSizeSpin->setValue(spin->value());
}

void MainWindow::onBufferSizeSettings()
{
    // 对齐 python _on_buffer_size_settings：ThemedDialog「缓冲区大小」，范围 1~128 MB
    ThemedDialog dialog(this, QStringLiteral("缓冲区大小"));
    dialog.setMinimumWidth(300);
    auto *row = new QHBoxLayout;
    row->addWidget(new QLabel(QStringLiteral("接收缓冲区大小(MB):"), &dialog));
    auto *spin = new QSpinBox(&dialog);
    spin->setRange(1, 128);
    spin->setValue(m_config.value("buffer_size_mb", DefaultBufferSizeMb).toInt());
    row->addWidget(spin);
    dialog.contentLayout()->addLayout(row);
    dialog.contentLayout()->addLayout(createDialogButtonRow(&dialog));
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    m_config.setValue("buffer_size_mb", spin->value());
    m_receiveView->setDisplayLimit(spin->value() * 1024 * 1024);
    trimReceiveBuffer();
    updateCounterLabel();
}

void MainWindow::onTsColorSettings()
{
    // 对齐 python ColorPickerDialog：ThemedDialog「时间戳配置」+ 深/浅主题颜色 + 预览 + 样式下拉
    ThemedDialog dialog(this, QStringLiteral("时间戳配置"));
    dialog.setMinimumWidth(380);
    QVBoxLayout *layout = dialog.contentLayout();
    QColor darkColor(m_config.value("ts_color_dark", "#00CC00").toString());
    QColor lightColor(m_config.value("ts_color_light", "#008C00").toString());
    // 色块用扁平按钮实现：既负责显示颜色，也负责点击选色
    const auto addColorRow = [&](const QString &label, const QString &toolTip, QColor *target) {
        auto *row = new QHBoxLayout;
        row->addWidget(new QLabel(label, &dialog));
        auto *swatch = new QPushButton(&dialog);
        swatch->setFixedSize(28, 28);
        swatch->setCursor(Qt::PointingHandCursor);
        swatch->setToolTip(toolTip);
        auto *hexLabel = new QLabel(target->name(), &dialog);
        const auto refresh = [swatch, hexLabel](const QColor &color) {
            swatch->setStyleSheet(QStringLiteral(
                "QPushButton { background-color: %1; border: 1px solid #888; border-radius: 4px; }")
                .arg(color.name()));
            hexLabel->setText(color.name());
        };
        refresh(*target);
        row->addWidget(swatch);
        row->addWidget(hexLabel);
        row->addStretch();
        layout->addLayout(row);
        QObject::connect(swatch, &QPushButton::clicked, &dialog, [&dialog, target, refresh]() {
            const QColor picked = QColorDialog::getColor(*target, &dialog, QStringLiteral("选择颜色"));
            if (picked.isValid()) {
                *target = picked;
                refresh(picked);
            }
        });
    };
    addColorRow(QStringLiteral("深色主题:"), QStringLiteral("点击选择深色主题颜色"), &darkColor);
    addColorRow(QStringLiteral("浅色主题:"), QStringLiteral("点击选择浅色主题颜色"), &lightColor);

    auto *previewGroup = new QGroupBox(QStringLiteral("预览效果"), &dialog);
    auto *grid = new QGridLayout(previewGroup);
    grid->setSpacing(8);
    const auto makePreview = [](const QColor &color) {
        auto *label = new QLabel(QStringLiteral("Hello"));
        label->setAlignment(Qt::AlignCenter);
        label->setStyleSheet(QStringLiteral("color: %1; font-weight: bold;").arg(color.name()));
        return label;
    };
    grid->addWidget(new QLabel(QStringLiteral("深色主题"), previewGroup), 0, 0);
    grid->addWidget(makePreview(darkColor), 0, 1);
    grid->addWidget(new QLabel(QStringLiteral("浅色主题"), previewGroup), 1, 0);
    grid->addWidget(makePreview(lightColor), 1, 1);
    layout->addWidget(previewGroup);

    auto *formatRow = new QHBoxLayout;
    formatRow->addWidget(new QLabel(QStringLiteral("时间戳样式:"), &dialog));
    auto *formatCombo = new QComboBox(&dialog);
    formatCombo->addItem(QStringLiteral("[YYYY-MM-DD hh:mm:ss.xxx]"), QStringLiteral("yyyy-MM-dd hh:mm:ss.xxx"));
    formatCombo->addItem(QStringLiteral("[YY-MM-DD hh:mm:ss.xxx]"), QStringLiteral("yy-MM-dd hh:mm:ss.xxx"));
    formatCombo->addItem(QStringLiteral("[MM-DD hh:mm:ss.xxx]"), QStringLiteral("MM-dd hh:mm:ss.xxx"));
    formatCombo->addItem(QStringLiteral("[hh:mm:ss.xxx]"), QStringLiteral("hh:mm:ss.xxx"));
    formatCombo->addItem(QStringLiteral("[hh:mm:ss]"), QStringLiteral("hh:mm:ss"));
    const QString currentFormat = canonicalTimestampFormat(
        m_config.value("ts_format", QStringLiteral("yyyy-MM-dd hh:mm:ss.xxx")).toString());
    const int formatIndex = formatCombo->findData(currentFormat);
    formatCombo->setCurrentIndex(formatIndex >= 0 ? formatIndex : 0);
    formatRow->addWidget(formatCombo, 1);
    layout->addLayout(formatRow);
    layout->addLayout(createDialogButtonRow(&dialog));

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    m_config.setValue("ts_format", formatCombo->currentData().toString());
    m_config.setValue("ts_color_dark", darkColor.name());
    m_config.setValue("ts_color_light", lightColor.name());
    applyTimestampStyle();
}

void MainWindow::onAutoSaveSettings()
{
    // 对齐 python AutoSaveDialog：ThemedDialog「自动保存日志」+ 启用勾选 + 目录（绝对路径）+ 浏览…
    ThemedDialog dialog(this, QStringLiteral("自动保存日志"));
    dialog.setMinimumWidth(560);
    QVBoxLayout *layout = dialog.contentLayout();
    auto *enabledCheck = new QCheckBox(QStringLiteral("启用自动保存日志"), &dialog);
    enabledCheck->setChecked(m_autoSaveButton->isChecked());
    layout->addWidget(enabledCheck);
    auto *pathRow = new QHBoxLayout;
    pathRow->addWidget(new QLabel(QStringLiteral("保存目录:"), &dialog));
    auto *dirEdit = new QLineEdit(resolveAutoSaveDir(
        m_config.value("auto_save_dir", "auto-gen/uart-log").toString()), &dialog);
    pathRow->addWidget(dirEdit, 1);
    auto *browseButton = new QPushButton(QStringLiteral("浏览…"), &dialog);
    pathRow->addWidget(browseButton);
    layout->addLayout(pathRow);
    layout->addLayout(createDialogButtonRow(&dialog));
    QObject::connect(browseButton, &QPushButton::clicked, &dialog, [&dialog, dirEdit]() {
        const QString selected = QFileDialog::getExistingDirectory(
            &dialog, QStringLiteral("选择自动保存日志目录"), dirEdit->text());
        if (!selected.isEmpty()) {
            dirEdit->setText(QDir::toNativeSeparators(selected));
        }
    });
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    const QString chosenDir = resolveAutoSaveDir(dirEdit->text());
    if (!QDir().mkpath(chosenDir)) {
        QMessageBox::warning(this, QStringLiteral("自动保存日志"),
                             QStringLiteral("保存目录不可用: %1").arg(chosenDir));
        m_autoSaveButton->setChecked(false);
        return;
    }
    m_config.setValue("auto_save_dir", chosenDir);
    m_autoSaveButton->setChecked(enabledCheck->isChecked());
}

void MainWindow::onKeywordSettings()
{
    // 对齐 python _on_rx_color_hilight：弹出 KeywordConfigDialog（1～10 组，草稿式编辑）。
    // 保存函数在锁内比较磁盘最新版本：其他窗口已改动时提示是否覆盖，
    // 文件短暂被占用时由对话框自动重试，失败则在对话框内提示并保留草稿。
    const QString path = keywordGroupsFilePath();
    KeywordConfigDialog dialog(
        this, loadKeywordGroups(),
        [path](const QJsonArray &draft, const QJsonArray &expected) {
            return saveKeywordGroupsChecked(path, draft, expected);
        });
    m_keywordDialog = &dialog;
    const int dialogResult = dialog.exec();
    m_keywordDialog = nullptr;
    if (dialogResult == QDialog::Accepted) {
        applyKeywordHighlight();
    }
}

void MainWindow::onResetDefaults()
{
    // 对齐 python _on_reset_defaults：ThemedDialog「恢复默认设置」+ 取消/恢复默认
    const QString configRoot = m_config.configRoot();
    ThemedDialog dialog(this, QStringLiteral("恢复默认设置"));
    dialog.setMinimumWidth(380);
    auto *label = new QLabel(QStringLiteral(
        "将清除以下全部数据并以默认参数重启程序：\n\n"
        "• 窗口大小 / 位置记忆\n"
        "• 主题 / 字体设置\n"
        "• 串口配置历史（备注、参数）\n"
        "• 检索历史 / 发送历史\n"
        "• 缓冲区大小 / 时间戳配置\n"
        "• 扩展命令面板配置\n\n"
        "将删除目录：%1").arg(configRoot), &dialog);
    label->setWordWrap(true);
    dialog.contentLayout()->addWidget(label);
    auto *buttonRow = new QHBoxLayout;
    buttonRow->addStretch();
    auto *cancelButton = new QPushButton(QStringLiteral("取消"), &dialog);
    connect(cancelButton, &QPushButton::clicked, &dialog, &QDialog::reject);
    buttonRow->addWidget(cancelButton);
    auto *resetButton = new QPushButton(QStringLiteral("恢复默认"), &dialog);
    connect(resetButton, &QPushButton::clicked, &dialog, &QDialog::accept);
    buttonRow->addWidget(resetButton);
    dialog.contentLayout()->addLayout(buttonRow);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    // 对齐 python _on_reset_defaults：先关闭串口与日志写入（closeEvent 中完成），
    // 再删除配置目录并重启；不能在窗口仍持有串口/文件时直接删目录。
    m_skipSaveOnClose = true;
    m_restartAfterReset = true;
    close();
}

void MainWindow::showFirstUseNoticeIfNeeded()
{
    // 诊断用命令行（自检/截图/冒烟）下不弹模态对话框，避免阻塞自动流程
    const QStringList arguments = QCoreApplication::arguments();
    for (const QString &flag : {QStringLiteral("--ui-self-test"), QStringLiteral("--screenshot"),
                                QStringLiteral("--smoke-test"),
                                QStringLiteral("--serial-loopback-test")}) {
        if (arguments.contains(flag)) {
            return;
        }
    }
    // 对齐 python 版 _show_first_use_paths_notice_if_needed
    if (m_config.value("first_use_notice_shown", false).toBool()) {
        return;
    }
    const QString configFile = QDir(m_config.configRoot()).filePath("app.json");
    const QString autoSaveDir = resolveAutoSaveDir(
        m_config.value("auto_save_dir", "auto-gen/uart-log").toString());
    ThemedDialog dialog(this, QStringLiteral("首次使用提示"));
    dialog.setMinimumWidth(420);
    auto *layout = dialog.contentLayout();
    auto *label = new QLabel(QStringLiteral(
        "检测到首次使用，本工具将默认在以下位置生成数据：\n\n"
        "配置文件路径：%1\n"
        "自动保存日志目录：%2\n\n"
        "可在关于中查看路径信息，在设置中修改自动保存日志目录。\n\n"
        "提示：移动 exe 到新目录后，会在新目录重新生成一套配置与数据。")
        .arg(configFile, autoSaveDir), &dialog);
    label->setWordWrap(true);
    layout->addWidget(label);
    layout->addStretch();
    auto *okButton = new QPushButton(QStringLiteral("确定"), &dialog);
    connect(okButton, &QPushButton::clicked, &dialog, &QDialog::accept);
    layout->addWidget(okButton, 0, Qt::AlignRight);
    dialog.exec();
    m_config.setValue("first_use_notice_shown", true);
}

void MainWindow::onAbout()
{
    // 对齐 python _on_about：ThemedDialog「关于 串口调试工具」+ 可点击路径 + 关闭
    const QString configFile = QDir(m_config.configRoot()).filePath("app.json");
    const QString autoSaveDir = resolveAutoSaveDir(
        m_config.value("auto_save_dir", "auto-gen/uart-log").toString());
    ThemedDialog dialog(this, QStringLiteral("关于 串口调试工具"));
    dialog.setMinimumWidth(600);
    QVBoxLayout *layout = dialog.contentLayout();
    auto *label = new QLabel(&dialog);
    label->setTextFormat(Qt::RichText);
    label->setWordWrap(true);
    label->setTextInteractionFlags(Qt::TextBrowserInteraction);
    label->setOpenExternalLinks(false);
    const QString linkColor = QStringLiteral("#5599dd");
    label->setText(QStringLiteral(
        "串口调试工具 V" APP_VERSION " (C++/Qt)<br><br>"
        "配置文件路径：<a href=\"%1\" style=\"text-decoration:none; color:%3;\">%2</a><br><br>"
        "自动保存日志路径：<a href=\"%4\" style=\"text-decoration:none; color:%3;\">%5</a>")
        .arg(QUrl::fromLocalFile(configFile).toString(), configFile, linkColor,
             QUrl::fromLocalFile(autoSaveDir).toString(), autoSaveDir));
    connect(label, &QLabel::linkActivated, this, [](const QString &href) {
        const QString path = QUrl(href).toLocalFile();
        if (path.isEmpty()) {
            return;
        }
        const QFileInfo info(path);
        const QString target = info.exists() ? path : info.path();
        // 与原版一致：文件用 /select, 高亮，目录直接打开
        if (info.isFile()) {
            QProcess::startDetached(QStringLiteral("explorer.exe"),
                                    {QStringLiteral("/select,"), QDir::toNativeSeparators(target)});
        } else {
            QProcess::startDetached(QStringLiteral("explorer.exe"),
                                    {QDir::toNativeSeparators(target)});
        }
    });
    layout->addWidget(label);
    layout->addStretch();
    auto *closeButton = new QPushButton(QStringLiteral("关闭"), &dialog);
    connect(closeButton, &QPushButton::clicked, &dialog, &QDialog::accept);
    layout->addWidget(closeButton, 0, Qt::AlignRight);
    dialog.exec();
}

void MainWindow::applyTheme()
{
    StartupTiming::mark("apply_theme_enter");
    // 与 python 版 utils/theme.py 一致：Fusion + 深色 QPalette.
    // QSS 覆盖不到的原生部件（下拉弹窗容器、滚动条底）由调色板绘制，
    // 缺深色调色板会漏出浅色白边。
    QPalette palette = qApp->palette();
    palette.setColor(QPalette::Window, QColor(0x2b, 0x2b, 0x2b));
    palette.setColor(QPalette::WindowText, QColor(208, 208, 208));
    palette.setColor(QPalette::Base, QColor(0x16, 0x16, 0x16));
    palette.setColor(QPalette::AlternateBase, QColor(0x1c, 0x1c, 0x1c));
    palette.setColor(QPalette::Text, QColor(208, 208, 208));
    palette.setColor(QPalette::Button, QColor(53, 53, 53));
    palette.setColor(QPalette::ButtonText, QColor(208, 208, 208));
    palette.setColor(QPalette::ToolTipBase, QColor(0x55, 0x55, 0x55));
    palette.setColor(QPalette::ToolTipText, QColor(208, 208, 208));
    palette.setColor(QPalette::Highlight, QColor(42, 130, 218));
    palette.setColor(QPalette::HighlightedText, QColor(255, 255, 255));
    palette.setColor(QPalette::PlaceholderText, QColor(130, 130, 130));
    qApp->setPalette(palette);

    QString styleSheet = QStringLiteral(R"(
        QMainWindow, QWidget#appShell { background: #2b2b2b; color: #d0d0d0; }
        QWidget#windowContent { background: #2b2b2b; }
        QFrame#mainWindowSurface { background: #2b2b2b; border: 1px solid #555555; }
        QWidget#keywordInputWrap { border: none; border-radius: 4px; background: #161616; }
        QPlainTextEdit#keywordInput { border: none; background: transparent; }
        QWidget#windowTitleBar { background: #2d2d2d; }
        QWidget { color: #d0d0d0; }
        QLabel#windowTitleText { color: #d0d0d0; font-weight: 700; }
        /* 对齐 Easycom title_bar.py 的 _DotButton：20x20 彩色圆点，由控件自绘，不设背景/边框 */
        QPushButton#windowMinButton, QPushButton#windowMaxButton, QPushButton#windowCloseButton {
            min-width: 20px; max-width: 20px; min-height: 20px; max-height: 20px;
            background: transparent; border: none; border-radius: 0; padding: 0;
        }
        QPushButton#windowSettingsButton, QPushButton#windowPinButton {
            min-width: 58px; max-width: 58px; min-height: 34px; max-height: 34px;
            background: transparent; border: none; border-radius: 0; padding: 0;
        }
        QPushButton#windowSettingsButton:hover, QPushButton#windowPinButton:hover { background: #393d42; }
        QPushButton#windowPinButton:checked { color: #ffffff; background: #28734b; }
        QPushButton#windowPinButton {
            min-width: 26px; max-width: 26px; min-height: 26px; max-height: 26px;
            border-radius: 4px; border: 1px solid transparent;
        }
        /* 对齐 python theme.py 的 QToolButton#menuBarBtn：透明无边框 + padding 2px 5px，
           并显式隐藏 Qt 自绘的下拉箭头（::menu-indicator）。设置按钮的 objectName 是
           windowSettingsButton，必须一并列出，否则它会退回 Fusion 默认按钮样式（出现框框） */
        QToolButton#menuBarButton, QToolButton#windowSettingsButton {
            color: #d6d9dd; background: transparent; border: none;
            border-radius: 4px; padding: 2px 5px;
        }
        QToolButton#menuBarButton:hover, QToolButton#windowSettingsButton:hover {
            background: #3a3a3a;
        }
        QToolButton#menuBarButton::menu-indicator,
        QToolButton#windowSettingsButton::menu-indicator { image: none; width: 0; }
        QPushButton#windowMinButton, QPushButton#windowMaxButton, QPushButton#windowCloseButton {
            min-width: 20px; max-width: 20px; min-height: 20px; max-height: 20px;
            background: transparent; border: none; padding: 0;
        }
        /* 只统一字号；字体族由界面/终端的 QFont 分别决定。原生控件与样式表控件同字号。
           Easycom 的界面控件固定 12pt，收发正文再按「字体大小」单独覆盖。 */
        * { font-size: __UI_FONT_SIZE__pt; }
        QPlainTextEdit#receiveView, QPlainTextEdit#sendInput,
        QWidget#lineNumberGutter, QWidget#sendLineNumberGutter {
            font-size: __DISPLAY_FONT_SIZE__pt;
        }
        QFrame#serialPanel, QFrame#workPanel {
            /* python 版这些面板是无边框透明容器，不再画可见外框 */
            background: transparent; border: none;
        }
        QWidget#leftPanel, QWidget#commandPanel { background: transparent; }
        QLabel#sectionTitle { color: #f0f2f4; font-weight: 700; }
        QLabel#mutedLabel { color: #8f969e; }
        QPlainTextEdit, QLineEdit, QComboBox, QSpinBox {
            /* 对齐 python：不写 border/background，由 Fusion + 深色 QPalette 绘制 */
            color: #d0d0d0; padding: 4px 6px; selection-background-color: #2a82da;
        }
        QPlainTextEdit#receiveView, QPlainTextEdit#sendInput { border: none; border-radius: 4px; }
        QPlainTextEdit#receiveView { background: #161616; }
        QPlainTextEdit#sendInput { background: #161616; }
        QComboBox QAbstractItemView {
            background: #161616; color: #d0d0d0; border: 1px solid #50555b;
            selection-background-color: #2a82da; selection-color: #ffffff;
        }
        /* 对齐 python theme.py：QMenu 背景/边框/内边距与选中色 */
        QMenu {
            background: #2a2a2a; color: #d0d0d0; border: 1px solid #555555; padding: 2px;
        }
        QMenu::item { padding: 4px 20px; }
        QMenu::item:selected { background: #2a82da; }
        QMenu#sendHistoryMenu { border-radius: 6px; padding: 3px; }
        QMenu#sendHistoryMenu::item, QMenu#sendHistoryMenu::item:selected {
            background: transparent; padding: 0px; margin: 0px;
        }
        QScrollArea#sendHistoryScroll, QWidget#sendHistoryRows {
            border: none; background: #2a2a2a;
        }
        QPushButton {
            min-height: 20px; background: #383c41; border: 1px solid #50555b;
            border-radius: 4px; padding: 4px 10px;
        }
        QPushButton:hover { background: #42474d; border-color: #747b84; }
        QPushButton:pressed { background: #30343a; }
        QPushButton:checked, QPushButton#modeButton:checked {
            color: #ffffff; background: #28734b; border-color: #3c9667;
        }
        QPushButton#modeButton, QPushButton#connectButton, QPushButton#optionButton,
        QPushButton#emojiButton {
            padding: 0;
        }
        QPushButton#emojiButton {
            background: transparent; border: 2px solid transparent; border-radius: 4px;
        }
        QPushButton#emojiButton:hover { border: 2px solid #8A8A8A; background: transparent; }
        QPushButton#emojiButton:checked {
            color: #000000; background: rgba(76, 175, 80, 128); border: 2px solid transparent;
        }
        QPushButton#emojiButton:checked:hover { background: rgba(76, 175, 80, 153); }
        QPushButton#optionButton {
            color: #aeb5bc; background: transparent;
            border: 1px solid #4a5056;
        }
        QPushButton#optionButton:hover { color: #ffffff; border-color: #747b84; }
        QPushButton#optionButton:checked {
            color: #ffffff; background: #28734b; border-color: #3c9667;
        }
        QPushButton#toolButton, QPushButton#autoSaveButton,
        QPushButton#xmodemButton, QPushButton#searchButton {
            min-width: 38px; max-width: 38px; min-height: 38px; max-height: 38px;
            color: #d0d0d0; background: transparent; border: none; padding: 0;
        }
        QPushButton#toolButton:hover, QPushButton#autoSaveButton:hover,
        QPushButton#xmodemButton:hover, QPushButton#searchButton:hover {
            background: transparent; border: none;
        }
        QPushButton#toolButton:checked, QPushButton#autoSaveButton:checked,
        QPushButton#xmodemButton:checked, QPushButton#searchButton:checked {
            color: #000000; background: rgba(76, 175, 80, 128); border: none;
        }
        QPushButton#toolButton:disabled, QPushButton#autoSaveButton:disabled,
        QPushButton#xmodemButton:disabled, QPushButton#searchButton:disabled {
            color: #686e75; background: transparent; border: none;
        }
        QWidget#toolRail > QPushButton { border-radius: 4px; }
        QWidget#toolRail > QPushButton:enabled:hover:!checked {
            background: rgba(235, 243, 250, 36);
        }
        QWidget#toolRail > QPushButton:enabled:hover:checked {
            background: rgba(76, 175, 80, 166);
        }
                QPushButton#connectButton {
            color: #d6d9dd; background: #383c41; border-color: #50555b;
        }
        QPushButton#connectButton:hover { background: #42474d; border-color: #747b84; }
        QPushButton#connectButton:checked { color: #ffffff; background: #28734b; border-color: #3c9667; }
        QPushButton#connectButton:checked:hover { background: #33865a; }
        QPushButton#sendButton {
            color: #d0d0d0; background: #4a4a4a; border: none; border-radius: 4px;
        }
        QPushButton#sendButton:hover { background: #555555; }
        QPushButton#compactButton, QPushButton#dangerButton { padding: 0; }
        QPushButton#dangerButton:hover { color: #ffffff; background: #7d3439; border-color: #a94b52; }
        QPushButton#addCommandButton {
            color: #aeb5bc; background: #303338; border-style: dashed; padding: 6px;
        }
        QPushButton#addCommandButton:hover { color: #ffffff; border-color: #747b84; }
        QSplitter::handle { background: #888888; border-radius: 2px; margin: 12px 0; }
        QScrollArea#commandScroll { background: transparent; border: none; }
        QScrollArea#commandScroll > QWidget > QWidget { background: transparent; }
        QWidget#toolRail { background: transparent; }
        QFrame#searchBar { background: transparent; border: none; }
        QScrollBar:vertical { background: transparent; width: 9px; margin: 2px; }
        QScrollBar::handle:vertical { background: #5b6168; min-height: 24px; border-radius: 4px; }
        QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }
        QStatusBar { background: transparent; border: none; }
        QLabel#connectionLabel { color: #8f969e; padding-left: 4px; }
        QLabel#logStatusLabel { color: #aeb4bb; padding-left: 4px; }
        QLabel#logStatusLabel:hover { color: #ffffff; }
        QLabel#counterLabel { color: #aeb4bb; padding-right: 6px; }
        QLabel#txBytesLabel, QLabel#selBytesLabel, QLabel#receiveSelBytesLabel {
            color: #FFFFFF; background: rgba(0, 0, 0, 140);
            border: none; border-radius: 6px; padding: 2px 8px;
        }
        /* 对齐 python EmojiButton：未勾选为透明无框，hover 只加 2px 灰边 */
        QPushButton#historyOverlayButton, QPushButton#expandButton {
            min-height: 0; background: transparent; border: 2px solid transparent;
            border-radius: 4px; padding: 0;
        }
        QPushButton#historyOverlayButton:hover, QPushButton#expandButton:hover {
            border: 2px solid #8A8A8A; background: transparent;
        }
        QPushButton#expandButton:checked {
            color: #000000; background: rgba(76, 175, 80, 128); border: 2px solid transparent;
        }
        QPushButton#expandButton:checked:hover { background: rgba(76, 175, 80, 153); }
        QPushButton#resetCountersButton {
            min-height: 0; color: #d3d8de; background: #383c41;
            border: 1px solid #50555b; border-radius: 3px; padding: 1px 6px;
        }
        QPushButton#resetCountersButton:hover { background: #42474d; border-color: #747b84; }
        QToolTip { background: #41464c; color: #ffffff; border: 1px solid #666d75; }
    )");
    styleSheet.replace(QStringLiteral("__UI_FONT_SIZE__"), QString::number(UiFontSizePt));
    styleSheet.replace(QStringLiteral("__DISPLAY_FONT_SIZE__"), QString::number(m_fontSizeSpin->value()));
    StartupTiming::mark("before_set_stylesheet");
    setStyleSheet(styleSheet);
    StartupTiming::mark("after_set_stylesheet");
    // QSS 里 QPushButton 的 min-height(20px)+padding(4px)+边框(1px) 会把控件最小高度抬到
    // 30px，覆盖 setFixedSize 设下的最小值，发送按钮因此被压成 80x30；样式生效后重新固定,
    // 保证发送按钮与间隔输入同宽对齐。
    m_sendButton->setFixedSize(SendColumnWidth, SendColumnWidth);
    m_intervalEdit->setFixedSize(SendColumnWidth, 38);
    // QSS 的 border/padding 会把 minimumSize 抬到 setFixedSize 之上/之下，样式生效后按 python
    // 的 search_h 重新固定检索栏尺寸（实测按钮 32→28、色块 28→24）
    if (m_searchBar != nullptr && m_searchColorButton != nullptr) {
        const int searchHeight = searchControlHeight();
        m_searchColorButton->setFixedSize(searchSwatchSide(), searchSwatchSide());
        for (QPushButton *button : m_searchBar->findChildren<QPushButton *>()) {
            if (button != m_searchColorButton) {
                button->setFixedSize(searchHeight, searchHeight);
            }
        }
    }
}

void MainWindow::updateToggleWidths()
{
    if (m_dtrButton == nullptr || m_rtsButton == nullptr) {
        return;
    }
    // 对齐 Easycom serial_config_panel.py：DTR/RTS 宽度按**建面板时的系统 9pt 字体**（不是主题字体）
    // 计算，实测 38 / 36；打开串口、发送回显、自动重连共用 DTR+RTS+6 = 80。
    QFont basisFont;
    basisFont.setFamily(QStringLiteral("Microsoft YaHei UI"));
    basisFont.setPointSize(9);
    const QFontMetrics basisMetrics(basisFont);
    const int dtrWidth = basisMetrics.horizontalAdvance(QStringLiteral("DTR")) + 14;
    const int rtsWidth = basisMetrics.horizontalAdvance(QStringLiteral("RTS")) + 14;
    m_dtrButton->setFixedWidth(dtrWidth);
    m_rtsButton->setFixedWidth(rtsWidth);
    const int toggleWidth = dtrWidth + 6 + rtsWidth;
    for (QPushButton *button : {m_openButton, m_echoCheck, m_reconnectCheck}) {
        if (button != nullptr) {
            button->setFixedWidth(toggleWidth);
        }
    }
    // 中文字体非等宽（如「数据位:」比「串口号:」宽），两行标签统一定宽后，
    // 第二行的发送回显/自动重连才能与第一行的 DTR/RTS/打开串口逐列对齐
    if (m_portLabel != nullptr) {
        int labelWidth = 0;
        for (QLabel *label : {m_portLabel, m_baudLabel, m_noteLabel,
                              m_dataBitsLabel, m_stopBitsLabel, m_parityLabel}) {
            labelWidth = qMax(labelWidth, label->fontMetrics().horizontalAdvance(label->text()));
        }
        for (QLabel *label : {m_portLabel, m_baudLabel, m_noteLabel,
                              m_dataBitsLabel, m_stopBitsLabel, m_parityLabel}) {
            label->setFixedWidth(labelWidth);
        }
    }
}

void MainWindow::applyDisplayFont(int pointSize)
{
    StartupTiming::mark("apply_display_enter");
    // 界面控件固定 UiFontSizePt（Easycom DEFAULT_UI_FONT_SIZE_PT），只有收发正文跟随「字体大小」。
    const QFont interfaceFont = makeInterfaceFont(UiFontSizePt);
    applyTheme();
    const QFont displayFont = makeDisplayFont(pointSize);
    m_receiveView->setFont(displayFont);
    m_sendInput->setFont(displayFont);
    m_commandPanel->setDisplayFont(displayFont);
    // 计数是界面文字，不继承父级编辑器的等宽字体。
    for (QLabel *label : {m_txBytesLabel, m_selBytesLabel, m_receiveSelLabel}) {
        label->setFont(interfaceFont);
    }
    const QFontMetrics uiMetrics(interfaceFont);
    const int serialHeight = qMax(28, uiMetrics.height() + 8);
    // 7 位波特率外还要留出下拉箭头、边框和输入内边距，不能只按 8 个 W 定宽。
    const int serialTextWidth = m_baudCombo->lineEdit()->fontMetrics()
                                    .horizontalAdvance(QStringLiteral("9999999"));
    const int serialColumnWidth = qMax(m_baudCombo->property("baseSerialWidth").toInt(),
                                       serialTextWidth + 48);
    for (QWidget *control : {static_cast<QWidget *>(m_portCombo),
                             static_cast<QWidget *>(m_baudCombo),
                             static_cast<QWidget *>(m_noteEdit),
                             static_cast<QWidget *>(m_dataBitsCombo),
                             static_cast<QWidget *>(m_stopBitsCombo),
                             static_cast<QWidget *>(m_parityCombo)}) {
        control->setFixedHeight(serialHeight);
        control->setFixedWidth(serialColumnWidth);
    }
    for (QPushButton *button : {m_dtrButton, m_rtsButton, m_openButton, m_echoCheck, m_reconnectCheck}) {
        button->setFixedHeight(serialHeight);
    }
    m_titleBar->setFixedHeight(qMax(34, uiMetrics.height() + 10));
    for (QToolButton *button : m_titleBar->findChildren<QToolButton *>()) {
        button->setFixedHeight(qMax(26, uiMetrics.height() + 4));
    }
    const int sendWidth = qMax(SendColumnWidth,
                               uiMetrics.horizontalAdvance(QStringLiteral("600000")) + 2 * IntervalPaddingX);
    m_sendButton->setFixedSize(sendWidth, SendColumnWidth);
    m_intervalEdit->setFixedSize(sendWidth, qMax(38, uiMetrics.height() + 8));
    statusBar()->setFixedHeight(qMax(24, uiMetrics.height() + 4));
    if (auto *reset = statusBar()->findChild<QPushButton *>(QStringLiteral("resetCountersButton"))) {
        reset->setFixedHeight(qMax(20, uiMetrics.height() + 2));
    }
    m_searchCombo->setFixedHeight(qMax(searchControlHeight(), uiMetrics.height() + 8));
    updateToggleWidths();
    m_receiveView->refreshGutterMetrics();
    syncSendCrlfGhostFont();
    updateSendCrlfGhost();
    updateSendByteCount();
    updateReceiveSelectionByteCount();
    updateIntervalUnitLabel();
}

void MainWindow::restoreSettings()
{
    StartupTiming::mark("restore_settings_enter");
    QFile historyFile(QDir(m_config.configRoot()).filePath("tx-history/history.json"));
    if (historyFile.open(QIODevice::ReadOnly)) {
        const QJsonDocument document = QJsonDocument::fromJson(historyFile.readAll());
        if (document.isArray()) {
            m_sendHistory = document.array();
        }
    }
    resize(m_config.value("window_width", 1100).toInt(),
           m_config.value("window_height", 700).toInt());
    StartupTiming::mark("restore_after_resize");
    // 恢复上次成功打开的端口与参数（没有记录时回落到 115200 / 8N1）
    const int lastBaudrate = m_config.value("last_baudrate", 115200).toInt();
    m_baudCombo->setCurrentText(
        QString::number(lastBaudrate > 0 ? lastBaudrate : 115200));
    m_dataBitsCombo->setCurrentText(
        QString::number(m_config.value("last_databits", 8).toInt()));
    m_stopBitsCombo->setCurrentText(
        QString::number(m_config.value("last_stopbits", 1.0).toDouble()));
    const int lastParityIndex =
        m_parityCombo->findData(m_config.value("last_parity", QStringLiteral("N")).toString());
    if (lastParityIndex >= 0) {
        m_parityCombo->setCurrentIndex(lastParityIndex);
    }
    m_pendingLastPort = m_config.value("last_port").toString();
    StartupTiming::mark("restore_after_serial_values");
    m_timestampCheck->setChecked(m_config.value("ts_enabled", false).toBool());
    m_sendHexCheck->setChecked(m_config.value("send_hex", false).toBool());
    m_crlfCheck->setChecked(m_config.value("send_crlf").toBool());
    m_echoCheck->setChecked(m_config.value("tx_echo_enabled", true).toBool());
    m_reconnectCheck->setChecked(m_config.value("auto_reconnect", false).toBool());
    m_autoSaveButton->setChecked(m_config.value("auto_save_enabled", false).toBool());
    m_encodingCombo->setCurrentText(m_config.value("encoding", "UTF-8").toString());
    m_commandCheck->setChecked(m_config.value("ext_cmd_enabled", false).toBool());
    m_terminalButton->setChecked(m_config.value("serial_mode", "normal").toString() == "terminal");
    m_titleBar->setPinned(m_config.value("window_pin_top", false).toBool());
    StartupTiming::mark("restore_after_toggles");
    const int savedFontSize = qBound(8, m_config.value("font_size", 11).toInt(), 48);
    StartupTiming::mark("restore_before_apply_font");
    if (m_fontSizeSpin->value() == savedFontSize) {
        applyDisplayFont(savedFontSize);
    } else {
        // valueChanged 已连接到 applyDisplayFont；不要在这里重复设置整窗 QSS。
        m_fontSizeSpin->setValue(savedFontSize);
    }
    // 屏幕常亮：启动时按配置恢复（对齐 python 版 __init__ 的 _set_keep_awake）
    setKeepAwake(m_config.value("keep_awake", false).toBool());
    onScrollModeChanged(m_config.value("scroll_mode", "manual").toString());
    syncTxEncodingMenuMarker(m_config.value("tx_encoding", "UTF-8").toString());
    applyKeywordHighlight();
}

namespace {

class PortScanRunnable final : public QRunnable
{
public:
    using Callback = std::function<void(const QVector<QPair<QString, QString>> &)>;

    PortScanRunnable(QObject *context, Callback callback)
        : m_context(context), m_callback(std::move(callback))
    {
        setAutoDelete(true);
    }

    void run() override
    {
        QVector<QPair<QString, QString>> ports;
        const QList<QSerialPortInfo> infos = QSerialPortInfo::availablePorts();
        ports.reserve(infos.size());
        for (const QSerialPortInfo &info : infos) {
            ports.append({info.portName(), info.description()});
        }
        QMetaObject::invokeMethod(
            m_context,
            [callback = std::move(m_callback), ports = std::move(ports)]() {
                callback(ports);
            },
            Qt::QueuedConnection);
    }

private:
    QObject *m_context = nullptr;
    Callback m_callback;
};

} // namespace

void MainWindow::refreshPorts()
{
    // 端口枚举放到后台线程，结果回到 UI 线程后再更新下拉框。
    if (m_portScanInFlight) {
        m_portScanQueued = true;
        return;
    }
    m_portScanInFlight = true;
    m_portScanQueued = false;
    m_portScanPool->start(new PortScanRunnable(
        this, [this](const QVector<QPair<QString, QString>> &ports) { applyPortScan(ports); }));
}

bool MainWindow::portAvailableInCache(const QString &port) const
{
    for (const auto &entry : m_cachedPorts) {
        if (entry.first == port) {
            return true;
        }
    }
    return false;
}

void MainWindow::applyPortScan(const QVector<QPair<QString, QString>> &ports)
{
    m_portScanInFlight = false;
    m_cachedPorts = ports;
    if (m_portScanQueued) {
        m_portScanQueued = false;
        QTimer::singleShot(0, this, [this]() { refreshPorts(); });
    }
    // 与 python 版 _poll_ports 一致：列表内容未变化时只刷新端口号着色；
    // 已连接的端口也不会被列表刷新断开。
    // 对齐 python 版 _com_sort_key：按 'COM26' 中数字升序排列，避免 COM16 排在 COM3 前面
    const auto portNumber = [](const QString &name) {
        bool ok = false;
        const int value = name.mid(3).trimmed().toInt(&ok);
        return ok ? value : 0;
    };
    QVector<QPair<QString, QString>> sorted = ports;
    std::sort(sorted.begin(), sorted.end(),
              [&portNumber](const QPair<QString, QString> &a, const QPair<QString, QString> &b) {
                  return portNumber(a.first) < portNumber(b.first);
              });
    QStringList available;
    for (const auto &entry : sorted) {
        if (entry.first.compare("COM1", Qt::CaseInsensitive) == 0) {
            continue;
        }
        available.append(entry.first);
    }
    const QString currentPort = m_portCombo->currentData().toString();
    QStringList currentItems;
    currentItems.reserve(m_portCombo->count());
    for (int index = 0; index < m_portCombo->count(); ++index) {
        currentItems.append(m_portCombo->itemData(index).toString());
    }
    // 失效端口会被保留在列表中以便继续显示，比较时需先排除
    if (currentItems.contains(currentPort) && !available.contains(currentPort)) {
        currentItems.removeAll(currentPort);
    }
    if (currentItems == available) {
        updatePortStatusStyle(currentPort, available);
        return;
    }

    const QSignalBlocker blocker(m_portCombo);
    m_portCombo->clear();
    for (const auto &entry : sorted) {
        if (entry.first.compare("COM1", Qt::CaseInsensitive) == 0) {
            continue;
        }
        const QString description = entry.second.isEmpty()
            ? entry.first
            : QStringLiteral("%1 - %2").arg(entry.first, entry.second);
        m_portCombo->addItem(entry.first, entry.first);
        m_portCombo->setItemData(m_portCombo->count() - 1, description, Qt::ToolTipRole);
    }
    if (!currentPort.isEmpty()) {
        if (!available.contains(currentPort)) {
            // python 版用 setEditText 保留已失效端口文本；C++ 组合框不可编辑，改为保留条目
            m_portCombo->addItem(currentPort, currentPort);
        }
        const int previousIndex = m_portCombo->findData(currentPort);
        if (previousIndex >= 0) {
            m_portCombo->setCurrentIndex(previousIndex);
        }
    } else if (!m_restoredLastPort && !m_pendingLastPort.isEmpty()) {
        // 首次刷新端口列表：优先回到上次成功打开的端口，并带入该端口保存的参数
        m_restoredLastPort = true;
        const int lastIndex = m_portCombo->findData(m_pendingLastPort);
        if (lastIndex >= 0) {
            m_portCombo->setCurrentIndex(lastIndex);
            applyPortHistory(m_pendingLastPort);
        }
    }
    updatePortStatusStyle(currentPort, available);
    const QString portToolTip = m_portCombo->currentData(Qt::ToolTipRole).toString();
    m_portCombo->setToolTip(portToolTip.isEmpty() ? m_portCombo->currentText() : portToolTip);
}

void MainWindow::refreshPortStatus()
{
    // 使用最近一次后台扫描的结果；若尚未有结果则触发一次扫描，避免 UI 线程阻塞枚举。
    if (m_cachedPorts.isEmpty()) {
        refreshPorts();
        return;
    }
    QStringList available;
    for (const auto &entry : m_cachedPorts) {
        if (entry.first.compare("COM1", Qt::CaseInsensitive) == 0) {
            continue;
        }
        available.append(entry.first);
    }
    updatePortStatusStyle(m_portCombo->currentData().toString(), available);
}

void MainWindow::updatePortStatusStyle(const QString &currentPort, const QStringList &available)
{
    // 对齐 python 版 _update_port_status_style：选中串口不在可用列表中时红底色提示。
    // 端口轮询每 2s 调一次，内容不变时必须跳过 setStyleSheet —— 重复设置样式表会触发
    // 样式重算与重绘（表现为窗口定期闪一下）
    const QString wanted = (!currentPort.isEmpty() && !available.contains(currentPort))
        ? QStringLiteral("QComboBox { background-color: rgba(244, 67, 54, 77); }")
        : QString();
    if (m_portCombo->styleSheet() == wanted) {
        return;
    }
    m_portCombo->setStyleSheet(wanted);
}

void MainWindow::togglePort()
{
    // 判断依据与 python 版 _on_open_clicked 一致：看按钮勾选状态而不是串口是否打开，
    // 这样重连中（端口未打开但按钮为勾选态）再点一次即取消重连
    if (!m_openButton->isChecked()) {
        // 用户关闭优先于尚未执行的热重配，避免定时器把端口重新打开。
        m_reconfigTimer->stop();
        m_hasPendingConfig = false;
        m_reconfigInProgress = false;
        setReconnecting(false);
        stopAutoReconnect();
        m_openButton->setStyleSheet(QString());
        if (m_asyncOpenPending) {
            m_asyncOpenPending = false;
            m_serial.cancelPendingOpen();
            m_connectionLabel->clear();
            m_connectionLabel->setToolTip(QString());
            m_openButton->setText(QStringLiteral("打开串口"));
            return;
        }
        m_serial.close();
        return;
    }
    if (m_portCombo->currentIndex() < 0) {
        // 无可用串口：与 python 版一致只回弹按钮状态，不写状态栏
        m_openButton->setChecked(false);
        return;
    }
    // 波特率合法性校验（允许手动输入，非法时红闪并回弹按钮）
    if (!baudRateValid()) {
        m_openButton->setChecked(false);
        flashBaudInvalid();
        return;
    }
    if (m_asyncOpenPending) {
        return;
    }
    openCurrentPort();
}

QString MainWindow::uartHistoryFilePath() const
{
    return QDir(m_config.configRoot()).filePath("uart-history/history.json");
}

void MainWindow::applyPortHistory(const QString &port)
{
    // 对齐 python 版 _on_port_changed + _load_port_config：切换端口时载入该端口备注与参数
    const QSignalBlocker noteBlocker(m_noteEdit);
    m_noteEdit->clear();
    if (port.isEmpty()) {
        return;
    }
    QFile file(uartHistoryFilePath());
    if (!file.open(QIODevice::ReadOnly)) {
        return;
    }
    const QJsonObject entry =
        QJsonDocument::fromJson(file.readAll()).object().value(port).toObject();
    if (entry.isEmpty()) {
        return;
    }
    const QSignalBlocker baudBlocker(m_baudCombo);
    const QSignalBlocker dataBlocker(m_dataBitsCombo);
    const QSignalBlocker stopBlocker(m_stopBitsCombo);
    const QSignalBlocker parityBlocker(m_parityCombo);
    m_noteEdit->setText(entry.value("note").toString());
    // 注意不能用 QString::number(double)：1000000 会被格式化成 "1e+06"
    const double baudValue = entry.value("baudrate").toDouble();
    if (entry.contains("baudrate") && baudValue >= 1.0) {
        // 自定义波特率不在选项内也直接写入（对齐 python setCurrentText）
        m_baudCombo->setCurrentText(QString::number(qRound64(baudValue)));
    }
    const QString dataBits = QString::number(entry.value("bytesize").toInt());
    if (m_dataBitsCombo->findText(dataBits) >= 0) {
        m_dataBitsCombo->setCurrentText(dataBits);
    }
    const QString stopBits = QString::number(entry.value("stopbits").toDouble());
    if (m_stopBitsCombo->findText(stopBits) >= 0) {
        m_stopBitsCombo->setCurrentText(stopBits);
    }
    const int parityIndex = m_parityCombo->findData(entry.value("parity").toString());
    if (parityIndex >= 0) {
        m_parityCombo->setCurrentIndex(parityIndex);
    }
}

void MainWindow::persistPortConfig()
{
    // 对齐 python 版 _save_current_config：打开串口时记录该端口参数
    const QString port = m_portCombo->currentData().toString();
    if (port.isEmpty()) {
        return;
    }
    const QJsonObject fields{
        {"baudrate", currentBaudRate()},
        {"bytesize", m_dataBitsCombo->currentText().toInt()},
        {"stopbits", m_stopBitsCombo->currentText().toDouble()},
        {"parity", m_parityCombo->currentData().toString()},
    };
    QString error;
    if (!updateUartHistoryFields(uartHistoryFilePath(), port, fields, &error)) {
        Diagnostics::event(QStringLiteral("WARNING"),
                           QStringLiteral("保存串口配置失败: %1").arg(error),
                           QStringLiteral("uart-history.save"));
    }
    // 同时记住「上次用的端口与参数」：下次启动直接回到这套配置，
    // 而不是每都次回到 115200 / 8N1 再手动挑端口。
    m_config.setValue("last_port", port);
    m_config.setValue("last_baudrate", currentBaudRate());
    m_config.setValue("last_databits", m_dataBitsCombo->currentText().toInt());
    m_config.setValue("last_parity", m_parityCombo->currentData().toString());
    m_config.setValue("last_stopbits", m_stopBitsCombo->currentText().toDouble());
}

bool MainWindow::flushPendingPortNote()
{
    if (m_noteSaveTimer != nullptr) {
        m_noteSaveTimer->stop();
    }
    if (!m_hasPendingPortNote) {
        return true;
    }
    if (m_pendingPortName.isEmpty()) {
        m_hasPendingPortNote = false;
        return true;
    }
    QString error;
    if (!updateUartHistoryFields(uartHistoryFilePath(), m_pendingPortName,
                                 QJsonObject{{QStringLiteral("note"), m_pendingPortNote}},
                                 &error)) {
        Diagnostics::event(QStringLiteral("WARNING"),
                           QStringLiteral("保存串口备注失败: %1").arg(error),
                           QStringLiteral("uart-history.note"));
        // 短暂文件占用/锁竞争：保留待保存内容并稍后重试。
        if (!m_confirmingClose && m_noteSaveTimer != nullptr) {
            m_noteSaveTimer->start(250);
        }
        return false;
    }
    m_hasPendingPortNote = false;
    return true;
}

bool MainWindow::refreshUartHistoryFromDisk()
{
    // 本地还有未提交的备注时保留输入；否则同步其他窗口刚保存的备注。
    // 串口参数只在切换端口时加载，避免同步触发当前连接热重配。
    if (m_hasPendingPortNote || (m_noteSaveTimer != nullptr && m_noteSaveTimer->isActive())) {
        return true;
    }
    const QString port = m_portCombo->currentData().toString();
    if (port.isEmpty()) {
        return true;
    }
    QJsonObject entry;
    QString error;
    if (!readUartHistoryEntry(uartHistoryFilePath(), port, &entry, &error)) {
        return false;
    }
    const QString note = entry.value(QStringLiteral("note")).toString();
    if (note != m_noteEdit->text()) {
        const QSignalBlocker blocker(m_noteEdit);
        m_noteEdit->setText(note);
    }
    return true;
}

int MainWindow::currentBaudRate() const
{
    return m_baudCombo->currentText().trimmed().toInt();
}

bool MainWindow::baudRateValid() const
{
    bool ok = false;
    const int baudRate = m_baudCombo->currentText().trimmed().toInt(&ok);
    return ok && baudRate > 0;
}

void MainWindow::flashBaudInvalid()
{
    // 对齐 python 版 _flash_baud_invalid：红色闪烁 200ms
    m_baudCombo->setStyleSheet(QStringLiteral(
        "QComboBox { color: #FFFFFF; background-color: rgba(244, 67, 54, 0.85); }"));
    QTimer::singleShot(200, this, [this]() { m_baudCombo->setStyleSheet(QString()); });
}

void MainWindow::onConfigChanged()
{
    // 对齐 python 版 SerialConfigPanel._on_config_changed：仅在连接状态下热重配
    if (!m_openButton->isChecked()) {
        return;
    }
    if (m_portCombo->currentIndex() < 0) {
        return;
    }
    m_hasPendingConfig = true;
    m_reconfigTimer->start();
}

void MainWindow::doReconfigure()
{
    if (!m_hasPendingConfig) {
        return;
    }
    m_hasPendingConfig = false;
    if (!m_openButton->isChecked() || m_portCombo->currentIndex() < 0 || !baudRateValid()
        || m_xmodemSession->isBusy()) {
        m_reconfigInProgress = false;
        return;
    }
    if (m_asyncOpenPending) {
        // 上一次异步打开尚未完成：保留重配请求，完成后或定时器下一拍再执行。
        m_hasPendingConfig = true;
        m_reconfigTimer->start();
        return;
    }
    // 同一会话内的热重配：不触发自动重连、不结束自动保存
    m_reconfigInProgress = true;
    if (!m_serial.close()) {
        // 对齐 python _on_reconfigure：关闭失败时保留重配请求，等串口线程退出后再重试
        m_hasPendingConfig = true;
        if (m_lifecycleTimer == nullptr) {
            m_lifecycleTimer = new QTimer(this);
            m_lifecycleTimer->setInterval(100);
            connect(m_lifecycleTimer, &QTimer::timeout, this,
                    &MainWindow::finishLifecycleTransition);
        }
        m_lifecycleTimer->start();
        return;
    }
    if (!openPort(m_portCombo->currentData().toString())) {
        m_reconfigInProgress = false;
    }
}

void MainWindow::openCurrentPort()
{
    // 对齐 python 版 _on_open_clicked：打开前保存当前端口配置
    persistPortConfig();
    openPort(m_portCombo->currentData().toString());
}

bool MainWindow::openPort(const QString &portName)
{
    if (portName.isEmpty() || (m_pythonScriptDialog && m_pythonScriptDialog->isRunning())) {
        return false;
    }
    if (m_asyncOpenPending) {
        m_serial.cancelPendingOpen();
        m_asyncOpenPending = false;
    }
    m_connectionLabel->setText(QStringLiteral("正在打开串口…"));
    m_connectionLabel->setToolTip(QString());
    m_asyncOpenPending = true;
    m_asyncOpenRequestId = m_serial.beginOpen(
        portName,
        currentBaudRate(),
        m_dataBitsCombo->currentText().toInt(),
        m_parityCombo->currentData().toString(),
        m_stopBitsCombo->currentText());
    return true;
}

void MainWindow::onSerialOpenFinished(quint64 requestId, bool ok, const QString &message)
{
    Q_UNUSED(message);
    if (!m_asyncOpenPending || requestId != m_asyncOpenRequestId) {
        return;
    }
    m_asyncOpenPending = false;
    if (!ok) {
        m_reconfigInProgress = false;
        return;
    }
    m_serial.setDtr(m_dtrButton->isChecked());
    m_serial.setRts(m_rtsButton->isChecked());
    if (m_hasPendingConfig && m_openButton->isChecked() && !m_xmodemSession->isBusy()) {
        m_reconfigTimer->start();
    }
}

void MainWindow::setReconnecting(bool active)
{
    // 对齐 python 版 SerialConfigPanel.set_reconnecting：仅重连中改写样式，
    // 其余情况由 stateChanged 清掉样式（绿色由 :checked 规则给出）。
    if (!active) {
        return;
    }
    m_openButton->setText(QStringLiteral("关闭串口"));
    m_openButton->setChecked(true);
    m_openButton->setStyleSheet(QStringLiteral(
        "QPushButton#connectButton { color: #000000; background: rgba(255, 235, 59, 102);"
        " border-color: #d8c93e; font-weight: 700; }"
        "QPushButton#connectButton:hover { background: rgba(255, 235, 59, 140); }"));
}

void MainWindow::startAutoReconnect(const QString &portName)
{
    m_reconnectPort = portName;
    m_reconnectAttempts = 0;
    m_reconnectScanning = true;
    m_reconnectScanTicks = 0;
    m_reconnectTimer->start();
}

void MainWindow::stopAutoReconnect()
{
    if (m_reconnectTimer == nullptr) {
        return;
    }
    m_reconnectTimer->stop();
    m_reconnectAttempts = 0;
    m_reconnectScanning = true;
    m_reconnectScanTicks = 0;
    m_reconnectPort.clear();
}

void MainWindow::onReconnectTick()
{
    // 脚本可能使用掉线的同一个端口；保留重连状态，等脚本结束后再尝试。
    if (m_pythonScriptDialog && m_pythonScriptDialog->isRunning()) return;
    // 重连目标固定为掉线时使用的端口：refreshPorts() 每 2s 重建下拉框，
    // 端口从列表消失时选中项会被改写，不能依赖组合框当前值。
    const QString port = m_reconnectPort;
    if (port.isEmpty() || m_closing) {
        stopAutoReconnect();
        return;
    }
    if (m_asyncOpenPending) {
        return;
    }
    refreshPorts();
    if (m_reconnectScanning) {
        // 扫描阶段：静默检测设备是否恢复，每 10s 输出一次状态
        const bool available = portAvailableInCache(port);
        if (!available) {
            ++m_reconnectScanTicks;
            // 对齐 python 版：扫描阶段每 10s 输出一次等待状态
            const int intervalMs = qMax(1, m_reconnectTimer->interval());
            if (m_reconnectScanTicks % qMax(1, (10 * 1000) / intervalMs) == 0) {
                appendSystemMessage(QStringLiteral("[自动重连] 未扫描到 %1，已等待 %2s...")
                                        .arg(port).arg(m_reconnectScanTicks * intervalMs / 1000));
            }
            return;
        }
        // 检测到设备，下一拍再开始连接
        m_reconnectScanning = false;
        m_reconnectAttempts = 0;
        return;
    }
    ++m_reconnectAttempts;
    // 对齐 python：首次与每 30 次才输出一行，避免长时间重连刷屏
    if (m_reconnectAttempts == 1 || m_reconnectAttempts % 30 == 0) {
        appendSystemMessage(QStringLiteral("[自动重连] 第 %1 次尝试 %2@%3bps...")
                                .arg(m_reconnectAttempts).arg(port)
                                .arg(currentBaudRate()));
    }
    openPort(port);
}

void MainWindow::appendSystemMessage(const QString &text)
{
    if (m_terminalMode) {
        m_receiveView->appendSystemText(text);
        return;
    }
    appendDisplayLine(text, QColor("#888888"), false);
}

void MainWindow::sendCurrent()
{
    bool valid = false;
    const QByteArray data = currentSendBytes(&valid);
    if (!valid) {
        // HEX 非法：输入框红框闪烁提示（python 版同位置为输入框闪烁），不占用状态栏
        m_sendInput->setStyleSheet(QStringLiteral(
            "QPlainTextEdit#sendInput { border: 1px solid #c0424a; }"));
        QTimer::singleShot(220, this, [this]() { m_sendInput->setStyleSheet(QString()); });
        return;
    }
    if (!m_serial.isOpen() || data.isEmpty()) {
        sendBytes(data);
        return;
    }
    if (sendBytes(data)) {
        recordSendHistory();
    }
}

bool MainWindow::sendBytes(const QByteArray &data)
{
    // 定时发送和终端键入不会经过已禁用的发送按钮。
    if (m_xmodemSession->isBusy()) {
        return false;
    }
    if (!m_serial.isOpen()) {
        flashPortButton();
        return false;
    }
    if (data.isEmpty()) {
        return false;
    }
    // 入队时冻结回显格式与 HEX 选项；实际写出后才由 txCompleted 回显和计数，
    // 避免界面选项或模式在异步写入期间改变造成错位。
    const bool echo = !m_terminalMode && m_echoCheck->isChecked();
    const bool forceHex = m_sendHexCheck->isChecked();
    if (m_serial.enqueueTx(data, echo, forceHex) == 0) {
        appendSystemMessage(QStringLiteral("发送队列已满或串口正在执行独占操作，本次未发送"));
        return false;
    }
    return true;
}

QString MainWindow::formatEchoBody(const QByteArray &data, bool forceHex) const
{
    // 对齐 python receive_panel._format_echo_body：HEX 模式直接输出十六进制；
    // 文本模式固定按 UTF-8 解码（不受接收编码影响），并把换行符替换成可视图标 ⤶
    if (forceHex) {
        return EncodingUtils::formatHex(data);
    }
    QString text = EncodingUtils::decode(data, QStringLiteral("UTF-8"));
    const QString lineEnding = currentLineEnding();
    if (!lineEnding.isEmpty()) {
        text.replace(lineEnding, EchoNewlineIcon);
    }
    text.replace(QStringLiteral("\r\n"), EchoNewlineIcon);
    text.replace(QLatin1Char('\r'), EchoNewlineIcon);
    text.replace(QLatin1Char('\n'), EchoNewlineIcon);
    return text;
}

QByteArray MainWindow::currentSendBytes(bool *ok) const
{
    QByteArray data;
    if (m_sendHexCheck->isChecked()) {
        data = EncodingUtils::parseHex(m_sendInput->toPlainText(), ok);
    } else {
        *ok = true;
        const QString normalized = EncodingUtils::normalizeLineEndings(
            m_sendInput->toPlainText(), currentLineEnding());
        data = EncodingUtils::encode(normalized, m_config.value("tx_encoding", "UTF-8").toString());
    }
    if (*ok && m_crlfCheck->isChecked()) {
        data.append(currentLineEnding().toLatin1());
    }
    return data;
}

void MainWindow::consumeReceived(const QByteArray &data, const QVector<SerialReceiveStamp> &stamps)
{
    m_rxBytes += static_cast<quint64>(data.size());
    // 重建或补放尚未完成：新接收批次必须排在已有数据之后。
    if (m_rebuildingDisplay || !m_pendingReceiveBatches.isEmpty()) {
        constexpr quint64 MaxPendingBytes = 16ull * 1024 * 1024;
        m_pendingReceiveBatches.append(PendingReceive{data, stamps});
        m_pendingReceiveBytes += quint64(data.size());
        // 硬上限：重建期间积压超过 16 MB 就丢最旧的，绝不无限增长
        while (m_pendingReceiveBytes > MaxPendingBytes && m_pendingReceiveBatches.size() > 1) {
            const PendingReceive dropped = m_pendingReceiveBatches.takeFirst();
            m_pendingReceiveBytes -= qMin<quint64>(m_pendingReceiveBytes,
                                                  quint64(dropped.data.size()));
            m_pendingRxDroppedBytes += quint64(dropped.data.size());
        }
        return;
    }
    processReceivedBatch(data, stamps);
}

void MainWindow::processReceivedBatch(const QByteArray &data,
                                      const QVector<SerialReceiveStamp> &stamps)
{
    scheduleCounterLabelUpdate();
    // 对齐 python _drain_received 的积压告警：待处理数据达到 8 MiB 时记录一次诊断
    const qsizetype pending = m_serial.pendingReceivedBytes();
    if (pending >= 8 * 1024 * 1024) {
        Diagnostics::event(QStringLiteral("WARNING"),
                           QStringLiteral("接收队列积压 bytes=%1; mode=%2")
                               .arg(pending)
                               .arg(m_terminalMode ? QStringLiteral("terminal")
                                                   : QStringLiteral("normal")),
                           QStringLiteral("rx.backlog"));
    } else {
        Diagnostics::recover(QStringLiteral("rx.backlog"));
    }
    if (m_terminalMode) {
        // 对齐 python terminal_receive_panel.append_data：先按字节累积，30ms 后再统一解码输出
        m_terminalByteBuf.append(data);
        if (!m_terminalFlushTimer->isActive()) {
            m_terminalFlushTimer->start();
        }
        return;
    }
    const qsizetype bufferBase = m_receiveBuffer.size();
    m_receiveBuffer.append(data);
    // 分段的到达时刻随数据一起进入行缓冲，半行（跨批）也能回溯到自己的时刻
    for (SerialReceiveStamp stamp : stamps) {
        stamp.offset += bufferBase;
        m_receiveBufferStamps.append(stamp);
    }
    QVector<QByteArray> completeLines;
    QVector<qsizetype> lineEnds;
    qsizetype processedBytes = 0;
    const qsizetype bufferSize = m_receiveBuffer.size();
    constexpr qsizetype MaxDisplayLineBytes = 4096;
    const bool hex = m_receiveHexCheck->isChecked();
    for (qsizetype index = 0; index < bufferSize; ++index) {
        const char byte = m_receiveBuffer.at(index);
        const bool delimiter = !hex && (byte == '\r' || byte == '\n');
        if (delimiter && byte == '\r' && index + 1 == bufferSize) {
            break;
        }
        qsizetype lineEnd = index + 1;
        if (delimiter && byte == '\r' && m_receiveBuffer.at(index + 1) == '\n') {
            ++lineEnd;
        }
        if (!delimiter && lineEnd - processedBytes < MaxDisplayLineBytes) {
            continue;
        }
        if (!hex && !delimiter) {
            const int safeLength = EncodingUtils::safeDecodeLength(
                m_receiveBuffer.mid(processedBytes, lineEnd - processedBytes),
                m_encodingCombo->currentText());
            lineEnd = processedBytes + safeLength;
        }
        if (lineEnd > processedBytes) {
            completeLines.append(m_receiveBuffer.mid(processedBytes, lineEnd - processedBytes));
            lineEnds.append(lineEnd);
            processedBytes = lineEnd;
            index = lineEnd - 1;
        }
    }
    // 时间戳必须在移除缓冲数据之前算：它依赖「行尾到段尾」的相对位置
    QVector<qint64> timestamps;
    timestamps.reserve(lineEnds.size());
    int stampCursor = 0;
    for (qsizetype lineEnd : lineEnds) {
        timestamps.append(estimateLineTimestampMs(lineEnd, stampCursor));
    }
    if (processedBytes > 0) {
        removeConsumedReceiveBytes(processedBytes);
    }
    appendReceivedLines(completeLines, timestamps);
    if (!m_receiveBuffer.isEmpty()) {
        // 半行超时必须按“最后一次收到数据”重新计时。旧逻辑只在计时器未启动时启动，
        // 持续高速输出时计时器不重置，会每 100ms 把正在接收的一行强行截成两行，
        // 导致自动保存日志出现断行/续行碎片。
        m_partialReceiveTimer->start(hex ? 50 : 100);
    } else {
        m_partialReceiveTimer->stop();
    }
}

qint64 MainWindow::estimateLineTimestampMs(qsizetype lineEnd, int &cursor)
{
    if (m_receiveBufferStamps.isEmpty() || lineEnd <= 0) {
        return 0;
    }
    // 行尾所在的段：最后一个起点不超过「行尾最后一个字节」的段
    const qsizetype lastByte = lineEnd - 1;
    int index = -1;
    const int begin = qBound(0, cursor, int(m_receiveBufferStamps.size()) - 1);
    for (int i = begin; i < m_receiveBufferStamps.size(); ++i) {
        if (m_receiveBufferStamps.at(i).offset <= lastByte) {
            index = i;
        } else {
            break;
        }
    }
    if (index < 0) {
        return 0;
    }
    cursor = index;
    const SerialReceiveStamp &stamp = m_receiveBufferStamps.at(index);
    // 段尾 = 下一段起点；最后一段的段尾就是缓冲末尾（其到达时刻即 stamp.timestampMs）
    const qsizetype segmentEnd = (index + 1 < m_receiveBufferStamps.size())
        ? m_receiveBufferStamps.at(index + 1).offset
        : m_receiveBuffer.size();
    const qsizetype tailGap = qMax<qsizetype>(0, segmentEnd - lineEnd);
    const qint64 estimated = stamp.timestampMs
        - qRound64(double(tailGap) * stamp.secondsPerByte * 1000.0);
    // 时间戳单调不回退；这里只夹到上一行的值，不加 1ms——
    // 高波特率下一行本来就可能不足 1ms，强行加 1 会让时间轴越跑越快。
    if (estimated <= m_lastRxTimestampMs) {
        return m_lastRxTimestampMs;
    }
    m_lastRxTimestampMs = estimated;
    return estimated;
}

void MainWindow::removeConsumedReceiveBytes(qsizetype consumed)
{
    if (consumed <= 0) {
        return;
    }
    m_receiveBuffer.remove(0, consumed);
    if (m_receiveBufferStamps.isEmpty()) {
        return;
    }
    // 保留仍覆盖新缓冲起点的段，其余丢弃，并把偏移平移到新起点
    int keep = 0;
    for (int i = 0; i < m_receiveBufferStamps.size(); ++i) {
        if (m_receiveBufferStamps.at(i).offset <= consumed) {
            keep = i;
        } else {
            break;
        }
    }
    if (m_receiveBuffer.isEmpty()) {
        m_receiveBufferStamps.clear();
        return;
    }
    m_receiveBufferStamps.remove(0, keep);
    for (SerialReceiveStamp &stamp : m_receiveBufferStamps) {
        stamp.offset = qMax<qsizetype>(0, stamp.offset - consumed);
    }
}

void MainWindow::flushPartialReceive()
{
    if (m_receiveBuffer.isEmpty()) {
        return;
    }
    const qsizetype safeLength = m_receiveHexCheck->isChecked() ? m_receiveBuffer.size()
        : EncodingUtils::safeDecodeLength(m_receiveBuffer, m_encodingCombo->currentText());
    if (safeLength <= 0) {
        return;
    }
    const QByteArray partial = m_receiveBuffer.left(safeLength);
    int stampCursor = 0;
    const qint64 timestampMs = estimateLineTimestampMs(safeLength, stampCursor);
    removeConsumedReceiveBytes(safeLength);
    appendReceivedLines({partial}, {timestampMs});
}

void MainWindow::flushTerminalBuffer()
{
    if (m_terminalByteBuf.isEmpty()) {
        return;
    }
    const QString encoding = m_encodingCombo->currentText();
    if (m_terminalByteBuf.size() > 1000000) {
        const QString text = EncodingUtils::decode(m_terminalByteBuf, encoding);
        m_terminalByteBuf.clear();
        m_receiveView->appendTerminalText(text);
        writeAutoSaveLine(text);
        return;
    }
    // 先按"不完整的多字节序列"切一刀，再按"没写完的转义序列"切一刀，剩下的留给下一批
    int safeLength = EncodingUtils::safeDecodeLength(m_terminalByteBuf, encoding);
    if (safeLength > 0) {
        const int csiStart = EncodingUtils::incompleteCsiStart(m_terminalByteBuf.left(safeLength));
        if (csiStart >= 0) {
            safeLength = csiStart;
        }
    }
    if (safeLength <= 0) {
        return;
    }
    const QString text = EncodingUtils::decode(m_terminalByteBuf.left(safeLength), encoding);
    m_terminalByteBuf.remove(0, safeLength);
    m_receiveView->appendTerminalText(text);
    writeAutoSaveLine(text);
}

void MainWindow::appendReceivedLine(const QByteArray &line)
{
    appendReceivedLines({line});
}

void MainWindow::appendReceivedLines(const QVector<QByteArray> &lines,
                                     const QVector<qint64> &timestamps)
{
    if (lines.isEmpty()) {
        return;
    }
    QVector<DisplayEntry> entries;
    entries.reserve(lines.size());
    for (int index = 0; index < lines.size(); ++index) {
        const QByteArray &rawData = lines.at(index);
        QByteArray body = rawData;
        QString rendered;
        if (m_receiveHexCheck->isChecked()) {
            rendered = EncodingUtils::formatHex(body);
        } else {
            while (body.endsWith('\r') || body.endsWith('\n')) {
                body.chop(1);
            }
            rendered = EncodingUtils::decode(body, m_encodingCombo->currentText());
        }
        DisplayEntry entry;
        entry.body = expandDisplayTabs(rendered);
        entry.rawData = rawData;
        entry.timestamped = true;
        if (index < timestamps.size()) {
            entry.timestampMs = timestamps.at(index);
        }
        entries.append(entry);
    }
    appendDisplayEntries(entries, true);
}

void MainWindow::appendDisplayLine(const QString &body, const QColor &color, bool timestamped,
                                   const QByteArray &rawData, bool remember, qint64 timestampMs)
{
    // 与原版 receive_panel 一致：多行内容按行拆分，每行独立生成时间戳
    QString normalized = body;
    normalized.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    normalized.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    QStringList lines = normalized.split(QLatin1Char('\n'));
    if (lines.size() > 1 && lines.last().isEmpty()) {
        lines.removeLast();
    }

    const bool rememberRaw = remember && !rawData.isNull() && lines.size() == 1;
    QVector<DisplayEntry> entries;
    entries.reserve(lines.size());
    for (const QString &rawLine : lines) {
        DisplayEntry entry;
        entry.body = expandDisplayTabs(rawLine);
        entry.rawData = rememberRaw ? rawData : QByteArray();
        entry.color = color;
        entry.timestamped = timestamped;
        // 多行拆分时保持同一到达时刻（系统消息/回显按当前时间）
        entry.timestampMs = timestampMs;
        entries.append(entry);
    }
    appendDisplayEntries(entries, remember);
}

void MainWindow::appendDisplayEntries(const QVector<DisplayEntry> &entries, bool remember)
{
    if (entries.isEmpty()) {
        return;
    }

    QScrollBar *verticalScrollBar = m_receiveView->verticalScrollBar();
    const bool followOutput = m_autoScroll;
    QTextCursor savedTextCursor;
    QTextDocument *document = m_receiveView->document();
    const int blocksBeforeAppend = document->blockCount();
    const int savedScrollPosition = verticalScrollBar->value();
    int blocksInserted = 0;
    if (!followOutput) {
        savedTextCursor = m_receiveView->textCursor();
    }
    const bool writeAutoLog = remember && !m_rebuildingDisplay
        && m_autoLogWriter != nullptr;
    QByteArray autoSavePayload;
    QTextCursor cursor = m_receiveView->textCursor();
    cursor.movePosition(QTextCursor::End);
    cursor.beginEditBlock();
    for (const DisplayEntry &entry : entries) {
        const QString &line = entry.body;
        const bool showTimestamp = entry.timestamped && m_timestampCheck->isChecked();
        // 有到达时刻就用到达时刻；系统消息/回显没有，回落到当前时间并固化下来，
        // 这样重新解码、切 HEX、改字号都不会让已有行的时间戳漂移。
        // 显示层再做一次单调钳制：重建期间缓冲区里可能残留重建前收到的半行，
        // 补放时它的时刻会比已渲染的行早 1ms，钳住才不会出现时间戳回退。
        qint64 timestampMs = entry.timestampMs > 0 ? entry.timestampMs
                                                   : QDateTime::currentMSecsSinceEpoch();
        if (showTimestamp && timestampMs < m_lastDisplayTimestampMs) {
            timestampMs = m_lastDisplayTimestampMs;
        }
        if (showTimestamp) {
            m_lastDisplayTimestampMs = timestampMs;
        }
        if (remember) {
            DisplayEntry stored = entry;
            stored.timestampMs = timestampMs;
            stored.byteSize = quint64(qMax(entry.rawData.size(), line.toUtf8().size() + 1));
            m_receiveTotalBytes += stored.byteSize;
            m_displayEntries.append(std::move(stored));
        }
        const QString timestamp = QDateTime::fromMSecsSinceEpoch(timestampMs).toString(
            qtTimestampFormat(m_config.value("ts_format", "yyyy-MM-dd hh:mm:ss.xxx").toString()));
        if (!document->isEmpty()) {
            cursor.insertBlock();
            ++blocksInserted;
        }
        if (showTimestamp) {
            QTextCharFormat timestampFormat;
            timestampFormat.setForeground(QColor(timestampColor()));
            // 时间戳不属于正文，不参与关键字着色（对齐 python RX_TEXT_KIND 的用法）
            cursor.insertText(QStringLiteral("[%1] ").arg(timestamp), timestampFormat);
        }
        QTextCharFormat bodyFormat;
        if (entry.color.isValid()) {
            bodyFormat.setForeground(entry.color);
        } else {
            // 只有普通接收正文才参与关键字着色：发送回显（橙色）与系统消息（灰色）
            // 都带 color，对齐 python 不给 echo/system 片段打 RX_TEXT_KIND 的做法。
            RxText::markBody(&bodyFormat, RxText::Plain);
        }
        cursor.insertText(line, bodyFormat);
        if (writeAutoLog) {
            autoSavePayload.append(
                (showTimestamp ? QStringLiteral("[%1] %2").arg(timestamp, line) : line).toUtf8());
            autoSavePayload.append("\r\n");
        }
    }
    cursor.endEditBlock();
    if (!autoSavePayload.isEmpty()) {
        writeAutoSavePayload(autoSavePayload);
    }

    const int blocksAfterAppend = document->blockCount();
    const int qtDroppedBlocks = qMax(0, blocksBeforeAppend + blocksInserted - blocksAfterAppend);
    if (qtDroppedBlocks > 0) {
        const int entriesToRemove = qMin(qtDroppedBlocks, m_displayEntries.size());
        quint64 removedEntryBytes = 0;
        for (int index = 0; index < entriesToRemove; ++index) {
            removedEntryBytes += m_displayEntries.at(index).byteSize;
        }
        if (entriesToRemove > 0) {
            m_displayEntries.remove(0, entriesToRemove);
        }
        m_receiveTotalBytes -= qMin(removedEntryBytes, m_receiveTotalBytes);
    }
    trimReceiveBuffer();
    const int manualDroppedBlocks = qMax(0, blocksAfterAppend - document->blockCount());
    const int totalDroppedBlocks = qtDroppedBlocks + manualDroppedBlocks;
    // 设置光标会同步发出 cursorPositionChanged，若此时立刻重算整篇高亮，
    // 会在 setTextCursor / setExtraSelections 内部重入自身，Qt 内部状态被打穿后会崩。
    // 这里先抑制，改动结束后统一延后刷新一次。
    const bool previousSuppress = m_suppressHighlightRefresh;
    m_suppressHighlightRefresh = true;
    if (followOutput) {
        m_receiveView->setTextCursor(cursor);
        m_receiveView->ensureCursorVisible();
        verticalScrollBar->setValue(verticalScrollBar->maximum());
    } else {
        m_receiveView->setTextCursor(savedTextCursor);
        verticalScrollBar->setValue(qBound(verticalScrollBar->minimum(),
                                           savedScrollPosition - totalDroppedBlocks,
                                           verticalScrollBar->maximum()));
    }
    m_suppressHighlightRefresh = previousSuppress;
    if (!previousSuppress && !m_highlightRefreshPending) {
        // 合并刷新：高流速下每批都排一次会把上万条选区反复重建，直接拖慢渲染
        m_highlightRefreshPending = true;
        QTimer::singleShot(0, this, [this]() {
            m_highlightRefreshPending = false;
            applyAllReceiveHighlights();
        });
    }
}

void MainWindow::rebuildReceiveView()
{
    if (m_receiveView == nullptr) {
        return;
    }
    // 重建期间又切了一次模式：记下来，等本次重建完成后按最新设置再重建一遍
    if (m_rebuildingDisplay) {
        m_rebuildPendingRestart = true;
        return;
    }
    if (m_displayEntries.isEmpty()) {
        return;
    }
    // 15 万行一次性重建（尤其 HEX 展开成 3 倍长度）会占用界面好几秒，
    // 这里按时间预算分片重建；同时只重建最近一段历史，避免整表重排把数据通道堵死。
    // 直接搬移而不是逐条深拷贝：15 万行的 QString/QByteArray 深拷贝本身就要 1 秒以上
    m_rebuildEntries = std::move(m_displayEntries);
    m_displayEntries.clear();
    // 切显示模式只重建最近 8000 行：再多也没有人会去翻，但会把接收队列拖垮导致丢数据
    constexpr int MaxRebuildEntries = 8000;
    if (m_rebuildEntries.size() > MaxRebuildEntries) {
        m_rebuildEntries.remove(0, m_rebuildEntries.size() - MaxRebuildEntries);
    }
    m_rebuildIndex = 0;
    m_rebuildSavedScroll = m_receiveView->verticalScrollBar()->value();
    m_rebuildingDisplay = true;
    m_lastDisplayTimestampMs = 0;
    // 清文档前先把检索结果整体作废：旧的匹配光标属于即将被清空的文档，
    // 留着它们会在重建后补放数据时被 setExtraSelections 读到而崩溃。
    if (m_search != nullptr) {
        m_search->clear();
    }
    m_searchMatches.clear();
    resetSearchNavState();
    updateSearchCountLabel();
    QElapsedTimer clearTimer;
    clearTimer.start();
    const int blocksBeforeClear = m_receiveView->document()->blockCount();
    // 重建期间关掉重绘：否则每片插入都会触发一次整篇布局+重绘，切一次模式要多花几百毫秒
    m_receiveView->setUpdatesEnabled(false);
    m_receiveView->clear();
    m_rebuildClock.start();
    m_rebuildMaxSliceMs = 0;
    if (clearTimer.elapsed() > 30) {
        qInfo("[rebuild] clear %d blocks %lldms",
              blocksBeforeClear, static_cast<long long>(clearTimer.elapsed()));
    }
    m_displayEntries.clear();
    m_receiveTotalBytes = 0;
    processRebuildSlice();
}

void MainWindow::processRebuildSlice()
{
    if (!m_rebuildingDisplay) {
        return;
    }
    constexpr int BudgetMs = 12;
    QElapsedTimer slice;
    slice.start();
    while (m_rebuildIndex < m_rebuildEntries.size() && slice.elapsed() < BudgetMs) {
        const DisplayEntry &entry = m_rebuildEntries.at(m_rebuildIndex);
        QString body = entry.body;
        if (!entry.rawData.isNull()) {
            if (m_receiveHexCheck != nullptr && m_receiveHexCheck->isChecked()) {
                body = EncodingUtils::formatHex(entry.rawData);
            } else {
                QByteArray textData = entry.rawData;
                while (textData.endsWith('\r') || textData.endsWith('\n')) {
                    textData.chop(1);
                }
                body = EncodingUtils::decode(textData, m_encodingCombo->currentText());
            }
        }
        QElapsedTimer oneLine;
        oneLine.start();
        // 时间戳按「当前开关 + 该行确实记下了到达时刻」决定，而不是沿用当初的开关状态：
        // 否则把时间戳打开后，重建出来的历史行仍然没有时间戳（要等新数据把窗口顶出去）。
        const bool timestampOn = m_timestampCheck != nullptr && m_timestampCheck->isChecked();
        const bool showTimestamp = timestampOn && entry.timestampMs > 0;
        appendDisplayLine(body, entry.color, showTimestamp, entry.rawData, true,
                          entry.timestampMs);
        if (oneLine.elapsed() > 60) {
            qInfo("[rebuild] 单行插入 %lldms index=%d bodyLen=%lld",
                  static_cast<long long>(oneLine.elapsed()), m_rebuildIndex,
                  static_cast<long long>(body.size()));
        }
        if (m_rebuildIndex % 2000 == 0) {
            QApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 0);
        }
        ++m_rebuildIndex;
    }
    if (slice.elapsed() > 60) {
        qInfo("[rebuild] 本片 %lldms index=%d/%lld",
              static_cast<long long>(slice.elapsed()), m_rebuildIndex,
              static_cast<long long>(m_rebuildEntries.size()));
    }
    m_rebuildMaxSliceMs = qMax(m_rebuildMaxSliceMs, slice.elapsed());
    if (m_rebuildIndex < m_rebuildEntries.size()) {
        QTimer::singleShot(0, this, &MainWindow::processRebuildSlice);
        return;
    }
    m_rebuildEntries.clear();
    m_rebuildIndex = 0;
    m_rebuildingDisplay = false;
    // 恢复重绘并一次性刷新，避免每片都重排整篇文档
    m_receiveView->setUpdatesEnabled(true);
    m_receiveView->viewport()->update();
    if (m_rebuildClock.isValid() && m_rebuildClock.elapsed() > 100) {
        qInfo("[rebuild] 完成 %lldms 最大片 %lldms", static_cast<long long>(m_rebuildClock.elapsed()),
              static_cast<long long>(m_rebuildMaxSliceMs));
    }
    if (!m_autoScroll) {
        m_receiveView->verticalScrollBar()->setValue(
            qMin(m_rebuildSavedScroll, m_receiveView->verticalScrollBar()->maximum()));
    }
    // 补上重建期间积压的接收数据：分片补放，且一旦又开始了新一轮重建就让给它，
    // 否则会在「重建 ↔ 补放」之间互相重入，队列无限增长。
    processPendingReplay();
}

void MainWindow::processPendingReplay()
{
    if (m_rebuildingDisplay) {
        return;
    }
    constexpr int BudgetMs = 12;
    QElapsedTimer slice;
    slice.start();
    while (!m_pendingReceiveBatches.isEmpty() && slice.elapsed() < BudgetMs) {
        const PendingReceive batch = m_pendingReceiveBatches.takeFirst();
        m_pendingReceiveBytes -= qMin<quint64>(m_pendingReceiveBytes, quint64(batch.data.size()));
        processReceivedBatch(batch.data, batch.stamps);
        if (m_rebuildingDisplay) {
            // 补放过程中又触发了重建：剩下的留给下一轮补放，避免重入
            QTimer::singleShot(0, this, &MainWindow::processPendingReplay);
            return;
        }
    }
    if (!m_pendingReceiveBatches.isEmpty()) {
        QTimer::singleShot(0, this, &MainWindow::processPendingReplay);
        return;
    }
    m_pendingReceiveBytes = 0;
    scheduleSearchRefresh();
    if (m_rebuildPendingRestart) {
        m_rebuildPendingRestart = false;
        rebuildReceiveView();
    }
}

void MainWindow::saveReceiveText()
{
    if (m_receiveTextExporter == nullptr || m_receiveTextExporter->isBusy() || m_saveDialogOpen) {
        return;
    }
    // 文件对话框打开前确定内容：后续接收、清屏、搜索与模式切换都不影响这份快照。
    const QString snapshot = ReceiveTextExport::plainTextFromRaw(
        m_receiveView->document()->toRawText());
    const QString portName = m_portCombo->currentData().toString().isEmpty()
        ? m_portCombo->currentText().trimmed() : m_portCombo->currentData().toString();
    const QString suggested = ReceiveTextExport::suggestedFileName(portName, m_noteEdit->text());
    m_saveDialogOpen = true;
    if (m_saveButton != nullptr) {
        m_saveButton->setEnabled(false);
    }
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("保存接收数据"), suggested,
        QStringLiteral("Text Files (*.txt);;Log Files (*.log);;All Files (*)"));
    m_saveDialogOpen = false;
    if (path.isEmpty()) {
        if (m_saveButton != nullptr) {
            m_saveButton->setEnabled(!m_receiveTextExporter->isBusy());
        }
        return;
    }
    if (!m_receiveTextExporter->start(snapshot, path)) {
        if (m_saveButton != nullptr) {
            m_saveButton->setEnabled(!m_receiveTextExporter->isBusy());
        }
    }
}

void MainWindow::toggleAutoSave(bool enabled)
{
    m_config.setValue("auto_save_enabled", enabled);
    if (enabled && m_serial.isOpen()) {
        startAutoSave();
    } else if (!enabled) {
        stopAutoSave();
        m_logStatusLabel->clear();
        m_logStatusLabel->setToolTip(QString());
        m_logStatusLabel->unsetCursor();
    } else {
        m_logStatusLabel->setText(QStringLiteral("自动保存已启用，等待串口连接"));
    }
}

void MainWindow::startAutoSave()
{
    if (m_autoLogWriter != nullptr || !m_serial.isOpen()) {
        return;
    }
    const QString logDirectory = resolveAutoSaveDir(
        m_config.value("auto_save_dir", "auto-gen/uart-log").toString());
    const QString portName = m_portCombo->currentData().toString().isEmpty()
        ? m_portCombo->currentText().trimmed() : m_portCombo->currentData().toString();
    const QString portPart = sanitizeFileNamePart(portName).isEmpty()
        ? QStringLiteral("COM") : sanitizeFileNamePart(portName);
    const QString notePart = sanitizeFileNamePart(m_noteEdit->text());
    const QString fileName = notePart.isEmpty()
        ? QStringLiteral("%1_%2.txt").arg(portPart, QDateTime::currentDateTime().toString("yyyyMMddHHmmss"))
        : QStringLiteral("%1_%2_%3.txt").arg(
              portPart, notePart, QDateTime::currentDateTime().toString("yyyyMMddHHmmss"));
    m_autoLogPath = QDir(logDirectory).filePath(fileName);
    m_autoLogWriter = new AsyncLogWriter(m_autoLogPath);
    AsyncLogWriter *writer = m_autoLogWriter;
    connect(writer, &AsyncLogWriter::failed, this, [this, writer](const QString &error) {
        if (m_autoLogWriter != writer) {
            return;
        }
        stopAutoSave();
        m_logStatusLabel->setText(QStringLiteral("⚠自动保存失败"));
        m_logStatusLabel->setToolTip(QStringLiteral("⚠自动保存失败: %1").arg(error));
        m_logStatusLabel->unsetCursor();
    });
    m_lastAutoLogPath = m_autoLogPath;
    m_logStatusLabel->setText(QStringLiteral("正在保存到 %1").arg(fileName));
    m_logStatusLabel->setToolTip(m_autoLogPath);
    m_logStatusLabel->setCursor(Qt::PointingHandCursor);
    writer->start();
}

void MainWindow::stopAutoSave()
{
    if (m_autoLogWriter == nullptr) {
        return;
    }
    AsyncLogWriter *writer = m_autoLogWriter;
    m_autoLogWriter = nullptr;
    QString error;
    if (writer->closeAndWait()) {
        error = writer->errorMessage();
        delete writer;
    } else {
        error = QStringLiteral("日志关闭超时，后台仍在写入");
        connect(writer, &QThread::finished, writer, &QObject::deleteLater);
        if (writer->isFinished()) {
            writer->deleteLater();
        }
    }
    m_autoLogPath.clear();
    if (!error.isEmpty()) {
        m_logStatusLabel->setText(QStringLiteral("⚠自动保存失败"));
        m_logStatusLabel->setToolTip(error);
        m_logStatusLabel->unsetCursor();
        return;
    }
    if (m_autoSaveButton->isChecked() && !m_lastAutoLogPath.isEmpty()) {
        m_logStatusLabel->setText(QStringLiteral("已保存日志: %1").arg(QFileInfo(m_lastAutoLogPath).fileName()));
        m_logStatusLabel->setToolTip(m_lastAutoLogPath);
        m_logStatusLabel->setCursor(Qt::PointingHandCursor);
    }
}

void MainWindow::writeAutoSaveLine(const QString &line)
{
    writeAutoSavePayload(line.toUtf8() + "\r\n");
}

void MainWindow::writeAutoSavePayload(const QByteArray &payload)
{
    if (m_autoLogWriter == nullptr) {
        return;
    }
    // 对齐 python _check_auto_log_writer：写入失败即停掉本次会话并在状态栏报错（不改 auto_save_enabled 开关）
    if (!m_autoLogWriter->write(payload)) {
        const QString error = m_autoLogWriter->errorMessage();
        stopAutoSave();
        m_logStatusLabel->setText(QStringLiteral("⚠自动保存失败"));
        m_logStatusLabel->setToolTip(QStringLiteral("⚠自动保存失败: %1").arg(error));
        m_logStatusLabel->unsetCursor();
    }
}

void MainWindow::resetSearchNavState()
{
    m_searchIndex = -1;
    m_searchNavActivated = false;
}

void MainWindow::updateSearchCountLabel()
{
    // 对齐 python _update_search_count_label：正则错误、截断后缀与「搜索中…」都由检索器状态决定
    const int total = m_searchMatches.size();
    if (m_search == nullptr) {
        m_searchCountLabel->setText(QStringLiteral("[-/0]"));
        m_searchCountLabel->setToolTip(QString());
        return;
    }
    if (!m_search->error().isEmpty()) {
        m_searchCountLabel->setText(QStringLiteral("[正则错误]"));
        m_searchCountLabel->setToolTip(m_search->error());
        return;
    }
    const QString suffix = m_search->limited() ? QStringLiteral("+") : QString();
    const QString current = (m_searchNavActivated && m_searchIndex >= 0 && m_searchIndex < total)
        ? QString::number(m_searchIndex + 1)
        : QStringLiteral("-");
    if (m_search->updating() && total == 0) {
        m_searchCountLabel->setText(QStringLiteral("[搜索中…]"));
    } else {
        m_searchCountLabel->setText(
            QStringLiteral("[%1/%2%3]").arg(current).arg(total).arg(suffix));
    }
    if (!suffix.isEmpty()) {
        m_searchCountLabel->setToolTip(QStringLiteral("已达上限，仅保留最近的匹配"));
    } else if (m_search->updating()) {
        m_searchCountLabel->setToolTip(QStringLiteral("正在更新匹配…"));
    } else {
        m_searchCountLabel->setToolTip(QString());
    }
}

void MainWindow::updateSearch()
{
    // 对齐 python _on_search_text_changed：丢弃旧结果，100ms 防抖后重新分片扫描
    if (m_shuttingDown) {
        return;
    }
    if (m_search != nullptr) {
        m_search->clear();
    }
    resetSearchNavState();
    m_searchMatches.clear();
    updateSearchCountLabel();
    applyAllReceiveHighlights();
    m_searchRefreshTimer->start();
}

void MainWindow::scheduleSearchRefresh()
{
    // 重建视图期间文档只有半成品，此时重扫既慢又没意义，等重建结束后统一刷一次
    if (m_rebuildingDisplay) {
        return;
    }
    // 对齐 python _defer_search_refresh：检索栏不可见或查询为空时不动
    if (m_searchBar == nullptr || !m_searchBar->isVisible() || m_search == nullptr
        || m_searchInput->text().trimmed().isEmpty()) {
        return;
    }
    m_search->markDirty();
    if (!m_searchScanTimer->isActive() && !m_searchRefreshTimer->isActive()) {
        m_searchRefreshTimer->start();
    }
}

void MainWindow::updateSearchHighlights()
{
    // 对齐 python _highlight_search：防抖到期后提交查询，检索器自行分片扫描
    m_searchRefreshTimer->stop();
    if (m_search == nullptr || m_shuttingDown) {
        return;
    }
    if (!m_searchBar->isVisible()) {
        m_search->clear();
        return;
    }
    const QString query = m_searchInput->text().trimmed();
    if (query.isEmpty()) {
        m_search->clear();
        return;
    }
    m_search->request(query, m_searchRegexButton->isChecked(),
                      m_searchCaseButton->isChecked(), m_searchWordButton->isChecked(),
                      true);
    applyAllReceiveHighlights();
}

void MainWindow::advanceSearch()
{
    // 对齐 python DocumentSearch._step：每拍只消耗 4ms 预算，再交还事件循环
    if (m_search != nullptr) {
        m_search->step();
    }
}

void MainWindow::updateCursorLineHighlight()
{
    applyAllReceiveHighlights();
}

void MainWindow::applyAllReceiveHighlights()
{
    // 窗口销毁过程中控件可能已拆解，重入刷新会访问已销毁对象
    // 重建视图期间文档是半成品，检索结果光标指向旧文档，此时刷高亮会崩
    // （setExtraSelections 会读已失效的 QTextFormat），必须先跳过。
    if (m_shuttingDown || m_receiveView == nullptr || m_rebuildingDisplay
        || m_suppressHighlightRefresh || m_refreshingHighlights) {
        return;
    }
    m_refreshingHighlights = true;
    struct RefreshGuard {
        bool *flag;
        ~RefreshGuard() { *flag = false; }
    } guard{&m_refreshingHighlights};
    // 匹配位置保留用于导航，只为可见行创建光标；关键字前景色由文档增量高亮器维护。
    QList<QTextEdit::ExtraSelection> selections;
    if (m_search != nullptr) {
        QColor highlight = searchHighlightColor();
        if (!highlight.isValid()) {
            highlight = QColor(QStringLiteral("#FFEB3B"));
        }
        highlight.setAlpha(qBound(0, m_config.value("search_opacity", 128).toInt(), 255));
        selections = m_search->selections(highlight);
    }
    if (m_receiveView->hasFocus()) {
        QTextCursor cursor = m_receiveView->textCursor();
        if (cursor.block().isValid()) {
            QColor color = m_receiveView->palette().color(QPalette::Highlight);
            color.setAlpha(40);
            QTextEdit::ExtraSelection selection;
            selection.format.setBackground(color);
            // python：FullWidthSelection 让高亮铺满整行宽度
            selection.format.setProperty(QTextFormat::FullWidthSelection, true);
            cursor.movePosition(QTextCursor::StartOfBlock);
            cursor.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
            selection.cursor = cursor;
            selections.append(selection);
        }
    }
    m_receiveView->setExtraSelections(selections);
}

void MainWindow::updateSearchColorButton()
{
    if (m_searchColorButton == nullptr) {
        return;
    }
    // 对齐 python _update_search_color_btn：底色带透明度，hover/focus 提亮、pressed 压暗
    QColor background = searchHighlightColor();
    if (!background.isValid()) {
        background = QColor(QStringLiteral("#FFEB3B"));
    }
    background.setAlpha(qBound(0, m_config.value("search_opacity", 128).toInt(), 255));
    QColor focusColor = background.lighter(118);
    focusColor.setAlpha(qMin(background.alpha() + 35, 255));
    QColor pressedColor = background.darker(118);
    pressedColor.setAlpha(qMin(background.alpha() + 20, 255));
    const auto rgba = [](const QColor &color) {
        return QStringLiteral("rgba(%1,%2,%3,%4)")
            .arg(color.red())
            .arg(color.green())
            .arg(color.blue())
            .arg(color.alpha());
    };
    m_searchColorButton->setStyleSheet(QStringLiteral(
        "QPushButton#searchColorButton { background-color: %1; border: 2px solid #000000;"
        " border-radius: 3px; padding: 0; }"
        "QPushButton#searchColorButton:hover { background-color: %2; border: 2px solid #000000; }"
        "QPushButton#searchColorButton:focus { background-color: %2; border: 2px solid #000000; }"
        "QPushButton#searchColorButton:pressed { background-color: %3; border: 2px solid #000000; }")
        .arg(rgba(background), rgba(focusColor), rgba(pressedColor)));
}

QColor MainWindow::searchHighlightColor() const
{
    // 深色主题取 search_color_dark（对齐 python _refresh_search_color）
    return QColor(m_config.value("search_color_dark", "#FFEB3B").toString());
}

void MainWindow::pickSearchColor()
{
    // 对齐 python _on_search_color_pick：ColorPickerDialog（深/浅色块 + 透明度 + 预览）
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("选择高亮颜色"));
    dialog.setMinimumWidth(380);
    auto *layout = new QVBoxLayout(&dialog);

    QString darkColor = m_config.value("search_color_dark", "#FFEB3B").toString();
    QString lightColor = m_config.value("search_color_light", "#FFEB3B").toString();
    int opacity = qBound(0, m_config.value("search_opacity", 128).toInt(), 255);
    const auto percentage = [](int value) { return qRound(value / 255.0 * 100); };

    const auto createSwatchRow = [&](const QString &text, QLabel *&swatch, QLabel *&valueLabel,
                                     QString &color) {
        auto *row = new QHBoxLayout;
        row->addWidget(new QLabel(text, &dialog));
        swatch = new QLabel(&dialog);
        swatch->setFixedSize(28, 28);
        swatch->setCursor(Qt::PointingHandCursor);
        swatch->setStyleSheet(QStringLiteral(
            "background-color:%1; border:1px solid #888; border-radius:4px;").arg(color));
        row->addWidget(swatch);
        valueLabel = new QLabel(color, &dialog);
        row->addWidget(valueLabel);
        row->addStretch();
        layout->addLayout(row);
    };
    QLabel *darkSwatch = nullptr;
    QLabel *lightSwatch = nullptr;
    QLabel *darkValue = nullptr;
    QLabel *lightValue = nullptr;
    createSwatchRow(QStringLiteral("深色主题:"), darkSwatch, darkValue, darkColor);
    createSwatchRow(QStringLiteral("浅色主题:"), lightSwatch, lightValue, lightColor);

    // 透明度滑块（检索高亮模式：python show_opacity=True）
    auto *opacityRow = new QHBoxLayout;
    opacityRow->addWidget(new QLabel(QStringLiteral("透明度:"), &dialog));
    auto *opacitySlider = new QSlider(Qt::Horizontal, &dialog);
    opacitySlider->setRange(0, 255);
    opacitySlider->setValue(opacity);
    opacitySlider->setTickPosition(QSlider::TicksBelow);
    opacitySlider->setTickInterval(32);
    opacityRow->addWidget(opacitySlider, 1);
    auto *opacityLabel = new QLabel(QStringLiteral("%1%").arg(percentage(opacity)), &dialog);
    opacityLabel->setFixedWidth(36);
    opacityLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    opacityRow->addWidget(opacityLabel);
    layout->addLayout(opacityRow);

    auto *previewBox = new QGroupBox(QStringLiteral("预览效果"), &dialog);
    auto *grid = new QGridLayout(previewBox);
    grid->setSpacing(8);
    grid->addWidget(new QLabel(QStringLiteral("深色主题"), previewBox), 0, 0);
    auto *darkPreview = new QLabel(QStringLiteral("Hello"), previewBox);
    darkPreview->setAlignment(Qt::AlignCenter);
    darkPreview->setFixedSize(90, 32);
    grid->addWidget(darkPreview, 0, 1);
    grid->addWidget(new QLabel(QStringLiteral("浅色主题"), previewBox), 1, 0);
    auto *lightPreview = new QLabel(QStringLiteral("Hello"), previewBox);
    lightPreview->setAlignment(Qt::AlignCenter);
    lightPreview->setFixedSize(90, 32);
    grid->addWidget(lightPreview, 1, 1);
    layout->addWidget(previewBox);

    const auto refreshPreview = [&]() {
        QColor darkBackground(darkColor);
        darkBackground.setAlpha(opacity);
        QColor lightBackground(lightColor);
        lightBackground.setAlpha(opacity);
        darkPreview->setStyleSheet(QStringLiteral(
            "color:#d0d0d0; background-color:rgba(%1,%2,%3,%4);"
            " font-weight:bold; border-radius:4px;")
            .arg(darkBackground.red()).arg(darkBackground.green()).arg(darkBackground.blue())
            .arg(darkBackground.alpha()));
        lightPreview->setStyleSheet(QStringLiteral(
            "color:#000000; background-color:rgba(%1,%2,%3,%4);"
            " font-weight:bold; border-radius:4px;")
            .arg(lightBackground.red()).arg(lightBackground.green()).arg(lightBackground.blue())
            .arg(lightBackground.alpha()));
    };
    refreshPreview();

    const auto pickColor = [&](const QString &title, QLabel *swatch, QLabel *valueLabel, QString &color) {
        const QColor picked = QColorDialog::getColor(QColor(color), &dialog, title);
        if (!picked.isValid()) {
            return;
        }
        color = picked.name();
        swatch->setStyleSheet(QStringLiteral(
            "background-color:%1; border:1px solid #888; border-radius:4px;").arg(color));
        valueLabel->setText(color);
        refreshPreview();
    };

    // QLabel 没有 clicked 信号：用事件过滤器等价替换 python 的 mousePressEvent 覆写
    darkSwatch->installEventFilter(new ClickableLabelFilter(darkSwatch, [&]() {
        pickColor(QStringLiteral("选择深色主题颜色"), darkSwatch, darkValue, darkColor);
    }));
    lightSwatch->installEventFilter(new ClickableLabelFilter(lightSwatch, [&]() {
        pickColor(QStringLiteral("选择浅色主题颜色"), lightSwatch, lightValue, lightColor);
    }));
    QObject::connect(opacitySlider, &QSlider::valueChanged, &dialog, [&](int value) {
        opacity = value;
        opacityLabel->setText(QStringLiteral("%1%").arg(percentage(value)));
        refreshPreview();
    });

    layout->addLayout(createDialogButtonRow(&dialog));
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    m_config.setValue("search_color_dark", darkColor);
    m_config.setValue("search_color_light", lightColor);
    m_config.setValue("search_opacity", opacity);
    updateSearchColorButton();
    updateSearchHighlights();
}

void MainWindow::jumpSearchMatch(int direction)
{
    const int total = m_searchMatches.size();
    if (total <= 0) {
        resetSearchNavState();
        updateSearchCountLabel();
        return;
    }
    if (!m_searchNavActivated) {
        // 与原版一致：首次跳转统一定位到最后一条
        m_searchIndex = total - 1;
        m_searchNavActivated = true;
    } else {
        m_searchIndex = (m_searchIndex + direction + total) % total;
    }
    const auto [start, length] = m_searchMatches.at(m_searchIndex);
    QTextCursor cursor = m_receiveView->textCursor();
    cursor.setPosition(start);
    cursor.setPosition(start + length, QTextCursor::KeepAnchor);
    m_receiveView->setTextCursor(cursor);
    m_receiveView->ensureCursorVisible();
    updateSearchCountLabel();
}

void MainWindow::loadSearchHistory()
{
    m_searchHistory.clear();
    QFile file(QDir(m_config.configRoot()).filePath("search-history/history.json"));
    if (file.open(QIODevice::ReadOnly)) {
        const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
        if (document.isArray()) {
            for (const QJsonValue &value : document.array()) {
                const QString item = value.toString().trimmed();
                if (!item.isEmpty() && !m_searchHistory.contains(item)
                    && m_searchHistory.size() < 32) {
                    m_searchHistory.append(item);
                }
            }
        }
    }
    refreshSearchComboItems();
}

void MainWindow::refreshSearchComboItems()
{
    // 对齐 python sync_search_history：只刷新下拉模型候选，不重设编辑框文本、选区与撤销栈。
    if (m_searchCombo == nullptr || m_searchInput == nullptr) {
        return;
    }
    const bool popupVisible = m_searchCombo->view() != nullptr && m_searchCombo->view()->isVisible();
    const QString currentText = m_searchInput->text();
    const int cursor = m_searchInput->cursorPosition();
    const int selectionStart = m_searchInput->selectionStart();
    const int selectionLength = m_searchInput->selectedText().size();
    // 整个模型刷新期间都不把程序性文本变化当成新草稿。
    const bool wasNavigating = m_searchHistoryNavigating;
    m_searchHistoryNavigating = true;
    auto *model = qobject_cast<QStringListModel *>(m_searchCombo->model());
    if (model == nullptr) {
        model = new QStringListModel(m_searchCombo);
        m_searchCombo->setModel(model);
    }
    const QSignalBlocker modelBlocker(model);
    model->setStringList(m_searchHistory);
    if (m_searchCombo->view() != nullptr) {
        m_searchCombo->view()->reset();
    }
    if (popupVisible) {
        if (!m_searchHistory.isEmpty()) {
            m_searchCombo->showPopup();
        } else {
            m_searchCombo->hidePopup();
        }
    }
    // setModel / modelReset 不应改写正在编辑的文本；若 Qt 自动选中了首项，用保留撤销栈的方式还原。
    if (m_searchInput->text() != currentText) {
        replaceLineEditTextPreservingUndo(m_searchInput, currentText);
    }
    m_searchHistoryNavigating = wasNavigating;
    if (selectionStart >= 0) {
        m_searchInput->setSelection(selectionStart, selectionLength);
    } else {
        m_searchInput->setCursorPosition(cursor);
    }
}

bool MainWindow::upsertSearchHistory(const QString &text)
{
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }
    // 与原版 _upsert_search_history 一致：去重后插到最前，最多 32 条
    const QStringList before = m_searchHistory;
    m_searchHistory.removeAll(trimmed);
    m_searchHistory.prepend(trimmed);
    while (m_searchHistory.size() > 32) {
        m_searchHistory.removeLast();
    }
    return m_searchHistory != before;
}

bool MainWindow::saveSearchHistory() const
{
    const QString directory = QDir(m_config.configRoot()).filePath("search-history");
    QDir().mkpath(directory);
    QJsonArray array;
    for (const QString &item : m_searchHistory) {
        array.append(item);
    }
    const QString path = QDir(directory).filePath("history.json");
    SharedData::JsonLock lock;
    if (!lock.lock(path, {})) {
        return false;
    }
    return SharedData::atomicWriteJsonArray(path, array);
}

bool MainWindow::reloadSearchHistoryFromDisk()
{
    if (m_searchHistoryDirty || m_searchHistorySaveTimer->isActive()) {
        return false;
    }
    QFile file(QDir(m_config.configRoot()).filePath("search-history/history.json"));
    if (!file.exists()) {
        return true;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
    if (!document.isArray()) {
        return false;
    }
    QStringList loaded;
    for (const QJsonValue &value : document.array()) {
        if (!value.isString()) {
            return false;
        }
        const QString item = value.toString().trimmed();
        if (!item.isEmpty() && !loaded.contains(item) && loaded.size() < 32) {
            loaded.append(item);
        }
    }
    if (loaded == m_searchHistory) {
        return true;
    }
    m_searchHistory = loaded;
    if (m_searchHistoryIndex >= m_searchHistory.size()) {
        m_searchHistoryIndex = -1;
    }
    refreshSearchComboItems();
    return true;
}

void MainWindow::scheduleSearchHistorySave()
{
    // 对齐 python _on_search_text_changed：输入即记为草稿，500ms 无输入后写入历史，
    // 这样「只是输入过」的关键词也会出现在历史下拉里（不必按回车）
    // 历史导航写入的文本不是新的草稿，不能覆盖导航前保存的草稿。
    if (m_searchHistoryNavigating) {
        return;
    }
    // 对齐 python _on_search_text_changed：手动编辑会离开历史导航，当前文本成为新草稿。
    m_searchHistoryIndex = -1;
    m_searchHistoryNavDraft = m_searchInput->text().trimmed();
    m_searchHistoryDraft = m_searchInput->text().trimmed();
    m_searchHistoryDirty = true;
    m_searchHistorySaveTimer->start();
}

bool MainWindow::flushSearchHistorySave()
{
    if (!m_searchHistoryDirty) {
        return true;
    }
    m_searchHistoryDirty = false;
    if (upsertSearchHistory(m_searchHistoryDraft)) {
        refreshSearchComboItems();
    }
    return saveSearchHistory();
}

void MainWindow::commitSearchHistory()
{
    if (m_shuttingDown) {
        return;
    }
    const QString text = m_searchInput->text().trimmed();
    if (text.isEmpty()) {
        return;
    }
    upsertSearchHistory(text);
    m_searchHistoryIndex = -1;
    m_searchHistoryDraft = text;
    m_searchHistoryNavDraft = text;
    refreshSearchComboItems();
    // 对齐 python _commit_search_history：提交后停掉防抖，避免重复写盘
    m_searchHistoryDirty = false;
    m_searchHistorySaveTimer->stop();
    saveSearchHistory();
}

void MainWindow::clearSearchHistory()
{
    m_searchHistory.clear();
    m_searchHistoryIndex = -1;
    m_searchHistoryDraft.clear();
    m_searchHistoryNavDraft.clear();
    m_searchHistoryDirty = false;
    m_searchHistorySaveTimer->stop();
    m_searchMatches.clear();
    resetSearchNavState();
    updateSearchCountLabel();
    refreshSearchComboItems();
    saveSearchHistory();
    m_searchInput->clear();
}

void MainWindow::navigateSearchHistory(int direction)
{
    // 对齐 python SearchHistoryNavigation：↑ 取更旧记录，↓ 返回较新记录或草稿。
    // 草稿与自动保存草稿分开保存；导航写入时置 m_searchHistoryNavigating，避免被 textChanged 覆盖。
    if (m_searchHistoryIndex == -1) {
        m_searchHistoryNavDraft = m_searchInput->text();
    }
    const bool firstEqualsDraft = !m_searchHistory.isEmpty()
        && m_searchHistory.first() == m_searchHistoryNavDraft;
    const int newIndex = HistoryNavigation::nextIndex(
        m_searchHistory.size(), m_searchHistoryIndex, direction, firstEqualsDraft);
    if (newIndex == m_searchHistoryIndex) {
        return;
    }
    m_searchHistoryIndex = newIndex;
    const QString text = newIndex == -1 ? m_searchHistoryNavDraft
                                        : m_searchHistory.at(newIndex);
    m_searchHistoryNavigating = true;
    replaceLineEditTextPreservingUndo(m_searchInput, text);
    m_searchHistoryNavigating = false;
    updateSearch();
}

void MainWindow::onFindShortcut()
{
    // 对齐 python 版 _on_find_shortcut：有选中文本时直接填充并打开检索栏
    const QString selected = m_receiveView->textCursor().selectedText();
    if (!selected.isEmpty()) {
        m_searchButton->setChecked(true);
        m_searchInput->setText(selected);
        updateSearch();
        m_searchInput->setFocus();
        return;
    }
    m_searchButton->setChecked(!m_searchButton->isChecked());
}

void MainWindow::setSendInputText(const QString &text, int cursorPos)
{
    // 对齐 python _replace_input_text：程序性替换文本时抑制 textChanged 里的 HEX 归一
    m_syncingSendText = true;
    m_sendInput->setPlainText(text);
    QTextCursor cursor = m_sendInput->textCursor();
    if (cursorPos < 0) {
        cursor.movePosition(QTextCursor::End);
    } else {
        cursor.setPosition(qBound(0, cursorPos, text.size()));
    }
    m_sendInput->setTextCursor(cursor);
    m_syncingSendText = false;
}

void MainWindow::onSendHexToggled(bool enabled)
{
    if (m_applyingSendHistory) {
        return;
    }
    resetSendHistoryNavigation();
    // 对齐 python _on_hex_mode_toggled：勾选时把文本转成 HEX，取消时把 HEX 还原成文本
    const QString text = m_sendInput->toPlainText();
    const QString encoding = m_config.value("tx_encoding", "UTF-8").toString();
    if (enabled) {
        if (!text.isEmpty()) {
            const QString normalized = EncodingUtils::normalizeLineEndings(text, currentLineEnding());
            setSendInputText(EncodingUtils::formatHex(EncodingUtils::encode(normalized, encoding)));
        }
    } else if (!text.isEmpty()) {
        setSendInputText(EncodingUtils::decode(hexToBytesLenient(text), encoding));
    }
    updateSendByteCount();
    updateSendCrlfGhost();
}

void MainWindow::onSendTextChanged()
{
    // 对齐 python _on_send_text_changed：用户编辑即离开历史导航（程序性替换期间不重置）。
    if (!m_syncingSendText) {
        resetSendHistoryNavigation();
    }
    // 对齐 python _on_send_text_changed：HEX 模式下实时把输入归一为 "AA BB" 形式
    if (!m_syncingSendText && m_sendInput != nullptr && m_sendHexCheck->isChecked()) {
        const QString raw = m_sendInput->toPlainText();
        const QString normalized = hexFormatPairs(raw);
        if (normalized != raw) {
            setSendInputText(normalized,
                             mapHexCursorPos(raw, normalized, m_sendInput->textCursor().position()));
        }
    }
    updateSendByteCount();
    updateSendCrlfGhost();
}

void MainWindow::syncSendCrlfGhostFont()
{
    if (m_sendCrlfGhost == nullptr) {
        return;
    }
    m_sendCrlfGhost->setFont(m_sendInput->font());
    // 全局 QSS 的控件字号规则会盖掉 setFont，这里把颜色与字体一起钉在发送框正文样式上
    m_sendCrlfGhost->setStyleSheet(
        QStringLiteral("QLabel { color: rgba(170, 170, 170, 0.70); %1}")
            .arg(displayFontCss(m_sendInput->font())));
}

void MainWindow::updateSendCrlfGhost()
{
    // 对齐 python SendPanel._update_crlf_ghost
    if (m_sendCrlfGhost == nullptr) {
        return;
    }
    if (!m_crlfCheck->isChecked()) {
        m_sendCrlfGhost->hide();
        return;
    }
    const QString lineEnding = currentLineEnding();
    if (m_sendHexCheck->isChecked()) {
        QStringList bytes;
        for (const char value : lineEnding.toLatin1()) {
            bytes.append(QStringLiteral("%1")
                             .arg(static_cast<unsigned char>(value), 2, 16, QLatin1Char('0'))
                             .toUpper());
        }
        m_sendCrlfGhost->setText(QStringLiteral(" ") + bytes.join(QLatin1Char(' ')));
    } else {
        m_sendCrlfGhost->setText(
            QString(lineEnding).replace(QLatin1Char('\r'), QStringLiteral("\\r"))
                .replace(QLatin1Char('\n'), QStringLiteral("\\n")));
    }

    QTextCursor cursor = m_sendInput->textCursor();
    cursor.movePosition(QTextCursor::End);
    const QRect endRect = m_sendInput->cursorRect(cursor);
    m_sendCrlfGhost->adjustSize();
    const int ghostWidth = m_sendCrlfGhost->sizeHint().width();
    const int ghostHeight = m_sendCrlfGhost->sizeHint().height();
    const int viewWidth = m_sendInput->viewport()->width();
    const int viewHeight = m_sendInput->viewport()->height();
    // python 用 endRect.y() - 1，实测比正文高 1px；这里与正文行顶对齐（同字体同字号时基线一致）
    int x = endRect.x() + 2;
    int y = endRect.y();
    if (x + ghostWidth > viewWidth - 4) {
        x = qMax(4, viewWidth - ghostWidth - 4);
        y = qMin(viewHeight - ghostHeight - 2, endRect.y() + endRect.height());
    }
    if (y + ghostHeight > viewHeight - 2) {
        y = qMax(2, viewHeight - ghostHeight - 2);
    }
    m_sendCrlfGhost->setGeometry(x, y, ghostWidth, ghostHeight);
    m_sendCrlfGhost->show();
    m_sendCrlfGhost->raise();
}

void MainWindow::recordSendHistory()
{
    const QString text = m_sendInput->toPlainText();
    if (text.isEmpty()) {
        return;
    }
    const QJsonObject entry{
        {"text", text},
        {"hex", m_sendHexCheck->isChecked()},
        {"crlf", m_crlfCheck->isChecked()},
    };
    QJsonArray updated;
    updated.append(entry);
    for (const QJsonValue value : m_sendHistory) {
        const QJsonObject existing = value.toObject();
        if (existing.value("text") == entry.value("text")
            && existing.value("hex") == entry.value("hex")
            && existing.value("crlf") == entry.value("crlf")) {
            continue;
        }
        if (updated.size() >= 32) {
            break;
        }
        updated.append(existing);
    }
    m_sendHistory = updated;
    saveSendHistory();
    resetSendHistoryNavigation();
}

void MainWindow::clearSendHistory()
{
    // 对齐 python SendPanel._on_clear_history：清空历史、输入框与导航草稿；
    // 之后按 ↓ 不会把清空前的旧草稿再写回输入框。
    m_sendHistory = {};
    saveSendHistory();
    m_sendInput->clear();
    resetSendHistoryNavigation();
    updateSendByteCount();
}

void MainWindow::resetSendHistoryNavigation()
{
    m_sendHistoryNavigator.reset();
}

QJsonObject MainWindow::currentSendHistoryEntry() const
{
    QJsonObject entry;
    if (m_sendInput == nullptr) {
        return entry;
    }
    entry.insert(QStringLiteral("text"), m_sendInput->toPlainText());
    entry.insert(QStringLiteral("hex"), m_sendHexCheck != nullptr && m_sendHexCheck->isChecked());
    entry.insert(QStringLiteral("crlf"), m_crlfCheck != nullptr && m_crlfCheck->isChecked());
    return entry;
}

bool MainWindow::cycleSendHistory(bool up)
{
    if (!m_sendHistoryNavigator.active()) {
        return false;
    }
    QJsonObject entry;
    if (m_sendHistoryNavigator.navigate(up ? 1 : -1, currentSendHistoryEntry(), &entry)) {
        applySendHistoryEntry(entry);
    }
    // 有历史或处于导航中时消费按键，避免多行首/末行或单行把光标移出后再触发默认行为。
    return true;
}

void MainWindow::applySendHistoryEntry(const QJsonObject &entry)
{
    if (m_sendInput == nullptr) {
        return;
    }
    // 抑制 HEX 转换、CRLF 触发的导航重置与 HEX 输入归一；用可撤销的选区替换保留撤销栈。
    m_applyingSendHistory = true;
    m_syncingSendText = true;
    replacePlainTextPreservingUndo(m_sendInput, entry.value(QStringLiteral("text")).toString());
    m_syncingSendText = false;
    if (m_sendHexCheck != nullptr) {
        m_sendHexCheck->setChecked(entry.value(QStringLiteral("hex")).toBool(false));
    }
    if (m_crlfCheck != nullptr) {
        m_crlfCheck->setChecked(entry.value(QStringLiteral("crlf")).toBool(false));
    }
    m_applyingSendHistory = false;
    updateSendByteCount();
    updateSendCrlfGhost();
}

void MainWindow::showSendHistory()
{
    // 对齐 python send_panel._show_history_menu：固定宽度菜单 + QScrollArea 行列表 + 每条可删除。
    // 旧实现把行塞进 QMenu::item（QWidgetAction），宽度随内容变化、也没有逐条删除。
    if (m_sendHistory.isEmpty()) {
        return;
    }
    constexpr int MenuMaxWidth = 400;
    constexpr int ScreenMargin = 16;
    constexpr int DeleteButtonSize = 26;
    constexpr int VisibleRows = 16;
    constexpr int RowMinExtraHeight = 12;
    constexpr int TagMinSize = 14;
    constexpr int ScrollInset = 8;
    constexpr int RowPaddingX = 8;
    constexpr int RowPaddingY = 2;
    constexpr int RowSpacing = 6;
    constexpr int TagSpacing = 4;

    QScreen *screen = QGuiApplication::screenAt(
        m_historyButton->mapToGlobal(m_historyButton->rect().center()));
    if (screen == nullptr) {
        screen = QGuiApplication::primaryScreen();
    }
    const QRect available = screen != nullptr ? screen->availableGeometry() : QRect();
    const int menuWidth = available.isValid()
        ? qMin(MenuMaxWidth, available.width() - ScreenMargin) : MenuMaxWidth;
    const int maxHeight = available.isValid() ? available.height() - 32 : 600;

    const QFont historyFont = m_sendInput->font();
    const QFontMetrics metrics(historyFont);
    const int tagIconSide = qMax(TagMinSize, metrics.height());
    const QString fontCss = displayFontCss(historyFont);

    auto *menu = new HistoryAnchorMenu(m_historyButton, this);
    menu->setObjectName("sendHistoryMenu");
    menu->setWindowFlags(menu->windowFlags() | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint);
    menu->setAttribute(Qt::WA_TranslucentBackground);
    menu->setAttribute(Qt::WA_DeleteOnClose);

    auto *scroll = new QScrollArea(menu);
    scroll->setObjectName("sendHistoryScroll");
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    auto *rowsWidget = new QWidget;
    rowsWidget->setObjectName("sendHistoryRows");
    auto *rowsLayout = new QVBoxLayout(rowsWidget);
    rowsLayout->setContentsMargins(0, 0, 0, 0);
    rowsLayout->setSpacing(0);
    scroll->setWidget(rowsWidget);

    // 行列表要跨 lambda 共享（删除后行数变化），用 shared_ptr 持有
    auto rows = std::make_shared<QVector<QPushButton *>>();
    const auto visibleHeight = [rows, maxHeight]() {
        int total = 0;
        for (int index = 0; index < rows->size() && index < VisibleRows; ++index) {
            total += qMax(rows->at(index)->minimumHeight(), rows->at(index)->sizeHint().height());
        }
        return qMin(maxHeight, total);
    };

    for (const QJsonValue &value : m_sendHistory) {
        const QJsonObject entry = value.toObject();
        const QString text = entry.value("text").toString();
        const bool hexOn = entry.value("hex").toBool(false);
        const bool crlfOn = entry.value("crlf").toBool(false);
        QString display = text;
        display.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
        display.replace(QLatin1Char('\r'), QLatin1Char('\n'));
        display.replace(QLatin1Char('\n'), EchoNewlineIcon);
        QStringList tags;
        if (hexOn) {
            tags.append(QStringLiteral(":/icons/hex-mode.png"));
        }
        if (crlfOn) {
            tags.append(QStringLiteral(":/icons/crlf.png"));
        }
        const int tagsWidth = tags.isEmpty()
            ? 0
            : tags.size() * tagIconSide + qMax(0, tags.size() - 1) * TagSpacing + 6;

        // 用 QPushButton 作行容器：原生 :hover 伪态最稳
        auto *row = new QPushButton(rowsWidget);
        row->setFlat(true);
        row->setCursor(Qt::PointingHandCursor);
        row->setObjectName("historyRow");
        row->setMinimumHeight(metrics.height() + RowMinExtraHeight);
        // 行样式表只能写 ID 选择器：裸 QPushButton 规则会传播到子控件，把 26px 的删除按钮
        // 撑到行高（图标比同行文字低 4px，即「后面的图标对不齐」）。min-height 要减掉 QSS
        // margin(2px*2)：QSS 的 min-height 算的是内容高、margin 另算，这样行高才等于
        // python 的 fm.height() + SEND_HISTORY_ROW_MIN_EXTRA_HEIGHT。
        row->setStyleSheet(QStringLiteral(
            "QPushButton#historyRow { border: none; border-radius: 4px; margin: 2px 3px;"
            " text-align: left; padding: 0px; background: transparent; min-height: %1px; }"
            "QPushButton#historyRow:hover { background: rgba(128,128,128,0.15); }")
            .arg(metrics.height() + RowMinExtraHeight - 4));
        auto *rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(RowPaddingX, RowPaddingY, RowPaddingX, RowPaddingY);
        rowLayout->setSpacing(RowSpacing);

        const int labelWidth = menuWidth - 8 - 14 - 16 - 6 - DeleteButtonSize - tagsWidth;
        QString shown = display;
        if (metrics.horizontalAdvance(display) > labelWidth) {
            QString elided = metrics.elidedText(
                display, Qt::ElideRight, labelWidth - metrics.horizontalAdvance(QStringLiteral("...")));
            if (elided.endsWith(QChar(0x2026))) {
                elided.chop(1);
            }
            shown = elided + QStringLiteral("...");
        }
        auto *textLabel = new QLabel(row);
        textLabel->setTextFormat(Qt::RichText);
        // 换行符图标单独染红（对齐 python FIXED_COLORS["history_newline"]）
        textLabel->setText(shown.toHtmlEscaped().replace(
            EchoNewlineIcon,
            QStringLiteral("<span style=\"color: #F00000;\">%1</span>").arg(EchoNewlineIcon)));
        textLabel->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        textLabel->setWordWrap(false);
        textLabel->setFixedWidth(labelWidth);
        textLabel->setStyleSheet(QStringLiteral("QLabel { %1 }").arg(fontCss));
        rowLayout->addWidget(textLabel);

        if (!tags.isEmpty()) {
            auto *tagWidget = new QWidget(row);
            tagWidget->setFixedWidth(tagsWidth - 6);
            tagWidget->setAttribute(Qt::WA_TransparentForMouseEvents, true);
            auto *tagLayout = new QHBoxLayout(tagWidget);
            tagLayout->setContentsMargins(0, 0, 0, 0);
            tagLayout->setSpacing(TagSpacing);
            for (const QString &tag : tags) {
                auto *tagLabel = new QLabel(tagWidget);
                tagLabel->setFixedSize(tagIconSide, tagIconSide);
                tagLabel->setAttribute(Qt::WA_TransparentForMouseEvents, true);
                tagLabel->setPixmap(QIcon(tag).pixmap(tagIconSide, tagIconSide));
                tagLayout->addWidget(tagLabel);
            }
            rowLayout->addWidget(tagWidget);
        }

        auto *deleteButton = new QPushButton(row);
        deleteButton->setObjectName("emojiButton");
        deleteButton->setFixedSize(DeleteButtonSize, DeleteButtonSize);
        deleteButton->setIcon(QIcon(QStringLiteral(":/icons/row-delete.png")));
        deleteButton->setIconSize(QSize(qMax(12, DeleteButtonSize - 8), qMax(12, DeleteButtonSize - 8)));
        deleteButton->setToolTip(QStringLiteral("删除此条发送历史"));
        rowLayout->addWidget(deleteButton);

        connect(row, &QPushButton::clicked, this, [this, entry, menu]() {
            // 对齐 python _on_menu_history_selected：先重置导航，再应用条目（保留撤销栈）。
            resetSendHistoryNavigation();
            applySendHistoryEntry(entry);
            menu->close();
        });
        connect(deleteButton, &QPushButton::clicked, this,
                [this, entry, row, menu, scroll, rowsLayout, rows, visibleHeight]() {
            if (!removeSendHistoryEntry(entry)) {
                return;
            }
            rows->removeOne(row);
            rowsLayout->removeWidget(row);
            row->hide();
            row->deleteLater();
            if (rows->isEmpty()) {
                menu->close();
                return;
            }
            // 行数变少后菜单要跟着变矮，并重新贴回按钮上方
            const int extraHeight = menu->height() - scroll->height();
            scroll->setFixedHeight(visibleHeight());
            menu->resize(menu->width(), scroll->height() + extraHeight);
            QScreen *anchorScreen = QGuiApplication::screenAt(
                m_historyButton->mapToGlobal(m_historyButton->rect().center()));
            if (anchorScreen == nullptr) {
                anchorScreen = QGuiApplication::primaryScreen();
            }
            const QRect anchorAvailable =
                anchorScreen != nullptr ? anchorScreen->availableGeometry() : QRect();
            const int top = m_historyButton->mapToGlobal(m_historyButton->rect().topLeft()).y()
                - menu->height();
            menu->move(menu->x(), anchorAvailable.isValid() ? qMax(anchorAvailable.top(), top) : top);
        });

        rowsLayout->addWidget(row);
        rows->append(row);
    }

    scroll->setFixedWidth(menuWidth - ScrollInset);
    scroll->setFixedHeight(visibleHeight());
    auto *action = new QWidgetAction(menu);
    action->setDefaultWidget(scroll);
    menu->addAction(action);
    menu->setFixedWidth(menuWidth);
    const QPoint anchorTopLeft = m_historyButton->mapToGlobal(m_historyButton->rect().topLeft());
    const QPoint anchorCenter = m_historyButton->mapToGlobal(m_historyButton->rect().center());
    menu->popup(QPoint(anchorCenter.x() - menuWidth / 2, anchorTopLeft.y()));
}

bool MainWindow::removeSendHistoryEntry(const QJsonObject &entry)
{
    for (int index = 0; index < m_sendHistory.size(); ++index) {
        if (m_sendHistory.at(index).toObject() == entry) {
            m_sendHistory.removeAt(index);
            resetSendHistoryNavigation();
            saveSendHistory();
            return true;
        }
    }
    return false;
}

void MainWindow::saveSendHistory() const
{
    const QString directory = QDir(m_config.configRoot()).filePath("tx-history");
    QDir().mkpath(directory);
    const QString path = QDir(directory).filePath("history.json");
    SharedData::JsonLock lock;
    if (!lock.lock(path, {})) {
        return;
    }
    SharedData::atomicWriteJsonArray(path, m_sendHistory);
}

bool MainWindow::reloadSendHistoryFromDisk()
{
    QFile file(QDir(m_config.configRoot()).filePath("tx-history/history.json"));
    if (!file.exists()) {
        return true;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
    if (!document.isArray()) {
        return false;
    }
    const QJsonArray loaded = document.array();
    if (loaded == m_sendHistory) {
        return true;
    }
    m_sendHistory = loaded;
    // 候选更新时不改正在编辑的草稿；仅丢弃旧的导航位置，避免索引指向另一条记录。
    resetSendHistoryNavigation();
    return true;
}

void MainWindow::setupSharedDataSync()
{
    const QString root = m_config.configRoot();
    m_sharedWatcher = new SharedData::SharedDataWatcher(this);
    m_sharedWatcher->addDirectory(QDir(root).filePath("cmd"), [this]() {
        return m_commandPanel != nullptr && m_commandPanel->syncFromDisk();
    });
    m_sharedWatcher->addDirectory(QDir(root).filePath("search-history"), [this]() {
        return reloadSearchHistoryFromDisk();
    });
    m_sharedWatcher->addDirectory(QDir(root).filePath("tx-history"), [this]() {
        return reloadSendHistoryFromDisk();
    });
    m_sharedWatcher->addDirectory(QDir(root).filePath("uart-history"), [this]() {
        if (m_closing) {
            return false;
        }
        return refreshUartHistoryFromDisk();
    });
    m_sharedWatcher->addDirectory(QDir(root).filePath("color-text"), [this]() {
        if (m_closing) {
            return false;
        }
        // 其他窗口已保存关键字配置：刷新接收区高亮；编辑窗未改动时同步其已保存基线。
        applyKeywordHighlight();
        if (m_keywordDialog != nullptr) {
            m_keywordDialog->refreshSavedGroups(loadKeywordGroups());
        }
        return true;
    });
    m_sharedWatcher->addDirectory(root, [this]() {
        if (m_closing || m_config.hasPendingChanges()) {
            return false;
        }
        m_config.discardPendingChanges();
        applyKeywordHighlight();
        return true;
    });
    m_sharedWatcher->start();
}

void MainWindow::openPythonScriptDialog()
{
    if (m_pythonScriptDialog == nullptr) {
        m_pythonScriptDialog = new PythonScriptDialog(&m_config, [this]() -> QString {
            if (m_xmodemSession->isBusy()) {
                return QStringLiteral("请先结束 BOOT/XMODEM 操作");
            }
            if (m_hasPendingConfig || m_reconfigInProgress || m_closing) {
                return QStringLiteral("串口正在切换，请稍候再运行 Python 脚本");
            }
            // Keep an already-open debug port receiving. Python opens its own ports;
            // Windows rejects a second open of the same COM port.
            return {};
        }, this);
    }
    m_pythonScriptDialog->show();
    m_pythonScriptDialog->raise();
    m_pythonScriptDialog->activateWindow();
}

void MainWindow::showXmodemDialog()
{
    if (!m_xmodemSession->isBusy()) {
        m_xmodemDialog->resetProgress();
    }
    m_xmodemDialog->show();
    m_xmodemDialog->raise();
    m_xmodemDialog->activateWindow();
}

void MainWindow::startXmodemBurn(const QString &filePath, quint32 startAddress, quint32 eraseLength,
                                 bool useAicFastBaud, qint32 aicFastBaudRate)
{
    if (m_xmodemSession->isBusy()) {
        return;
    }
    if (!m_serial.isOpen()) {
        flashPortButton();
        return;
    }
    m_xmodemDialog->setBusy(true);
    m_xmodemDialog->resetProgress();
    appendXmodemLog(QStringLiteral("[XMODEM] 准备烧录: %1").arg(QFileInfo(filePath).fileName()));
    m_sendButton->setEnabled(false);
    m_commandPanel->setEnabled(false);
    m_openButton->setEnabled(false);
    // 固定使用 1024 字节块（XMODEM-1K）
    if (!m_xmodemSession->startBurn(filePath, startAddress, eraseLength, 1024,
                                    useAicFastBaud, aicFastBaudRate)) {
        m_xmodemDialog->setBusy(false);
        m_sendButton->setEnabled(true);
        m_commandPanel->setEnabled(true);
        m_openButton->setEnabled(true);
        appendXmodemLog(QStringLiteral("[XMODEM] 无法启动烧录"));
    }
}

void MainWindow::startXmodemTransfer(const QString &filePath, quint32 startAddress)
{
    // 设备已经在 XMODEM 接收态（用户自己进了 BOOT 并发了 x 地址 长度）：
    // 只传文件，不再触发 BOOT / 再发地址命令，否则会把设备的接收会话冲掉。
    // 传完必须发运行命令 g <地址>，否则设备停在 Boot > 不会运行新固件。
    if (m_xmodemSession->isBusy()) {
        return;
    }
    if (!m_serial.isOpen()) {
        flashPortButton();
        return;
    }
    m_xmodemDialog->setBusy(true);
    m_xmodemDialog->resetProgress();
    appendXmodemLog(QStringLiteral("[XMODEM] 直接传输文件: %1（完成后发送 g %2）")
                        .arg(QFileInfo(filePath).fileName())
                        .arg(QString::number(startAddress, 16).toUpper()));
    m_sendButton->setEnabled(false);
    m_commandPanel->setEnabled(false);
    m_openButton->setEnabled(false);
    const QByteArray runCommand =
        QByteArray("g ") + QByteArray::number(startAddress, 16).toUpper();
    if (!m_xmodemSession->startTransferOnly(filePath, 1024, runCommand)) {
        m_xmodemDialog->setBusy(false);
        m_sendButton->setEnabled(true);
        m_commandPanel->setEnabled(true);
        m_openButton->setEnabled(true);
        appendXmodemLog(QStringLiteral("[XMODEM] 无法启动传输"));
    }
}

void MainWindow::startFlashRead(const QString &filePath, quint32 startAddress, quint64 byteLength,
                                bool useAicFastBaud, qint32 aicFastBaudRate)
{
    if (m_xmodemSession->isBusy()) {
        return;
    }
    if (!m_serial.isOpen()) {
        QMessageBox::warning(m_xmodemDialog, QStringLiteral("Flash 导出"),
                             QStringLiteral("请先打开串口，再导出整片 Flash。"));
        flashPortButton();
        return;
    }
    m_xmodemDialog->setBusy(true);
    m_xmodemDialog->resetProgress();
    m_xmodemDialog->setProgress(0, 0, static_cast<qint64>(byteLength));
    m_sendButton->setEnabled(false);
    m_commandPanel->setEnabled(false);
    m_openButton->setEnabled(false);
    appendXmodemLog(QStringLiteral("[Flash] 准备导出 %1 字节，输出：%2")
                        .arg(byteLength)
                        .arg(QDir::toNativeSeparators(filePath)));
    if (!m_xmodemSession->startFlashRead(filePath, startAddress, byteLength,
                                         useAicFastBaud, aicFastBaudRate)) {
        m_xmodemDialog->setBusy(false);
        m_sendButton->setEnabled(true);
        m_commandPanel->setEnabled(true);
        m_openButton->setEnabled(true);
        appendXmodemLog(QStringLiteral("[Flash] 无法启动导出（串口未打开或当前正忙）"));
        QMessageBox::warning(m_xmodemDialog, QStringLiteral("Flash 导出"),
                             QStringLiteral("无法启动 Flash 导出，请确认串口已打开且没有其他操作。"));
    }
}

void MainWindow::startXmodemBoot()
{
    if (m_xmodemSession->isBusy()) {
        return;
    }
    if (!m_serial.isOpen()) {
        flashPortButton();
        return;
    }
    m_xmodemDialog->setBusy(true);
    appendXmodemLog(QStringLiteral("[XMODEM] 准备触发 BOOT"));
    m_sendButton->setEnabled(false);
    m_commandPanel->setEnabled(false);
    m_openButton->setEnabled(false);
    if (!m_xmodemSession->startBoot()) {
        m_xmodemDialog->setBusy(false);
        m_sendButton->setEnabled(true);
        m_commandPanel->setEnabled(true);
        m_openButton->setEnabled(true);
        appendXmodemLog(QStringLiteral("[XMODEM] 无法启动 BOOT"));
    }
}

void MainWindow::stopXmodem()
{
    m_xmodemSession->stop();
}

void MainWindow::finishXmodem(bool ok, const QString &message)
{
    m_xmodemDialog->setBusy(false);
    m_sendButton->setEnabled(true);
    m_commandPanel->setEnabled(true);
    m_openButton->setEnabled(true);
    if (ok) {
        m_xmodemDialog->setProgress(100, 0, 0);
        appendXmodemLog(QStringLiteral("[XMODEM] 烧录成功: %1").arg(message));
        // 烧录成功后自动关闭配置窗口；hide 保证一定隐藏，close 走完整关闭流程
        m_xmodemDialog->hide();
        m_xmodemDialog->close();
    } else {
        appendXmodemLog(QStringLiteral("[XMODEM] 烧录失败: %1").arg(message));
    }
}

void MainWindow::finishBoot(bool ok, const QString &message)
{
    m_xmodemDialog->setBusy(false);
    m_sendButton->setEnabled(true);
    m_commandPanel->setEnabled(true);
    m_openButton->setEnabled(true);
    appendXmodemLog(QStringLiteral("[XMODEM] %1").arg(message));
}

void MainWindow::finishFlashRead(bool ok, const QString &message, const QString &filePath)
{
    m_xmodemDialog->setBusy(false);
    m_sendButton->setEnabled(true);
    m_commandPanel->setEnabled(true);
    m_openButton->setEnabled(true);
    const QString nativePath = QDir::toNativeSeparators(filePath);
    if (ok) {
        QByteArray digest;
        QFile exported(filePath);
        if (exported.open(QIODevice::ReadOnly)) {
            QCryptographicHash hash(QCryptographicHash::Sha256);
            if (hash.addData(&exported)) {
                digest = hash.result().toHex();
            }
        }
        const QString digestText = digest.isEmpty()
            ? QStringLiteral("（无法重新读取文件计算 SHA-256）")
            : QString::fromLatin1(digest);
        appendXmodemLog(QStringLiteral("[Flash] %1：%2；SHA-256: %3")
                            .arg(message, nativePath, digestText));
        QMessageBox completed(m_xmodemDialog);
        completed.setIcon(QMessageBox::Information);
        completed.setWindowTitle(QStringLiteral("Flash 导出完成"));
        completed.setText(message);
        completed.setInformativeText(QStringLiteral("文件：%1\nSHA-256：%2").arg(nativePath, digestText));
        completed.setTextInteractionFlags(Qt::TextSelectableByMouse);
        QPushButton *openFolder = completed.addButton(QStringLiteral("打开所在目录"),
                                                       QMessageBox::ActionRole);
        completed.addButton(QStringLiteral("确定"), QMessageBox::AcceptRole);
        completed.exec();
        if (completed.clickedButton() == openFolder) {
            QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(filePath).absolutePath()));
        }
    } else {
        appendXmodemLog(QStringLiteral("[Flash] 导出失败：%1").arg(message));
        if (!message.contains(QStringLiteral("用户终止"))) {
            QMessageBox::warning(m_xmodemDialog, QStringLiteral("Flash 导出失败"), message);
        }
    }
}

QString MainWindow::currentLineEnding() const
{
    return m_config.value("tx_line_ending", "\r\n").toString();
}

bool MainWindow::confirmCloseEdits()
{
    if (m_confirmingClose) {
        return false;
    }
    m_confirmingClose = true;
    bool accepted = false;
    bool searchHistoryFailed = false;
    // 确认框会运行嵌套事件循环：先暂停自动重试，再显式提交，避免重试与确认并发。
    m_config.setPersistencePaused(true);
    if (m_commandPanel != nullptr) {
        m_commandPanel->setPersistencePaused(true);
    }
    QStringList unsaved;
    if (m_noteSaveTimer != nullptr) {
        m_noteSaveTimer->stop();
    }
    if (!flushPendingPortNote()) {
        unsaved.append(QStringLiteral("串口历史"));
    }
    if (m_splitterSaveTimer != nullptr && m_splitterSaveTimer->isActive()) {
        m_splitterSaveTimer->stop();
        saveSplitterRatio();
    }
    if (m_searchHistoryDirty) {
        if (m_searchHistorySaveTimer != nullptr) {
            m_searchHistorySaveTimer->stop();
        }
        if (!flushSearchHistorySave()) {
            searchHistoryFailed = true;
            unsaved.append(QStringLiteral("检索历史"));
        }
    }
    if (!m_skipSaveOnClose) {
        m_config.setValue(QStringLiteral("window_width"), width());
        m_config.setValue(QStringLiteral("window_height"), height());
    }
    if (!m_config.flushPending(15)) {
        unsaved.append(QStringLiteral("应用设置"));
    }
    if (m_commandPanel != nullptr && !m_commandPanel->flushPending()) {
        unsaved.append(QStringLiteral("扩展命令"));
    }
    if (unsaved.isEmpty()) {
        accepted = true;
    } else {
        QMessageBox box(this);
        box.setIcon(QMessageBox::Warning);
        box.setWindowTitle(QStringLiteral("保存失败"));
        box.setText(QStringLiteral("%1未能保存。要放弃未保存的修改并关闭窗口吗？")
                        .arg(unsaved.join(QStringLiteral("、"))));
        QPushButton *discard = box.addButton(QStringLiteral("放弃"),
                                             QMessageBox::DestructiveRole);
        QPushButton *cancel = box.addButton(QStringLiteral("取消"),
                                            QMessageBox::RejectRole);
        box.setDefaultButton(cancel);
        box.setEscapeButton(cancel);
        box.exec();
        accepted = box.clickedButton() == discard;
    }
    m_confirmingClose = false;
    if (!accepted) {
        // 取消关闭：保留当前连接与定时发送，恢复自动重试。
        m_config.setPersistencePaused(false);
        if (m_commandPanel != nullptr) {
            m_commandPanel->setPersistencePaused(false);
        }
        if (m_hasPendingPortNote && m_noteSaveTimer != nullptr) {
            m_noteSaveTimer->start(250);
        }
        if (searchHistoryFailed) {
            m_searchHistoryDirty = true;
            if (m_searchHistorySaveTimer != nullptr) {
                m_searchHistorySaveTimer->start();
            }
        }
    }
    return accepted;
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (m_pythonScriptDialog && m_pythonScriptDialog->isRunning()) {
        m_pythonScriptDialog->raise();
        m_pythonScriptDialog->activateWindow();
        event->ignore();
        return;
    }
    if (m_xmodemSession->isBusy()) {
        appendXmodemLog(QStringLiteral("[XMODEM] 请先停止或等待当前操作完成，再关闭窗口"));
        event->ignore();
        return;
    }
    // 关闭窗口时等待正在进行的接收快照写入完成，避免快照写到一半被析构。
    if (m_receiveTextExporter != nullptr && m_receiveTextExporter->isBusy()) {
        m_receiveTextExporter->waitForFinished();
    }
    const bool firstCloseRequest = !m_closing;
    if (firstCloseRequest && !m_restartAfterReset && !m_skipSaveOnClose) {
        if (!confirmCloseEdits()) {
            event->ignore();
            return;
        }
    }
    if (m_asyncOpenPending) {
        m_asyncOpenPending = false;
        m_serial.cancelPendingOpen();
    }
    stopAutoSave();
    stopAutoReconnect();
    // 恢复默认设置时先结束串口与日志写入，再删除目录并重启（对齐 python _on_reset_defaults）
    if (!m_serial.close()) {
        m_closing = true;
        m_pendingClose = true;
        if (m_lifecycleTimer == nullptr) {
            m_lifecycleTimer = new QTimer(this);
            m_lifecycleTimer->setInterval(100);
            connect(m_lifecycleTimer, &QTimer::timeout, this,
                    &MainWindow::finishLifecycleTransition);
        }
        m_lifecycleTimer->start();
        if (m_connectionLabel != nullptr) {
            m_connectionLabel->setText(QStringLiteral("⚠正在等待串口线程结束…"));
        }
        event->ignore();
        return;
    }
    if (m_restartAfterReset) {
        Diagnostics::shutdown();
        const QString configRoot = m_config.configRoot();
        if (!QDir(configRoot).removeRecursively()) {
            // 删不掉就不再重启，恢复默认标记以免 closeEvent 再次跳保存
            m_skipSaveOnClose = false;
            m_restartAfterReset = false;
            Diagnostics::initialize(QDir(configRoot).filePath(QStringLiteral("diagnostics")));
            Diagnostics::event(QStringLiteral("ERROR"),
                               QStringLiteral("恢复默认失败: 无法删除 %1").arg(configRoot));
            QMessageBox::warning(this, QStringLiteral("恢复默认失败"), configRoot);
            event->ignore();
            return;
        }
        QProcess::startDetached(QCoreApplication::applicationFilePath(),
                                QCoreApplication::arguments().mid(1));
        QMainWindow::closeEvent(event);
        return;
    }
    // 恢复默认设置时跳过保存，避免重建配置目录覆写已删除的配置
    if (!m_skipSaveOnClose) {
        m_config.setValue("window_width", width());
        m_config.setValue("window_height", height());
    }
    QMainWindow::closeEvent(event);
}

void MainWindow::finishLifecycleTransition()
{
    if (m_serial.isOpen()) {
        return;
    }
    if (m_lifecycleTimer != nullptr) {
        m_lifecycleTimer->stop();
    }
    if (m_pendingClose) {
        m_pendingClose = false;
        close();
        return;
    }
    if (m_hasPendingConfig) {
        // 热重配期间关闭串口失败：线程已退出，重试一次完整重配
        m_hasPendingConfig = false;
        doReconfigure();
    }
}

MainWindow::~MainWindow()
{
    if (m_portScanPool != nullptr) {
        m_portScanPool->waitForDone(5000);
    }
    // 窗口销毁期间停止检索调度：搜索框清空/控件隐藏会同步触发 updateSearch，
    // 而那时接收区可能已在拆解，重入刷新会访问已销毁的控件。
    m_shuttingDown = true;
    if (m_receiveTextExporter != nullptr) {
        m_receiveTextExporter->waitForFinished();
    }
    if (m_searchRefreshTimer != nullptr) {
        m_searchRefreshTimer->stop();
    }
    if (m_searchScanTimer != nullptr) {
        m_searchScanTimer->stop();
    }
    if (m_lifecycleTimer != nullptr) {
        m_lifecycleTimer->stop();
    }
}

void MainWindow::clearEditorFocus(const QPoint *globalClickPos)
{
    QWidget *editor = focusWidget();
    if (editor == nullptr) {
        return;
    }
    const bool textEditor = qobject_cast<QLineEdit *>(editor) != nullptr
        || qobject_cast<QPlainTextEdit *>(editor) != nullptr
        || qobject_cast<QTextEdit *>(editor) != nullptr
        || qobject_cast<QAbstractSpinBox *>(editor) != nullptr
        || (qobject_cast<QComboBox *>(editor) != nullptr
            && static_cast<QComboBox *>(editor)->isEditable());
    if (!textEditor) {
        return;
    }
    // 点在输入控件自身范围内（如边框）不能清焦点，即使事件冒泡到了窗口。
    if (globalClickPos != nullptr && editor->rect().contains(editor->mapFromGlobal(*globalClickPos))) {
        return;
    }
    editor->clearFocus();
    // 接收区的当前行高亮取决于 hasFocus()；失焦后立即重算，检索匹配保持不动。
    applyAllReceiveHighlights();
}

bool MainWindow::eventFilter(QObject *watched, QEvent *event)
{
    if ((watched == this || watched == m_titleBar) && event->type() == QEvent::MouseButtonPress) {
        const auto *mouseEvent = static_cast<QMouseEvent *>(event);
        if (mouseEvent->button() == Qt::LeftButton) {
            const QPoint clickPosition = mouseEvent->globalPosition().toPoint();
            clearEditorFocus(&clickPosition);
        }
    }
    if (watched == this && event->type() == QEvent::WindowDeactivate
        && QApplication::activePopupWidget() == nullptr) {
        clearEditorFocus(nullptr);
    }
    if (watched == m_receiveView
        && (event->type() == QEvent::FocusIn || event->type() == QEvent::FocusOut)) {
        QTimer::singleShot(0, this, &MainWindow::applyAllReceiveHighlights);
    }
    if (watched == m_searchInput && event->type() == QEvent::KeyPress) {        const auto *keyEvent = static_cast<QKeyEvent *>(event);
        // 下拉未展开时 ↑↓ 切换检索历史（对齐 python 版 eventFilter）
        if (!m_searchCombo->view()->isVisible()) {
            if (keyEvent->key() == Qt::Key_Up) {
                navigateSearchHistory(1);
                return true;
            }
            if (keyEvent->key() == Qt::Key_Down) {
                navigateSearchHistory(-1);
                return true;
            }
        }
    }
    if (watched == m_sendInput && event->type() == QEvent::Resize
        && m_historyButton != nullptr && m_clearHistoryButton != nullptr) {
        // 与原版 _position_overlay_btns 一致：▼ 在最右，🗑 在其左，计数浮窗再往左
        const int w = m_sendInput->width();
        const int h = m_sendInput->height();
        m_historyButton->move(qMax(0, w - 36), qMax(0, h - 36));
        m_clearHistoryButton->move(qMax(0, w - 72), qMax(0, h - 36));
        updateSendByteCount();
    }
    if (watched == m_logStatusLabel && event->type() == QEvent::MouseButtonRelease) {
        const auto *mouseEvent = static_cast<QMouseEvent *>(event);
        const QString path = m_autoLogPath.isEmpty() ? m_lastAutoLogPath : m_autoLogPath;
        if (mouseEvent->button() == Qt::LeftButton && !path.isEmpty() && QFileInfo::exists(path)) {
            QDesktopServices::openUrl(QUrl::fromLocalFile(path));
            return true;
        }
    }
    if (watched == m_splitter && event->type() == QEvent::Resize) {
        // 对齐 python：监听 splitter 自身尺寸变化（窗口 resizeEvent 之外还有布局引起的收缩），
        // 按保存的区间位置重算右侧面板宽度；拖拽越界仍由 clampExtCmdWidth 兜底。
        resizeExtCmdToRatio();
        clampExtCmdWidth();
    }
    if (watched == m_receiveView && event->type() == QEvent::Resize
        && m_receiveSelLabel != nullptr && m_receiveSelLabel->isVisible()) {
        // 对齐 python ReceivePanel.resizeEvent → _reposition_sel_label
        positionReceiveSelectionLabel();
    }
    if (watched == m_receiveView && event->type() == QEvent::Resize) {
        QTimer::singleShot(0, this, &MainWindow::applyAllReceiveHighlights);
    }
    if (watched == m_intervalEdit
        && (event->type() == QEvent::Resize || event->type() == QEvent::FontChange
            || event->type() == QEvent::StyleChange)) {
        // 尺寸/字号/主题变化都会改变居中文字的位置，单位浮层要跟着重算
        updateIntervalUnitLabel();
    }
    return QMainWindow::eventFilter(watched, event);
}

bool MainWindow::nativeEvent(const QByteArray &eventType, void *message, qintptr *result)
{
#ifdef Q_OS_WIN
    Q_UNUSED(eventType)
    MSG *nativeMessage = static_cast<MSG *>(message);
    if (nativeMessage->message == WM_ENTERSIZEMOVE) {
        m_sizeBeforeMove = size();
        m_inMoveLoop = true;
        return false;
    }
    if (nativeMessage->message == WM_EXITSIZEMOVE) {
        const bool movedWithoutResize = m_inMoveLoop && size() == m_sizeBeforeMove;
        m_inMoveLoop = false;
        m_sizeBeforeMove = QSize();
        if (movedWithoutResize && !isMaximized()) {
            const QPoint cursorPosition = QCursor::pos();
            QScreen *screen = QGuiApplication::screenAt(cursorPosition);
            if (screen != nullptr
                && cursorPosition.y() <= screen->geometry().top() + SnapMaximizeEdgePx) {
                QTimer::singleShot(0, this, [this]() {
                    showMaximized();
                    updateMainWindowSurface();
                    if (m_titleBar != nullptr) {
                        m_titleBar->syncMaximizeState();
                    }
                });
            }
        }
        return false;
    }
    if (nativeMessage->message == WM_NCCALCSIZE && nativeMessage->wParam) {
        // 窗口带 WS_THICKFRAME（缩放需要），Windows 会因此为非客户区留出约 6px 边框，
        // 静止时表现为窗口顶部的一条白边。这里声明客户区等于整个窗口。
        *result = 0;
        return true;
    }
    if (nativeMessage->message == WM_NCACTIVATE || nativeMessage->message == WM_NCPAINT) {
        // 客户区已覆盖整个窗口，没有非客户区可画。不拦这两条消息时，窗口激活/去激活
        // 会让系统按默认边框尺寸重画一次那段其实不存在的边框 —— 表现为窗口顶部/边缘
        // 闪出一条白线（切到另一块显示器点窗口时最明显）。
        *result = nativeMessage->message == WM_NCACTIVATE ? TRUE : 0;
        return true;
    }
    if (nativeMessage->message == WM_SYSCOMMAND) {
        // 无边框窗口的系统菜单命令（任务栏右键/键盘）需要显式转到 Qt：
        // 否则最小化/还原时 Qt 的窗口状态会与真实状态脱节（对齐 python nativeEvent）
        const WPARAM command = nativeMessage->wParam & 0xFFF0;
        if (command == SC_MINIMIZE) {
            showMinimized();
            *result = 0;
            return true;
        }
        if (command == SC_RESTORE && isMinimized()) {
            showNormal();
            *result = 0;
            return true;
        }
    }
    if (nativeMessage->message == WM_NCHITTEST && !isMaximized()) {
        const QPoint globalPosition(GET_X_LPARAM(nativeMessage->lParam), GET_Y_LPARAM(nativeMessage->lParam));
        const QPoint localPosition = mapFromGlobal(globalPosition);
        // 对齐 python _is_interactive_widget：鼠标落在可交互控件上时让控件优先响应点击。
        // 缺少这一步时，标题栏按钮（设置/关于/脚本，位于窗口顶边缩放区内）的点击会被
        // 当成缩放命中，按钮收不到点击 —— 表现为「点设置弹不出菜单」。
        if (isInteractiveWidget(childAt(localPosition))) {
            return false;
        }
        constexpr int resizeBorder = 6;
        const bool left = localPosition.x() < resizeBorder;
        const bool right = localPosition.x() >= width() - resizeBorder;
        const bool top = localPosition.y() < resizeBorder;
        const bool bottom = localPosition.y() >= height() - resizeBorder;
        if (top && left) *result = HTTOPLEFT;
        else if (top && right) *result = HTTOPRIGHT;
        else if (bottom && left) *result = HTBOTTOMLEFT;
        else if (bottom && right) *result = HTBOTTOMRIGHT;
        else if (left) *result = HTLEFT;
        else if (right) *result = HTRIGHT;
        else if (top) *result = HTTOP;
        else if (bottom) *result = HTBOTTOM;
        else return false;
        return true;
    }
#else
    Q_UNUSED(eventType)
    Q_UNUSED(message)
    Q_UNUSED(result)
#endif
    return false;
}

bool MainWindow::isInteractiveWidget(QWidget *widget) const
{
    // 对齐 python MainWindow._is_interactive_widget
    QWidget *current = widget;
    while (current != nullptr && current != this) {
        if (qobject_cast<QAbstractButton *>(current) != nullptr
            || qobject_cast<QAbstractSpinBox *>(current) != nullptr
            || qobject_cast<QComboBox *>(current) != nullptr
            || qobject_cast<QLineEdit *>(current) != nullptr
            || qobject_cast<QPlainTextEdit *>(current) != nullptr
            || qobject_cast<QTextEdit *>(current) != nullptr
            || qobject_cast<QAbstractItemView *>(current) != nullptr
            || qobject_cast<QScrollBar *>(current) != nullptr
            || qobject_cast<QSlider *>(current) != nullptr) {
            return true;
        }
        current = current->parentWidget();
    }
    return false;
}

void MainWindow::updateCounterLabel()
{
    if (m_counterLabel == nullptr) {
        return;
    }
    // 原版格式: RX: 145335 B(0.22%) TX: 0 B —— 百分比按「缓冲区大小」设置换算（对齐 python set_buffer_mb）
    const double bufferLimit =
        qMax(1, m_config.value("buffer_size_mb", DefaultBufferSizeMb).toInt()) * 1024.0 * 1024.0;
    const double percent = m_rxBytes > 0 ? (double(m_rxBytes) * 100.0 / bufferLimit) : 0.0;
    m_counterLabel->setText(QStringLiteral("RX: %1 B(%2%)  TX: %3 B")
                                .arg(m_rxBytes)
                                .arg(QString::number(percent, 'f', 2))
                                .arg(m_txBytes));
}

void MainWindow::scheduleCounterLabelUpdate()
{
    if (m_counterUpdateScheduled) {
        return;
    }
    m_counterUpdateScheduled = true;
    QTimer::singleShot(100, this, [this]() {
        m_counterUpdateScheduled = false;
        updateCounterLabel();
    });
}

void MainWindow::updateSendByteCount()
{
    if (m_txBytesLabel == nullptr || m_sendInput == nullptr) {
        return;
    }
    bool valid = false;
    const QByteArray data = currentSendBytes(&valid);
    if (!valid || data.isEmpty()) {
        m_txBytesLabel->hide();
    } else {
        m_txBytesLabel->setText(QStringLiteral("发送: %1 Byte").arg(data.size()));
        m_txBytesLabel->adjustSize();
        m_txBytesLabel->show();
    }
    // 选中字节数：与原版一致，HEX 模式按解析出的字节数，文本模式按编码后长度
    const QString selected = m_sendInput->textCursor().selectedText();
    if (selected.isEmpty()) {
        m_selBytesLabel->hide();
    } else {
        const int count = m_sendHexCheck->isChecked()
            ? EncodingUtils::parseHex(selected, nullptr).size()
            : EncodingUtils::encode(selected, m_config.value("tx_encoding", "UTF-8").toString()).size();
        m_selBytesLabel->setText(QStringLiteral("选中: %1 Byte").arg(count));
        m_selBytesLabel->adjustSize();
        m_selBytesLabel->show();
    }

    // 与原版 _position_overlay_btns 一致：计数浮窗贴在 🗑 左侧，选中浮窗再往左
    const int txWidth = m_txBytesLabel->sizeHint().width();
    const int txHeight = m_txBytesLabel->sizeHint().height();
    const int anchorX = qMax(0, m_sendInput->width() - 72) - txWidth - 8;
    // 对齐 python _position_overlay_btns：tx_y = h - tx_h - 8
    const int y = qMax(0, m_sendInput->height() - txHeight - 8);
    if (m_selBytesLabel->isVisible()) {
        m_selBytesLabel->move(qMax(0, anchorX - m_selBytesLabel->sizeHint().width() - 6), y);
    }
    m_txBytesLabel->move(qMax(0, anchorX), y);
}

void MainWindow::positionReceiveSelectionLabel()
{
    if (m_receiveSelLabel == nullptr || m_receiveView == nullptr) {
        return;
    }
    // 对齐 python _reposition_sel_label：贴 _view_wrap 右下角，右边距 20、底边距 6
    const int labelWidth = m_receiveSelLabel->sizeHint().width();
    const int labelHeight = m_receiveSelLabel->sizeHint().height();
    m_receiveSelLabel->setGeometry(m_receiveView->width() - labelWidth - 20,
                                   m_receiveView->height() - labelHeight - 6,
                                   labelWidth, labelHeight);
}

void MainWindow::updateReceiveSelectionByteCount()
{
    // 对齐 python receive_panel._on_selection_changed
    if (m_receiveSelLabel == nullptr || m_receiveView == nullptr) {
        return;
    }
    QString text = m_receiveView->textCursor().selectedText();
    if (text.isEmpty()) {
        m_receiveSelLabel->hide();
        return;
    }
    // python：段落分隔符按 CRLF 计入字节数，再按接收编码取长度
    text.replace(QChar(0x2029), QStringLiteral("\r\n"));
    const int count = EncodingUtils::encode(text, m_encodingCombo->currentText()).size();
    m_receiveSelLabel->setText(QStringLiteral("选中: %1 Byte").arg(count));
    m_receiveSelLabel->adjustSize();
    m_receiveSelLabel->show();
    positionReceiveSelectionLabel();
    m_receiveSelLabel->raise();
}

void MainWindow::updateIntervalUnitLabel()
{
    if (m_intervalEdit == nullptr) {
        return;
    }
    auto *edit = static_cast<IntervalEdit *>(m_intervalEdit);
    const QFontMetrics metrics(m_intervalEdit->font());
    const int unitWidth = metrics.horizontalAdvance(QStringLiteral("ms"));
    const QString text = m_intervalEdit->text();
    if (text.isEmpty()) {
        // 空输入时单位由 placeholder「 ms 」提示，不再重复绘制
        edit->setUnitVisible(false);
        edit->setProperty("unitVisible", false);
        return;
    }
    // 文本左对齐（与 python 一致），单位紧跟在数字右侧
    const int unitX = IntervalPaddingX + metrics.horizontalAdvance(text) + UnitGap;
    // 6 位数字（100000~600000）加单位放不下时只保证数字本身完整可见
    const bool fits = unitX + unitWidth <= m_intervalEdit->width() - IntervalPaddingX;
    edit->setUnitOffset(unitX);
    edit->setUnitVisible(fits);
    // 供 --ui-self-test 断言（自绘没有子控件可 findChild）
    edit->setProperty("unitVisible", fits);
    edit->setProperty("unitOffset", unitX);
    edit->setProperty("unitWidth", unitWidth);
}

void MainWindow::appendXmodemLog(const QString &message)
{
    const QString text = message.trimmed();
    if (text.isEmpty()) {
        return;
    }
    if (m_terminalMode) {
        m_receiveView->appendTerminalText(text + "\r\n");
    } else {
        appendDisplayLine(text);
    }
}

int MainWindow::intervalMs() const
{
    // 对齐 python SendPanel：空 / 非法 / 超出 10..600000 一律视为无效
    if (m_intervalEdit == nullptr) {
        return -1;
    }
    const QString text = m_intervalEdit->text().trimmed();
    bool ok = false;
    int value = text.toInt(&ok);
    if (!ok) {
        // 容错手写的 "1000 ms"：只取其中的数字
        static const QRegularExpression digits(QStringLiteral("[0-9]+"));
        const QRegularExpressionMatch match = digits.match(text);
        if (!match.hasMatch()) {
            return -1;
        }
        value = match.captured(0).toInt(&ok);
        if (!ok) {
            return -1;
        }
    }
    if (value < 10 || value > 600000) {
        return -1;
    }
    return value;
}

void MainWindow::flashIntervalInput()
{
    // 对齐 python SendPanel._flash_interval：红框闪烁 220ms
    if (m_intervalEdit == nullptr) {
        return;
    }
    m_intervalEdit->setStyleSheet(QStringLiteral(
        "QLineEdit#msInput { border: 2px solid rgba(244, 67, 54, 0.95); border-radius: 3px; }"));
    QTimer::singleShot(220, m_intervalEdit, [this]() {
        if (m_intervalEdit != nullptr) {
            m_intervalEdit->setStyleSheet(QString());
        }
    });
}

void MainWindow::flashPortButton()
{
    // 未打开串口时提示：按钮短暂变红，随后恢复为未连接（灰色）外观。
    m_openButton->setStyleSheet(QStringLiteral(
        "QPushButton#connectButton { color: #ffffff; background: #c0424a;"
        " border-color: #d1676e; font-weight: 700; }"));
    QTimer::singleShot(200, this, [this]() { m_openButton->setStyleSheet(QString()); });
}
