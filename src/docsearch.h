#pragma once

#include <QColor>
#include <QObject>
#include <QPair>
#include <QRegularExpression>
#include <QString>
#include <QTextBlock>
#include <QTextEdit>
#include <QVector>

#include <deque>

class QPlainTextEdit;
class QTextDocument;
class QComboBox;

// 检索历史导航的索引约定（对齐 python gui/document_search.py）：
//   >= 0 : items 下标（最新记录在 0）
//   -1   : 草稿（尚未进入历史列表）
//   -2   : 之前选中的历史记录已从列表中移除
constexpr int SearchHistoryDraftIndex = -1;
constexpr int SearchHistoryMissingIndex = -2;

// 对齐 python next_history_index：↑（direction=+1）向更旧的记录，
// ↓（direction=-1）向更新记录或草稿。首条记录与草稿相同时两者只占一步，
// 反向导航直接回到草稿。返回下一次导航应使用的索引（-1 表示草稿）。
int nextHistoryIndex(const QStringList &items, int index, int direction, const QString &draft);

// 仅刷新检索历史下拉候选，不重设编辑框文本/选区/光标，因此不会清空 QLineEdit
// 的撤销栈；下拉正展开时保持展开（items 为空则收起）。
// navIndex 语义见上；返回按新列表同步后的索引（找不到原记录时为
// SearchHistoryMissingIndex，草稿仍为 SearchHistoryDraftIndex）。
int syncSearchHistory(QComboBox *combo, const QStringList &items, int navIndex);

// 为下拉框安装 QStringListModel。建议在界面初始化时调用一次：
// syncSearchHistory 首次遇到其他 model 时也会安装，但替换 model 可能
// 让组合框重设编辑框（撤销栈随之丢失）；安装后再调用 syncSearchHistory 则只改
// model 内容，完全不触碰编辑框。
void ensureSearchHistoryModel(QComboBox *combo);

// 对齐 python gui/document_search.py + core/text_matching.py：
// 检索与绘制分离，按约 4ms 预算分片，最多保留最新 9999 条匹配，只高亮可见范围。
// 内容变化只重扫被修改段落及其后内容，未受影响的前缀结果复用。
// 与 python 的差异：终端里也用 QRegularExpression（Python 终端模式用 re 模块），
// 因而不支持 Python 专有正则语法；防抖与分片定时器由调用方提供（MainWindow
// 复用 searchRefreshTimer / searchScanTimer），该类本身不创建定时器。
class DocumentSearch final : public QObject
{
    Q_OBJECT

public:
    static constexpr int MaxMatches = 9999;
    static constexpr int StepBudgetMs = 4;
    static constexpr int DebounceMs = 100;
    // 高亮窗口在可见范围前后各留 512 个 UTF-16 位置（对齐 python selections()）
    static constexpr int VisiblePadding = 512;

    explicit DocumentSearch(QPlainTextEdit *editor, QObject *parent = nullptr);

    // 终端模式：整篇文本快照匹配，允许跨段落（对齐 python DocumentSearch(qt=False)）
    void setMultiLine(bool multiline);

    // 设置查询与选项；查询/选项变化会丢弃旧结果。enabled=false 等价于 clear()。
    void request(const QString &query, bool regex, bool caseSensitive, bool wholeWord,
                 bool enabled);
    // 只丢弃结果，保留查询；用于开关检索栏、切换模式
    void clear();

    // 内容变化：标记需要重扫（contentsChange 已自动处理，供外部显式触发）
    void markDirty();
    // 分片扫描：由调用方的 100ms 防抖定时器触发
    void begin();
    // 分片扫描：由调用方的 1ms 单次定时器反复触发
    void step();

    bool updating() const;
    QString error() const { return m_error; }
    bool limited() const { return m_limited; }
    const QVector<QPair<int, int>> &matches() const { return m_matches; }
    QList<QTextEdit::ExtraSelection> selections(const QColor &color) const;
    // 诊断/测试用：累计扫描了多少个文本窗口/快照分片。增量检索在「纯追加且已达上限、
    // 保留前缀仍是最新 MaxMatches 条」时只需扫描新增部分，该计数不会随历史规模增长。
    quint64 scanWorkUnits() const { return m_scanWorkUnits; }

signals:
    // 匹配集合或状态变化：接收区据此刷新计数与导航索引
    void updated();
    // 可见范围/尺寸变化：只需重画高亮
    void repaintRequested();
    // 需要重新开始一轮防抖扫描（内容变化或上一轮只覆盖了部分内容）：
    // 调用方据此启动 100ms 防抖定时器，到期后调用 begin()
    void refreshNeeded();
    // 本轮扫描还有剩余工作，调用方需要再次启动 1ms 步进定时器
    void stepNeeded();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void onContentsChange(int position, int removed, int added);
    void abortTask();
    void finish();
    void buildPattern();
    void trimStaleMatches(int dirty);
    void scanMultiLineStep();
    void scanBlockStep();

    QPlainTextEdit *m_editor = nullptr;
    QTextDocument *m_document = nullptr;

    // 当前查询（m_key = 查询 + 三个选项的合成键）
    QString m_key;
    QString m_query;
    bool m_regex = false;
    bool m_caseSensitive = false;
    bool m_wholeWord = false;
    bool m_multiLine = false;
    QRegularExpression m_pattern;
    int m_captureIndex = 0;
    QString m_error;

    int m_version = 0;
    int m_dirty = 0;
    bool m_dirtyValid = true;
    // 待扫描改动全部是「追加到文档末尾」时为 true，m_appendPoint 是最早的追加位置；
    // 插入点之前的内容不变，旧匹配只要 end <= m_appendPoint 就仍然有效。
    bool m_dirtyAppendOnly = false;
    int m_appendPoint = 0;
    int m_taskVersion = 0;
    int m_taskLength = 0;
    int m_taskDirty = 0;
    bool m_taskDirtyValid = false;
    bool m_taskAppendOnly = true;
    bool m_taskActive = false;
    bool m_scanDone = false;
    bool m_busy = false;
    // 本轮扫描前保留下来的 MaxMatches 条结果已经全部位于修改位置之前：
    // 丢弃的更旧结果不可能再进入「最近 MaxMatches 条」，无需整篇回扫。
    bool m_baseLimited = false;
    // 本轮扫描起点（按段落对齐；0 表示整篇重扫）
    int m_from = 0;

    // 本次扫描前仍然有效（位于 m_from 之前）的匹配，按文档顺序
    QVector<QPair<int, int>> m_base;
    // 本轮新扫出的匹配，按文档顺序（前端最旧、后端最新）
    std::deque<QPair<int, int>> m_found;
    bool m_limitedFound = false;

    // 终端模式：整篇快照 + 一次性全局匹配，避免分块破坏跨行语义
    QString m_snapshot;
    int m_snapshotVersion = -1;
    int m_snapshotPosition = 0;
    QRegularExpressionMatchIterator m_iterator;
    bool m_iteratorReady = false;

    // 普通模式：从最新段落向前逐段匹配
    QTextBlock m_scanBlock;
    // 当前段落剩余扫描窗口的末端（-1 表示该段落已扫完）
    int m_scanBlockEnd = -1;

    QVector<QPair<int, int>> m_matches;
    bool m_limited = false;
    quint64 m_scanWorkUnits = 0;
};
