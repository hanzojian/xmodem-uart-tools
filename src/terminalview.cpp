#include "terminalview.h"

#include "keywordhighlighter.h"
#include "rxtextformat.h"

#include <QApplication>
#include <QClipboard>
#include <QKeyEvent>
#include <QKeySequence>
#include <QJsonArray>
#include <QJsonObject>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QRegularExpression>
#include <QScrollBar>
#include <QStyleHints>
#include <QTextBlock>
#include <QTextDocumentFragment>
#include <QWheelEvent>

namespace {

// 与原版 line_number_gutter 一致：灰色行号，右对齐，宽度随位数增长
class LineNumberGutter final : public QWidget
{
public:
    explicit LineNumberGutter(TerminalView *view)
        : QWidget(view), m_view(view)
    {
        setObjectName("lineNumberGutter");
        setAttribute(Qt::WA_TransparentForMouseEvents);
    }

    QSize sizeHint() const override { return QSize(m_view->gutterWidth(), 0); }

protected:
    void paintEvent(QPaintEvent *event) override { m_view->paintGutter(event); }

private:
    TerminalView *m_view;
};

} // namespace

TerminalView::TerminalView(QWidget *parent)
    : QPlainTextEdit(parent)
{
    setReadOnly(true);
    // 接收区是只读日志流，不需要撤销历史。若不关闭，QTextDocument 会把每个编辑块
    // 连同文本和格式一直留在 undo 栈里，裁剪掉的行仍然占内存，长时间挂测内存只增不减。
    setUndoRedoEnabled(false);
    m_gutter = new LineNumberGutter(this);
    connect(this, &QPlainTextEdit::blockCountChanged, this, &TerminalView::updateGutterGeometry);
    connect(this, &QPlainTextEdit::updateRequest, this,
            [this](const QRect &rect, int dy) {
        if (m_gutter == nullptr) {
            return;
        }
        if (dy != 0) {
            m_gutter->scroll(0, dy);
        } else {
            m_gutter->update(0, rect.y(), m_gutter->width(), rect.height());
        }
    });
    updateGutterGeometry(0);
    // 关键字前景色：仅接收正文（RxTextFormat 标记为 Plain 的片段），通过 layout 格式层叠加
    m_keywordHighlighter = new KeywordHighlighter(this, this);
    connect(this, &QPlainTextEdit::cursorPositionChanged, this, [this]() {
        if (m_keywordHighlighter != nullptr) {
            m_keywordHighlighter->refresh();
        }
    });
    connect(this, &QPlainTextEdit::textChanged, this, [this]() {
        if (m_keywordHighlighter != nullptr) {
            m_keywordHighlighter->refresh();
        }
    });
    // 对齐 python：双击/三击需要鼠标移动事件才能判断「按住拖动」状态
    viewport()->setMouseTracking(true);
    viewport()->installEventFilter(this);
    connect(verticalScrollBar(), &QScrollBar::valueChanged, this, [this](int value) {
        if (m_scrollMode != ScrollMode::SemiAuto) {
            return;
        }
        // 对齐 python 版 _on_user_scroll：滚离底部关闭自动滚动，回到底部重新开启
        QScrollBar *bar = verticalScrollBar();
        const bool atBottom = value >= bar->maximum();
        if (atBottom == m_atBottom) {
            return;
        }
        m_atBottom = atBottom;
        emit autoScrollSuspended(!atBottom);
    });
}

void TerminalView::resetLineClick()
{
    m_lineClickTimer.invalidate();
    m_lineClickBlock = QTextBlock();
    m_lineClickHeld = false;
}

