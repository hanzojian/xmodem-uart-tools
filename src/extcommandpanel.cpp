#include "extcommandpanel.h"

#include "appconfig.h"
#include "diagnostics.h"
#include "encodingutils.h"

#include <QAbstractItemView>
#include <QAbstractTextDocumentLayout>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QComboBox>
#include <QCursor>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFocusEvent>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QIcon>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMargins>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPolygon>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSet>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QStyle>
#include <QStyleOptionFrame>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextEdit>
#include <QTextOption>
#include <QTimer>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <QDebug>

namespace {
// python config/layout.py：EXT_CMD_ROW_HEIGHT = 32（行内控件统一按这个高度）
constexpr int RowHeight = 32;
constexpr int RowNumberWidth = 44;
// python EmojiButton：icon_side = max(12, 按钮宽 - 8)
constexpr int EmojiIconSide = RowHeight - 8;
// 全局 QSS 里 QLineEdit 的左右 padding（见 applyTheme），幽灵提示定位依赖此值
constexpr int RowInputPaddingX = 6;
// python ExtCmdPanel.SAVE_INTERVAL_MS = 60：持续输入也按固定间隔提交
constexpr int SaveIntervalMs = 60;
// python runtime.EMOJI_POPUP_DELAY_MS = 250：悬停提示延迟
constexpr int HoverDelayMs = 250;
// python config.layout.TOOLTIP_EDGE_GAP_PX
constexpr int TooltipEdgeGap = 4;
// 暗色主题色（与 mainwindow QSS / python theme.THEME_COLORS["dark"] 一致）
constexpr QColor NoteColor(0xf0, 0xc2, 0x7c);        // command_note
constexpr QColor NoteCornerColor(0xf1, 0xb8, 0x62);  // command_note_corner
constexpr QColor HighlightColor(0x2a, 0x82, 0xda);   // highlight
constexpr QColor TooltipBaseColor(0x55, 0x55, 0x55); // tooltip_base
constexpr QColor TooltipTextColor(0xd0, 0xd0, 0xd0); // tooltip_text

// 以下 hex 处理与 python ExtCmdPanel 的同名静态方法逐条对应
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

// 全局 QSS 的控件字号规则会盖掉控件上的 setFont，行尾幽灵提示需要与同行输入框（正文字号）
// 完全一致，因此用控件级样式表把字体族和字号一起钉住。
QString fontCssFor(const QFont &font)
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

// 只钉字体族（字号交给全局控件规则）——python 的 _cfg_combo 只设 font-family
QString fontFamilyCssFor(const QFont &font)
{
    QStringList families;
    for (const QString &family : font.families()) {
        families.append(QStringLiteral("\"%1\"").arg(family));
    }
    return families.isEmpty()
        ? QString()
        : QStringLiteral("font-family: %1; ").arg(families.join(QStringLiteral(", ")));
}

// 行内注释与数字标签（对齐 python utils/theme.py 的 #extCmdNumber / #extCmdNote 规则）
QString commandNoteCss(const QFont &font)
{
    return QStringLiteral("QTextEdit#extCmdNote { color: #f0c27c; background: transparent; "
                          "border: 1px solid transparent; border-radius: 4px; %1 } "
                          "QTextEdit#extCmdNote:focus { background: #161616; border-color: #2a82da; }")
        .arg(fontCssFor(font));
}

QString commandNumberCss(const QFont &font)
{
    return QStringLiteral("QLabel#extCmdNumber { color: #f0c27c; background: transparent; %1 }")
        .arg(fontCssFor(font));
}

} // namespace

// python HoverPopup：挂在窗口上的轻量提示标签，side="left" 时出现在控件左侧。
class ExtHoverPopup final : public QObject
{
public:
    ExtHoverPopup(QWidget *widget, const QString &text, const QString &side)
        : QObject(widget), m_widget(widget), m_text(text), m_side(side)
    {
        m_timer = new QTimer(this);
        m_timer->setSingleShot(true);
        m_timer->setInterval(HoverDelayMs);
        connect(m_timer, &QTimer::timeout, this, [this]() { showPopup(); });
        widget->installEventFilter(this);
    }

    ~ExtHoverPopup() override { close(); }

    void close()
    {
        qInfo("[hover] close");
        if (m_timer != nullptr) {
            m_timer->stop();
        }
        if (m_popup != nullptr) {
            m_popup->hide();
            m_popup->deleteLater();
            m_popup = nullptr;
        }
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (watched != m_widget) {
            return false;
        }
        const QEvent::Type kind = event->type();
        qInfo("[hover] event %d", int(kind));
        if (kind == QEvent::Enter) {
            m_timer->start();
        } else if (kind == QEvent::Leave || kind == QEvent::MouseButtonPress || kind == QEvent::Move
                   || kind == QEvent::Hide || kind == QEvent::WindowDeactivate) {
            close();
        }
        return false;
    }

private:
    void showPopup()
    {
        qInfo("[hover] showPopup popup=%d", m_popup != nullptr);
        if (m_popup != nullptr || m_text.isEmpty()) {
            return;
        }
        QWidget *window = m_widget->window();
        if (window == nullptr) {
            return;
        }
        auto *popup = new QLabel(m_text, window);
        connect(this, &QObject::destroyed, popup, &QObject::deleteLater);
        popup->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        popup->setAttribute(Qt::WA_StyledBackground, true);
        popup->setStyleSheet(QStringLiteral("QLabel { background: #555555; color: #d0d0d0; border-radius: 4px; "
                                            "padding: 1px 10px; font-size: 16px; }"));
        popup->setWordWrap(false);
        const int maxWidth = window->width() - 20;
        if (maxWidth > 40) {
            popup->setMaximumWidth(maxWidth);
        }
        popup->adjustSize();
        const int popupWidth = popup->width();
        const int popupHeight = popup->height();
        const QPoint position = m_widget->mapTo(window, QPoint(0, 0));
        int x;
        int y;
        if (m_side == QLatin1String("left")) {
            x = position.x() - popupWidth - TooltipEdgeGap;
            y = position.y() + (m_widget->height() - popupHeight) / 2;
        } else {
            x = position.x() + (m_widget->width() - popupWidth) / 2;
            y = position.y() - popupHeight - TooltipEdgeGap;
        }
        x = qMax(TooltipEdgeGap, qMin(x, window->width() - popupWidth - TooltipEdgeGap));
        popup->setGeometry(QRect(x, y, popupWidth, popupHeight));
        popup->show();
        popup->raise();
        m_popup = popup;
    }

    QWidget *m_widget = nullptr;
    QString m_text;
    QString m_side;
    QLabel *m_popup = nullptr;
    QTimer *m_timer = nullptr;
};

// 行内命令输入框：有注释时在右上角绘制金色角标（对齐 python _CommandInput）。
class ExtCommandInput final : public QLineEdit
{
public:
    explicit ExtCommandInput(QWidget *parent = nullptr) : QLineEdit(parent) {}

    bool hasNote() const { return m_hasNote; }
    void setHasNote(bool hasNote)
    {
        if (m_hasNote == hasNote) {
            return;
        }
        m_hasNote = hasNote;
        update();
    }

protected:
    void paintEvent(QPaintEvent *event) override
    {
        QLineEdit::paintEvent(event);
        if (!m_hasNote) {
            return;
        }
        // 无描边填充以控件外沿为界，用 width() 才能覆盖最右一列像素。
        const int right = width();
        const int size = 10;
        QPainter painter(this);
        painter.setPen(Qt::NoPen);
        painter.setBrush(NoteCornerColor);
        QPolygon polygon;
        polygon << QPoint(right - size, 0) << QPoint(right, 0) << QPoint(right, size);
        painter.drawPolygon(polygon);
    }

private:
    bool m_hasNote = false;
};

// 行内注释编辑器（对应 python _NoteDisplay + _CommandNote）：只读时作为轻量展示，
// 进入编辑后同样的控件切换为可写、可换行。文本始终缓存去掉首尾空白后的值。
class ExtCommandNote final : public QTextEdit
{
public:
    explicit ExtCommandNote(QLabel *number, QWidget *parent = nullptr);

    QString text() const { return m_text; }
    void setNoteText(const QString &text);
    void refresh();
    void edit();
    void finish();
    void startFinishTimer(int delayMs);
    void setFocusOutHandler(std::function<void(QFocusEvent *)> handler)
    {
        m_focusOutHandler = std::move(handler);
    }

protected:
    void keyPressEvent(QKeyEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;

private:
    void cacheText();
    void fitHeight();
    void finishAfterClick();

    QPointer<QLabel> m_number;
    QString m_text;
    QTimer *m_finishTimer = nullptr;
    std::function<void(QFocusEvent *)> m_focusOutHandler;
};

ExtCommandNote::ExtCommandNote(QLabel *number, QWidget *parent)
    : QTextEdit(parent), m_number(number)
{
    setObjectName(QStringLiteral("extCmdNote"));
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setAcceptRichText(false);
    setTabChangesFocus(true);
    setPlaceholderText(QStringLiteral("输入注释，自动保存"));
    setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    document()->setDocumentMargin(3);
    connect(this, &QTextEdit::textChanged, this, [this]() { cacheText(); });
    connect(document()->documentLayout(), &QAbstractTextDocumentLayout::documentSizeChanged, this,
            [this](const QSizeF &) { fitHeight(); });
    m_finishTimer = new QTimer(this);
    m_finishTimer->setSingleShot(true);
    connect(m_finishTimer, &QTimer::timeout, this, [this]() { finishAfterClick(); });
    finish();
}

void ExtCommandNote::setNoteText(const QString &text)
{
    if (toPlainText() != text) {
        const QSignalBlocker blocker(this);
        setPlainText(text);
    }
    m_text = toPlainText().trimmed();
    refresh();
    fitHeight();
}

void ExtCommandNote::refresh()
{
    const bool visible = !isReadOnly() || !m_text.isEmpty();
    if (m_number != nullptr) {
        m_number->setVisible(visible);
    }
    setVisible(visible);
}

void ExtCommandNote::edit()
{
    m_finishTimer->stop();
    setReadOnly(false);
    setFocusPolicy(Qt::StrongFocus);
    setAttribute(Qt::WA_TransparentForMouseEvents, false);
    refresh();
    setFocus();
    moveCursor(QTextCursor::End);
}

void ExtCommandNote::finish()
{
    m_finishTimer->stop();
    setReadOnly(true);
    setFocusPolicy(Qt::NoFocus);
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    if (toPlainText() != m_text) {
        const QSignalBlocker blocker(this);
        setPlainText(m_text);
    }
    refresh();
}

void ExtCommandNote::startFinishTimer(int delayMs)
{
    m_finishTimer->start(qMax(0, delayMs));
}

void ExtCommandNote::keyPressEvent(QKeyEvent *event)
{
    if ((event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter)
        && !(event->modifiers() & Qt::ShiftModifier)) {
        clearFocus();
        return;
    }
    QTextEdit::keyPressEvent(event);
}

void ExtCommandNote::focusOutEvent(QFocusEvent *event)
{
    QTextEdit::focusOutEvent(event);
    if (m_focusOutHandler) {
        m_focusOutHandler(event);
    } else {
        finish();
    }
}

void ExtCommandNote::finishAfterClick()
{
    if (QApplication::mouseButtons() & Qt::LeftButton) {
        m_finishTimer->start(25);
    } else {
        finish();
    }
}

void ExtCommandNote::cacheText()
{
    m_text = toPlainText().trimmed();
}

void ExtCommandNote::fitHeight()
{
    // 与编辑器的 1px 透明边框及文档边距对齐，进入编辑时保持原行高。
    setFixedHeight(int(std::ceil(document()->size().height())) + 2 * frameWidth());
}

// 整个面板共用一个只读悬停预览，跟随悬停输入框及其所在整行（对齐 python _CommandPreview）。
class ExtCommandPreview final : public QTextEdit
{
public:
    explicit ExtCommandPreview(QWidget *parent);

