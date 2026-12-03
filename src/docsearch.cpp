#include "docsearch.h"

#include <QElapsedTimer>
#include <QEvent>
#include <QPlainTextEdit>
#include <QRegularExpressionMatchIterator>
#include <QScrollBar>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>

#include <algorithm>

namespace {
// 长单行/超长文本的分块扫描粒度（UTF-16 位置）
constexpr int ScanChunkChars = 64 * 1024;
// 终端模式生成整篇快照时每批读取的字符数
constexpr int SnapshotChunkChars = 64 * 1024;
// 每次让出事件循环前最多处理的匹配数，避免单个 globalMatch 拖太久
constexpr int MatchesPerStep = 512;
} // namespace

DocumentSearch::DocumentSearch(QPlainTextEdit *editor, QObject *parent)
    : QObject(parent), m_editor(editor),
      m_document(editor != nullptr ? editor->document() : nullptr)
{
    if (m_document != nullptr) {
        connect(m_document, &QTextDocument::contentsChange,
                this, &DocumentSearch::onContentsChange);
    }
    if (m_editor != nullptr) {
        connect(m_editor->verticalScrollBar(), &QScrollBar::valueChanged,
                this, [this](int) { emit repaintRequested(); });
        connect(m_editor->horizontalScrollBar(), &QScrollBar::valueChanged,
                this, [this](int) { emit repaintRequested(); });
        m_editor->viewport()->installEventFilter(this);
        m_editor->installEventFilter(this);
    }
}

void DocumentSearch::setMultiLine(bool multiline)
{
    if (m_multiLine == multiline) {
        return;
    }
    // 跨行语义变化后旧结果作废；调用方随后的 request() 会重新扫描
    m_multiLine = multiline;
    clear();
}

bool DocumentSearch::eventFilter(QObject *watched, QEvent *event)
{
    if (m_editor == nullptr) {
        return QObject::eventFilter(watched, event);
    }
    if (watched == m_editor && event->type() == QEvent::Hide) {
        clear();
    }
    switch (event->type()) {
    case QEvent::Resize:
    case QEvent::Show:
    case QEvent::FontChange:
    case QEvent::PaletteChange:
        emit repaintRequested();
        break;
    default:
        break;
    }
    return QObject::eventFilter(watched, event);
}

void DocumentSearch::abortTask()
{
    m_taskActive = false;
    m_scanDone = false;
    m_busy = false;
    m_snapshot.clear();
    m_snapshotVersion = -1;
    m_snapshotPosition = 0;
    m_iteratorReady = false;
}

void DocumentSearch::clear()
{
    abortTask();
    m_dirty = 0;
    m_dirtyValid = true;
    m_key.clear();
    m_query.clear();
    m_regex = false;
    m_caseSensitive = false;
    m_wholeWord = false;
    m_error.clear();
    m_taskDirtyValid = false;
    m_taskAppendOnly = true;
    m_matches.clear();
    m_base.clear();
    m_found.clear();
    m_limitedFound = false;
    m_limited = false;
    emit updated();
}

void DocumentSearch::request(const QString &query, bool regex, bool caseSensitive,
                             bool wholeWord, bool enabled)
{
    if (!enabled || query.isEmpty()) {
        clear();
        return;
    }
    const QString key = QStringLiteral("%1\x1f%2\x1f%3\x1f%4")
                            .arg(query)
                            .arg(regex ? 1 : 0)
                            .arg(caseSensitive ? 1 : 0)
                            .arg(wholeWord ? 1 : 0);
    if (key != m_key) {
        clear();
        m_key = key;
        m_query = query;
        m_regex = regex;
        m_caseSensitive = caseSensitive;
        m_wholeWord = wholeWord;
        buildPattern();
        emit updated();
    }
    if (!m_error.isEmpty()) {
        return;
    }
    if (!m_taskActive) {
        begin();
    } else {
        emit repaintRequested();
    }
}