bool TerminalView::handleLineClick(QEvent *event)
{
    // 对齐 python receive_panel._handle_line_click：
    // 双击按 Qt 选词规则选中当前词，三击（第二次按下落在同一行）选中整行但不含段落分隔符。
    const QEvent::Type kind = event->type();
    if (kind == QEvent::Hide || kind == QEvent::Wheel) {
        resetLineClick();
        return false;
    }
    if (m_lineClickTimer.isValid()
        && m_lineClickTimer.hasExpired(QApplication::doubleClickInterval())) {
        resetLineClick();
    }
    if (m_lineClickHeld) {
        if (kind == QEvent::MouseMove) {
            const auto *mouseEvent = static_cast<QMouseEvent *>(event);
            if (mouseEvent->buttons().testFlag(Qt::LeftButton)) {
                return true;
            }
        }
        if (kind == QEvent::MouseButtonRelease) {
            const auto *mouseEvent = static_cast<QMouseEvent *>(event);
            if (mouseEvent->button() == Qt::LeftButton) {
                resetLineClick();
                return true;
            }
        }
    }
    if (kind == QEvent::MouseButtonPress || kind == QEvent::MouseButtonDblClick) {
        const auto *mouseEvent = static_cast<QMouseEvent *>(event);
        const QPoint position = mouseEvent->position().toPoint();
        const QTextCursor cursor = cursorForPosition(position);
        const bool plainLeft = mouseEvent->button() == Qt::LeftButton
            && mouseEvent->modifiers() == Qt::NoModifier;
        const int doubleClickDistance = QApplication::styleHints()->mouseDoubleClickDistance();
        const bool triple = kind == QEvent::MouseButtonPress && plainLeft
            && m_lineClickTimer.isValid()
            && (position - m_lineClickPosition).manhattanLength() <= doubleClickDistance
            && m_lineClickBlock.isValid() && cursor.block() == m_lineClickBlock;
        resetLineClick();
        if (kind == QEvent::MouseButtonDblClick && mouseEvent->button() == Qt::LeftButton) {
            if (plainLeft) {
                m_lineClickPosition = position;
                m_lineClickBlock = cursor.block();
                m_lineClickTimer.start();
            }
            // 使用 Qt 选词规则，避免其默认三击处理另行选入段落分隔符
            QTextCursor selection = cursor;
            selection.select(QTextCursor::WordUnderCursor);
            setFocus(Qt::MouseFocusReason);
            setTextCursor(selection);
            return true;
        }
        if (triple) {
            m_lineClickHeld = true;
            QTextCursor selection = cursor;
            selection.movePosition(QTextCursor::StartOfBlock);
            // 不包含段落分隔符，避免选区和当前行高亮落到下一行
            selection.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
            setFocus(Qt::MouseFocusReason);
            setTextCursor(selection);
            return true;
        }
    } else if (kind == QEvent::MouseMove && m_lineClickTimer.isValid()) {
        const auto *mouseEvent = static_cast<QMouseEvent *>(event);
        if (mouseEvent->modifiers() != Qt::NoModifier
            || (mouseEvent->position().toPoint() - m_lineClickPosition).manhattanLength()
                > QApplication::styleHints()->mouseDoubleClickDistance()) {
            resetLineClick();
        }
    } else if (kind == QEvent::MouseButtonRelease) {
        const auto *mouseEvent = static_cast<QMouseEvent *>(event);
        if (mouseEvent->button() != Qt::LeftButton
            || mouseEvent->modifiers() != Qt::NoModifier) {
            resetLineClick();
        }
    }
    return false;
}

bool TerminalView::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == viewport() && handleLineClick(event)) {
        return true;
    }
    if (watched == this
        && (event->type() == QEvent::KeyPress || event->type() == QEvent::FocusOut
            || event->type() == QEvent::Hide)) {
        resetLineClick();
    }
    return QPlainTextEdit::eventFilter(watched, event);
}

void TerminalView::setScrollMode(ScrollMode mode)
{
    m_scrollMode = mode;
    m_atBottom = true;
}

TerminalView::ScrollMode TerminalView::scrollMode() const
{
    return m_scrollMode;
}

int TerminalView::gutterWidth() const
{
    if (m_gutter == nullptr) {
        return 0;
    }
    // 对齐 python LineNumberGutter(max_digits=6)：LEFT_PADDING + advance("9" × 6) + RIGHT_PADDING，
    // 固定 6 位宽度（不随行数变化），与发送输入框的装订线保持一致
    return 6 + fontMetrics().horizontalAdvance(QStringLiteral("999999")) + 6;
}

void TerminalView::updateGutterGeometry(int blockCount)
{
    Q_UNUSED(blockCount)
    if (m_gutter == nullptr) {
        return;
    }
    setViewportMargins(gutterWidth(), 0, 0, 0);
    // 装订线贴控件左上角（不能用 contentsRect：QSS 的 padding 会把 contentsRect 右移 6px，
    // 导致分隔线比发送框装订线右移 6px）；viewport 的 6px 内边距由 QSS 自己提供
    m_gutter->setGeometry(QRect(rect().left(), rect().top(), gutterWidth(), rect().height()));
}

