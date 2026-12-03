#pragma once

#include <QFontMetrics>
#include <QKeyEvent>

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

protected:
    void keyPressEvent(QKeyEvent *event) override
    {
        const bool enter = event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter;
        if (enter && !(event->modifiers() & Qt::ControlModifier) && m_sendHandler) {
            m_sendHandler();
            event->accept();
            return;
        }
        QPlainTextEdit::keyPressEvent(event);
    }

public:
    std::function<void()> m_sendHandler;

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