    void setCloseHints(std::function<void()> handler) { m_closeHints = std::move(handler); }
    void applyFont(const QFont &font);
    void scheduleReposition();
    void stop();
    void forgetEditor(QLineEdit *editor);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void refresh();
    void followCursor();
    void reposition();

    QTimer *m_delay = nullptr;
    QTimer *m_repositionTimer = nullptr;
    QPointer<QLineEdit> m_editor;
    QString m_shownText;
    std::function<void()> m_closeHints;
};

ExtCommandPreview::ExtCommandPreview(QWidget *parent)
    : QTextEdit(parent)
{
    setObjectName(QStringLiteral("extCmdPreview"));
    setReadOnly(true);
    setFocusPolicy(Qt::NoFocus);
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    hide();
    m_delay = new QTimer(this);
    m_delay->setSingleShot(true);
    m_delay->setInterval(HoverDelayMs);
    connect(m_delay, &QTimer::timeout, this, [this]() { refresh(); });
    m_repositionTimer = new QTimer(this);
    m_repositionTimer->setSingleShot(true);
    connect(m_repositionTimer, &QTimer::timeout, this, [this]() { reposition(); });
}

void ExtCommandPreview::applyFont(const QFont &font)
{
    setFont(font);
    setStyleSheet(QStringLiteral("QTextEdit#extCmdPreview { background: #555555; color: #d0d0d0; "
                                 "border: 1px solid #555555; border-radius: 4px; %1 }")
                      .arg(fontCssFor(font)));
}

bool ExtCommandPreview::eventFilter(QObject *watched, QEvent *event)
{
    const QEvent::Type kind = event->type();
    qInfo("[preview] filter %s type=%d", watched->metaObject()->className(), int(kind));
    if (auto *button = qobject_cast<ExtSendButton *>(watched)) {
        if (kind == QEvent::Enter) {
            // 仅连接当前按钮：滚动、重排或下次进入时关闭旧提示。
            if (m_closeHints) {
                m_closeHints();
            }
        } else if (kind == QEvent::Wheel || kind == QEvent::KeyPress || kind == QEvent::FocusIn
                   || kind == QEvent::FocusOut) {
            button->closeHint();
        }
        return false;
    }
    if (auto *edit = qobject_cast<QLineEdit *>(watched)) {
        if (kind == QEvent::Enter) {
            stop();
            m_editor = edit;
            connect(edit, &QLineEdit::textChanged, this, [this](const QString &) { refresh(); });
            connect(edit, &QLineEdit::cursorPositionChanged, this, [this](int, int) { followCursor(); });
            connect(edit, &QObject::destroyed, this, [this]() { stop(); });
            m_delay->start();
        } else if (edit == m_editor) {
            if (kind == QEvent::Leave || kind == QEvent::Hide || kind == QEvent::WindowDeactivate) {
                stop();
            } else if (kind == QEvent::Resize || kind == QEvent::FontChange) {
                refresh();
            }
        }
        return false;
    }
    if (kind == QEvent::Move || kind == QEvent::LayoutRequest) {
        scheduleReposition();
    }
    return QTextEdit::eventFilter(watched, event);
}

void ExtCommandPreview::stop()
{
    qInfo("[preview] stop editor=%d", m_editor != nullptr);
    if (m_delay != nullptr) {
        m_delay->stop();
    }
    if (m_repositionTimer != nullptr) {
        m_repositionTimer->stop();
    }
    if (m_editor != nullptr) {
        QObject::disconnect(m_editor, nullptr, this, nullptr);
        m_editor = nullptr;
    }
    hide();
}

void ExtCommandPreview::forgetEditor(QLineEdit *editor)
{
    if (m_editor == editor) {
        stop();
    }
}

void ExtCommandPreview::scheduleReposition()
{
    qInfo("[preview] scheduleReposition editor=%d", m_editor != nullptr);
    // 滚动和重排只移动祖先控件，数字按钮自身可能收不到 Move 或 Leave。
    if (m_closeHints) {
        m_closeHints();
    }
    if (m_editor != nullptr && m_repositionTimer != nullptr && !m_repositionTimer->isActive()) {
        m_repositionTimer->start(0);
    }
}

void ExtCommandPreview::reposition()
{
    QLineEdit *dbgEditor = m_editor.data();
    qInfo("[preview] reposition editor=%d inside=%d", dbgEditor != nullptr,
          dbgEditor != nullptr && dbgEditor->rect().contains(dbgEditor->mapFromGlobal(QCursor::pos())));
    // 滚动、重排后即使鼠标没动，也不要在原位置留下过期内容。
    QLineEdit *editor = m_editor.data();
    if (editor == nullptr) {
        return;
    }
    if (editor->rect().contains(editor->mapFromGlobal(QCursor::pos()))) {
        refresh();
    } else {
        stop();
    }
}

void ExtCommandPreview::refresh()
{
    qInfo("[preview] refresh delay=%d", m_delay != nullptr && m_delay->isActive());
    QLineEdit *editor = m_editor.data();
    if (editor == nullptr || (m_delay != nullptr && m_delay->isActive())) {
        return;
    }
    const QString text = editor->text();
    if (!editor->isVisible() || text.isEmpty()) {
        qInfo("[preview] refresh hide empty/invisible");
        hide();
        return;
    }
    QWidget *row = editor->parentWidget();
    QWidget *panel = parentWidget();
    if (row == nullptr || panel == nullptr) {
        hide();
        return;
    }
    const QPoint position = row->mapTo(panel, QPoint(0, 0));
    int above = position.y() - TooltipEdgeGap;
    int below = panel->height() - position.y() - row->height() - TooltipEdgeGap;
    // 滚动、布局和光标更新不改变正文。宽度与字体变化仍由 Qt 重新排版。
    if (width() != row->width()) {
        setFixedWidth(row->width());
    }
    if (text != m_shownText) {
        setPlainText(text);
        m_shownText = text;
    }
    if (isHidden()) {
        show();
    }
    raise();
    // 使用实际排版高度，包含中英文、连续 HEX 和 emoji 的自动换行。
    int popupHeight = int(std::ceil(document()->size().height())) + height() - viewport()->height();
    // 超长注释可能占满视口，必要时从命令输入框上沿起算可用空间。
    if (popupHeight > qMax(above, below)) {
        above += editor->y();
    }
    if (qMax(above, below) <= 0) {
        qInfo("[preview] refresh hide no room above=%d below=%d", above, below);
        hide();
        return;
    }
    // 优先在上方完整显示。两侧都放不下时，按较大一侧的空间限制高度。
    popupHeight = qMin(popupHeight, qMax(above, below));
    const int y = (above >= popupHeight) ? above - popupHeight : panel->height() - below;
    setGeometry(position.x(), y, row->width(), popupHeight);
    qInfo("[preview] shown geom=%d,%d %dx%d row=%d,%d %dx%d", position.x(), y, row->width(), popupHeight,
          position.x(), position.y(), row->width(), row->height());
    followCursor();
}

void ExtCommandPreview::followCursor()
{
    // 超长命令超过单侧可用空间时，始终露出正在编辑的部分。
    QLineEdit *editor = m_editor.data();
    if (!isVisible() || editor == nullptr) {
        return;
    }
    QTextCursor cursor = textCursor();
    const int position = qBound(0, editor->cursorPosition(),
                                qMax(0, document()->characterCount() - 1));
    cursor.setPosition(position);
    setTextCursor(cursor);
    ensureCursorVisible();
}

// ===== ExtSendButton =====

ExtSendButton::ExtSendButton(const QString &text, QWidget *parent)
    : QPushButton(text, parent)
{
    // 左键发送，右键编辑注释，拖动排序（对齐 python DraggableSendButton.hint）。
    m_hint = new ExtHoverPopup(this, QStringLiteral("左键发送，右键编辑注释，拖动排序"),
                               QStringLiteral("left"));
}

void ExtSendButton::closeHint()
{
    if (m_hint != nullptr) {
        m_hint->close();
    }
}

void ExtSendButton::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        m_pressPos = event->position().toPoint();
        m_hasPressPos = true;
        m_dragging = false;
    }
    QPushButton::mousePressEvent(event);
}

void ExtSendButton::mouseMoveEvent(QMouseEvent *event)
{
    if (m_hasPressPos && (event->buttons() & Qt::LeftButton)) {
        if (!m_dragging
            && (event->position().toPoint() - m_pressPos).manhattanLength() >= QApplication::startDragDistance()) {
            m_dragging = true;
            emit dragStarted(mapToGlobal(event->position().toPoint()));
        }
        if (m_dragging) {
            emit dragMoved(mapToGlobal(event->position().toPoint()));
        }
    }
    QPushButton::mouseMoveEvent(event);
}

void ExtSendButton::mouseReleaseEvent(QMouseEvent *event)
{
    if (m_dragging && event->button() == Qt::LeftButton) {
        emit dragFinished(mapToGlobal(event->position().toPoint()));
        m_hasPressPos = false;
        m_dragging = false;
        // 拖动结束不触发 clicked；复位按下状态避免按钮停留在按下外观。
        setDown(false);
        return;
    }
    m_hasPressPos = false;
    QPushButton::mouseReleaseEvent(event);
}

// ===== ExtDoubleClickButton =====

ExtDoubleClickButton::ExtDoubleClickButton(const QString &text, QWidget *parent)
    : QPushButton(text, parent)
{
    m_clock.start();
}

