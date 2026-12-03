#include "keywordhighlighter.h"

#include "rxtextformat.h"

#include <QEvent>
#include <QJsonObject>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QSet>
#include <QTextBlock>
#include <QTextDocument>
#include <QTextFragment>
#include <QTextLayout>
#include <QTimer>
#include <QVariant>

#include <algorithm>

namespace {
// 单个块的区间缓存条数上限（对齐 python 的 256 项 LRU）
constexpr int MaxCachedBlocks = 256;
// 控件未显示（启动阶段/离屏回归）时最多着色的块数，避免为整篇历史文本重算格式
constexpr int HiddenBlockLimit = 4096;
} // namespace

KeywordHighlighter::KeywordHighlighter(QPlainTextEdit *editor, QObject *parent)
    : QObject(parent), m_editor(editor)
{
    if (m_editor == nullptr) {
        return;
    }
    m_editor->viewport()->installEventFilter(this);
    m_editor->installEventFilter(this);
    connect(m_editor->verticalScrollBar(), &QScrollBar::valueChanged, this, [this](int) {
        schedulePaint();
    });
    connect(m_editor->horizontalScrollBar(), &QScrollBar::valueChanged, this, [this](int) {
        schedulePaint();
    });
}

bool KeywordHighlighter::eventFilter(QObject *watched, QEvent *event)
{
    switch (event->type()) {
    case QEvent::Resize:
    case QEvent::Show:
    case QEvent::Hide:
    case QEvent::FontChange:
        schedulePaint();
        break;
    default:
        break;
    }
    return QObject::eventFilter(watched, event);
}

void KeywordHighlighter::setRules(const QJsonArray &groups)
{
    QStringList keyParts;
    QVector<Rule> rules;
    for (const QJsonValue &value : groups) {
        const QJsonObject group = value.toObject();
        const bool enabled = group.value(QStringLiteral("enabled")).toBool(true);
        const QColor color(group.value(QStringLiteral("color")).toString());
        const bool caseSensitive = group.value(QStringLiteral("case_sensitive")).toBool(false);
        const bool wholeWord = group.value(QStringLiteral("whole_word")).toBool(false);
        keyParts.append(QStringLiteral("%1|%2|%3|%4")
                            .arg(enabled ? 1 : 0)
                            .arg(color.name())
                            .arg(caseSensitive ? 1 : 0)
                            .arg(wholeWord ? 1 : 0));
        for (const QJsonValue &text : group.value(QStringLiteral("texts")).toArray()) {
            keyParts.append(text.toString());
        }
        if (!enabled || !color.isValid()) {
            continue;
        }
        QRegularExpression::PatternOptions options = QRegularExpression::NoPatternOption;
        if (!caseSensitive) {
            options |= QRegularExpression::CaseInsensitiveOption;
        }
        for (const QJsonValue &text : group.value(QStringLiteral("texts")).toArray()) {
            const QString literalText = text.toString();
            if (literalText.isEmpty()) {
                continue;
            }
            QString pattern = QRegularExpression::escape(literalText);
            if (wholeWord) {
                pattern = QStringLiteral("(?<![\\p{L}\\p{N}])(?:%1)(?![\\p{L}\\p{N}])").arg(pattern);
            }
            QRegularExpression expression(pattern, options);
            if (!expression.isValid()) {
                continue;
            }
            expression.optimize();
            rules.append(Rule{expression, color});
        }
    }
    const QString key = keyParts.join(QLatin1Char('\x1f'));
    if (key != m_ruleKey) {
        m_ruleKey = key;
        m_cache.clear();
        m_cacheOrder.clear();
    }
    m_rules = rules;
    // 规则变化必须立即生效（对齐 python set_rules 末尾的 refresh()）：
    // 同步绘制当前范围，避免调用方随后读取 layout 格式时还看不到新颜色。
    paint();
}

void KeywordHighlighter::refresh()
{
    if (m_painted.isEmpty() && m_rules.isEmpty()) {
        return;
    }
    schedulePaint();
}

void KeywordHighlighter::schedulePaint()
{
    if (m_paintScheduled) {
        return;
    }
    m_paintScheduled = true;
    QTimer::singleShot(0, this, [this]() {
        m_paintScheduled = false;
        paint();
    });
}

void KeywordHighlighter::clearPainted()
{
    for (const QTextCursor &anchor : m_painted) {
        const QTextBlock block = anchor.block();
        if (block.isValid() && block.layout() != nullptr) {
            block.layout()->clearFormats();
        }
    }
    m_painted.clear();
}

