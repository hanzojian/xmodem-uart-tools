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

// 对齐 core/keyword_matching.py 的 _fold：Python IGNORECASE 下还可与 ASCII 字母
// 相等的字符（İ ı ſ K）与 A-Z 做一对一映射，仅用于候选预筛。
QString foldForKeywordSearch(const QString &text)
{
    QString folded;
    folded.reserve(text.size());
    for (const QChar character : text) {
        const ushort code = character.unicode();
        if (code >= 'A' && code <= 'Z') {
            folded.append(QChar(code + ('a' - 'A')));
        } else if (code == 0x0130 || code == 0x0131) { // İ / ı
            folded.append(QLatin1Char('i'));
        } else if (code == 0x017F) { // ſ
            folded.append(QLatin1Char('s'));
        } else if (code == 0x212A) { // K (Kelvin sign)
            folded.append(QLatin1Char('k'));
        } else {
            folded.append(character);
        }
    }
    return folded;
}

// 对齐 core/keyword_matching.py 的 _STABLE_RUN：只保留 ASCII 与 CJK 统一表意文字的
// 最长连续片段。大小写不敏感的非 ASCII 字面量在这些字符上的折叠关系是确定的，
// 可以用来做安全预筛；没有稳定片段时返回空串（始终进入候选）。
QString longestStableRun(const QString &literal)
{
    int bestStart = -1;
    int bestLength = 0;
    int runStart = -1;
    for (int index = 0; index <= literal.size(); ++index) {
        bool stable = false;
        if (index < literal.size()) {
            const ushort code = literal.at(index).unicode();
            stable = code <= 0x7f || (code >= 0x4e00 && code <= 0x9fff);
        }
        if (stable && runStart < 0) {
            runStart = index;
        } else if (!stable && runStart >= 0) {
            if (index - runStart > bestLength) {
                bestStart = runStart;
                bestLength = index - runStart;
            }
            runStart = -1;
        }
    }
    return bestLength > 0 ? literal.mid(bestStart, bestLength) : QString();
}

bool isAsciiText(const QString &text)
{
    for (const QChar character : text) {
        if (character.unicode() > 0x7f) {
            return false;
        }
    }
    return true;
}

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
    // 文档内容变化需要重新着色（旧布局格式可能已过期）；纯追加到已着色范围之后时
    // onContentsChange 会忽略，避免离屏输出反复打断当前可见范围。
    connect(m_editor->document(), &QTextDocument::contentsChange,
            this, &KeywordHighlighter::onContentsChange);
}

bool KeywordHighlighter::eventFilter(QObject *watched, QEvent *event)
{
    Q_UNUSED(watched)
    switch (event->type()) {
    case QEvent::Resize:
    case QEvent::Show:
    case QEvent::Hide:
    case QEvent::FontChange:
    case QEvent::PaletteChange:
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
        if (!enabled || !color.isValid()) {
            continue;
        }
        for (const QJsonValue &text : group.value(QStringLiteral("texts")).toArray()) {
            const QString literal = text.toString();
            keyParts.append(QStringLiteral("%1:%2").arg(literal.size()).arg(literal));
        }
    }
    const QString key = keyParts.join(QLatin1Char('\x1e'));
    if (m_rulesBuilt && key == m_ruleKey) {
        // 规则与颜色都没变化：保留已编译规则和命中缓存，不触发重新布局。
        return;
    }
    m_ruleKey = key;
    buildIndex(groups);
    m_cache.clear();
    m_cacheOrder.clear();
    // 规则变化必须立即生效（对齐 python set_rules 末尾的 refresh()）：
    // 同步绘制当前范围，避免调用方随后读取 layout 格式时还看不到新颜色。
    paint();
}