void ExtDoubleClickButton::mousePressEvent(QMouseEvent *event)
{
    m_firstPressMs = event->button() == Qt::LeftButton ? m_clock.elapsed() : -1;
    QPushButton::mousePressEvent(event);
}

void ExtDoubleClickButton::mouseDoubleClickEvent(QMouseEvent *event)
{
    event->accept();
    // Qt 根据窗口内坐标派发双击；同步重排后，第二次点击可能落到另一个按钮。
    const qint64 first = m_firstPressMs;
    m_firstPressMs = -1;
    if (event->button() == Qt::LeftButton && first >= 0
        && (m_clock.elapsed() - first) <= qint64(QApplication::doubleClickInterval())) {
        emit doubleClicked();
    }
}

void ExtDoubleClickButton::hideEvent(QHideEvent *event)
{
    // 切换配置或回收命令行后，原来的第一次点击失效。
    m_firstPressMs = -1;
    QPushButton::hideEvent(event);
}

void ExtDoubleClickButton::changeEvent(QEvent *event)
{
    if (event->type() == QEvent::EnabledChange) {
        m_firstPressMs = -1;
    }
    QPushButton::changeEvent(event);
}

// ===== ExtCommandPanel =====

ExtCommandPanel::ExtCommandPanel(AppConfig *config, QWidget *parent)
    : QWidget(parent),
      m_config(config),
      m_store(QDir(config->configRoot()).filePath(QStringLiteral("cmd")))
{
    buildUi();
    m_preview = new ExtCommandPreview(this);
    m_preview->setCloseHints([this]() { closeSendHints(); });
    applyPreviewFont();
    installEventFilter(m_preview);
    if (m_rowsContainer != nullptr) {
        m_rowsContainer->installEventFilter(m_preview);
    }
    if (m_scrollArea != nullptr) {
        if (QScrollBar *bar = m_scrollArea->verticalScrollBar()) {
            connect(bar, &QScrollBar::valueChanged, m_preview, [this](int) { m_preview->scheduleReposition(); });
        }
    }
    m_loadRetryTimer = new QTimer(this);
    m_loadRetryTimer->setSingleShot(true);
    m_loadRetryTimer->setInterval(1000);
    connect(m_loadRetryTimer, &QTimer::timeout, this, &ExtCommandPanel::loadFromDisk);
    m_saveRetryTimer = new QTimer(this);
    m_saveRetryTimer->setSingleShot(true);
    connect(m_saveRetryTimer, &QTimer::timeout, this, [this]() { saveNow(false); });
    loadFromDisk();
}

ExtCommandPanel::~ExtCommandPanel()
{
    if (m_preview != nullptr) {
        m_preview->stop();
    }
    flushPendingInternal(false);
}

void ExtCommandPanel::applyPreviewFont()
{
    if (m_preview != nullptr) {
        m_preview->applyFont(previewFont());
    }
}

QFont ExtCommandPanel::noteFont() const
{
    // 对齐 python EXT_CMD_NOTE_FONT_SIZE_PT = 10（显示字体族）。
    QFont font = m_displayFont.pointSize() > 0 ? m_displayFont : QFont();
    font.setPointSize(10);
    return font;
}

QFont ExtCommandPanel::previewFont() const
{
    // 对齐 python EXT_CMD_FONT_SIZE_PT = 12（显示字体族）。
    QFont font = m_displayFont.pointSize() > 0 ? m_displayFont : QFont();
    font.setPointSize(12);
    return font;
}

void ExtCommandPanel::refreshNoteStyles(RowWidgets &row)
{
    if (row.noteNumber != nullptr) {
        row.noteNumber->setFont(noteFont());
        row.noteNumber->setStyleSheet(commandNumberCss(noteFont()));
    }
    if (row.note != nullptr) {
        row.note->setFont(noteFont());
        row.note->setStyleSheet(commandNoteCss(noteFont()));
    }
}

void ExtCommandPanel::setDisplayFont(const QFont &font)
{
    m_displayFont = font;
    // 对齐 python set_display_font：配置文件下拉框同样跟随显示字体（否则它是 QComboBox 的
    // UI 字体 10pt，与下面命令行输入框的 Hack 11pt 不一致）
    if (m_configCombo != nullptr) {
        m_configCombo->setFont(font);
        if (m_configCombo->lineEdit() != nullptr) {
            m_configCombo->lineEdit()->setFont(font);
        }
        m_configCombo->setStyleSheet(
            QStringLiteral("QComboBox { %1}").arg(fontFamilyCssFor(font)));
    }
    for (RowWidgets &row : m_rows) {
        row.input->setFont(m_displayFont);
        syncGhostFont(row);
        updateRowCrlfGhost(row);
        refreshNoteStyles(row);
    }
    applyPreviewFont();
}

void ExtCommandPanel::refreshLineEnding()
{
    // 对齐 python refresh_line_ending_ui
    for (RowWidgets &row : m_rows) {
        updateRowCrlfTooltip(row);
        updateRowCrlfGhost(row);
    }
}

bool ExtCommandPanel::flushPending()
{
    return flushPendingInternal(true);
}

bool ExtCommandPanel::syncFromDisk()
{
    if (m_loading || !m_loaded) {
        return false;
    }
    if (m_persistencePaused || m_dragSourceRow != nullptr || m_fullConflict || m_deferredSave
        || (m_saveTimer != nullptr && m_saveTimer->isActive())) {
        return false;
    }
    syncFromDiskInternal(false);
    return true;
}

void ExtCommandPanel::setPersistencePaused(bool paused)
{
    m_persistencePaused = paused;
    if (paused) {
        if (m_saveTimer != nullptr && m_saveTimer->isActive()) {
            m_deferredSave = true;
            m_saveTimer->stop();
        }
    } else if (m_deferredSave) {
        m_deferredSave = false;
        scheduleSave();
    }
}

void ExtCommandPanel::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    QTimer::singleShot(0, this, &ExtCommandPanel::updateAllRowGhosts);
    if (m_preview != nullptr) {
        m_preview->scheduleReposition();
    }
}

void ExtCommandPanel::hideEvent(QHideEvent *event)
{
    QWidget::hideEvent(event);
    if (m_preview != nullptr) {
        m_preview->stop();
    }
    closeSendHints();
    if (m_dragSourceRow != nullptr) {
        clearRowDrag();
    }
    flushPendingInternal(false);
}

void ExtCommandPanel::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    QTimer::singleShot(0, this, &ExtCommandPanel::updateAllRowGhosts);
    if (m_preview != nullptr) {
        m_preview->scheduleReposition();
    }
}

QString ExtCommandPanel::txEncoding() const
{
    return m_config->value("tx_encoding", "UTF-8").toString();
}

QString ExtCommandPanel::lineEnding() const
{
    return m_config->value("tx_line_ending", "\r\n").toString();
}

QString ExtCommandPanel::lineEndingDisplay() const
{
    return QString(lineEnding()).replace("\r", "\\r").replace("\n", "\\n");
}

ExtCommandPanel::RowWidgets *ExtCommandPanel::rowFor(QWidget *container)
{
    for (RowWidgets &row : m_rows) {
        if (row.container == container) {
            return &row;
        }
    }
    return nullptr;
}

void ExtCommandPanel::setRowText(RowWidgets &row, const QString &text, int cursorPos)
{
    const bool wasSyncing = row.syncing;
    row.syncing = true;
    row.input->setText(text);
    // 对齐 python：程序性设置文本时光标回到开头，长指令从头显示而非尾部
    row.input->setCursorPosition(qBound(0, cursorPos < 0 ? 0 : cursorPos, text.size()));
    row.syncing = wasSyncing;
}

void ExtCommandPanel::onRowTextChanged(RowWidgets &row)
{
    if (row.syncing) {
        return;
    }
    if (row.hex->isChecked()) {
        const QString raw = row.input->text();
        const int oldPos = row.input->cursorPosition();
        const QString normalized = hexFormatPairs(raw);
        if (normalized != raw) {
            setRowText(row, normalized, mapHexCursorPos(raw, normalized, oldPos));
        }
    }
    updateRowCrlfGhost(row);
    scheduleSave();
}

void ExtCommandPanel::onRowHexToggled(RowWidgets &row, bool checked)
{
    if (row.syncing) {
        return;
    }
    const QString text = row.input->text();
    if (checked) {
        if (!text.isEmpty()) {
            setRowText(row, EncodingUtils::formatHex(EncodingUtils::encode(text, txEncoding())));
        }
    } else if (!text.isEmpty()) {
        setRowText(row, EncodingUtils::decode(hexToBytesLenient(text), txEncoding()));
    }
    updateRowHexTooltip(row);
    updateRowCrlfGhost(row);
    scheduleSave();
}

void ExtCommandPanel::updateRowHexTooltip(RowWidgets &row)
{
    row.hex->setToolTip(row.hex->isChecked() ? QStringLiteral("HEX发送: 启用")
                                             : QStringLiteral("HEX发送: 禁用"));
}

void ExtCommandPanel::updateRowCrlfTooltip(RowWidgets &row)
{
    const QString text = QStringLiteral("追加%1: ").arg(lineEndingDisplay())
        + (row.crlf->isChecked() ? QStringLiteral("启用") : QStringLiteral("禁用"));
    row.crlf->setToolTip(text);
}

void ExtCommandPanel::syncGhostFont(RowWidgets &row)
{
    if (row.ghost == nullptr) {
        return;
    }
    row.ghost->setFont(row.input->font());
    row.ghost->setStyleSheet(
        QStringLiteral("QLabel { color: rgba(170, 170, 170, 0.70); %1}")
            .arg(fontCssFor(row.input->font())));
}