void TerminalView::changeEvent(QEvent *event)
{
    QPlainTextEdit::changeEvent(event);
    // 全局 QSS 改字号（字体大小设置/主题重建）会让装订线宽度变化，必须重算
    if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange) {
        updateGutterGeometry(blockCount());
    }
}

void TerminalView::refreshGutterMetrics()
{
    updateGutterGeometry(blockCount());
}

void TerminalView::setKeywordGroups(const QJsonArray &groups)
{
    if (m_keywordHighlighter == nullptr) {
        return;
    }
    m_keywordHighlighter->setRules(groups);
}

bool TerminalView::hasKeywordRules() const
{
    return m_keywordHighlighter != nullptr && m_keywordHighlighter->hasEnabledRules();
}

void TerminalView::paintGutter(QPaintEvent *event)
{
    QPainter painter(m_gutter);
    // 对齐 python line_number_gutter：装订线背景与接收区同色（视觉上透明），
    // 只在右侧画一条 8% 白的分隔线，不再整块填深色。
    painter.fillRect(event->rect(), QColor("#161616"));
    painter.setPen(QColor(255, 255, 255, 20));
    painter.drawLine(m_gutter->width() - 1, event->rect().top(),
                     m_gutter->width() - 1, event->rect().bottom());

    QTextBlock block = firstVisibleBlock();
    int blockNumber = block.blockNumber();
    // 装订线原点在控件左上角（rect()），而 QSS 的 padding 会让 viewport 下移、文档坐标却从 0 起
    // —— 用「viewport 偏移 + 首行光标矩形」换算正文首行真实 y，否则行号会比正文高 4px
    const QTextBlock firstBlock = firstVisibleBlock();
    const int documentTop =
        qRound(blockBoundingGeometry(firstBlock).translated(contentOffset()).top());
    const int textTop = viewport()->mapTo(this, QPoint(0, 0)).y() - rect().top()
        + cursorRect(QTextCursor(firstBlock)).top();
    const int topInset = textTop - documentTop;
    int top = qRound(blockBoundingGeometry(block).translated(contentOffset()).top()) + topInset;
    int bottom = top + qRound(blockBoundingRect(block).height());

    painter.setPen(QColor("#8f8f8f"));
    while (block.isValid() && top <= event->rect().bottom()) {
        if (block.isVisible() && bottom >= event->rect().top()) {
            painter.drawText(0, top, m_gutter->width() - 6,
                             fontMetrics().height(), Qt::AlignRight | Qt::AlignVCenter,
                             QString::number(blockNumber + 1));
        }
        block = block.next();
        top = bottom;
        bottom = top + qRound(blockBoundingRect(block).height());
        ++blockNumber;
    }
}

void TerminalView::setLineNumbersVisible(bool visible)
{
    if (m_gutter == nullptr) {
        return;
    }
    m_gutter->setVisible(visible);
    setViewportMargins(visible ? gutterWidth() : 0, 0, 0, 0);
}

bool TerminalView::lineNumbersVisible() const
{
    return m_gutter != nullptr && m_gutter->isVisible();
}

void TerminalView::resizeEvent(QResizeEvent *event)
{
    QPlainTextEdit::resizeEvent(event);
    if (m_gutter == nullptr) {
        return;
    }
    m_gutter->setGeometry(QRect(rect().left(), rect().top(), gutterWidth(), rect().height()));
}

void TerminalView::wheelEvent(QWheelEvent *event)
{
    // 对齐 python receive_panel.eventFilter：Ctrl+滚轮按 120 的倍数换算字号步进
    if (event->modifiers().testFlag(Qt::ControlModifier)) {
        m_zoomWheelDelta += event->angleDelta().y();
        const int steps = m_zoomWheelDelta / 120;
        m_zoomWheelDelta -= steps * 120;
        if (steps != 0) {
            emit zoomStepsRequested(steps);
        }
        event->accept();
        return;
    }
    QPlainTextEdit::wheelEvent(event);
}

void TerminalView::setTerminalMode(bool enabled)
{
    m_terminalMode = enabled;
    setFocusPolicy(enabled ? Qt::StrongFocus : Qt::ClickFocus);
}