void KeywordHighlighter::buildIndex(const QJsonArray &groups)
{
    m_rules.clear();
    m_candidates.clear();
    m_buckets.clear();
    for (const QJsonValue &value : groups) {
        const QJsonObject group = value.toObject();
        if (!group.value(QStringLiteral("enabled")).toBool(true)) {
            continue;
        }
        const QColor color(group.value(QStringLiteral("color")).toString());
        if (!color.isValid()) {
            continue;
        }
        const bool caseSensitive = group.value(QStringLiteral("case_sensitive")).toBool(false);
        const bool wholeWord = group.value(QStringLiteral("whole_word")).toBool(false);
        QRegularExpression::PatternOptions options = QRegularExpression::NoPatternOption;
        if (!caseSensitive) {
            options |= QRegularExpression::CaseInsensitiveOption;
        }
        QSet<QString> seen;
        for (const QJsonValue &text : group.value(QStringLiteral("texts")).toArray()) {
            const QString literal = text.toString();
            if (literal.isEmpty() || seen.contains(literal)) {
                continue;
            }
            seen.insert(literal);
            QString pattern = QRegularExpression::escape(literal);
            if (wholeWord) {
                // 对齐 python keyword_pattern 的 (?<!\w)...(?!\w)：下划线算词字符，
                // 字母/数字按 Unicode 类别判断；其余命中语义仍交给 Unicode 正则。
                pattern = QStringLiteral("(?<![\\p{L}\\p{N}_])(?:%1)(?![\\p{L}\\p{N}_])")
                              .arg(pattern);
            }
            QRegularExpression expression(pattern, options);
            if (!expression.isValid()) {
                continue;
            }
            expression.optimize();
            const int ruleIndex = m_rules.size();
            m_rules.append(Rule{expression, color});

            Candidate candidate;
            candidate.literal = literal;
            candidate.caseSensitive = caseSensitive;
            candidate.rule = ruleIndex;
            // 串口命令常有很长的公共前缀。大小写不敏感的非 ASCII 字面量尽量按
            // 整词（最长稳定片段）索引；空键始终进入候选。
            QString key = literal;
            if (!caseSensitive && !isAsciiText(literal)) {
                key = longestStableRun(literal);
            }
            candidate.key = foldForKeywordSearch(key);
            const int candidateIndex = m_candidates.size();
            m_candidates.append(candidate);

            int bucketIndex = -1;
            for (int index = 0; index < m_buckets.size(); ++index) {
                if (m_buckets.at(index).width == candidate.key.size()) {
                    bucketIndex = index;
                    break;
                }
            }
            if (bucketIndex < 0) {
                CandidateBucket bucket;
                bucket.width = candidate.key.size();
                m_buckets.append(bucket);
                bucketIndex = m_buckets.size() - 1;
            }
            m_buckets[bucketIndex].byKey[candidate.key].append(candidateIndex);
        }
    }
    m_rulesBuilt = true;
}