void ExtCommandPanel::updateRowCrlfGhost(RowWidgets &row)
{
    if (row.ghost == nullptr) {
        return;
    }
    if (!row.crlf->isChecked()) {
        row.ghost->hide();
        return;
    }
    const QByteArray ending = lineEnding().toLatin1();
    if (row.hex->isChecked()) {
        QStringList bytes;
        for (const char value : ending) {
            bytes.append(QStringLiteral("%1").arg(static_cast<unsigned char>(value), 2, 16,
                                                  QLatin1Char('0')).toUpper());
        }
        row.ghost->setText(QStringLiteral(" ") + bytes.join(QLatin1Char(' ')));
    } else {
        row.ghost->setText(lineEndingDisplay());
    }
    row.ghost->setFont(row.input->font());
    row.ghost->adjustSize();

    const QLineEdit *input = row.input;
    const QFontMetrics metrics(input->font());
    const int textWidth = metrics.horizontalAdvance(input->displayText());
    const int ghostWidth = row.ghost->sizeHint().width();
    const int ghostHeight = row.ghost->sizeHint().height();
    // 全局 QSS 给 QLineEdit 设了 padding: 4px 6px，但这个 padding 不写进 textMargins()，
    // 且 SE_LineEditContents 只返回边框内缩（实测 left=1）。取两者较大值可保证浮层永远
    // 落在正文右侧；最坏情况只是多出几像素空隙，不会压住文字。
    QStyleOptionFrame frameOption;
    frameOption.initFrom(input);
    frameOption.rect = input->rect();
    frameOption.lineWidth = input->style()->pixelMetric(QStyle::PM_DefaultFrameWidth, &frameOption, input);
    frameOption.midLineWidth = 0;
    frameOption.state |= QStyle::State_Sunken;
    const QRect styleContent = input->style()->subElementRect(QStyle::SE_LineEditContents,
                                                              &frameOption, input);
    const int leftInset = qMax(RowInputPaddingX,
                               styleContent.isValid() ? styleContent.left() : 0);
    // 判宽同样取保守值（再扣掉两侧边框），宁可提前隐藏也不让浮层压住正文
    const int availableWidth = input->width() - 2 * leftInset - 2;
    // 文本超出输入框可视宽度时 QLineEdit 会左右滚动，幽灵浮层会盖在正文上，此时直接隐藏
    if (textWidth + ghostWidth + 8 > availableWidth) {
        row.ghost->hide();
        return;
    }
    const int x = leftInset + textWidth + 5;
    const int y = qMax(0, (input->height() - ghostHeight) / 2);
    row.ghost->setGeometry(x, y, ghostWidth, ghostHeight);
    row.ghost->show();
    row.ghost->raise();
}

void ExtCommandPanel::updateAllRowGhosts()
{
    for (RowWidgets &row : m_rows) {
        updateRowCrlfGhost(row);
    }
}

void ExtCommandPanel::buildUi()
{
    // 结构与尺寸沿用既有 C++ 版 ExtCmdPanel：配置文件选择器 + 命令列表（行内插入/删除）。
    auto *outerLayout = new QVBoxLayout(this);
    outerLayout->setContentsMargins(0, 0, 0, 0);
    outerLayout->setSpacing(0);

    auto *frame = new QFrame(this);
    frame->setObjectName("extCmdFrame");
    auto *frameLayout = new QVBoxLayout(frame);
    frameLayout->setContentsMargins(0, 2, 8, 2);
    frameLayout->setSpacing(4);

    auto *headerLayout = new QHBoxLayout;
    headerLayout->setSpacing(4);
    m_configCombo = new QComboBox(frame);
    m_configCombo->setObjectName("configCombo");
    m_configCombo->setEditable(true);
    m_configCombo->setInsertPolicy(QComboBox::NoInsert);
    m_configCombo->setFixedHeight(RowHeight);
    headerLayout->addWidget(m_configCombo, 1);

    // 配置文件的 ✕/＋ 与行内同名按钮用同一尺寸和同一顺序（行内是 删除 ✖ 在前、插入 ➕ 在后）。
    // V1.1：删除配置改用双击保护，单击不执行危险操作。
    m_deleteConfigButton = new ExtDoubleClickButton(QString(), frame);
    m_deleteConfigButton->setObjectName("emojiButton");
    m_deleteConfigButton->setToolTip(QStringLiteral("双击删除当前配置文件"));
    m_deleteConfigButton->setFixedSize(RowHeight, RowHeight);
    m_deleteConfigButton->setIcon(QIcon(":/icons/row-delete.png"));
    m_deleteConfigButton->setIconSize(QSize(EmojiIconSide, EmojiIconSide));
    headerLayout->addWidget(m_deleteConfigButton);
    m_addConfigButton = new QPushButton(frame);
    m_addConfigButton->setObjectName("emojiButton");
    m_addConfigButton->setToolTip(QStringLiteral("新建配置文件"));
    m_addConfigButton->setFixedSize(RowHeight, RowHeight);
    m_addConfigButton->setIcon(QIcon(":/icons/row-add.png"));
    m_addConfigButton->setIconSize(QSize(EmojiIconSide, EmojiIconSide));
    headerLayout->addWidget(m_addConfigButton);
    frameLayout->addLayout(headerLayout);

    auto *scrollArea = new QScrollArea(frame);
    m_scrollArea = scrollArea;
    scrollArea->setObjectName("commandScroll");
    scrollArea->setWidgetResizable(true);
    scrollArea->setFrameShape(QFrame::NoFrame);
    // 和数字按钮一样，不在鼠标按下时抢走行内注释的焦点。
    scrollArea->setFocusPolicy(Qt::TabFocus);
    // 与原版一致：滚动条不显示
    scrollArea->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *container = new QWidget(scrollArea);
    m_rowsContainer = container;
    m_rowsLayout = new QVBoxLayout(container);
    m_rowsLayout->setContentsMargins(0, 0, 0, 0);
    m_rowsLayout->setSpacing(2);
    // 行内 ➕ 已是唯一的添加入口，因此不再有底部 ➕；命令列表恒至少有 1 行（见 applyRows），
    // 保证空配置下仍能通过行内 ➕ 新增指令
    m_rowsLayout->addStretch();
    scrollArea->setWidget(container);
    frameLayout->addWidget(scrollArea, 1);
    outerLayout->addWidget(frame);

    // 拖动排序时的目标位置指示线（不属于布局，跟随滚动内容）。
    m_dragLine = new QFrame(container);
    m_dragLine->setFrameShape(QFrame::HLine);
    m_dragLine->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    m_dragLine->hide();

    m_saveTimer = new QTimer(this);
    m_saveTimer->setSingleShot(true);
    m_saveTimer->setInterval(SaveIntervalMs);
    connect(m_saveTimer, &QTimer::timeout, this, &ExtCommandPanel::saveCommands);
    connect(m_addConfigButton, &QPushButton::clicked, this, &ExtCommandPanel::addConfig);
    connect(m_deleteConfigButton, &ExtDoubleClickButton::doubleClicked, this, &ExtCommandPanel::deleteConfig);
    connect(m_configCombo, &QComboBox::currentIndexChanged, this, &ExtCommandPanel::switchConfig);
    connect(m_configCombo->lineEdit(), &QLineEdit::editingFinished, this,
            &ExtCommandPanel::onConfigNameEditingFinished);
}

QString ExtCommandPanel::configLabel(const ExtPanel::ConfigEntry &entry)
{
    return entry.note.isEmpty() ? QStringLiteral("配置文件%1").arg(entry.id) : entry.note;
}

void ExtCommandPanel::applyIndexModel(const ExtPanel::Store::Index &index, int preferredId, bool keepDraft)
{
    m_configs = index.files;
    int position = -1;
    for (int i = 0; i < m_configs.size(); ++i) {
        if (m_configs.at(i).id == preferredId) {
            position = i;
            break;
        }
    }
    if (position < 0) {
        // 与 python _apply_index 一致：找不到原选择时退回原位置（或末尾）。
        position = qBound(0, m_currentIndex, m_configs.size() - 1);
    }
    m_currentIndex = qBound(0, position, m_configs.size() - 1);
    refreshConfigCombo(keepDraft);
    updateConfigButtons();
}

void ExtCommandPanel::refreshConfigCombo(bool keepDraft)
{
    if (m_configCombo == nullptr) {
        return;
    }
    QLineEdit *edit = m_configCombo->lineEdit();
    // 按配置 ID 增删候选，避免 clear() 清空正在编辑的名称及其撤销栈。
    const bool hasDraft = keepDraft && edit != nullptr && edit->isModified();
    QString draft;
    int cursor = 0;
    if (hasDraft) {
        draft = edit->text();
        cursor = edit->cursorPosition();
    }
    {
        const QSignalBlocker comboBlocker(m_configCombo);
        std::unique_ptr<QSignalBlocker> modelBlocker;
        if (hasDraft) {
            // 草稿存在时让持久模型索引跟随增删，最后只重置下拉视图。
            modelBlocker = std::make_unique<QSignalBlocker>(m_configCombo->model());
        }
        QSet<int> ids;
        for (const ExtPanel::ConfigEntry &entry : std::as_const(m_configs)) {
            ids.insert(entry.id);
        }
        for (int i = m_configCombo->count() - 1; i >= 0; --i) {
            if (!ids.contains(m_configCombo->itemData(i).toInt())) {
                m_configCombo->removeItem(i);
            }
        }
        for (int i = 0; i < m_configs.size(); ++i) {
            const ExtPanel::ConfigEntry &entry = m_configs.at(i);
            const QString label = configLabel(entry);
            if (i >= m_configCombo->count() || m_configCombo->itemData(i).toInt() != entry.id) {
                m_configCombo->insertItem(i, label, entry.id);
            } else if (m_configCombo->itemText(i) != label) {
                m_configCombo->setItemText(i, label);
            }
        }
        if (m_configCombo->currentIndex() != m_currentIndex) {
            m_configCombo->setCurrentIndex(m_currentIndex);
        }
        if (hasDraft && edit != nullptr && edit->text() != draft) {
            edit->setText(draft);
            edit->setModified(true);
            edit->setCursorPosition(qBound(0, cursor, draft.size()));
        }
    }
    if (hasDraft) {
        if (QAbstractItemView *view = m_configCombo->view()) {
            view->reset();
        }
    }
    updateConfigButtons();
}

void ExtCommandPanel::updateConfigButtons()
{
    if (m_addConfigButton != nullptr) {
        const bool full = m_configs.size() >= ExtPanel::MaxConfigs;
        m_addConfigButton->setEnabled(!m_loading && !full);
        m_addConfigButton->setToolTip(full ? QStringLiteral("已达 %1 份配置上限").arg(ExtPanel::MaxConfigs)
                                           : QStringLiteral("新建配置文件"));
    }
    if (m_deleteConfigButton != nullptr) {
        m_deleteConfigButton->setEnabled(!m_loading && !m_configs.isEmpty());
        m_deleteConfigButton->setToolTip(m_configs.size() <= 1
                                             ? QStringLiteral("双击重置当前配置文件")
                                             : QStringLiteral("双击删除当前配置文件"));
    }
}

void ExtCommandPanel::setLoadingUi(bool loading)
{
    if (m_rowsContainer != nullptr) {
        m_rowsContainer->setEnabled(!loading);
    }
    if (m_configCombo != nullptr) {
        m_configCombo->setEnabled(!loading);
    }
    if (m_addConfigButton != nullptr) {
        m_addConfigButton->setEnabled(!loading && m_configs.size() < ExtPanel::MaxConfigs);
    }
    if (m_deleteConfigButton != nullptr) {
        m_deleteConfigButton->setEnabled(!loading && !m_configs.isEmpty());
    }
    if (!loading) {
        updateConfigButtons();
        updateAddButtons();
    }
}