void TerminalView::setSerialConnected(bool connected)
{
    m_serialConnected = connected;
}

void TerminalView::setFollowOutput(bool enabled)
{
    m_followOutput = enabled;
}

void TerminalView::setDisplayLimit(qsizetype characters)
{
    m_displayLimitCharacters = qMax<qsizetype>(1, characters);
    trimDocument();
}

void TerminalView::appendTerminalText(const QString &text)
{
    const bool followOutput = m_followOutput;
    QTextCursor savedTextCursor;
    QScrollBar *bar = verticalScrollBar();
    const int savedScrollPosition = bar->value();
    const int blocksBeforeAppend = document()->blockCount();
    int blocksInserted = 0;
    if (!followOutput) {
        savedTextCursor = textCursor();
    }

    m_pendingInput.append(text);
    // 光标必须跨批次保持：设备常用「ESC[2K\r」刷新同一行状态。若每批都从文档末尾新建光标，
    // 光标移动类 CSI 只在本批内有效，跨批的状态栏/进度条输出就会错乱。
    QTextCursor cursor = m_terminalCursor;
    if (cursor.isNull() || cursor.document() != document()) {
        cursor = QTextCursor(document());
        cursor.movePosition(QTextCursor::End);
    }
    // 对齐 python terminal_receive_panel._insert_styled：ANSI 着色片段保留设备颜色，
    // 未着色的正文标记为普通正文，关键字前景色只叠加到这部分内容上。
    // 注意：格式必须按「当前 SGR 状态」逐段取，不能在循环外算一次——
    // 否则同一批数据里的 \033[32m 颜色对这一段正文完全不生效。
    const auto currentFormat = [this]() {
        QTextCharFormat format = m_terminalFormat;
        const bool styled = m_terminalFormat.hasProperty(QTextFormat::ForegroundBrush)
            || m_terminalFormat.hasProperty(QTextFormat::BackgroundBrush)
            || m_terminalFormat.fontWeight() != QFont::Normal;
        RxText::markBody(&format, styled ? RxText::Ansi : RxText::Plain);
        return format;
    };
    int position = 0;
    while (position < m_pendingInput.size()) {
        const int runStart = position;
        while (position < m_pendingInput.size()) {
            const ushort code = m_pendingInput.at(position).unicode();
            if (code < 0x20 || code == 0x1b) {
                break;
            }
            ++position;
        }
        if (position > runStart) {
            cursor.insertText(m_pendingInput.mid(runStart, position - runStart), currentFormat());
            continue;
        }

        const QChar character = m_pendingInput.at(position);
        if (character == QChar(0x1b)) {
            if (position + 1 >= m_pendingInput.size()) {
                break;
            }
            if (m_pendingInput.at(position + 1) != '[') {
                position += 2;
                continue;
            }
            int finalIndex = position + 2;
            while (finalIndex < m_pendingInput.size()
                   && !m_pendingInput.at(finalIndex).isLetter()
                   && m_pendingInput.at(finalIndex) != '~') {
                ++finalIndex;
            }
            if (finalIndex >= m_pendingInput.size()) {
                break;
            }
            const QString parameters = m_pendingInput.mid(position + 2, finalIndex - position - 2);
            handleCsi(cursor, parameters, m_pendingInput.at(finalIndex));
            position = finalIndex + 1;
            continue;
        }
        if (character == '\r') {
            cursor.movePosition(QTextCursor::StartOfBlock);
        } else if (character == '\n') {
            cursor.movePosition(QTextCursor::EndOfBlock);
            cursor.insertBlock();
            ++blocksInserted;
        } else if (character == '\b') {
            // 对齐 python：退格只是左移一格，后续字符覆盖它（不是删除）
            cursor.movePosition(QTextCursor::Left, QTextCursor::MoveAnchor);
        } else if (character == '\t') {
            cursor.insertText("    ", currentFormat());
        }
        ++position;
    }
    m_pendingInput.remove(0, position);
    // 记住光标，供下一批数据继续在同一位置续写
    m_terminalCursor = cursor;
    trimDocument();
    if (!followOutput) {
        setTextCursor(savedTextCursor);
        const int blocksRemoved = qMax(
            0, blocksBeforeAppend + blocksInserted - document()->blockCount());
        bar->setValue(qBound(bar->minimum(), savedScrollPosition - blocksRemoved,
                             bar->maximum()));
        return;
    }
    // 用户拖选时不能抢走控件光标，否则选区末端跟到最新输出、复制到的永远是末尾内容。
    // 此时 ensureCursorVisible 会滚到那个已不动的旧光标处，因此改用滚动条跟到末尾。
    if (textCursor().hasSelection()) {
        verticalScrollBar()->setValue(verticalScrollBar()->maximum());
        return;
    }
    setTextCursor(cursor);
    ensureCursorVisible();
}

