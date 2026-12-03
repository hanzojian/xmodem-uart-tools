#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QPlainTextEdit>
#include <QPoint>
#include <QTextBlock>
#include <QPair>
#include <QTextCharFormat>
#include <QVector>
#include <QtTypes>

class KeywordHighlighter;

class TerminalView final : public QPlainTextEdit
{
    Q_OBJECT

public:
    enum class ScrollMode { Manual, SemiAuto };

    explicit TerminalView(QWidget *parent = nullptr);

    void setTerminalMode(bool enabled);
    void setSerialConnected(bool connected);
    void setFollowOutput(bool enabled);
    // 对齐 python 版 config.scroll_mode：半自动模式下滚离底部自动关闭自动滚动
    void setScrollMode(ScrollMode mode);
    ScrollMode scrollMode() const;

signals:
    void autoScrollSuspended(bool suspended);
    void controlInputRequested(const QByteArray &data);
    void textInputRequested(const QString &text);
    void returnRequested();
    void searchRequested();
    void inputRejected();
    // Ctrl+滚轮缩放：按 120 的倍数上报步进，由 MainWindow 写回 font_size
    void zoomStepsRequested(int steps);

public:
    void appendTerminalText(const QString &text);
    void appendSystemText(const QString &text);
    void resetTerminal();
    void setDisplayLimit(qsizetype characters);
    void setLineNumbersVisible(bool visible);
    bool lineNumbersVisible() const;

    int gutterWidth() const;
    void paintGutter(QPaintEvent *event);
    // 字体/字号变化后重算装订线宽度与 viewport 边距（由 MainWindow::applyTheme 显式调用）
    void refreshGutterMetrics();
    // 关键字前景色：由 KeywordHighlighter 在 QTextLayout 格式层叠加，不改写正文。
    // 传空数组即关闭着色（终端模式只保留 ANSI 颜色与检索高亮）。
    void setKeywordGroups(const QJsonArray &groups);
    bool hasKeywordRules() const;

protected:
    void keyPressEvent(QKeyEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void changeEvent(QEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    // 对齐 python _handle_line_click：双击按 Qt 规则选词，三击选中整行（不含段落分隔符）
    bool handleLineClick(QEvent *event);
    void resetLineClick();

    void handleCsi(QTextCursor &cursor, const QString &parameters, QChar command);
    void applySgr(const QList<int> &parameters);
    QColor ansiColor(int code, bool background) const;
    void trimDocument();
    void updateGutterGeometry(int blockCount);
    // 剪贴板用的纯文本（对齐 python _normalized_selection_text）
    QString normalizedSelectionText() const;

    bool m_terminalMode = false;
    bool m_serialConnected = false;
    bool m_followOutput = true;
    ScrollMode m_scrollMode = ScrollMode::Manual;
    bool m_atBottom = true;
    QString m_pendingInput;
    int m_zoomWheelDelta = 0;
    qsizetype m_displayLimitCharacters = 64 * 1024 * 1024;
    QTextCharFormat m_terminalFormat;
    QWidget *m_gutter = nullptr;
    KeywordHighlighter *m_keywordHighlighter = nullptr;
    // 双击/三击状态（对齐 python _line_click_timer/_line_click_pos/_line_click_block）
    QElapsedTimer m_lineClickTimer;
    QPoint m_lineClickPosition;
    QTextBlock m_lineClickBlock;
    // CSI s/u：保存/恢复光标位置（对齐 python 的 _cursor_stack）
    QVector<QPair<int, int>> m_cursorStack;
    // 跨批保持的终端光标（设备常用 ESC[2K\r 刷新同一行）
    QTextCursor m_terminalCursor;
    bool m_lineClickHeld = false;
};