void ExtCommandPanel::enterLoadFailure(const QString &path, ExtPanel::Store::Status status, const QString &detail)
{
    if (m_saveTimer != nullptr) {
        m_saveTimer->stop();
    }
    m_deferredSave = false;
    m_loaded = false;
    m_loading = true;
    setLoadingUi(true);
    if (m_configCombo != nullptr && m_configCombo->lineEdit() != nullptr) {
        m_configCombo->lineEdit()->setPlaceholderText(QStringLiteral("配置读取失败，将自动重试"));
    }
    Diagnostics::event(QStringLiteral("WARNING"),
                       QStringLiteral("扩展命令读取失败: %1 (%2)").arg(QDir::toNativeSeparators(path), detail),
                       QStringLiteral("cmd.load"));
    if (!m_loadWarned) {
        m_loadWarned = true;
        const QString reason = status == ExtPanel::Store::Status::Corrupt
            ? QStringLiteral("文件损坏或格式不受支持（%1）").arg(detail)
            : QStringLiteral("文件无法读取（%1）").arg(detail);
        const QString message = QStringLiteral("无法读取扩展命令配置：\n%1\n%2\n\n原文件不会被覆盖。修复或移除该文件后会自动重试。")
                                    .arg(QDir::toNativeSeparators(path), reason);
        QTimer::singleShot(0, this, [this, message]() {
            if (!m_loading) {
                return;
            }
            QMessageBox::warning(this, QStringLiteral("扩展命令读取失败"), message);
        });
    }
    if (m_loadRetryTimer != nullptr && !m_loadRetryTimer->isActive()) {
        m_loadRetryTimer->start(1000);
    }
}

void ExtCommandPanel::finishLoadSuccess()
{
    m_loading = false;
    m_loaded = true;
    m_loadWarned = false;
    if (m_loadRetryTimer != nullptr) {
        m_loadRetryTimer->stop();
    }
    if (m_configCombo != nullptr && m_configCombo->lineEdit() != nullptr) {
        m_configCombo->lineEdit()->setPlaceholderText(QString());
    }
    setLoadingUi(false);
    renumberRows();
    updateAddButtons();
    updateAllRowGhosts();
    if (m_preview != nullptr) {
        m_preview->scheduleReposition();
    }
    nudgeScroll();
}

void ExtCommandPanel::loadFromDisk()
{
    const ExtPanel::Store::IndexResult indexResult = m_store.readIndex();
    if (!indexResult.ok()) {
        enterLoadFailure(m_store.indexPath(), indexResult.status, indexResult.error);
        return;
    }
    const int wanted = indexResult.index.current;
    const ExtPanel::Store::RowsResult rowsResult = m_store.readRows(wanted);
    applyIndexModel(indexResult.index, wanted, false);
    if (!rowsResult.ok()) {
        enterLoadFailure(m_store.configFilePath(wanted), rowsResult.status, rowsResult.error);
        return;
    }
    m_loading = false;
    m_loaded = true;
    m_loadWarned = false;
    if (m_loadRetryTimer != nullptr) {
        m_loadRetryTimer->stop();
    }
    rebuildRows(rowsResult.rows);
    finishLoadSuccess();
}

void ExtCommandPanel::reloadForStoreChange(const ExtPanel::Store::Index &index, int preferredId)
{
    int targetId = index.current;
    for (const ExtPanel::ConfigEntry &entry : std::as_const(index.files)) {
        if (entry.id == preferredId) {
            targetId = preferredId;
            break;
        }
    }
    const ExtPanel::Store::RowsResult rowsResult = m_store.readRows(targetId);
    applyIndexModel(index, targetId, false);
    if (!rowsResult.ok()) {
        enterLoadFailure(m_store.configFilePath(targetId), rowsResult.status, rowsResult.error);
        return;
    }
    m_fullSnapshot.clear();
    m_fullConflict = false;
    if (m_saveRetryTimer != nullptr) {
        m_saveRetryTimer->stop();
    }
    rebuildRows(rowsResult.rows);
    finishLoadSuccess();
}

void ExtCommandPanel::switchConfig(int index)
{
    if (m_loading || index < 0 || index >= m_configs.size() || index == m_currentIndex) {
        return;
    }
    if (!flushPendingInternal(true)) {
        refreshConfigCombo();
        return;
    }
    const int configId = m_configs.at(index).id;
    // 先确认目标命令行可读再切换索引，避免把磁盘 current 改成无法展示的配置。
    const ExtPanel::Store::RowsResult rowsResult = m_store.readRows(configId);
    if (!rowsResult.ok()) {
        reportStoreFailure(QStringLiteral("无法切换到该配置"), m_store.configFilePath(configId),
                           rowsResult.status, rowsResult.error, true);
        refreshConfigCombo();
        return;
    }
    const ExtPanel::Store::IndexResult indexResult = m_store.selectConfig(configId);
    if (!indexResult.ok()) {
        reportStoreFailure(QStringLiteral("配置切换未保存"), m_store.indexPath(),
                           indexResult.status, indexResult.error, true);
        refreshConfigCombo();
        return;
    }
    m_fullSnapshot.clear();
    m_fullConflict = false;
    if (m_saveRetryTimer != nullptr) {
        m_saveRetryTimer->stop();
    }
    applyIndexModel(indexResult.index, configId, false);
    rebuildRows(rowsResult.rows);
    finishLoadSuccess();
}

void ExtCommandPanel::addConfig()
{
    if (m_loading) {
        return;
    }
    if (m_configs.size() >= ExtPanel::MaxConfigs) {
        QMessageBox::information(this, QStringLiteral("无法新建扩展命令配置"),
                                 QStringLiteral("扩展命令配置最多 %1 份。").arg(ExtPanel::MaxConfigs));
        return;
    }
    if (!flushPendingInternal(true)) {
        return;
    }
    const ExtPanel::Store::IndexResult result = m_store.addConfig();
    if (!result.ok()) {
        if (result.status == ExtPanel::Store::Status::ProfilesFull) {
            syncFromDiskInternal(true);
            QMessageBox::warning(this, QStringLiteral("未新建扩展命令配置"),
                                 QStringLiteral("其他窗口已新增配置，当前已达到 %1 份上限。")
                                     .arg(ExtPanel::MaxConfigs));
        } else {
            reportStoreFailure(QStringLiteral("未新建扩展命令配置"), m_store.indexPath(),
                               result.status, result.error, true);
        }
        return;
    }
    reloadForStoreChange(result.index, result.index.current);
}

void ExtCommandPanel::deleteConfig()
{
    if (m_loading || m_configs.isEmpty()) {
        return;
    }
    if (!flushPendingInternal(true)) {
        return;
    }
    const int configId = m_configs.at(m_currentIndex).id;
    const ExtPanel::Store::IndexResult result = m_store.removeConfig(configId);
    if (!result.ok()) {
        reportStoreFailure(QStringLiteral("配置删除未保存"), m_store.indexPath(),
                           result.status, result.error, true);
        return;
    }
    reloadForStoreChange(result.index, result.index.current);
}

bool ExtCommandPanel::finishConfigNameEdit(bool interactive)
{
    if (m_loading || m_configs.isEmpty() || m_currentIndex < 0 || m_currentIndex >= m_configs.size()) {
        return true;
    }
    QLineEdit *edit = m_configCombo != nullptr ? m_configCombo->lineEdit() : nullptr;
    if (edit == nullptr) {
        return true;
    }
    if (edit->isModified()) {
        edit->setModified(false);
        const int configId = m_configs.at(m_currentIndex).id;
        const QString note = edit->text().trimmed();
        const ExtPanel::Store::IndexResult result = m_store.renameConfig(configId, note);
        if (!result.ok()) {
            // 保留用户草稿及其撤销栈，等待重试/修复。
            edit->setModified(true);
            reportStoreFailure(QStringLiteral("配置名称未保存"), m_store.indexPath(),
                               result.status, result.error, interactive);
            return false;
        }
        applyIndexModel(result.index, configId, true);
    }
    // 若撤销了全部本地输入，结束编辑时恢复已保存的名称。
    if (m_configCombo != nullptr && m_configCombo->currentIndex() == m_currentIndex
        && edit->text() != configLabel(m_configs.at(m_currentIndex))) {
        const QSignalBlocker blocker(m_configCombo);
        m_configCombo->setEditText(configLabel(m_configs.at(m_currentIndex)));
        edit->setModified(false);
    }
    return true;
}

void ExtCommandPanel::onConfigNameEditingFinished()
{
    finishConfigNameEdit(true);
}

void ExtCommandPanel::reportStoreFailure(const QString &title, const QString &path,
                                         ExtPanel::Store::Status status, const QString &detail, bool interactive)
{
    QString reason;
    switch (status) {
    case ExtPanel::Store::Status::Corrupt:
        reason = QStringLiteral("文件损坏或格式不受支持（%1）").arg(detail);
        break;
    case ExtPanel::Store::Status::Busy:
        reason = QStringLiteral("文件正被其他操作占用，请稍后重试");
        break;
    case ExtPanel::Store::Status::IoError:
        reason = QStringLiteral("无法写入文件（%1）").arg(detail);
        break;
    case ExtPanel::Store::Status::ProfilesFull:
        reason = QStringLiteral("扩展命令配置数量已达到 %1 份上限").arg(ExtPanel::MaxConfigs);
        break;
    case ExtPanel::Store::Status::RowsFull:
        reason = QStringLiteral("扩展命令合并后超过 %1 行上限").arg(ExtPanel::MaxRows);
        break;
    default:
        reason = detail;
        break;
    }
    Diagnostics::event(QStringLiteral("WARNING"),
                       QStringLiteral("%1: %2 (%3)").arg(title, QDir::toNativeSeparators(path), detail),
                       QStringLiteral("cmd.store"));
    if (interactive) {
        QMessageBox::warning(this, title,
                             QStringLiteral("%1\n%2\n\n原文件不会被覆盖。").arg(reason, QDir::toNativeSeparators(path)));
    }
}

void ExtCommandPanel::rebuildRows(const QVector<ExtPanel::RowData> &items)
{
    if (m_preview != nullptr) {
        m_preview->stop();
    }
    closeSendHints();
    for (RowWidgets &row : m_rows) {
        if (m_preview != nullptr) {
            m_preview->forgetEditor(row.input);
        }
        if (row.note != nullptr) {
            if (row.note->hasFocus()) {
                row.note->clearFocus();
            }
            row.note->finish();
        }
        if (row.container != nullptr) {
            row.container->hide();
            row.container->setParent(nullptr);
            row.container->deleteLater();
        }
    }
    m_rows.clear();
    m_snapshot.clear();
    applyRows(items);
}