void TerminalView::appendSystemText(const QString &text)
{
    const bool followOutput = m_followOutput;
    QTextCursor savedTextCursor;
    QScrollBar *bar = verticalScrollBar();
    const int savedScrollPosition = bar->value();
    QTextDocument *textDocument = document();
    const int blocksBeforeAppend = textDocument->blockCount();
    int blocksInserted = 0;
    if (!followOutput) {
        savedTextCursor = textCursor();
    }

    // 对齐 python 版 append_system_message：灰色、无时间戳，插在终端光标处
    QTextCharFormat systemFormat;
    systemFormat.setForeground(QColor("#888888"));
    QTextCursor cursor(document());
    cursor.movePosition(QTextCursor::End);
    if (!document()->isEmpty()) {
        cursor.insertText("\r\n", m_terminalFormat);
        ++blocksInserted;
    }
    QString normalizedText = text;
    normalizedText.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    normalizedText.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    blocksInserted += normalizedText.count(QLatin1Char('\n'));
    cursor.insertText(text, systemFormat);
    trimDocument();
    if (!followOutput) {
        setTextCursor(savedTextCursor);
        const int blocksRemoved = qMax(
            0, blocksBeforeAppend + blocksInserted - textDocument->blockCount());
        bar->setValue(qBound(bar->minimum(), savedScrollPosition - blocksRemoved,
                             bar->maximum()));
        return;
    }
    if (textCursor().hasSelection()) {
        verticalScrollBar()->setValue(verticalScrollBar()->maximum());
        return;
    }
    setTextCursor(cursor);
    ensureCursorVisible();
}

void TerminalView::resetTerminal()
{
    clear();
    m_pendingInput.clear();
    m_terminalFormat = QTextCharFormat();
    m_cursorStack.clear();
    m_terminalCursor = QTextCursor(document());
    m_terminalCursor.movePosition(QTextCursor::End);
}

void TerminalView::trimDocument()
{
    QTextDocument *textDocument = document();
    const qsizetype characterCount = textDocument->characterCount() - 1;
    // 字符预算之外再加一道块数上限：QTextDocument 每块约 1 KB 固定开销，
    // 短行终端输出只按字符裁剪同样会把内存推到 GB 级。
    constexpr int MaxTerminalBlocks = 150000;
    const int blocksOverCap = textDocument->blockCount() - MaxTerminalBlocks;
    if (characterCount <= m_displayLimitCharacters && blocksOverCap <= 0) {
        return;
    }

    qsizetype removeCount = qMax<qsizetype>(0, characterCount - m_displayLimitCharacters);
    if (blocksOverCap > 0) {
        // 只多删一小段，避免一次搬移十几万块造成明显卡顿
        const QTextBlock keepBlock = textDocument->findBlockByNumber(blocksOverCap + 2000);
        removeCount = qMax<qsizetype>(removeCount, keepBlock.position());
    }
    if (removeCount <= 0) {
        return;
    }
    if (removeCount < characterCount
        && textDocument->characterAt(int(removeCount - 1)).isHighSurrogate()
        && textDocument->characterAt(int(removeCount)).isLowSurrogate()) {
        ++removeCount;
    }

    QTextCursor cursor(textDocument);
    cursor.setPosition(0);
    cursor.setPosition(int(removeCount), QTextCursor::KeepAnchor);
    cursor.removeSelectedText();
}