void DocumentSearch::buildPattern()
{
    m_captureIndex = 0;
    m_pattern = QRegularExpression();
    m_error.clear();
    if (m_query.isEmpty()) {
        return;
    }
    QString source = m_regex ? m_query : QRegularExpression::escape(m_query);
    if (m_regex) {
        if (m_wholeWord) {
            source = QStringLiteral("\\b(?:%1)\\b").arg(source);
        }
        m_captureIndex = 0;
    } else {
        // 对齐 python qt 版：非正则用正向前瞻包装以统计重叠命中；
        // 全字边界只认字母/数字，下划线不算词字符（与 Qt 字面量全字查找一致）。
        if (m_wholeWord) {
            source = QStringLiteral("(?<![\\p{L}\\p{N}])(?:%1)(?![\\p{L}\\p{N}])").arg(source);
        }
        m_captureIndex = 1;
        source = QStringLiteral("(?=(%1))").arg(source);
    }
    QRegularExpression expression(source);
    if (!m_caseSensitive) {
        expression.setPatternOptions(QRegularExpression::CaseInsensitiveOption);
    }
    if (!expression.isValid()) {
        m_error = expression.errorString();
        m_matches.clear();
        m_limited = false;
        return;
    }
    expression.optimize();
    m_pattern = expression;
}

void DocumentSearch::markDirty()
{
    // 文档改动已由 onContentsChange 记录脏位置；这里不覆盖它，
    // 否则会退化成每次接收都整篇重扫。保留接口是因为调用方在
    // 「接收区内容变化后安排刷新」处需要显式表达意图。
}

void DocumentSearch::onContentsChange(int position, int removed, int added)
{
    if (removed == 0 && added == 0) {
        return;
    }
    ++m_version;
    m_snapshot.clear();
    m_snapshotVersion = -1;
    m_snapshotPosition = 0;
    m_iteratorReady = false;

    const int characterCount = m_document != nullptr ? m_document->characterCount() : 0;
    const QTextBlock block = m_document != nullptr
        ? m_document->findBlock(qMin(position, qMax(0, characterCount - 1)))
        : QTextBlock();
    const int dirty = block.isValid() ? block.position() : 0;
    m_dirty = m_dirtyValid ? qMin(dirty, m_dirty) : dirty;
    m_dirtyValid = true;

    if (m_taskActive) {
        m_taskAppendOnly = m_taskAppendOnly && removed == 0 && position >= m_taskLength;
        m_taskDirty = m_taskDirtyValid ? qMin(m_taskDirty, dirty) : dirty;
        m_taskDirtyValid = true;
        if (removed > 0) {
            // 删除/覆盖会让挂起的扫描持有越界位置：直接作废，从头重扫
            abortTask();
            m_dirty = 0;
        }
    }

    // 变更段落之前的位置仍然有效；旧结果的尾部立即丢弃，避免导航选中已被删除的文本
    trimStaleMatches(dirty);
    emit repaintRequested();
    // 内容变化后由调用方的 100ms 防抖定时器重新提交查询（对齐 python schedule()）
    if (!m_key.isEmpty() && m_error.isEmpty()) {
        emit refreshNeeded();
    }
}

void DocumentSearch::trimStaleMatches(int dirty)
{
    if (m_matches.isEmpty()) {
        return;
    }
    int keep = 0;
    while (keep < m_matches.size()
           && m_matches.at(keep).first + m_matches.at(keep).second <= dirty) {
        ++keep;
    }
    if (keep < m_matches.size()) {
        m_matches.resize(keep);
        emit updated();
    }
}

void DocumentSearch::begin()
{
    if (m_taskActive || !m_dirtyValid || m_key.isEmpty() || !m_error.isEmpty()) {
        return;
    }
    m_busy = true;
    m_scanDone = false;
    m_taskDirtyValid = false;
    m_taskVersion = m_version;
    m_taskLength = m_document != nullptr ? m_document->characterCount() - 1 : 0;
    m_taskAppendOnly = true;
    // 结果被上限截断时可能缺少较早的匹配，必须从头补齐，不能把保留的前缀当成完整结果
    m_from = (m_limited || m_multiLine) ? 0 : m_dirty;
    m_base.clear();
    m_base.reserve(m_matches.size());
    for (const auto &span : m_matches) {
        if (span.first + span.second <= m_from) {
            m_base.append(span);
        }
    }
    m_dirty = 0;
    m_dirtyValid = false;
    m_found.clear();
    m_limitedFound = false;
    m_snapshot.clear();
    m_snapshotVersion = -1;
    m_snapshotPosition = 0;
    m_iteratorReady = false;
    m_scanBlock = m_document != nullptr ? m_document->lastBlock() : QTextBlock();
    m_scanBlockEnd = -1;
    m_taskActive = true;
    emit updated();
    emit stepNeeded();
}