void ExtCommandPanel::applyRows(const QVector<ExtPanel::RowData> &items)
{
    QHash<QString, ExtPanel::RowData> beforeById;
    for (const ExtPanel::RowData &row : std::as_const(m_snapshot)) {
        beforeById.insert(row.id, row);
    }
    QHash<QString, ExtPanel::RowData> targetById;
    for (const ExtPanel::RowData &row : std::as_const(items)) {
        targetById.insert(row.id, row);
    }
    // 1) 回收已消失的行。
    for (int i = m_rows.size() - 1; i >= 0; --i) {
        if (!targetById.contains(m_rows.at(i).id)) {
            if (m_preview != nullptr) {
                m_preview->forgetEditor(m_rows.at(i).input);
            }
            RowWidgets removed = m_rows.takeAt(i);
            if (removed.note != nullptr) {
                if (removed.note->hasFocus()) {
                    removed.note->clearFocus();
                }
                removed.note->finish();
            }
            if (removed.container != nullptr) {
                removed.container->hide();
                removed.container->setParent(nullptr);
                removed.container->deleteLater();
            }
        }
    }
    // 2) 按稳定 ID 更新变化行、追加新行；未变化的行不碰编辑器，以保留撤销栈和选区。
    for (const ExtPanel::RowData &item : items) {
        bool found = false;
        for (int i = 0; i < m_rows.size(); ++i) {
            if (m_rows.at(i).id != item.id) {
                continue;
            }
            found = true;
            const auto beforeIt = beforeById.constFind(item.id);
            if (beforeIt == beforeById.constEnd() || beforeIt.value() != item) {
                setRowData(m_rows[i], item, false);
            }
            break;
        }
        if (!found) {
            addRow(item, -1);
        }
    }
    // 3) 按目标顺序重排（不重建控件，编辑/导航/选择状态保留）。
    QStringList oldOrder;
    oldOrder.reserve(m_rows.size());
    for (const RowWidgets &row : std::as_const(m_rows)) {
        oldOrder.append(row.id);
    }
    QVector<RowWidgets> ordered;
    ordered.reserve(m_rows.size());
    for (const ExtPanel::RowData &item : items) {
        for (int i = 0; i < m_rows.size(); ++i) {
            if (m_rows.at(i).id == item.id) {
                ordered.append(m_rows.at(i));
                m_rows.removeAt(i);
                break;
            }
        }
    }
    for (const RowWidgets &row : std::as_const(m_rows)) {
        ordered.append(row);
    }
    QStringList newOrder;
    newOrder.reserve(ordered.size());
    for (const RowWidgets &row : std::as_const(ordered)) {
        newOrder.append(row.id);
    }
    m_rows = ordered;
    if (oldOrder != newOrder) {
        relayoutRows();
    }
    // 行内 ➕ 是唯一添加入口，空列表必须保留一行，否则该配置无法新增命令。
    if (m_rows.isEmpty()) {
        addRow({}, -1);
    }
    m_snapshot = items;
    renumberRows();
    updateAddButtons();
    updateAllRowGhosts();
    if (m_preview != nullptr) {
        m_preview->scheduleReposition();
    }
}

bool ExtCommandPanel::saveNow(bool interactive)
{
    if (!m_loaded || m_configs.isEmpty() || m_currentIndex < 0 || m_currentIndex >= m_configs.size()) {
        return true;
    }
    const int configId = m_configs.at(m_currentIndex).id;
    QVector<ExtPanel::RowData> edited;
    edited.reserve(m_rows.size());
    for (const RowWidgets &row : std::as_const(m_rows)) {
        ExtPanel::RowData data;
        data.id = row.id;
        data.text = row.input != nullptr ? row.input->text() : QString();
        data.note = row.note != nullptr ? row.note->text() : QString();
        data.hex = row.hex != nullptr && row.hex->isChecked();
        data.crlf = row.crlf == nullptr || row.crlf->isChecked();
        edited.append(data);
    }
    const ExtPanel::Store::SaveResult result = m_store.saveRows(configId, m_snapshot, edited);
    if (result.ok()) {
        m_fullSnapshot.clear();
        m_fullConflict = false;
        if (m_saveRetryTimer != nullptr) {
            m_saveRetryTimer->stop();
        }
        if (result.merged == edited) {
            m_snapshot = result.merged;
        } else {
            // 合并进其他窗口的修改：此刻界面还是本地可见值，以它为基线，只把远端变化落到界面。
            m_snapshot = edited;
            applyRows(result.merged);
        }
        return true;
    }
    switch (result.status) {
    case ExtPanel::Store::Status::RowsFull: {
        const bool first = !m_fullConflict;
        m_fullConflict = true;
        m_fullSnapshot = result.merged;
        Diagnostics::event(QStringLiteral("WARNING"),
                           QStringLiteral("扩展命令行数超过上限，已保留本地编辑"), QStringLiteral("cmd.rows-full"));
        if (first && interactive) {
            QMessageBox::warning(this, QStringLiteral("扩展命令未保存"),
                                 QStringLiteral("其他窗口也新增了命令，合并后超过 %1 行。\n"
                                                "已保留当前窗口的编辑。请在任一窗口删除多余命令，腾出空间后将自动重试。")
                                     .arg(ExtPanel::MaxRows));
        }
        if (m_saveRetryTimer != nullptr && !m_saveRetryTimer->isActive()) {
            m_saveRetryTimer->start(1000);
        }
        return false;
    }
    case ExtPanel::Store::Status::ConfigDeleted: {
        m_fullSnapshot.clear();
        m_fullConflict = false;
        if (m_saveRetryTimer != nullptr) {
            m_saveRetryTimer->stop();
        }
        // 当前配置被其他窗口删除：按磁盘索引重新对齐。
        syncFromDiskInternal(true);
        return true;
    }
    case ExtPanel::Store::Status::Busy: {
        if (m_persistencePaused) {
            m_deferredSave = true;
        } else if (m_saveRetryTimer != nullptr) {
            m_saveRetryTimer->start(50);
        }
        return false;
    }
    default: {
        if (result.status == ExtPanel::Store::Status::Corrupt) {
            reportStoreFailure(QStringLiteral("扩展命令未保存"), m_store.configFilePath(configId),
                               result.status, result.error, interactive);
        } else {
            Diagnostics::event(QStringLiteral("WARNING"),
                               QStringLiteral("扩展命令保存失败: %1").arg(result.error), QStringLiteral("cmd.save"));
        }
        if (m_persistencePaused) {
            m_deferredSave = true;
        } else if (m_saveRetryTimer != nullptr) {
            m_saveRetryTimer->start(500);
        }
        return false;
    }
    }
}

void ExtCommandPanel::saveCommands()
{
    saveNow(true);
}

void ExtCommandPanel::scheduleSave()
{
    if (!m_loaded) {
        return;
    }
    if (m_persistencePaused) {
        m_deferredSave = true;
        return;
    }
    // 持续输入也按固定间隔提交，不等待用户停下。
    if (m_saveTimer != nullptr && !m_saveTimer->isActive()) {
        m_saveTimer->start(SaveIntervalMs);
    }
}

bool ExtCommandPanel::flushPendingInternal(bool interactive)
{
    if (!finishConfigNameEdit(interactive)) {
        return false;
    }
    if (!m_loaded) {
        return true;
    }
    if (m_deferredSave || (m_saveTimer != nullptr && m_saveTimer->isActive()) || m_fullConflict) {
        m_deferredSave = false;
        if (m_saveTimer != nullptr) {
            m_saveTimer->stop();
        }
        return saveNow(interactive);
    }
    return true;
}

void ExtCommandPanel::syncFromDiskInternal(bool force)
{
    if (m_loading || !m_loaded) {
        return;
    }
    if (!force
        && (m_persistencePaused || m_dragSourceRow != nullptr || m_fullConflict || m_deferredSave
            || (m_saveTimer != nullptr && m_saveTimer->isActive()))) {
        return;
    }
    const ExtPanel::Store::IndexResult indexResult = m_store.readIndex();
    if (!indexResult.ok()) {
        return;
    }
    const ExtPanel::Store::Index &index = indexResult.index;
    const int currentId = (m_currentIndex >= 0 && m_currentIndex < m_configs.size())
        ? m_configs.at(m_currentIndex).id
        : index.current;
    int position = -1;
    for (int i = 0; i < index.files.size(); ++i) {
        if (index.files.at(i).id == currentId) {
            position = i;
            break;
        }
    }
    if (position < 0) {
        position = qBound(0, m_currentIndex, index.files.size() - 1);
    }
    const int targetId = index.files.at(position).id;
    const bool switched = m_configs.isEmpty() || currentId != targetId;
    const ExtPanel::Store::RowsResult rowsResult = m_store.readRows(targetId);
    if (!rowsResult.ok()) {
        return;
    }
    applyIndexModel(index, targetId, !switched);
    if (switched) {
        if (m_saveTimer != nullptr) {
            m_saveTimer->stop();
        }
        m_fullSnapshot.clear();
        m_fullConflict = false;
        if (m_saveRetryTimer != nullptr) {
            m_saveRetryTimer->stop();
        }
        rebuildRows(rowsResult.rows);
        finishLoadSuccess();
    } else if (m_saveTimer == nullptr || !m_saveTimer->isActive()) {
        // 未提交的本地输入在保存时与磁盘数据合并，不在此处覆盖。
        if (rowsResult.rows != m_snapshot) {
            applyRows(rowsResult.rows);
        }
    }
}

void ExtCommandPanel::relayoutRows()
{
    if (m_rowsLayout == nullptr) {
        return;
    }
    for (const RowWidgets &row : std::as_const(m_rows)) {
        m_rowsLayout->removeWidget(row.container);
    }
    for (int i = 0; i < m_rows.size(); ++i) {
        m_rowsLayout->insertWidget(i, m_rows.at(i).container);
    }
}