QString TerminalView::normalizedSelectionText() const
{
    // 对齐 python _normalized_selection_text：提取可稳定粘贴的纯文本，
    // 规避 NUL 等控制符导致外部应用提前截断
    const QTextCursor cursor = textCursor();
    if (!cursor.hasSelection()) {
        return QString();
    }
    QString text = cursor.selection().toPlainText();
    if (text.isEmpty()) {
        text = cursor.selectedText();
    }
    text.replace(QChar(0x2029), QLatin1Char('\n'));
    text.replace(QChar(0x2028), QLatin1Char('\n'));
    text.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    QString cleaned;
    cleaned.reserve(text.size());
    for (const QChar character : text) {
        if (character == QLatin1Char('\n') || character == QLatin1Char('\t')
            || character.unicode() >= 0x20) {
            cleaned.append(character);
        }
    }
    return cleaned;
}

void TerminalView::keyPressEvent(QKeyEvent *event)
{
    // 对齐 python receive_panel / terminal_receive_panel 的 eventFilter：显式接管 Ctrl+A / Ctrl+C。
    // QPlainTextEdit 默认复制在大段文本上会被截断，且剪贴板里的 U+2029 与 C0 控制符（尤其
    // \x00）会让外部应用粘贴时提前截断，表现为「全选复制只得到一部分」。
    if (event->matches(QKeySequence::SelectAll)) {
        selectAll();
        return;
    }
    if (event->key() == Qt::Key_C && event->modifiers().testFlag(Qt::ControlModifier)) {
        const QString text = normalizedSelectionText();
        if (!text.isEmpty()) {
            QApplication::clipboard()->setText(text);
        }
        return;
    }
    if (!m_terminalMode) {
        QPlainTextEdit::keyPressEvent(event);
        return;
    }
    if (event->matches(QKeySequence::Find)) {
        emit searchRequested();
        return;
    }
    if (!m_serialConnected) {
        emit inputRejected();
        return;
    }

    switch (event->key()) {
    case Qt::Key_Up: emit controlInputRequested("\x1b[A"); return;
    case Qt::Key_Down: emit controlInputRequested("\x1b[B"); return;
    case Qt::Key_Right: emit controlInputRequested("\x1b[C"); return;
    case Qt::Key_Left: emit controlInputRequested("\x1b[D"); return;
    case Qt::Key_Backspace: emit controlInputRequested("\x08"); return;
    case Qt::Key_Return:
    case Qt::Key_Enter: emit returnRequested(); return;
    default: break;
    }
    if (!event->text().isEmpty()) {
        emit textInputRequested(event->text());
    }
}

void TerminalView::handleCsi(QTextCursor &cursor, const QString &parameters, QChar command)
{
    QList<int> values;
    for (const QString &part : parameters.split(';')) {
        bool valid = false;
        const int value = part.toInt(&valid);
        values.append(valid ? value : 0);
    }
    const int amount = values.isEmpty() || values.first() == 0 ? 1 : values.first();
    if (command == 'm') {
        applySgr(values);
    } else if (command == 'C') {
        cursor.movePosition(QTextCursor::Right, QTextCursor::MoveAnchor, amount);
    } else if (command == 'D') {
        cursor.movePosition(QTextCursor::Left, QTextCursor::MoveAnchor, amount);
    } else if (command == 'A') {
        cursor.movePosition(QTextCursor::Up, QTextCursor::MoveAnchor, amount);
    } else if (command == 'B') {
        cursor.movePosition(QTextCursor::Down, QTextCursor::MoveAnchor, amount);
    } else if (command == 'G') {
        cursor.movePosition(QTextCursor::StartOfBlock);
        cursor.movePosition(QTextCursor::Right, QTextCursor::MoveAnchor, qMax(0, amount - 1));
    } else if (command == 'J') {
        // 对齐 python：0/缺省=光标到末尾，1=开头到光标，2=整屏
        const int mode = values.value(0);
        if (mode == 1) {
            cursor.movePosition(QTextCursor::Start, QTextCursor::KeepAnchor);
            cursor.removeSelectedText();
            cursor.movePosition(QTextCursor::Start);
        } else if (mode == 2) {
            clear();
            cursor = QTextCursor(document());
        } else {
            cursor.movePosition(QTextCursor::End, QTextCursor::KeepAnchor);
            cursor.removeSelectedText();
        }
    } else if (command == 'K') {
        const int mode = values.value(0);
        if (mode == 1) {
            // 开头到光标
            const QTextCursor restore = cursor;
            cursor.movePosition(QTextCursor::StartOfBlock, QTextCursor::KeepAnchor);
            cursor.removeSelectedText();
            cursor.setPosition(restore.block().position());
        } else if (mode == 2) {
            // 整行清空
            cursor.movePosition(QTextCursor::StartOfBlock);
            cursor.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
            cursor.removeSelectedText();
        } else {
            // 光标到行尾
            cursor.movePosition(QTextCursor::EndOfBlock, QTextCursor::KeepAnchor);
            cursor.removeSelectedText();
        }
    } else if (command == 's') {
        m_cursorStack.append({cursor.blockNumber(), cursor.positionInBlock()});
    } else if (command == 'u' && !m_cursorStack.isEmpty()) {
        const QPair<int, int> saved = m_cursorStack.takeLast();
        const QTextBlock block = document()->findBlockByNumber(qMax(0, saved.first));
        if (block.isValid()) {
            cursor.setPosition(qMin(block.position() + saved.second,
                                    block.position() + block.length() - 1));
        }
    }
}

