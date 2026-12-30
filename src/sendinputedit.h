#pragma once

#include <QFontMetrics>
#include <QHideEvent>
#include <QJsonArray>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPushButton>

#include <functional>
#include <QPainter>
#include <QPalette>
#include <QPlainTextEdit>
#include <QSet>
#include <QTextBlock>
#include <QTextCursor>
#include <QTextDocument>
#include <QVBoxLayout>
#include <QWidget>

// 发送/检索历史共用的索引状态机：
// index = -1 表示草稿，0 表示最新记录；direction = +1 向旧(↑)，-1 向新(↓)。
// 对齐 Easycom V1.1 gui/document_search.py next_history_index：
// 首条记录与草稿相同时两者只占一步，反向导航直接回到草稿；
// 已到边界时返回原索引（调用方据此不重写输入框）。
namespace HistoryNavigation {
inline int nextIndex(int count, int index, int direction, bool firstEntryEqualsDraft)
{
    int candidate = index + direction;
    if (candidate == 0 && count > 0 && firstEntryEqualsDraft) {
        candidate += direction;
    }
    if (candidate >= count) {
        return index;
    }
    return qMax(-1, candidate);
}
} // namespace HistoryNavigation

// 发送历史导航状态（对齐 python SendPanel._history_index/_history_draft）：
// 草稿保存完整条目（文本 + HEX + CRLF），而非仅文本；历史数组由 MainWindow 持有并落盘。
class SendHistoryNavigator
{
public:
    void setHistory(const QJsonArray *history) { m_history = history; }
    bool hasEntries() const { return m_history != nullptr && !m_history->isEmpty(); }
    bool active() const { return hasEntries() || m_index != -1; }
    void reset()
    {
        m_index = -1;
        m_draft = QJsonObject();
    }
    int index() const { return m_index; }
    const QJsonObject &draft() const { return m_draft; }

    // direction: +1 = 向旧(↑)，-1 = 向新(↓)。
    // currentEntry 只在从草稿进入导航时记录为草稿；返回 true 表示索引变化，entry 为要应用的条目。
    bool navigate(int direction, const QJsonObject &currentEntry, QJsonObject *entry = nullptr)
    {
        if (m_history == nullptr) {
            return false;
        }
        if (m_index == -1) {
            m_draft = currentEntry;
        }
        const int count = m_history->size();
        const bool firstEqualsDraft = count > 0 && m_history->at(0).toObject() == m_draft;
        const int next = HistoryNavigation::nextIndex(count, m_index, direction, firstEqualsDraft);
        if (next == m_index) {
            return false;
        }
        m_index = next;
        if (entry != nullptr) {
            *entry = (m_index == -1) ? m_draft : m_history->at(m_index).toObject();
        }
        return true;
    }

private:
    const QJsonArray *m_history = nullptr;
    int m_index = -1;
    QJsonObject m_draft;
};

// 程序性替换全文但保留撤销栈（setPlainText 会清空撤销历史）。
inline void replacePlainTextPreservingUndo(QPlainTextEdit *editor, const QString &text)
{
    if (editor == nullptr) {
        return;
    }
    QTextCursor cursor = editor->textCursor();
    cursor.beginEditBlock();
    cursor.select(QTextCursor::Document);
    if (text.isEmpty()) {
        cursor.removeSelectedText();
    } else {
        cursor.insertText(text);
    }
    cursor.endEditBlock();
    cursor.movePosition(QTextCursor::End);
    editor->setTextCursor(cursor);
}

// 单行输入框（检索框）同理：用选区替换代替 setText，保留撤销栈与选区语义。
inline void replaceLineEditTextPreservingUndo(QLineEdit *editor, const QString &text)
{
    if (editor == nullptr) {
        return;
    }
    if (editor->text() == text) {
        editor->setCursorPosition(text.size());
        return;
    }
    editor->selectAll();
    if (text.isEmpty()) {
        editor->del();
    } else {
        editor->insert(text);
    }
    editor->setCursorPosition(editor->text().size());
}

// 破坏性按钮（清空发送历史 / 清空检索历史）：只响应鼠标左键双击。
// 对齐 python DoubleClickEmojiButton：单击、空格/回车或程序化 click() 都不会触发回调。
class DoubleClickButton final : public QPushButton
{
public:
    explicit DoubleClickButton(QWidget *parent = nullptr) : QPushButton(parent) {}