void DocumentSearch::step()
{
    if (!m_taskActive) {
        return;
    }
    QElapsedTimer budget;
    budget.start();
    while (m_taskActive && !m_scanDone && budget.elapsed() < StepBudgetMs) {
        if (m_document == nullptr) {
            m_scanDone = true;
            break;
        }
        if (m_multiLine) {
            scanMultiLineStep();
        } else {
            scanBlockStep();
        }
    }
    if (!m_taskActive) {
        return;
    }
    if (m_scanDone) {
        finish();
        return;
    }
    emit stepNeeded();
}

void DocumentSearch::scanMultiLineStep()
{
    const int length = m_document->characterCount() - 1;
    if (m_snapshotVersion != m_taskVersion) {
        if (m_snapshotPosition < length) {
            const int start = m_snapshotPosition;
            int end = qMin(length, start + SnapshotChunkChars);
            if (end < length && m_document->characterAt(end).isLowSurrogate()) {
                --end;
            }
            if (end <= start) {
                end = qMin(length, start + 1);
            }
            QTextCursor cursor(m_document);
            cursor.setPosition(start);
            cursor.setPosition(end, QTextCursor::KeepAnchor);
            QString chunk = cursor.selectedText();
            chunk.replace(QChar(0x2029), QLatin1Char('\n'));
            chunk.replace(QChar(0x2028), QLatin1Char('\n'));
            chunk.replace(QChar(0x00A0), QLatin1Char(' '));
            m_snapshot.append(chunk);
            m_snapshotPosition = end;
            return;
        }
        m_snapshotVersion = m_taskVersion;
        m_iterator = m_pattern.globalMatch(m_snapshot);
        m_iteratorReady = true;
    }
    // 快照生成期间文档被覆盖/删除，快照里的位置不再可靠：放弃本轮，等调用方重扫
    if (m_taskVersion != m_version && !m_taskAppendOnly) {
        abortTask();
        m_dirty = 0;
        m_dirtyValid = true;
        return;
    }
    for (int processed = 0; processed < MatchesPerStep; ++processed) {
        if (!m_iterator.hasNext()) {
            m_scanDone = true;
            return;
        }
        const QRegularExpressionMatch match = m_iterator.next();
        const int start = match.capturedStart(m_captureIndex);
        const int end = match.capturedEnd(m_captureIndex);
        if (end <= start) {
            continue;
        }
        if (m_found.size() >= size_t(MaxMatches)) {
            // 正序扫描：保留最近 MaxMatches 条，最旧的从队首丢弃
            m_found.pop_front();
            m_limitedFound = true;
        }
        m_found.push_back({start, end - start});
    }
}

void DocumentSearch::scanBlockStep()
{
    if (!m_scanBlock.isValid() || m_scanBlock.position() < m_from) {
        m_scanDone = true;
        return;
    }
    const QTextBlock block = m_scanBlock;
    const QString text = block.text();
    const int blockPosition = block.position();
    const int end = m_scanBlockEnd < 0 ? int(text.size()) : m_scanBlockEnd;
    if (end <= 0) {
        m_scanBlock = block.previous();
        m_scanBlockEnd = -1;
        return;
    }

    const int start = qMax(0, end - ScanChunkChars);
    // 分块两侧带「查询长度 + 2」的上下文，保证全字边界与跨块字面量不被块边界错判
    const int padding = m_regex ? 2 : qMin(int(text.size()), int(m_query.size()) + 2);
    const int lo = qMax(0, start - padding);
    const int hi = qMin(int(text.size()), end + padding);
    const int beginBound = start - lo;
    const int endBound = end - lo;
    const QString window = text.mid(lo, hi - lo);

    QVector<QPair<int, int>> chunkSpans;
    QRegularExpressionMatchIterator iterator = m_pattern.globalMatch(window);
    while (iterator.hasNext()) {
        const QRegularExpressionMatch match = iterator.next();
        const int capturedStart = match.capturedStart(m_captureIndex);
        const int capturedEnd = match.capturedEnd(m_captureIndex);
        if (capturedEnd <= capturedStart) {
            continue;
        }
        if (capturedStart < beginBound || capturedStart >= endBound) {
            continue;
        }
        chunkSpans.append({blockPosition + lo + capturedStart, capturedEnd - capturedStart});
    }
    // 段落从右往左扫、每个分块内升序：push_front 逆序插入后 m_found 仍整体升序
    for (auto it = chunkSpans.crbegin(); it != chunkSpans.crend(); ++it) {
        if (m_found.size() >= size_t(MaxMatches)) {
            // 已经从最新内容往前收满上限，更早的匹配不再需要
            m_limitedFound = true;
            m_scanDone = true;
            return;
        }
        m_found.push_front(*it);
    }

    if (start == 0) {
        m_scanBlock = block.previous();
        m_scanBlockEnd = -1;
    } else {
        m_scanBlockEnd = start;
    }
}