QVector<KeywordHighlighter::Span> KeywordHighlighter::spansForBlock(const QTextBlock &block)
{
    struct Fragment {
        int position = 0;
        QString text;
        bool plain = false;
    };
    QVector<Fragment> fragments;
    for (auto iterator = block.begin(); !iterator.atEnd(); ++iterator) {
        const QTextFragment fragment = iterator.fragment();
        if (!fragment.isValid() || fragment.text().isEmpty()) {
            continue;
        }
        const QTextCharFormat format = fragment.charFormat();
        if (!RxText::isBody(format)) {
            continue;
        }
        Fragment item;
        item.position = fragment.position() - block.position();
        item.text = fragment.text();
        item.plain = format.property(RxText::KindProperty).toInt() == RxText::Plain;
        fragments.append(item);
    }
    if (fragments.isEmpty()) {
        return {};
    }

    // 缓存键 = 块内片段的位置 + 文本；块内容不变时直接复用命中区间
    QString key;
    for (const Fragment &fragment : fragments) {
        key.append(QString::number(fragment.position));
        key.append(QLatin1Char(':'));
        key.append(fragment.text);
        key.append(QLatin1Char('\x1f'));
    }
    const auto cached = m_cache.constFind(key);
    if (cached != m_cache.constEnd()) {
        m_cacheOrder.removeAll(key);
        m_cacheOrder.append(key);
        return cached.value();
    }

    QVector<Span> result;
    // 相邻正文片段合并成区间后再匹配，避免关键词被片段边界切断
    QString runText;
    int runStart = -1;
    int runEnd = -1;
    QVector<QPair<int, int>> plainRanges;
    const auto flushRun = [&]() {
        if (runText.isEmpty() || runStart < 0) {
            runText.clear();
            return;
        }
        struct Hit {
            int start = 0;
            int end = 0;
            QColor color;
        };
        QVector<Hit> hits;
        for (const Rule &rule : m_rules) {
            QRegularExpressionMatchIterator iterator = rule.pattern.globalMatch(runText);
            while (iterator.hasNext()) {
                const QRegularExpressionMatch match = iterator.next();
                const int start = match.capturedStart(0);
                const int end = match.capturedEnd(0);
                if (end <= start) {
                    continue;
                }
                hits.append(Hit{runStart + start, runStart + end, rule.color});
            }
        }
        // 起点相同时长匹配优先，其次按规则顺序（先到先得，与 python 分组优先级一致）
        std::sort(hits.begin(), hits.end(), [](const Hit &left, const Hit &right) {
            if (left.start != right.start) {
                return left.start < right.start;
            }
            return (left.end - left.start) > (right.end - right.start);
        });
        int previousEnd = -1;
        for (const Hit &hit : hits) {
            if (hit.start < previousEnd) {
                continue;
            }
            previousEnd = hit.end;
            // 只对普通正文着色；ANSI 片段保留设备颜色
            for (const auto &plainRange : plainRanges) {
                const int begin = qMax(plainRange.first, hit.start);
                const int finish = qMin(plainRange.second, hit.end);
                if (finish > begin) {
                    result.append(Span{begin, finish - begin, hit.color});
                }
            }
        }
        runText.clear();
        runStart = -1;
        runEnd = -1;
        plainRanges.clear();
    };
    for (const Fragment &fragment : fragments) {
        if (runStart >= 0 && fragment.position != runEnd) {
            flushRun();
        }
        if (runStart < 0) {
            runStart = fragment.position;
        }
        runText.append(fragment.text);
        runEnd = fragment.position + int(fragment.text.size());
        if (fragment.plain) {
            plainRanges.append({fragment.position, runEnd});
        }
    }
    flushRun();

    m_cache.insert(key, result);
    m_cacheOrder.append(key);
    while (m_cacheOrder.size() > MaxCachedBlocks) {
        m_cache.remove(m_cacheOrder.takeFirst());
    }
    return result;
}

void KeywordHighlighter::paint()
{
    if (m_editor == nullptr) {
        return;
    }
    const bool hasRules = !m_rules.isEmpty();
    QVector<QTextBlock> blocks;
    if (hasRules) {
        if (m_editor->isVisible()) {
            const QPoint topLeft(0, 0);
            const QPoint bottomRight(m_editor->viewport()->width(),
                                     m_editor->viewport()->height());
            QTextBlock first = m_editor->cursorForPosition(topLeft).block();
            QTextBlock last = m_editor->cursorForPosition(bottomRight).block();
            // 上下各多带两块：折行与边界块同样需要着色
            for (int step = 0; step < 2 && first.previous().isValid(); ++step) {
                first = first.previous();
            }
            for (int step = 0; step < 2 && last.next().isValid(); ++step) {
                last = last.next();
            }
            for (QTextBlock block = first; block.isValid() && block.position() <= last.position();
                 block = block.next()) {
                blocks.append(block);
            }
        } else {
            // 控件尚未显示（启动阶段、离屏回归）：只处理文档开头有限数量的块，
            // 既保证规则立即生效，又不至于为整篇历史文本重算格式。
            QTextBlock block = m_editor->document()->firstBlock();
            for (int index = 0; block.isValid() && index < HiddenBlockLimit; ++index) {
                blocks.append(block);
                block = block.next();
            }
        }
    }
    for (QTextBlock &block : blocks) {
        if (!block.isVisible() || block.layout() == nullptr) {
            continue;
        }
        const QVector<Span> spans = spansForBlock(block);
        QVector<QTextLayout::FormatRange> formats;
        formats.reserve(spans.size());
        for (const Span &span : spans) {
            QTextLayout::FormatRange item;
            item.start = span.start;
            item.length = span.length;
            item.format.setForeground(span.color);
            formats.append(item);
        }
        block.layout()->setFormats(formats);
    }
    // 清掉已经离开可见范围的旧格式（块仍有效才清，避免访问已释放的 block）
    QSet<int> keptNumbers;
    for (const QTextBlock &block : blocks) {
        keptNumbers.insert(block.blockNumber());
    }
    for (const QTextCursor &anchor : m_painted) {
        const QTextBlock block = anchor.block();
        if (block.isValid() && !keptNumbers.contains(block.blockNumber())
            && block.layout() != nullptr) {
            block.layout()->clearFormats();
        }
    }
    m_painted.clear();
    for (const QTextBlock &block : blocks) {
        m_painted.append(QTextCursor(block));
    }
    m_editor->viewport()->update();
}