    void setDoubleClickHandler(std::function<void()> handler)
    {
        m_doubleClickHandler = std::move(handler);
    }

protected:
    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton) {
            m_firstPressValid = true;
            event->accept();
            return;
        }
        QPushButton::mousePressEvent(event);
    }

    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton) {
            event->accept();
            return;
        }
        QPushButton::mouseReleaseEvent(event);
    }

    void mouseDoubleClickEvent(QMouseEvent *event) override
    {
        event->accept();
        const bool firstPressValid = m_firstPressValid;
        m_firstPressValid = false;
        if (event->button() == Qt::LeftButton && firstPressValid && m_doubleClickHandler) {
            m_doubleClickHandler();
        }
    }

    void hideEvent(QHideEvent *event) override
    {
        m_firstPressValid = false;
        QPushButton::hideEvent(event);
    }

    void changeEvent(QEvent *event) override
    {
        if (event->type() == QEvent::EnabledChange) {
            m_firstPressValid = false;
        }
        QPushButton::changeEvent(event);
    }

private:
    std::function<void()> m_doubleClickHandler;
    bool m_firstPressValid = false;
};

// 发送输入框/关键词输入框：暴露行号装订线需要的可见块信息
//（firstVisibleBlock/blockBoundingGeometry 在 QPlainTextEdit 里是 protected，
// 与 terminalview.cpp 的 paintGutter 做法一致）
class SendInputEdit final : public QPlainTextEdit
{
public:
    explicit SendInputEdit(QWidget *parent = nullptr) : QPlainTextEdit(parent) {}

    // 回车=发送、Ctrl+回车=换行。默认的 QPlainTextEdit 会把回车插成换行，
    // payload 里就多出一个 \r\n——设备的命令行（例如 bootrom 的 x 命令）会因此被丢弃。
    void setSendHandler(std::function<void()> handler) { m_sendHandler = std::move(handler); }
    // ↑↓ 历史切换：仅单行或首/末行边界交给回调；回调返回 true 表示按键已消费。
    void setHistoryHandler(std::function<bool(bool up)> handler)
    {
        m_historyHandler = std::move(handler);
    }

protected:
    void keyPressEvent(QKeyEvent *event) override
    {
        const bool enter = event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter;
        if (enter && !(event->modifiers() & Qt::ControlModifier) && m_sendHandler) {
            m_sendHandler();
            event->accept();
            return;
        }
        const bool up = event->key() == Qt::Key_Up;
        const bool down = event->key() == Qt::Key_Down;
        if ((up || down) && m_historyHandler) {
            // 多行时中间行优先交给默认光标移动；单行或首/末行边界才切换历史。
            const int blockCount = document()->blockCount();
            const int line = textCursor().blockNumber();
            const bool atBoundary = up ? (blockCount <= 1 || line == 0)
                                       : (blockCount <= 1 || line == blockCount - 1);
            if (atBoundary && m_historyHandler(up)) {
                event->accept();
                return;
            }
        }
        QPlainTextEdit::keyPressEvent(event);
    }

public:
    std::function<void()> m_sendHandler;
    std::function<bool(bool)> m_historyHandler;

