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

// 对齐 python gui/keyword_highlighter.py：
// 通过可见文本块的 QTextLayout 格式层应用关键字前景色，不改写文档正文；
// 规则命中区间有有界缓存，规则/颜色不变时复用；滚动、尺寸、字号变化后只为新出现的
// 内容着色；时间戳、发送回显和系统消息（未标记为正文的片段）不参与匹配。
class KeywordHighlighter final : public QObject
{
    Q_OBJECT

public:
    explicit KeywordHighlighter(QPlainTextEdit *editor, QObject *parent = nullptr);

    // 规则与 python color-text/color_text.json 的每组字段一致：
    // {"color":"#FF0000","texts":["Error"],"case_sensitive":false,"whole_word":false,"enabled":true}
    void setRules(const QJsonArray &groups);
    bool hasEnabledRules() const { return !m_rules.isEmpty(); }

    // 重新为当前可见内容着色（规则/主题/字体变化后调用）
    void refresh();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    struct Span {
        int start = 0;
        int length = 0;
        QColor color;
    };
    void paint();
    void schedulePaint();
    void clearPainted();
    QVector<Span> spansForBlock(const QTextBlock &block);

    QPlainTextEdit *m_editor = nullptr;
    struct Rule {
        QRegularExpression pattern;
        QColor color;
    };
    QVector<Rule> m_rules;
    QString m_ruleKey;
    QHash<QString, QVector<Span>> m_cache;
    QStringList m_cacheOrder;
    // 已着色块的锚点：随文档编辑自动调整，绘制时才解析成当前块
    QVector<QTextCursor> m_painted;
    bool m_paintScheduled = false;
};