void DocumentSearch::finish()
{
    m_taskActive = false;
    m_scanDone = false;
    m_busy = false;
    m_iteratorReady = false;

    // 对齐 python：_base（较早、仍然有效）+ _found（本轮新扫出），两者都按文档顺序
    QVector<QPair<int, int>> spans = m_base;
    spans.reserve(m_base.size() + int(m_found.size()));
    for (const auto &span : m_found) {
        spans.append(span);
    }
    m_limited = m_limitedFound || spans.size() > MaxMatches;
    if (spans.size() > MaxMatches) {
        spans = spans.mid(spans.size() - MaxMatches);
    }
    if (m_taskDirtyValid) {
        // 本轮扫描期间被改动的位置之后不可信，先丢弃
        QVector<QPair<int, int>> filtered;
        filtered.reserve(spans.size());
        for (const auto &span : spans) {
            if (span.first + span.second <= m_taskDirty) {
                filtered.append(span);
            }
        }
        spans = filtered;
    }
    m_matches = spans;
    m_base.clear();
    m_found.clear();
    m_limitedFound = false;
    emit updated();
    // 本轮扫描期间又收到了数据（或结果被截断需要补齐）：再排一轮防抖扫描
    if (m_dirtyValid) {
        emit refreshNeeded();
    }
}

bool DocumentSearch::updating() const
{
    return m_busy || (!m_key.isEmpty() && m_dirtyValid && m_error.isEmpty());
}

QList<QTextEdit::ExtraSelection> DocumentSearch::selections(const QColor &color) const
{
    QList<QTextEdit::ExtraSelection> extras;
    if (m_matches.isEmpty() || m_editor == nullptr || !m_editor->isVisible()
        || m_document == nullptr) {
        return extras;
    }
    const QPoint topLeft(0, 0);
    const QPoint bottomRight(m_editor->viewport()->width(), m_editor->viewport()->height());
    const int visibleStart =
        qMax(0, m_editor->cursorForPosition(topLeft).position() - VisiblePadding);
    const int visibleEnd = m_editor->cursorForPosition(bottomRight).position() + VisiblePadding;
    auto first = std::lower_bound(
        m_matches.cbegin(), m_matches.cend(), visibleStart,
        [](const QPair<int, int> &span, int position) { return span.first < position; });
    // 起点在窗口之前、但覆盖到窗口的匹配也要画
    while (first != m_matches.cbegin()) {
        const auto previous = first - 1;
        if (previous->first + previous->second <= visibleStart) {
            break;
        }
        first = previous;
    }
    const int characterCount = m_document->characterCount();
    QTextCharFormat format;
    format.setBackground(color);
    for (auto it = first; it != m_matches.cend() && it->first <= visibleEnd; ++it) {
        if (it->first + it->second > characterCount) {
            continue;
        }
        QTextEdit::ExtraSelection selection;
        selection.format = format;
        selection.cursor = QTextCursor(m_document);
        selection.cursor.setPosition(it->first);
        selection.cursor.setPosition(it->first + it->second, QTextCursor::KeepAnchor);
        extras.append(selection);
    }
    return extras;
}