    void paintGutter(QPainter &painter, const QRect &clip, int gutterWidth,
                     const QSet<int> &highlighted)
    {
        // 装订线与输入框是同一行的兄弟控件（同一 y 起点），而 QSS 的 padding/边框会让
        // viewport 下移，文档坐标又只从 0 开始 —— 用「viewport 偏移 + 首行光标矩形」算出
        // 正文首行的真实 y，再以它对齐行号，否则行号会比正文高 4px。
        const QTextBlock firstBlock = document()->firstBlock();
        const int documentTop =
            qRound(blockBoundingGeometry(firstBlock).translated(contentOffset()).top());
        const int textTop =
            viewport()->mapTo(this, QPoint(0, 0)).y() + cursorRect(QTextCursor(firstBlock)).top();
        const int topInset = textTop - documentTop;

        QTextBlock block = document()->firstBlock();
        int blockNumber = block.blockNumber();
        int top = qRound(blockBoundingGeometry(block).translated(contentOffset()).top()) + topInset;
        int bottom = top + qRound(blockBoundingRect(block).height());
        const int lineHeight = fontMetrics().height();
        while (block.isValid() && top <= clip.bottom()) {
            if (block.isVisible() && bottom >= clip.top()) {
                const QRect numberRect(6, top, gutterWidth - 12, lineHeight);
                if (highlighted.contains(blockNumber)) {
                    QColor color = palette().color(QPalette::Highlight);
                    color.setAlpha(70);
                    painter.fillRect(QRect(0, top, gutterWidth, lineHeight), color);
                    painter.setPen(QColor("#ffffff"));
                } else {
                    painter.setPen(QColor("#8f8f8f"));
                }
                painter.drawText(numberRect, Qt::AlignRight | Qt::AlignVCenter,
                                 QString::number(blockNumber + 1));
            }
            block = block.next();
            top = bottom;
            bottom = top + qRound(blockBoundingRect(block).height());
            ++blockNumber;
        }
    }
};

// 输入框左侧的行号装订线（对齐 python gui/line_number_gutter.py 的 LineNumberGutter）
class SendLineGutter final : public QWidget
{
public:
    explicit SendLineGutter(SendInputEdit *editor, QWidget *parent = nullptr,
                            int maxDigits = 6,
                            const QString &objectName = QStringLiteral("sendLineNumberGutter"))
        : QWidget(parent), m_editor(editor), m_maxDigits(maxDigits)
    {
        setObjectName(objectName);
        setFocusPolicy(Qt::NoFocus);
        setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
        m_editor->installEventFilter(this);
        m_editor->viewport()->installEventFilter(this);
        connect(m_editor, &QPlainTextEdit::blockCountChanged, this, [this](int) { update(); });
        connect(m_editor, &QPlainTextEdit::cursorPositionChanged, this, [this]() { update(); });
        connect(m_editor, &QPlainTextEdit::updateRequest, this,
                [this](const QRect &rect, int dy) {
                    if (dy != 0) {
                        scroll(0, dy);
                    } else {
                        update(0, rect.y(), width(), rect.height());
                    }
                });
        syncMetrics();
    }

    void syncMetrics()
    {
        if (m_editor == nullptr) {
            return;
        }
        // python：LEFT_PADDING(6) + advance("9" × max_digits) + RIGHT_PADDING(6)
        setFont(m_editor->font());
        const int digitsWidth = QFontMetrics(font()).horizontalAdvance(
            QString(m_maxDigits, QLatin1Char('9')));
        m_width = 6 + digitsWidth + 6;
        setFixedWidth(m_width);
        update();
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange) {
            syncMetrics();
        }
        if (event->type() == QEvent::FocusIn || event->type() == QEvent::FocusOut) {
            // 当前行高亮只在编辑框有焦点时绘制；失焦后立即擦掉。
            update();
        }
        return QWidget::eventFilter(watched, event);
    }

    void paintEvent(QPaintEvent *event) override
    {
        if (m_editor == nullptr) {
            return;
        }
        QPainter painter(this);
        painter.fillRect(event->rect(), QColor("#161616"));
        painter.setPen(QColor(255, 255, 255, 20));
        painter.drawLine(width() - 1, event->rect().top(), width() - 1, event->rect().bottom());

        // 对齐 python _highlighted_blocks：编辑框有焦点时高亮当前行/选中行
        QSet<int> highlighted;
        if (m_editor->hasFocus()) {
            const QTextCursor cursor = m_editor->textCursor();
            if (!cursor.hasSelection()) {
                highlighted.insert(cursor.blockNumber());
            } else {
                const int start = qMin(cursor.selectionStart(), cursor.selectionEnd());
                int end = qMax(cursor.selectionStart(), cursor.selectionEnd());
                if (end > start) {
                    --end;
                }
                QTextBlock block = m_editor->document()->findBlock(start);
                while (block.isValid() && block.position() <= end) {
                    highlighted.insert(block.blockNumber());
                    block = block.next();
                }
            }
        }
        m_editor->paintGutter(painter, event->rect(), width(), highlighted);
    }

private:
    SendInputEdit *m_editor = nullptr;
    int m_width = 0;
    int m_maxDigits = 6;
};