void ExtCommandPanel::addRow(const ExtPanel::RowData &item, int insertIndex)
{
    // 行结构：上方可选的注释行（[编号] + 注释），下方命令输入行
    // （输入框(弹性) | 发送(行号) | HEX | CRLF 🔚 | 删除 ✖ | 行内插入 ➕）。
    auto *container = new QWidget(this);
    auto *stack = new QVBoxLayout(container);
    stack->setContentsMargins(0, 0, 0, 0);
    stack->setSpacing(0);
    auto *commandLine = new QHBoxLayout;
    commandLine->setContentsMargins(0, 0, 0, 0);
    commandLine->setSpacing(3);
    stack->addLayout(commandLine);

    RowWidgets row;
    row.container = container;
    row.id = item.id;

    auto *input = new ExtCommandInput(container);
    row.input = input;
    input->setObjectName(QStringLiteral("extCmdInput"));
    // 对齐 python：长指令从行首开始显示（否则光标在末尾，输入框会滚到尾部，看不到开头）
    input->setCursorPosition(0);
    if (m_displayFont.pointSize() > 0) {
        input->setFont(m_displayFont);
    }
    input->setClearButtonEnabled(true);
    input->setFixedHeight(RowHeight);
    // 输入框尺寸变化时重算行尾幽灵提示（见 eventFilter）
    input->installEventFilter(this);
    commandLine->addWidget(input, 1);

    row.send = new ExtSendButton(QStringLiteral("0"), container);
    row.send->setObjectName("rowSendButton");
    // 右键按下时先保留旧注释的焦点，防止空注释提前收起让光标下的行发生变化。
    row.send->setFocusPolicy(Qt::TabFocus);
    row.send->setFixedSize(RowNumberWidth, RowHeight);
    row.send->setContextMenuPolicy(Qt::CustomContextMenu);
    row.send->setAccessibleDescription(QStringLiteral("左键发送，右键编辑注释，拖动排序"));
    commandLine->addWidget(row.send);

    row.hex = new QPushButton(container);
    row.hex->setObjectName("emojiButton");
    row.hex->setCheckable(true);
    row.hex->setFixedSize(RowHeight, RowHeight);
    row.hex->setIcon(QIcon(":/icons/hex-mode.png"));
    row.hex->setIconSize(QSize(EmojiIconSide, EmojiIconSide));
    commandLine->addWidget(row.hex);

    row.crlf = new QPushButton(container);
    row.crlf->setObjectName("emojiButton");
    row.crlf->setCheckable(true);
    row.crlf->setFixedSize(RowHeight, RowHeight);
    row.crlf->setIcon(QIcon(":/icons/crlf.png"));
    row.crlf->setIconSize(QSize(EmojiIconSide, EmojiIconSide));
    commandLine->addWidget(row.crlf);

    row.remove = new ExtDoubleClickButton(QString(), container);
    row.remove->setObjectName("emojiButton");
    row.remove->setToolTip(QStringLiteral("双击删除命令行"));
    row.remove->setFixedSize(RowHeight, RowHeight);
    row.remove->setIcon(QIcon(":/icons/row-delete.png"));
    row.remove->setIconSize(QSize(EmojiIconSide, EmojiIconSide));
    commandLine->addWidget(row.remove);

    // 行内插入 ➕：在本行下方插入一条空命令行
    row.insert = new QPushButton(container);
    row.insert->setObjectName("emojiButton");
    row.insert->setToolTip(QStringLiteral("在下方插入命令行"));
    row.insert->setFixedSize(RowHeight, RowHeight);
    row.insert->setIcon(QIcon(":/icons/row-add.png"));
    row.insert->setIconSize(QSize(EmojiIconSide, EmojiIconSide));
    commandLine->addWidget(row.insert);

    // 行内幽灵文本：提示行尾会追加的换行符（对齐 python ghost_lbl）
    row.ghost = new QLabel(lineEndingDisplay(), input);
    row.ghost->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    syncGhostFont(row);
    row.ghost->hide();

    // 拖动排序时源行高亮 / 指示线（不参与布局）。
    auto *overlay = new QFrame(container);
    overlay->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    overlay->hide();
    row.dragOverlay = overlay;

    const int rowIndex = insertIndex < 0 ? m_rows.size() : qBound(0, insertIndex, m_rows.size());
    if (rowIndex < m_rows.size()) {
        m_rowsLayout->insertWidget(m_rowsLayout->indexOf(m_rows.at(rowIndex).container), container);
    } else {
        // 追加到命令列表末尾：layout 最后一项是 stretch，插在它前面
        m_rowsLayout->insertWidget(qMax(0, m_rowsLayout->count() - 1), container);
    }
    m_rows.insert(rowIndex, row);

    if (m_preview != nullptr) {
        input->installEventFilter(m_preview);
        row.send->installEventFilter(m_preview);
    }

    QWidget *rowContainer = container;
    connect(input, &QLineEdit::textChanged, this, [this, rowContainer]() {
        if (RowWidgets *target = rowFor(rowContainer)) {
            onRowTextChanged(*target);
        }
    });
    connect(row.hex, &QPushButton::toggled, this, [this, rowContainer](bool checked) {
        if (RowWidgets *target = rowFor(rowContainer)) {
            onRowHexToggled(*target, checked);
        }
    });
    connect(row.crlf, &QPushButton::toggled, this, [this, rowContainer](bool) {
        RowWidgets *target = rowFor(rowContainer);
        if (target == nullptr) {
            return;
        }
        updateRowCrlfTooltip(*target);
        updateRowCrlfGhost(*target);
        if (!target->syncing) {
            scheduleSave();
        }
    });
    connect(row.send, &QPushButton::clicked, this, [this, rowContainer]() { sendRow(rowContainer); });
    // 等系统发出上下文菜单事件再展开，避免右键释放时触发新编辑框的粘贴菜单。
    connect(row.send, &QWidget::customContextMenuRequested, this,
            [this, rowContainer](const QPoint &) { editNote(rowContainer); });
    connect(row.send, &ExtSendButton::dragStarted, this,
            [this, rowContainer](const QPoint &position) { startRowDrag(rowContainer, position); });
    connect(row.send, &ExtSendButton::dragMoved, this, [this](const QPoint &position) { moveRowDrag(position); });
    connect(row.send, &ExtSendButton::dragFinished, this,
            [this](const QPoint &position) { finishRowDrag(position); });
    connect(row.insert, &QPushButton::clicked, this, [this, rowContainer]() { insertRowBelow(rowContainer); });
    connect(row.remove, &ExtDoubleClickButton::doubleClicked, this,
            [this, rowContainer]() { removeRow(rowContainer); });

    ExtPanel::RowData data = item;
    if (data.id.isEmpty()) {
        // 与 python uuid4().hex 相同的 32 位十六进制稳定行 ID。
        data.id = QUuid::createUuid().toString(QUuid::WithoutBraces).remove(QLatin1Char('-'));
    }
    setRowData(m_rows[rowIndex], data, false);
    updateRowHexTooltip(m_rows[rowIndex]);
    updateRowCrlfTooltip(m_rows[rowIndex]);
    QTimer::singleShot(0, this, [this, rowContainer]() {
        if (RowWidgets *target = rowFor(rowContainer)) {
            updateRowCrlfGhost(*target);
        }
    });
}

void ExtCommandPanel::setRowData(RowWidgets &row, const ExtPanel::RowData &item, bool reused)
{
    row.syncing = true;
    row.id = item.id;
    // 复用其他命令的控件时，即使内容相同也要清除旧撤销栈和选区。
    if (reused || row.input->text() != item.text) {
        setRowText(row, item.text, 0);
    }
    row.hex->setChecked(item.hex);
    row.crlf->setChecked(item.crlf);
    const QString noteText = item.note.trimmed();
    if (!noteText.isEmpty() || row.note != nullptr) {
        ensureNote(row);
        if (row.note != nullptr && (reused || row.note->text() != noteText)) {
            row.note->setNoteText(noteText);
        }
    }
    row.syncing = false;
    updateNoteIndicators(row);
    updateRowHexTooltip(row);
    updateRowCrlfTooltip(row);
    updateRowCrlfGhost(row);
}

void ExtCommandPanel::insertRowBelow(QWidget *rowWidget)
{
    if (m_rows.size() >= ExtPanel::MaxRows) {
        QMessageBox::information(this, QStringLiteral("未插入命令行"),
                                 QStringLiteral("每份配置最多 %1 行命令行。").arg(ExtPanel::MaxRows));
        return;
    }
    int index = -1;
    for (int i = 0; i < m_rows.size(); ++i) {
        if (m_rows.at(i).container == rowWidget) {
            index = i;
            break;
        }
    }
    if (index < 0) {
        return;
    }
    addRow({}, index + 1);
    renumberRows();
    updateAddButtons();
    scheduleSave();
    if (index + 1 < m_rows.size()) {
        focusRowInput(m_rows.at(index + 1).container);
    }
}

void ExtCommandPanel::focusRowInput(QWidget *container)
{
    RowWidgets *row = rowFor(container);
    if (row == nullptr) {
        return;
    }
    QLineEdit *input = row->input;
    // 插入后布局尚未更新，延后一帧再聚焦并把新行滚动到可见位置
    QTimer::singleShot(0, this, [this, input]() {
        input->setFocus(Qt::OtherFocusReason);
        if (m_scrollArea != nullptr) {
            m_scrollArea->ensureWidgetVisible(input, 0, 6);
        }
    });
}

void ExtCommandPanel::removeRow(QWidget *rowWidget)
{
    if (m_dragSourceRow != nullptr) {
        finishRowDrag(rowWidget->mapToGlobal(QPoint(0, 0)));
    }
    for (int index = 0; index < m_rows.size(); ++index) {
        if (m_rows.at(index).container == rowWidget) {
            if (m_preview != nullptr) {
                m_preview->forgetEditor(m_rows.at(index).input);
            }
            RowWidgets removed = m_rows.takeAt(index);
            if (removed.note != nullptr) {
                if (removed.note->hasFocus()) {
                    removed.note->clearFocus();
                }
                removed.note->finish();
            }
            rowWidget->hide();
            rowWidget->setParent(nullptr);
            rowWidget->deleteLater();
            break;
        }
    }
    // 删掉最后一行时补回一条空行：行内 ➕ 是唯一的添加入口，全空状态无法再添加命令
    if (m_rows.isEmpty()) {
        addRow({}, -1);
    }
    renumberRows();
    updateAddButtons();
    updateAllRowGhosts();
    scheduleSave();
}

void ExtCommandPanel::renumberRows()
{
    for (int index = 0; index < m_rows.size(); ++index) {
        RowWidgets &row = m_rows[index];
        row.send->setText(QString::number(index + 1));
        if (row.noteNumber != nullptr) {
            row.noteNumber->setText(QStringLiteral("[%1]").arg(index + 1));
        }
    }
}

void ExtCommandPanel::updateAddButtons()
{
    const bool canAdd = !m_loading && m_rows.size() < ExtPanel::MaxRows;
    for (const RowWidgets &row : std::as_const(m_rows)) {
        row.remove->setEnabled(!m_rows.isEmpty() && !m_loading);
        if (row.insert != nullptr) {
            row.insert->setEnabled(canAdd);
            row.insert->setToolTip(m_rows.size() >= ExtPanel::MaxRows
                                       ? QStringLiteral("已达 %1 行上限").arg(ExtPanel::MaxRows)
                                       : QStringLiteral("在下方插入命令行"));
        }
    }
}

