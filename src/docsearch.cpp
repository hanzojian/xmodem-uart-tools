#include "docsearch.h"

#include <QAbstractItemView>
#include <QComboBox>
#include <QElapsedTimer>
#include <QEvent>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QRegularExpressionMatchIterator>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QStringListModel>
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

int nextHistoryIndex(const QStringList &items, int index, int direction, const QString &draft)
{
    // 与 python next_history_index 一致：None（当前记录已移除）与草稿都从 -1 起算。
    const int base = index < 0 ? -1 : index;
    int candidate = base + direction;
    // 首条记录与草稿相同时两者只占一步：第一次按 ↑ 直接到更旧记录，
    // 反向导航直接回到草稿。
    if (candidate == 0 && !items.isEmpty() && items.first() == draft) {
        candidate += direction;
    }
    if (candidate >= items.size()) {
        // 已在最新端（或列表为空）：保持原状态（草稿/已移除/现有下标）。
        return index;
    }
    return qMax(-1, candidate);
}

void ensureSearchHistoryModel(QComboBox *combo)
{
    if (combo == nullptr || qobject_cast<QStringListModel *>(combo->model()) != nullptr) {
        return;
    }
    auto *model = new QStringListModel(combo);
    combo->setModel(model);
    if (!combo->isEditable()) {
        combo->setCurrentIndex(-1);
    }
}