void TerminalView::applySgr(const QList<int> &parameters)
{
    const QList<int> codes = parameters.isEmpty() ? QList<int>{0} : parameters;
    for (int index = 0; index < codes.size(); ++index) {
        const int code = codes.at(index);
        if (code == 0) {
            m_terminalFormat = QTextCharFormat();
        } else if (code == 1) {
            m_terminalFormat.setFontWeight(QFont::Bold);
        } else if (code == 22) {
            m_terminalFormat.setFontWeight(QFont::Normal);
        } else if ((code >= 30 && code <= 37) || (code >= 90 && code <= 97)) {
            m_terminalFormat.setForeground(ansiColor(code, false));
        } else if ((code >= 40 && code <= 47) || (code >= 100 && code <= 107)) {
            m_terminalFormat.setBackground(ansiColor(code, true));
        } else if (code == 39) {
            m_terminalFormat.clearForeground();
        } else if (code == 49) {
            m_terminalFormat.clearBackground();
        } else if ((code == 38 || code == 48) && index + 2 < codes.size() && codes.at(index + 1) == 5) {
            const int paletteIndex = qBound(0, codes.at(index + 2), 255);
            QColor color;
            if (paletteIndex < 16) {
                color = ansiColor((code == 38 ? 30 : 40) + (paletteIndex % 8), code == 48);
            } else if (paletteIndex < 232) {
                const int value = paletteIndex - 16;
                // 对齐 python _xterm256_to_hex：int(c * 255 / 5)
                const auto channel = [](int component) { return int(component * 255 / 5); };
                color = QColor(channel(value / 36), channel((value / 6) % 6), channel(value % 6));
            } else {
                // 对齐 python：int((idx - 232) * 255 / 23)
                const int gray = int((paletteIndex - 232) * 255 / 23);
                color = QColor(gray, gray, gray);
            }
            if (code == 38) m_terminalFormat.setForeground(color);
            else m_terminalFormat.setBackground(color);
            index += 2;
        } else if ((code == 38 || code == 48) && index + 4 < codes.size() && codes.at(index + 1) == 2) {
            const QColor color(qBound(0, codes.at(index + 2), 255),
                               qBound(0, codes.at(index + 3), 255),
                               qBound(0, codes.at(index + 4), 255));
            if (code == 38) m_terminalFormat.setForeground(color);
            else m_terminalFormat.setBackground(color);
            index += 4;
        }
    }
}

QColor TerminalView::ansiColor(int code, bool background) const
{
    // 与 python core/ansi_parser.py 的 _ANSI_FG/_ANSI_BG 完全一致（Windows Terminal 配色），
    // 这样同一个日志在两侧工具里颜色相同。
    static const QColor normal[] = {
        QColor("#0C0C0C"), QColor("#C50F1F"), QColor("#13A10E"), QColor("#C19C00"),
        QColor("#0037DA"), QColor("#881798"), QColor("#3A96DD"), QColor("#CCCCCC")
    };
    static const QColor bright[] = {
        QColor("#767676"), QColor("#E74856"), QColor("#16C60C"), QColor("#F9F1A5"),
        QColor("#3B78FF"), QColor("#B4009E"), QColor("#61D6D6"), QColor("#F2F2F2")
    };
    const int base = background ? (code >= 100 ? 100 : 40) : (code >= 90 ? 90 : 30);
    const int index = qBound(0, code - base, 7);
    return (base == 90 || base == 100) ? bright[index] : normal[index];
}