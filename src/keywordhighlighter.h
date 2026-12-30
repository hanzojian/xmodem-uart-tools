#pragma once

#include <QColor>
#include <QHash>
#include <QJsonArray>
#include <QObject>
#include <QRegularExpression>
#include <QStringList>
#include <QTextCursor>
#include <QVector>

class QPlainTextEdit;
class QTextBlock;

// 对齐 python gui/keyword_highlighter.py + core/keyword_matching.py（V1.1）：
// - 通过可见文本块的 QTextLayout 格式层应用关键字前景色，不改写文档正文与字符格式；
// - 仅普通接收正文（RxText::Plain）着色；ANSI 片段保留设备颜色；时间戳、发送回显和
//   系统消息等未标记为正文的片段不参与匹配，也不会被覆盖；
// - 规则编译后常驻，匹配前先用「大小写折叠后的稳定片段」做候选预筛（KeywordIndex 的
//   C++ 版本），缩小候选集合；最终命中仍由 Unicode 正则语义决定（大小写、整词）；
// - 规则命中区间有有界 LRU 缓存，块内容与片段种类不变时直接复用；
// - 文档追加完全落在已着色块之后时不打断当前着色（新块进入视口时再由滚动/视口事件着色）。
class KeywordHighlighter final : public QObject
{
    Q_OBJECT

public:
    explicit KeywordHighlighter(QPlainTextEdit *editor, QObject *parent = nullptr);

    // 规则与 python color-text/color_text.json 的每组字段一致：
    // {"color":"#FF0000","texts":["Error"],"case_sensitive":false,"whole_word":false,"enabled":true}
    void setRules(const QJsonArray &groups);
    bool hasEnabledRules() const { return !m_rules.isEmpty(); }

    // 重新为当前可见内容着色（规则/主题/字体变化后调用）。
    // setRules 已在规则变化时同步生效，此接口供外部显式刷新使用。
    void refresh();

    // 文档追加提示：Qt 可能把本次编辑的布局失效范围合并进 contentsChange，使起点早于
    // 真实追加起点。追加开始前以真实追加起点调用 beginAppend()，追加（含 endEditBlock）
    // 结束后调用 endAppend()；支持嵌套，按深度配对。
    void beginAppend(int position);
    void endAppend();

    // 诊断/测试用：真正执行着色的次数（追加到已着色范围之外的文本不应使其增加）。
    quint64 paintCount() const { return m_paintCount; }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    struct Span {
        int start = 0;
        int length = 0;
        QColor color;
    };
    struct Rule {
        // 已编译的字面量模式：escape(literal)，整词时为
        // (?<![\p{L}\p{N}_])(?:literal)(?![\p{L}\p{N}_])，关闭大小写时为 NoPatternOption。
        QRegularExpression pattern;
        QColor color;
    };
    struct Candidate {
        QString literal;
        QString key;          // 折叠后的预筛键
        int rule = 0;         // m_rules 下标
        bool caseSensitive = false;
    };
    struct CandidateBucket {
        int width = 0;
        QHash<QString, QVector<int>> byKey; // 折叠键 -> m_candidates 下标
    };

    void paint();
    void schedulePaint();
    void clearPainted();
    void onContentsChange(int position, int removed, int added);
    void buildIndex(const QJsonArray &groups);
    QVector<int> candidatesFor(const QString &text) const;
    QVector<Span> spansForBlock(const QTextBlock &block);

    QPlainTextEdit *m_editor = nullptr;
    QVector<Rule> m_rules;
    QVector<Candidate> m_candidates;
    QVector<CandidateBucket> m_buckets;
    QString m_ruleKey;
    bool m_rulesBuilt = false;
    QHash<QString, QVector<Span>> m_cache;
    QStringList m_cacheOrder;
    // 已着色块的锚点：随文档编辑自动调整，绘制时才解析成当前块
    QVector<QTextCursor> m_painted;
    bool m_paintScheduled = false;
    int m_appendDepth = 0;
    int m_appendStart = -1;
    quint64 m_paintCount = 0;
};