int syncSearchHistory(QComboBox *combo, const QStringList &items, int navIndex)
{
    if (combo == nullptr) {
        return navIndex;
    }
    // 先按旧列表取出原记录，再改 model。
    const QString previous = (navIndex >= 0 && navIndex < combo->count())
        ? combo->itemText(navIndex) : combo->currentText();
    const bool hadListModel = qobject_cast<QStringListModel *>(combo->model()) != nullptr;
    QLineEdit *lineEdit = combo->lineEdit();
    QString editText;
    int cursorPosition = 0;
    int selectionStart = -1;
    int selectionLength = 0;
    if (!hadListModel && lineEdit != nullptr) {
        // 仅首次替换 model 时组合框才可能重设编辑框；记录文本/选区以便恢复。
        // 已经使用 QStringListModel 时下面的 setStringList 被 QSignalBlocker 包住，
        // 完全不触碰 QLineEdit，因此撤销栈、选区与光标都保持不变。
        editText = lineEdit->text();
        cursorPosition = lineEdit->cursorPosition();
        selectionStart = lineEdit->selectionStart();
        selectionLength = lineEdit->selectedText().size();
    }
    if (!hadListModel) {
        ensureSearchHistoryModel(combo);
    }
    QStringListModel *model = qobject_cast<QStringListModel *>(combo->model());
    if (model == nullptr) {
        return navIndex;
    }
    {
        // 阻断 modelReset 传回组合框：否则它可能自动选中首项并改写输入框。
        const QSignalBlocker blocker(model);
        model->setStringList(items);
    }
    if (!hadListModel && lineEdit != nullptr) {
        if (lineEdit->text() != editText) {
            const QSignalBlocker blocker(combo);
            lineEdit->setText(editText);
        }
        if (selectionLength > 0 && selectionStart >= 0) {
            lineEdit->setSelection(selectionStart, selectionLength);
        } else {
            lineEdit->setCursorPosition(qMin(cursorPosition, int(lineEdit->text().size())));
        }
    }
    if (QAbstractItemView *view = combo->view()) {
        view->reset();
        if (view->isVisible()) {
            // 下拉正展开时重建条目后保持展开；没有候选时收起。
            if (items.isEmpty()) {
                combo->hidePopup();
            } else {
                combo->showPopup();
            }
        }
    }
    if (navIndex == SearchHistoryDraftIndex) {
        return SearchHistoryDraftIndex;
    }
    const int found = items.indexOf(previous);
    return found >= 0 ? found : SearchHistoryMissingIndex;
}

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
    m_baseLimited = false;
    m_dirtyAppendOnly = false;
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
    m_dirtyAppendOnly = false;
    m_appendPoint = 0;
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
            // 对齐 python SearchPattern(qt=True)：正则整词除 \b 外还限制两侧不能是
            // 字母/数字，否则以非词字符开头或结尾的正则（如 "foo-"）会匹配到单词旁边。
            source = QStringLiteral("(?<![\\p{L}\\p{N}])(?:%1)(?![\\p{L}\\p{N}])").arg(source);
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
    const int length = qMax(0, characterCount - 1);
    const QTextBlock block = m_document != nullptr
        ? m_document->findBlock(qMin(position, qMax(0, characterCount - 1)))
        : QTextBlock();
    const int dirty = block.isValid() ? block.position() : 0;
    // 纯追加到文档末尾：插入点之前的内容完全不变，旧的匹配只要 end <= position
    // 就仍然有效（即使它们位于「包含插入点的段落」里；Qt 会把追加的
    // insertBlock/insertText 合并成一条起点在旧文档末尾、段落起点更早的 contentsChange）。
    const bool endAppend = removed == 0 && added > 0 && position >= 0
        && position + added == length;
    if (!m_dirtyValid) {
        m_dirtyAppendOnly = endAppend;
        m_appendPoint = endAppend ? position : 0;
        m_dirty = dirty;
        m_dirtyValid = true;
    } else if (m_dirtyAppendOnly && endAppend) {
        m_appendPoint = qMin(m_appendPoint, position);
        m_dirty = qMin(m_dirty, dirty);
    } else {
        // 追加后又出现覆盖/删除，或本轮改动不全是末尾追加：无法只靠插入点定位，
        // 退回保守的整篇/段首重扫（追加点之前的待扫描新文本也不能漏掉）。
        m_dirty = (m_dirtyAppendOnly && !endAppend) ? 0 : qMin(m_dirty, dirty);
        m_dirtyAppendOnly = false;
    }

    if (m_taskActive) {
        m_taskAppendOnly = m_taskAppendOnly && removed == 0 && position >= m_taskLength;
        m_taskDirty = m_taskDirtyValid ? qMin(m_taskDirty, dirty) : dirty;
        m_taskDirtyValid = true;
        if (removed > 0) {
            // 删除/覆盖会让挂起的扫描持有越界位置：直接作废，从头重扫
            abortTask();
            m_dirty = 0;
            m_dirtyAppendOnly = false;
        }
    }

    // 变更段落之前的位置仍然有效；纯末尾追加时保留边界是插入点（其所在段落中
    // 结束于插入点及之前的匹配仍有效）。旧结果的尾部立即丢弃，避免导航选中已被删除的文本。
    trimStaleMatches((m_dirtyAppendOnly && m_dirtyValid) ? m_appendPoint : m_dirty);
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
    // 本轮扫描起点：纯末尾追加且追加只新增了段落（插入点正好是上一段的段落分隔符）时，
    // 从追加后的新段落开始；追加落在段内或非追加改动时，从修改段落开头开始。
    int fromPosition = m_dirty;
    if (m_dirtyAppendOnly && !m_multiLine && m_document != nullptr) {
        const int length = m_document->characterCount() - 1;
        if (length > 0) {
            const int point = qBound(0, m_appendPoint, length - 1);
            const QTextBlock block = m_document->findBlock(point);
            if (block.isValid()) {
                QTextBlock startBlock = block;
                if (point == block.position() + block.length() - 1
                    && block.next().isValid()) {
                    startBlock = block.next();
                }
                fromPosition = startBlock.position();
            }
        } else {
            fromPosition = 0;
        }
    }
    // 追加时，若完整的最近 MaxMatches 条仍全部位于扫描起点之前，被丢弃的更旧结果
    // 不可能再进入窗口，只需扫描新增部分；覆盖/删除/命中段落改变导致保留不足时
    // 仍需回扫补齐（对齐 python 3f1b121 的 _base_limited 优化；并修正了纯末尾追加
    // 时「修改位置」取上一段段首、导致总是整篇重扫的问题）。
    int prefix = 0;
    for (const auto &span : m_matches) {
        if (span.first + span.second <= fromPosition) {
            ++prefix;
        } else {
            break;
        }
    }
    m_baseLimited = m_limited && prefix == MaxMatches && !m_multiLine;
    const bool rescan = m_multiLine || (m_limited && !m_baseLimited);
    m_from = rescan ? 0 : fromPosition;
    m_base.clear();
    if (!rescan) {
        m_base.reserve(prefix);
        for (int index = 0; index < prefix; ++index) {
            m_base.append(m_matches.at(index));
        }
    }
    m_dirty = 0;
    m_dirtyValid = false;
    m_dirtyAppendOnly = false;
    m_appendPoint = 0;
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
        m_dirtyAppendOnly = false;
        m_dirtyValid = true;
        // 本轮已作废且结果为空，需要调用方重新排一轮防抖扫描
        // （对齐 python _step 在版本冲突后的 schedule()）。
        emit refreshNeeded();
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

    // 非正则查询的匹配长度等于查询长度，可以按 64K 窗口扫描；两侧带「查询长度 + 2」
    // 的上下文，保证全字边界与跨窗口字面量不被边界错判。正则匹配长度不受查询约束，
    // 必须整段扫描，否则跨窗口的长匹配会被窗口截断而漏报。
    const bool chunked = !m_regex;
    const int start = chunked ? qMax(0, end - ScanChunkChars) : 0;
    const int padding = chunked ? qMin(int(text.size()), int(m_query.size()) + 2) : 0;
    const int lo = qMax(0, start - padding);
    const int hi = qMin(int(text.size()), end + padding);
    const int beginBound = start - lo;
    const int endBound = end - lo;
    const QString window = text.mid(lo, hi - lo);

    QVector<QPair<int, int>> chunkSpans;
    QRegularExpressionMatchIterator iterator = m_pattern.globalMatch(window);
    ++m_scanWorkUnits;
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
    m_limited = m_baseLimited || m_limitedFound || spans.size() > MaxMatches;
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
    m_baseLimited = false;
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
    // QTextCursor 的有效位置是 0..characterCount()-1；匹配 end 为开区间，
    // 最大只能是 characterCount()-1，超出说明文档已缩短而结果尚未刷新。
    const int lastValidPosition = m_document->characterCount() - 1;
    QTextCharFormat format;
    format.setBackground(color);
    for (auto it = first; it != m_matches.cend() && it->first <= visibleEnd; ++it) {
        if (it->first < 0 || it->first + it->second > lastValidPosition) {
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