QVector<int> KeywordHighlighter::candidatesFor(const QString &text) const
{
    QVector<int> result;
    if (m_candidates.isEmpty()) {
        return result;
    }
    const QString folded = foldForKeywordSearch(text);
    for (const CandidateBucket &bucket : m_buckets) {
        const int width = bucket.width;
        if (width <= 0) {
            // 空键（没有稳定片段的大小写不敏感非 ASCII 字面量）始终是候选。
            for (auto it = bucket.byKey.cbegin(); it != bucket.byKey.cend(); ++it) {
                result.append(it.value());
            }
            continue;
        }
        if (width > folded.size()) {
            continue;
        }
        if (bucket.byKey.size() <= 16) {
            for (auto it = bucket.byKey.cbegin(); it != bucket.byKey.cend(); ++it) {
                if (folded.contains(it.key())) {
                    result.append(it.value());
                }
            }
        } else {
            // 大词表只查本行实际出现的片段，重复出现仍只取一次。
            QSet<QString> seen;
            const int lastStart = folded.size() - width;
            for (int offset = 0; offset <= lastStart; ++offset) {
                const QString piece = folded.mid(offset, width);
                const auto it = bucket.byKey.constFind(piece);
                if (it == bucket.byKey.cend() || seen.contains(piece)) {
                    continue;
                }
                seen.insert(piece);
                result.append(it.value());
            }
        }
    }
    return result;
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

void KeywordHighlighter::beginAppend(int position)
{
    if (m_appendDepth == 0) {
        m_appendStart = position;
    }
    ++m_appendDepth;
}

void KeywordHighlighter::endAppend()
{
    if (m_appendDepth <= 0) {
        return;
    }
    --m_appendDepth;
    if (m_appendDepth == 0) {
        m_appendStart = -1;
    }
}

void KeywordHighlighter::onContentsChange(int position, int removed, int added)
{
    if (removed == 0 && added == 0) {
        return;
    }
    // 用户浏览历史时，视口之后（已着色块之后）的追加无需中断当前着色。
    // added > removed 表示插入/追加；removed == 0 时一定是插入；若处于
    // beginAppend()/endAppend() 中，以真实追加起点为准（Qt 可能合并失效范围）。
    if (!m_painted.isEmpty() && added > removed && (removed == 0 || m_appendStart >= 0)) {
        const int appendPosition = m_appendStart >= 0 ? m_appendStart : position;
        const QTextBlock last = m_painted.last().block();
        if (last.isValid() && appendPosition >= last.position() + last.length()) {
            return;
        }
    }
    schedulePaint();
}

QVector<KeywordHighlighter::Span> KeywordHighlighter::spansForBlock(const QTextBlock &block)
{
    if (m_rules.isEmpty()) {
        return {};
    }
    struct Fragment {
        int position = 0;
        QString text;
        int kind = RxText::Other;
    };
    QVector<Fragment> fragments;
    for (auto iterator = block.begin(); !iterator.atEnd(); ++iterator) {
        const QTextFragment fragment = iterator.fragment();
        if (!fragment.isValid() || fragment.text().isEmpty()) {
            continue;
        }
        const QTextCharFormat format = fragment.charFormat();
        const QVariant value = format.property(RxText::KindProperty);
        if (!value.isValid()) {
            continue;
        }
        const int kind = value.toInt();
        if (kind != RxText::Plain && kind != RxText::Ansi) {
            continue;
        }
        fragments.append(Fragment{int(fragment.position() - block.position()),
                                  fragment.text(), kind});
    }
    if (fragments.isEmpty()) {
        return {};
    }

    // 缓存键 = 块内正文片段的位置 + 文本 + 种类（普通/ANSI）；块内容与片段种类
    // 都不变时直接复用命中区间。字段带长度前缀，避免文本里的分隔符造成歧义。
    QString key;
    for (const Fragment &fragment : fragments) {
        key.append(QString::number(fragment.position));
        key.append(QLatin1Char(':'));
        key.append(QString::number(fragment.kind));
        key.append(QLatin1Char(':'));
        key.append(QString::number(fragment.text.size()));
        key.append(QLatin1Char(':'));
        key.append(fragment.text);
        key.append(QChar(0x1f));
    }
    const auto cached = m_cache.constFind(key);
    if (cached != m_cache.constEnd()) {
        m_cacheOrder.removeAll(key);
        m_cacheOrder.append(key);
        return cached.value();
    }

    QVector<Span> result;
    // 相邻正文片段合并成区间后再匹配，避免关键词被片段边界切断；
    // 命中后再只保留落在普通正文（Plain）里的部分，ANSI 片段保留设备颜色。
    QString runText;
    int runStart = -1;
    int runEnd = -1;
    QVector<QPair<int, int>> plainRanges;
    const auto flushRun = [&]() {
        if (!runText.isEmpty() && runStart >= 0) {
            struct Hit {
                int start = 0;
                int end = 0;
                int rule = 0;
            };
            QVector<Hit> hits;
            const QVector<int> candidateIndexes = candidatesFor(runText);
            for (const int candidateIndex : candidateIndexes) {
                const Candidate &candidate = m_candidates.at(candidateIndex);
                if (candidate.caseSensitive && !runText.contains(candidate.literal)) {
                    continue;
                }
                QRegularExpressionMatchIterator iterator =
                    m_rules.at(candidate.rule).pattern.globalMatch(runText);
                while (iterator.hasNext()) {
                    const QRegularExpressionMatch match = iterator.next();
                    const int start = match.capturedStart(0);
                    const int end = match.capturedEnd(0);
                    if (end <= start) {
                        continue;
                    }
                    hits.append(Hit{runStart + start, runStart + end, candidate.rule});
                }
            }
            // 起点相同时长匹配优先，其次按规则（分组）顺序；先到先得，
            // 保证同起点同长度时颜色由靠前的分组决定（对齐 python 排序键）。
            std::sort(hits.begin(), hits.end(), [](const Hit &left, const Hit &right) {
                if (left.start != right.start) {
                    return left.start < right.start;
                }
                const int leftLength = left.end - left.start;
                const int rightLength = right.end - right.start;
                if (leftLength != rightLength) {
                    return leftLength > rightLength;
                }
                return left.rule < right.rule;
            });
            int previousEnd = -1;
            int plainIndex = 0;
            for (const Hit &hit : hits) {
                if (hit.start < previousEnd) {
                    continue;
                }
                previousEnd = hit.end;
                // 命中区间与普通正文区间都有序：滑过已结束的片段，再收集重叠部分。
                while (plainIndex < plainRanges.size()
                       && plainRanges.at(plainIndex).second <= hit.start) {
                    ++plainIndex;
                }
                for (int index = plainIndex; index < plainRanges.size(); ++index) {
                    const int lo = plainRanges.at(index).first;
                    const int hi = plainRanges.at(index).second;
                    if (lo >= hit.end) {
                        break;
                    }
                    const int begin = qMax(lo, hit.start);
                    const int finish = qMin(hi, hit.end);
                    if (finish > begin) {
                        result.append(Span{begin, finish - begin,
                                           m_rules.at(hit.rule).color});
                    }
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
        if (fragment.kind == RxText::Plain) {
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
    ++m_paintCount;
    if (m_editor == nullptr) {
        return;
    }
    QVector<QTextBlock> blocks;
    if (!m_rules.isEmpty()) {
        if (m_editor->isVisible()) {
            const QPoint topLeft(0, 0);
            const QPoint bottomRight(m_editor->viewport()->width(),
                                     m_editor->viewport()->height());
            QTextBlock first = m_editor->cursorForPosition(topLeft).block();
            QTextBlock last = m_editor->cursorForPosition(bottomRight).block();
            // 上下多带两块：折行与边界块同样需要着色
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
    QVector<QTextBlock> paintedBlocks;
    paintedBlocks.reserve(blocks.size());
    QSet<int> keptNumbers;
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
        // 没有新格式且原本就没有格式时不触发重新布局；有旧格式必须清掉。
        if (!formats.isEmpty() || !block.layout()->formats().isEmpty()) {
            block.layout()->setFormats(formats);
        }
        keptNumbers.insert(block.blockNumber());
        paintedBlocks.append(block);
    }
    // 清掉已经离开可见范围的旧格式（只对仍有效且本次未保留的块操作）
    for (const QTextCursor &anchor : m_painted) {
        const QTextBlock block = anchor.block();
        if (block.isValid() && !keptNumbers.contains(block.blockNumber())
            && block.layout() != nullptr) {
            block.layout()->clearFormats();
        }
    }
    m_painted.clear();
    m_painted.reserve(paintedBlocks.size());
    for (const QTextBlock &block : paintedBlocks) {
        m_painted.append(QTextCursor(block));
    }
    m_editor->viewport()->update();
}