void ExtCommandPanel::sendRow(QWidget *rowWidget)
{
    // 数字按钮在按下时保留焦点，确认左键点击后再结束编辑，避免提前改变行位置。
    clearEditorFocus();
    // 对齐 python ExtCmdPanel._on_send（含 HEX 归一化、空文本仅发换行符等分支）
    RowWidgets *target = rowFor(rowWidget);
    if (target == nullptr) {
        return;
    }
    RowWidgets &row = *target;
    QString text = row.input->text();
    const QByteArray lineEndingBytes = lineEnding().toLatin1();
    QByteArray data;
    if (row.hex->isChecked()) {
        if (text.trimmed().isEmpty()) {
            data = lineEndingBytes;
        } else {
            const QString cleaned = hexClean(text);
            QString normalized;
            if (!cleaned.isEmpty()) {
                QString padded = cleaned;
                if (padded.size() % 2 != 0) {
                    padded = padded.left(padded.size() - 1) + QLatin1Char('0') + padded.right(1);
                }
                normalized = hexFormatPairs(cleaned);
                data = QByteArray::fromHex(padded.toLatin1());
            }
            if (!normalized.isEmpty() && normalized != text) {
                setRowText(row, normalized);
                updateRowCrlfGhost(row);
                QTimer::singleShot(0, this, [this, rowWidget]() {
                    RowWidgets *refreshed = rowFor(rowWidget);
                    if (refreshed != nullptr) {
                        updateRowCrlfGhost(*refreshed);
                    }
                });
                scheduleSave();
            }
            if (row.crlf->isChecked()) {
                data.append(lineEndingBytes);
            }
        }
    } else if (text.isEmpty()) {
        if (!row.crlf->isChecked()) {
            return;
        }
        data = lineEndingBytes;
    } else {
        if (row.crlf->isChecked()) {
            text.append(lineEnding());
        }
        data = EncodingUtils::encode(text, txEncoding());
    }
    if (!data.isEmpty()) {
        emit sendRequested(data);
    }
}

QString ExtCommandPanel::configFilePath(int id) const
{
    return m_store.configFilePath(id);
}

void ExtCommandPanel::ensureNote(RowWidgets &row)
{
    if (row.note != nullptr || row.container == nullptr) {
        return;
    }
    auto *stack = qobject_cast<QVBoxLayout *>(row.container->layout());
    if (stack == nullptr) {
        return;
    }
    auto *number = new QLabel(QStringLiteral("[%1]").arg(row.send->text()), row.container);
    number->setObjectName(QStringLiteral("extCmdNumber"));
    number->setContentsMargins(3, 4, 0, 0);
    number->setFont(noteFont());
    number->setStyleSheet(commandNumberCss(noteFont()));
    auto *note = new ExtCommandNote(number, row.container);
    note->setFont(noteFont());
    note->setStyleSheet(commandNoteCss(noteFont()));
    auto *line = new QHBoxLayout;
    line->setContentsMargins(0, 0, 0, 0);
    line->setSpacing(2);
    line->addWidget(number, 0, Qt::AlignTop);
    line->addWidget(note, 1);
    stack->insertLayout(0, line);
    row.noteNumber = number;
    row.note = note;

    QWidget *container = row.container;
    note->setFocusOutHandler([this, container](QFocusEvent *event) {
        RowWidgets *target = rowFor(container);
        if (target == nullptr || target->note == nullptr) {
            return;
        }
        if (event->reason() == Qt::PopupFocusReason) {
            return;
        }
        QWidget *focus = QApplication::focusWidget();
        if (event->reason() == Qt::MouseFocusReason && focus != nullptr && m_rowsContainer != nullptr
            && m_rowsContainer->isAncestorOf(focus)
            && focus->objectName() == QLatin1String("emojiButton")) {
            // 按下时收起空注释会让按钮移出鼠标。删除按钮还需为第二次点击保留位置。
            const bool doubleClickProtected = qobject_cast<ExtDoubleClickButton *>(focus) != nullptr;
            target->note->startFinishTimer(doubleClickProtected ? QApplication::doubleClickInterval() : 0);
        } else {
            target->note->finish();
        }
    });
    connect(note, &QTextEdit::textChanged, this, [this, container]() {
        RowWidgets *target = rowFor(container);
        if (target != nullptr) {
            onNoteChanged(*target);
        }
    });
}

void ExtCommandPanel::editNote(QWidget *rowWidget)
{
    RowWidgets *row = rowFor(rowWidget);
    if (row == nullptr) {
        return;
    }
    ensureNote(*row);
    ExtCommandNote *note = row->note;
    if (note == nullptr) {
        return;
    }
    closeSendHints();
    note->edit();
    QPointer<ExtCommandNote> guard(note);
    QTimer::singleShot(0, this, [this, guard]() {
        if (guard.isNull() || m_scrollArea == nullptr) {
            return;
        }
        m_scrollArea->ensureWidgetVisible(guard.data(), 0, 4);
    });
}

void ExtCommandPanel::onNoteChanged(RowWidgets &row)
{
    if (row.note == nullptr) {
        return;
    }
    row.note->refresh();
    updateNoteIndicators(row);
    if (!row.syncing) {
        scheduleSave();
    }
}

void ExtCommandPanel::updateNoteIndicators(RowWidgets &row)
{
    if (row.input != nullptr) {
        row.input->setHasNote(row.note != nullptr && !row.note->text().isEmpty());
    }
}

void ExtCommandPanel::closeSendHints()
{
    for (const RowWidgets &row : std::as_const(m_rows)) {
        if (row.send != nullptr) {
            row.send->closeHint();
        }
    }
}

void ExtCommandPanel::clearEditorFocus()
{
    QWidget *editor = QApplication::focusWidget();
    if (editor == nullptr) {
        return;
    }
    if (qobject_cast<QLineEdit *>(editor) != nullptr || qobject_cast<QTextEdit *>(editor) != nullptr
        || qobject_cast<QPlainTextEdit *>(editor) != nullptr
        || qobject_cast<QAbstractSpinBox *>(editor) != nullptr
        || (qobject_cast<QComboBox *>(editor) != nullptr && static_cast<QComboBox *>(editor)->isEditable())) {
        editor->clearFocus();
    }
}

void ExtCommandPanel::nudgeScroll()
{
    // 触发布局重算，让滚动条范围与当前命令行数量同步（滚动条保持隐藏样式）。
    if (m_rowsContainer != nullptr) {
        m_rowsContainer->adjustSize();
    }
    if (m_scrollArea != nullptr) {
        m_scrollArea->updateGeometry();
        if (QScrollBar *bar = m_scrollArea->verticalScrollBar()) {
            bar->update();
        }
    }
}

int ExtCommandPanel::dragSlotAt(const QPoint &globalPos) const
{
    if (m_rowsContainer == nullptr) {
        return 0;
    }
    const QPoint local = m_rowsContainer->mapFromGlobal(globalPos);
    for (int index = 0; index < m_rows.size(); ++index) {
        const QWidget *widget = m_rows.at(index).container;
        if (local.y() < widget->geometry().center().y()) {
            return index;
        }
    }
    return m_rows.size();
}

void ExtCommandPanel::startRowDrag(QWidget *rowWidget, const QPoint &globalPos)
{
    if (m_rows.size() < 2) {
        return;
    }
    RowWidgets *row = rowFor(rowWidget);
    if (row == nullptr || row->dragOverlay == nullptr) {
        return;
    }
    m_dragSourceRow = rowWidget;
    row->dragOverlay->setGeometry(row->container->rect());
    row->dragOverlay->setStyleSheet(
        QStringLiteral("QFrame { border: 2px solid #2a82da; border-radius: 4px; background: transparent; }"));
    row->dragOverlay->show();
    row->dragOverlay->raise();
    if (m_dragLine != nullptr) {
        m_dragLine->setStyleSheet(
            QStringLiteral("QFrame { border: none; background: #2a82da; min-height: 3px; max-height: 3px; }"));
        m_dragLine->raise();
    }
    if (m_preview != nullptr) {
        m_preview->scheduleReposition();
    }
    moveRowDrag(globalPos);
}

void ExtCommandPanel::moveRowDrag(const QPoint &globalPos)
{
    if (m_dragSourceRow == nullptr || m_dragLine == nullptr || m_rowsContainer == nullptr) {
        return;
    }
    const int slot = dragSlotAt(globalPos);
    m_dragTargetSlot = slot;
    int lineY = 0;
    if (slot >= 0 && slot < m_rows.size()) {
        lineY = m_rows.at(slot).container->geometry().top() - 2;
    } else if (!m_rows.isEmpty()) {
        lineY = m_rows.last().container->geometry().bottom() + 1;
    }
    m_dragLine->setGeometry(0, qMax(0, lineY), m_rowsContainer->width(), 3);
    m_dragLine->show();
    m_dragLine->raise();
}

void ExtCommandPanel::finishRowDrag(const QPoint &globalPos)
{
    if (m_dragSourceRow == nullptr) {
        return;
    }
    moveRowDrag(globalPos);
    QWidget *source = m_dragSourceRow;
    int sourceIndex = -1;
    for (int index = 0; index < m_rows.size(); ++index) {
        if (m_rows.at(index).container == source) {
            sourceIndex = index;
            break;
        }
    }
    const int targetSlot = m_dragTargetSlot;
    clearRowDrag();
    if (sourceIndex < 0 || targetSlot < 0) {
        return;
    }
    const int targetIndex = targetSlot - (targetSlot > sourceIndex ? 1 : 0);
    if (targetIndex == sourceIndex) {
        return;
    }
    RowWidgets row = m_rows.takeAt(sourceIndex);
    m_rows.insert(qBound(0, targetIndex, m_rows.size()), row);
    relayoutRows();
    renumberRows();
    scheduleSave();
    nudgeScroll();
    if (m_preview != nullptr) {
        m_preview->scheduleReposition();
    }
}

void ExtCommandPanel::clearRowDrag()
{
    if (m_dragSourceRow != nullptr) {
        if (RowWidgets *row = rowFor(m_dragSourceRow)) {
            if (row->dragOverlay != nullptr) {
                row->dragOverlay->hide();
            }
        }
    }
    m_dragSourceRow = nullptr;
    m_dragTargetSlot = -1;
    if (m_dragLine != nullptr) {
        m_dragLine->hide();
    }
}

bool ExtCommandPanel::eventFilter(QObject *watched, QEvent *event)
{
    // 输入框宽度变化（首次布局、拖动分割条、窗口缩放）后必须重算幽灵提示，
    // 否则会沿用布局前的旧几何，出现提示压住正文、或该显示时不显示的问题。
    if (event->type() == QEvent::Resize) {
        if (auto *edit = qobject_cast<QLineEdit *>(watched)) {
            RowWidgets *row = rowFor(edit->parentWidget());
            if (row != nullptr) {
                updateRowCrlfGhost(*row);
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}
