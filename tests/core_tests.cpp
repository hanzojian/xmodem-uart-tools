#include "encodingutils.h"
#include "asynclogwriter.h"
#include "receivetextexport.h"
#include "sendinputedit.h"
#include "docsearch.h"
#include "keywordhighlighter.h"
#include "rxtextformat.h"
#include "serialreceivequeue.h"
#include "serialcontroller.h"
#include "flashdump.h"
#include "terminalview.h"
#include "xmodemsession.h"

#include <QApplication>
#include <QComboBox>
#include <QCoreApplication>
#include <QDebug>
#include <QDateTime>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMouseEvent>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QScrollBar>
#include <QStringList>
#include <QStringListModel>
#include <QTimer>
#include <QTextBlock>
#include <QTextCharFormat>
#include <QTextCursor>
#include <QTextDocument>
#include <QTemporaryDir>
#include <QFile>
#include <QTextLayout>
#include <QJsonArray>
#include <QJsonObject>

#include <cstdio>

namespace {

bool check(bool condition, const char *message)
{
    if (!condition) {
        qCritical() << message;
        std::fprintf(stderr, "[test-failure] %s\n", message);
    }
    return condition;
}

}

namespace {

bool pumpSearch(DocumentSearch &search, int maxSteps = 200000)
{
    for (int step = 0; step < maxSteps && search.updating(); ++step) {
        search.step();
        QCoreApplication::processEvents();
    }
    return !search.updating();
}

QJsonObject keywordGroup(const QString &color, const QStringList &texts, bool caseSensitive,
                         bool wholeWord)
{
    QJsonArray array;
    for (const QString &text : texts) {
        array.append(text);
    }
    return QJsonObject{{QStringLiteral("enabled"), true},
                       {QStringLiteral("case_sensitive"), caseSensitive},
                       {QStringLiteral("whole_word"), wholeWord},
                       {QStringLiteral("color"), color},
                       {QStringLiteral("texts"), array}};
}

bool runSearchAndHighlightTests()
{
    // ---- 检索历史导航辅助（对齐 python next_history_index）----
    {
        const QStringList history{QStringLiteral("newest"), QStringLiteral("middle"),
                                  QStringLiteral("oldest")};
        int index = SearchHistoryDraftIndex;
        if (!check(nextHistoryIndex(history, index, 1, QStringLiteral("draft")) == 0,
                   "history: up from draft should select the newest record")) return false;
        index = 0;
        if (!check(nextHistoryIndex(history, index, 1, QStringLiteral("draft")) == 1
                       && nextHistoryIndex(history, 1, 1, QStringLiteral("draft")) == 2,
                   "history: up should walk towards older records")) return false;
        if (!check(nextHistoryIndex(history, 2, 1, QStringLiteral("draft")) == 2,
                   "history: up at the oldest record should stay")) return false;
        if (!check(nextHistoryIndex(history, 2, -1, QStringLiteral("draft")) == 1
                       && nextHistoryIndex(history, 1, -1, QStringLiteral("draft")) == 0
                       && nextHistoryIndex(history, 0, -1, QStringLiteral("draft"))
                              == SearchHistoryDraftIndex,
                   "history: down should walk back to the draft")) return false;

        // 首条记录与草稿相同：两者只占一步
        const QStringList same{QStringLiteral("same"), QStringLiteral("older"),
                               QStringLiteral("oldest")};
        if (!check(nextHistoryIndex(same, SearchHistoryDraftIndex, 1, QStringLiteral("same")) == 1,
                   "history: duplicate draft/first record was not skipped upwards")) return false;
        if (!check(nextHistoryIndex(same, 1, -1, QStringLiteral("same"))
                       == SearchHistoryDraftIndex,
                   "history: down from a duplicate record should return to the draft")) return false;
        if (!check(nextHistoryIndex(same, SearchHistoryDraftIndex, 1, QStringLiteral("other")) == 0,
                   "history: non-duplicate draft should select the first record")) return false;

        // 空列表、已移除记录
        if (!check(nextHistoryIndex(QStringList(), SearchHistoryDraftIndex, 1, QStringLiteral("x"))
                           == SearchHistoryDraftIndex
                       && nextHistoryIndex(QStringList(), SearchHistoryDraftIndex, -1,
                                           QStringLiteral("x"))
                              == SearchHistoryDraftIndex,
                   "history: empty list should keep the draft state")) return false;
        if (!check(nextHistoryIndex(QStringList(), SearchHistoryMissingIndex, 1, QStringLiteral("x"))
                       == SearchHistoryMissingIndex,
                   "history: empty list should keep the removed-record state")) return false;

        // 32 条历史往返：不会停在边界之外，也能回到草稿
        QStringList many;
        for (int i = 0; i < 32; ++i) {
            many.append(QStringLiteral("entry-%1").arg(i));
        }
        index = SearchHistoryDraftIndex;
        for (int i = 0; i < 40; ++i) {
            index = nextHistoryIndex(many, index, 1, QStringLiteral("draft"));
        }
        if (!check(index == 31, "history: up navigation ran past the oldest record")) return false;
        for (int i = 0; i < 40; ++i) {
            index = nextHistoryIndex(many, index, -1, QStringLiteral("draft"));
        }
        if (!check(index == SearchHistoryDraftIndex,
                   "history: down navigation did not return to the draft")) return false;
    }

    // ---- 下拉列表同步不得改写编辑框文本/选区/撤销栈 ----
    {
        QComboBox combo;
        combo.setEditable(true);
        combo.setInsertPolicy(QComboBox::NoInsert);
        combo.setCompleter(nullptr);
        ensureSearchHistoryModel(&combo);
        const QStringList history{QStringLiteral("alpha"), QStringLiteral("beta"),
                                  QStringLiteral("gamma")};
        if (!check(syncSearchHistory(&combo, history, SearchHistoryDraftIndex)
                           == SearchHistoryDraftIndex
                       && combo.count() == 3 && combo.itemText(0) == QStringLiteral("alpha"),
                   "history sync did not populate the dropdown")) return false;
        combo.setEditText(QStringLiteral("al"));
        combo.lineEdit()->insert(QStringLiteral("phabet"));
        combo.lineEdit()->setSelection(2, 3);
        const QString selectedBefore = combo.lineEdit()->selectedText();
        const int cursorBefore = combo.lineEdit()->cursorPosition();
        if (!check(syncSearchHistory(&combo, history, SearchHistoryDraftIndex)
                           == SearchHistoryDraftIndex
                       && combo.currentText() == QStringLiteral("alphabet")
                       && combo.lineEdit()->selectedText() == selectedBefore
                       && combo.lineEdit()->cursorPosition() == cursorBefore,
                   "history sync changed the search editor text, selection or cursor")) return false;
        combo.lineEdit()->undo();
        if (!check(combo.currentText() == QStringLiteral("al"),
                   "history sync cleared the search editor undo stack")) return false;
        combo.lineEdit()->redo();
        if (!check(combo.currentText() == QStringLiteral("alphabet"),
                   "history sync broke the search editor redo stack")) return false;

        // 导航索引随列表重排/删除同步，且同样不改写编辑框
        combo.setEditText(QStringLiteral("beta"));
        if (!check(syncSearchHistory(&combo, history, 1) == 1
                       && combo.currentText() == QStringLiteral("beta"),
                   "history sync changed the selected record text")) return false;
        const QStringList reordered{QStringLiteral("gamma"), QStringLiteral("alpha"),
                                    QStringLiteral("beta")};
        if (!check(syncSearchHistory(&combo, reordered, 1) == 2
                       && combo.currentText() == QStringLiteral("beta"),
                   "history sync did not remap the selected record index")) return false;
        if (!check(syncSearchHistory(&combo, QStringList{QStringLiteral("gamma")}, 2)
                           == SearchHistoryMissingIndex
                       && combo.currentText() == QStringLiteral("beta"),
                   "history sync did not report a removed record without touching the editor"))
            return false;

        // 首次接入（组合框仍是默认 model）时也尽量保持输入文本
        QComboBox plainCombo;
        plainCombo.setEditable(true);
        plainCombo.setCompleter(nullptr);
        plainCombo.setEditText(QStringLiteral("typed"));
        plainCombo.lineEdit()->insert(QStringLiteral("!"));
        if (!check(syncSearchHistory(&plainCombo, history, SearchHistoryDraftIndex)
                           == SearchHistoryDraftIndex
                       && plainCombo.currentText() == QStringLiteral("typed!"),
                   "history sync on first use changed the editor text")) return false;
    }

    // ---- 检索达到上限后的增量追加 / 早期编辑回退整篇重扫 ----
    {
        QPlainTextEdit editor;
        editor.resize(420, 160);
        editor.show();
        QCoreApplication::processEvents();
        QStringList lines;
        lines.reserve(10005);
        for (int i = 0; i < 10005; ++i) {
            lines.append(QStringLiteral("hit"));
        }
        editor.setPlainText(lines.join(QLatin1Char('\n')));
        QCoreApplication::processEvents();
        DocumentSearch search(&editor);
        search.request(QStringLiteral("hit"), false, true, false, true);
        if (!check(pumpSearch(search), "limited search did not finish")) return false;
        if (!check(search.matches().size() == DocumentSearch::MaxMatches && search.limited()
                       && search.matches().last() == qMakePair(10004 * 4, 3),
                   "limited search did not keep the newest MaxMatches results")) return false;

        const quint64 workBeforeAppend = search.scanWorkUnits();
        QTextCursor appendCursor(editor.document());
        appendCursor.movePosition(QTextCursor::End);
        appendCursor.insertBlock();
        appendCursor.insertText(QStringLiteral("hit"));
        search.request(QStringLiteral("hit"), false, true, false, true);
        if (!check(pumpSearch(search), "incremental append search did not finish")) return false;
        if (!check(search.matches().size() == DocumentSearch::MaxMatches && search.limited()
                       && search.matches().last() == qMakePair(40020, 3),
                   "limited search lost new matches after append")) return false;
        if (!check(search.scanWorkUnits() - workBeforeAppend <= 4,
                   "appending to a limited search rescanned the whole document")) return false;

        QTextCursor missCursor(editor.document());
        missCursor.movePosition(QTextCursor::End);
        missCursor.insertBlock();
        missCursor.insertText(QStringLiteral("miss"));
        const quint64 workBeforeMiss = search.scanWorkUnits();
        search.request(QStringLiteral("hit"), false, true, false, true);
        if (!check(pumpSearch(search), "non-matching append search did not finish")) return false;
        if (!check(search.matches().size() == DocumentSearch::MaxMatches && search.limited()
                       && search.matches().last() == qMakePair(40020, 3),
                   "non-matching append changed the retained match window")) return false;
        if (!check(search.scanWorkUnits() - workBeforeMiss <= 4,
                   "non-matching append rescanned the whole document")) return false;

        // 删除/覆盖或修改命中段落：不足以维持最近 MaxMatches 条时必须整篇回扫
        const quint64 workBeforeEdit = search.scanWorkUnits();
        QTextCursor headCursor(editor.document());
        headCursor.setPosition(0);
        headCursor.insertText(QStringLiteral("x"));
        search.request(QStringLiteral("hit"), false, true, false, true);
        if (!check(pumpSearch(search), "early-edit search did not finish")) return false;
        if (!check(search.matches().size() == DocumentSearch::MaxMatches && search.limited()
                       && search.matches().last() == qMakePair(40021, 3),
                   "limited search did not refill results after an early edit")) return false;
        if (!check(search.scanWorkUnits() - workBeforeEdit > 5000,
                   "limited search did not fall back to a full scan after an early edit")) return false;
    }

    // ---- 未达上限时的段落级增量 ----
    {
        QPlainTextEdit editor;
        editor.resize(420, 160);
        editor.show();
        QCoreApplication::processEvents();
        editor.setPlainText(QStringLiteral("alpha\nbeta"));
        QCoreApplication::processEvents();
        DocumentSearch search(&editor);
        search.request(QStringLiteral("a"), false, true, false, true);
        if (!check(pumpSearch(search), "paragraph search did not finish")) return false;
        if (!check(search.matches().size() == 3 && !search.limited()
                       && search.matches().at(0) == qMakePair(0, 1)
                       && search.matches().at(1) == qMakePair(4, 1)
                       && search.matches().at(2) == qMakePair(9, 1),
                   "literal search returned wrong spans")) return false;

        const quint64 workBeforeAppend = search.scanWorkUnits();
        QTextCursor appendCursor(editor.document());
        appendCursor.movePosition(QTextCursor::End);
        appendCursor.insertBlock();
        appendCursor.insertText(QStringLiteral("gamma"));
        search.request(QStringLiteral("a"), false, true, false, true);
        if (!check(pumpSearch(search), "incremental paragraph search did not finish")) return false;
        if (!check(search.matches().size() == 5 && search.matches().at(3) == qMakePair(12, 1)
                       && search.matches().at(4) == qMakePair(15, 1),
                   "incremental search reordered or lost matches after append")) return false;
        if (!check(search.scanWorkUnits() - workBeforeAppend <= 2,
                   "append rescanned unaffected paragraphs")) return false;

        // 修改中间段落：保留其前的结果，重扫该段落及之后内容
        QTextCursor editCursor(editor.document());
        editCursor.setPosition(10);
        editCursor.insertText(QStringLiteral("x"));
        search.request(QStringLiteral("a"), false, true, false, true);
        if (!check(pumpSearch(search), "edited paragraph search did not finish")) return false;
        if (!check(search.matches().size() == 5 && search.matches().at(2) == qMakePair(9, 1)
                       && search.matches().at(3) == qMakePair(13, 1)
                       && search.matches().at(4) == qMakePair(16, 1),
                   "edited paragraph search returned stale or wrong spans")) return false;
    }

    {
        // ---- 正则长匹配跨 64K 扫描窗口、正则/字面量整词、跨段落终端模式 ----
        QPlainTextEdit editor;
        editor.resize(420, 160);
        editor.show();
        QCoreApplication::processEvents();
        editor.setPlainText(QString(70000, QLatin1Char('a')) + QStringLiteral("XYZ"));
        QCoreApplication::processEvents();
        DocumentSearch search(&editor);
        search.request(QStringLiteral("a+XYZ"), true, true, false, true);
        if (!check(pumpSearch(search), "regex long-line search did not finish")) return false;
        if (!check(search.matches().size() == 1
                       && search.matches().first() == qMakePair(0, 70003),
                   "regex match crossing a 64K scan window was missed")) return false;

        editor.setPlainText(QString(65535, QLatin1Char('a')) + QStringLiteral("XYZtail"));
        QCoreApplication::processEvents();
        search.request(QStringLiteral("aXYZ"), false, true, false, true);
        if (!check(pumpSearch(search), "literal long-line search did not finish")) return false;
        if (!check(search.matches().size() == 1
                       && search.matches().first() == qMakePair(65534, 4),
                   "literal match crossing a 64K scan window was missed or duplicated")) return false;

        // 对齐 python SearchPattern(qt=True)：正则整词两侧还限制不能是字母/数字。
        // "x-foo" 里 "-foo" 的左侧是字母 x：只有 \b 会放过它，额外的后顾断言会拒绝。
        editor.setPlainText(QStringLiteral("x-foo foo- xfoo-"));
        QCoreApplication::processEvents();
        search.request(QStringLiteral("-foo"), true, true, true, true);
        if (!check(pumpSearch(search), "regex whole-word search did not finish")) return false;
        if (!check(search.matches().isEmpty(),
                   "regex whole-word search matched next to a word")) return false;

        // 对齐 Qt 字面量全字查找：只拒绝紧邻字母/数字的部分词，下划线不算词字符
        editor.setPlainText(QStringLiteral("error xerror error2"));
        QCoreApplication::processEvents();
        search.request(QStringLiteral("error"), false, true, true, true);
        if (!check(pumpSearch(search), "literal whole-word search did not finish")) return false;
        if (!check(search.matches().size() == 1 && search.matches().first() == qMakePair(0, 5),
                   "literal whole-word search accepted a partial word")) return false;
        editor.setPlainText(QStringLiteral("error_code"));
        QCoreApplication::processEvents();
        search.request(QStringLiteral("error"), false, true, true, true);
        if (!check(pumpSearch(search), "literal underscore search did not finish")) return false;
        if (!check(search.matches().size() == 1 && search.matches().first() == qMakePair(0, 5),
                   "literal whole-word search changed Qt's underscore semantics")) return false;

        // 终端模式：整篇快照匹配，允许跨段落（段落分隔符按换行处理）
        editor.setPlainText(QStringLiteral("alpha\nbeta\ngamma"));
        QCoreApplication::processEvents();
        DocumentSearch multiLineSearch(&editor);
        multiLineSearch.setMultiLine(true);
        multiLineSearch.request(QStringLiteral("alpha\\nbeta"), true, true, false, true);
        if (!check(pumpSearch(multiLineSearch), "multi-line search did not finish")) return false;
        if (!check(multiLineSearch.matches().size() == 1
                       && multiLineSearch.matches().first() == qMakePair(0, 10),
                   "multi-line search did not match across paragraphs")) return false;
    }

    {
        // ---- 只返回可见范围内的选区，滚动后跟随可见范围 ----
        QPlainTextEdit editor;
        editor.resize(360, 140);
        editor.show();
        QCoreApplication::processEvents();
        QStringList lines;
        for (int i = 0; i < 300; ++i) {
            lines.append(QStringLiteral("needle line %1").arg(i));
        }
        editor.setPlainText(lines.join(QLatin1Char('\n')));
        QCoreApplication::processEvents();
        DocumentSearch search(&editor);
        search.request(QStringLiteral("needle"), false, true, false, true);
        if (!check(pumpSearch(search), "visible-range search did not finish")) return false;
        if (!check(search.matches().size() == 300 && !search.limited(),
                   "visible-range search did not find all lines")) return false;

        const QColor color("#FFFF00");
        const QList<QTextEdit::ExtraSelection> topSelections = search.selections(color);
        if (!check(!topSelections.isEmpty() && topSelections.size() < 300,
                   "search did not limit highlight selections to the visible range")) return false;
        const int topPosition = editor.cursorForPosition(QPoint(0, 0)).position();
        const int bottomPosition = editor.cursorForPosition(
            QPoint(editor.viewport()->width(), editor.viewport()->height())).position();
        bool withinRange = true;
        for (const QTextEdit::ExtraSelection &selection : topSelections) {
            const int start = selection.cursor.selectionStart();
            const int end = selection.cursor.selectionEnd();
            if (start < topPosition - DocumentSearch::VisiblePadding
                || start > bottomPosition + DocumentSearch::VisiblePadding
                || end - start != 6 || selection.format.background().color() != color) {
                withinRange = false;
            }
        }
        if (!check(withinRange, "search returned a highlight selection outside the visible range"))
            return false;

        QScrollBar *bar = editor.verticalScrollBar();
        bar->setValue(bar->maximum());
        QCoreApplication::processEvents();
        const QList<QTextEdit::ExtraSelection> bottomSelections = search.selections(color);
        bool hasLast = false;
        for (const QTextEdit::ExtraSelection &selection : bottomSelections) {
            if (selection.cursor.selectionStart() == search.matches().last().first) {
                hasLast = true;
            }
        }
        if (!check(hasLast, "scrolling did not move search highlights to the visible range")) return false;
    }

    {
        // ---- 关键字高亮：仅普通正文、跨 ANSI 片段、不覆盖时间戳/ANSI ----
        QPlainTextEdit editor;
        editor.resize(480, 200);
        editor.show();
        QCoreApplication::processEvents();
        KeywordHighlighter highlighter(&editor);
        {
            const QString stamp = QStringLiteral("[12:00:00] ");
            QTextCharFormat timestampFormat; // 未标记 RxText 种类：不参与关键字匹配
            QTextCharFormat ansiFormat;
            RxText::markBody(&ansiFormat, RxText::Ansi);
            ansiFormat.setForeground(QColor("#C50F1F"));
            QTextCharFormat plainFormat;
            RxText::markBody(&plainFormat, RxText::Plain);
            QTextCursor cursor(editor.document());
            cursor.insertText(stamp, timestampFormat);
            cursor.insertText(QStringLiteral("er"), ansiFormat);
            cursor.insertText(QStringLiteral("ror tail"), plainFormat);
            QCoreApplication::processEvents();
            highlighter.setRules(QJsonArray{
                keywordGroup("#123456", QStringList{QStringLiteral("error"),
                                                    QStringLiteral("tail"),
                                                    QStringLiteral("12")},
                             false, true),
                keywordGroup("#FF0000", QStringList{QStringLiteral("er")}, false, false)});
            QCoreApplication::processEvents();
            const int stampLength = int(stamp.size());
            const QVector<QTextLayout::FormatRange> formats =
                editor.document()->firstBlock().layout()->formats();
            bool spansOk = formats.size() == 2
                && formats.at(0).start == stampLength + 2 && formats.at(0).length == 3
                && formats.at(0).format.foreground().color() == QColor("#123456")
                && formats.at(1).start == stampLength + 6 && formats.at(1).length == 4
                && formats.at(1).format.foreground().color() == QColor("#123456");
            if (!check(spansOk, "keyword highlight crossed ANSI or covered timestamp fragments"))
                return false;
            QTextCursor checkCursor(editor.document());
            checkCursor.setPosition(0);
            checkCursor.setPosition(1, QTextCursor::KeepAnchor);
            const QTextCharFormat timestampChecked = checkCursor.charFormat();
            checkCursor.setPosition(stampLength);
            checkCursor.setPosition(stampLength + 1, QTextCursor::KeepAnchor);
            const QTextCharFormat ansiChecked = checkCursor.charFormat();
            checkCursor.setPosition(stampLength + 2);
            checkCursor.setPosition(stampLength + 3, QTextCursor::KeepAnchor);
            const QTextCharFormat plainChecked = checkCursor.charFormat();
            if (!check(!timestampChecked.property(RxText::KindProperty).isValid()
                           && ansiChecked.property(RxText::KindProperty).toInt() == RxText::Ansi
                           && ansiChecked.foreground().color() == QColor("#C50F1F")
                           && plainChecked.property(RxText::KindProperty).toInt() == RxText::Plain,
                       "keyword highlight modified document character formats")) return false;
        }

        const auto setBody = [&editor](const QString &text) {
            editor.clear();
            QTextCursor cursor(editor.document());
            QTextCharFormat format;
            RxText::markBody(&format, RxText::Plain);
            cursor.insertText(text, format);
            QCoreApplication::processEvents();
        };
        const auto layoutFormats = [&editor]() {
            return editor.document()->firstBlock().layout()->formats();
        };

        // 大小写不敏感：K/Kelvin、S/long-s 与 ASCII 字母等价；最终仍由 Qt 正则决定
        setBody(QStringLiteral("K\u212A k"));
        highlighter.setRules(QJsonArray{
            keywordGroup("#112233", QStringList{QStringLiteral("k")}, false, false)});
        QCoreApplication::processEvents();
        {
            const auto formats = layoutFormats();
            if (!check(formats.size() == 3 && formats.at(0).start == 0
                           && formats.at(1).start == 1 && formats.at(2).start == 3
                           && formats.at(0).length == 1 && formats.at(1).length == 1
                           && formats.at(2).length == 1,
                       "case-insensitive keyword missed K/Kelvin or plain k")) return false;
        }
        setBody(QStringLiteral("s\u017F"));
        highlighter.setRules(QJsonArray{
            keywordGroup("#112233", QStringList{QStringLiteral("S")}, false, false)});
        QCoreApplication::processEvents();
        {
            const auto formats = layoutFormats();
            if (!check(formats.size() == 2 && formats.at(0).start == 0
                           && formats.at(1).start == 1,
                       "case-insensitive keyword missed ASCII S or long s")) return false;
        }
        setBody(QStringLiteral("\u0130\u0131 i"));
        highlighter.setRules(QJsonArray{
            keywordGroup("#112233", QStringList{QStringLiteral("i")}, false, false)});
        QCoreApplication::processEvents();
        {
            const auto formats = layoutFormats();
            // Qt/PCRE2 不把 İ/ı 等价于 i：预筛只是放宽候选，不能制造误报
            if (!check(formats.size() == 1 && formats.first().start == 3
                           && formats.first().length == 1,
                       "keyword prefilter did not preserve Qt Unicode case semantics")) return false;
        }
        setBody(QStringLiteral("caf\u00E9 \u00E4\u00F6"));
        highlighter.setRules(QJsonArray{
            keywordGroup("#445566", QStringList{QStringLiteral("CAF\u00C9"),
                                                QStringLiteral("\u00C4\u00D6")},
                         false, false)});
        QCoreApplication::processEvents();
        {
            const auto formats = layoutFormats();
            if (!check(formats.size() == 2 && formats.at(0).start == 0
                           && formats.at(0).length == 4 && formats.at(1).start == 5
                           && formats.at(1).length == 2,
                       "case-insensitive keyword missed non-ASCII literals")) return false;
        }
        setBody(QStringLiteral("\u212A K"));
        highlighter.setRules(QJsonArray{
            keywordGroup("#778899", QStringList{QStringLiteral("K")}, true, false)});
        QCoreApplication::processEvents();
        {
            const auto formats = layoutFormats();
            if (!check(formats.size() == 1 && formats.first().start == 2
                           && formats.first().length == 1,
                       "case-sensitive keyword matched a folded variant")) return false;
        }

        // 整词：下划线算词字符（对齐 python keyword_pattern 的 \w）；Unicode 字母同理
        setBody(QStringLiteral("error error_code xerror error2 \u9519\u8BEFerror\u9519\u8BEF"));
        highlighter.setRules(QJsonArray{
            keywordGroup("#AABBCC", QStringList{QStringLiteral("error")}, true, true)});
        QCoreApplication::processEvents();
        {
            const auto formats = layoutFormats();
            if (!check(formats.size() == 1 && formats.first().start == 0
                           && formats.first().length == 5,
                       "whole-word keyword matched next to underscore/digit/letter")) return false;
        }
        setBody(QStringLiteral("\u00E9error\u00E9 ERROR"));
        highlighter.setRules(QJsonArray{
            keywordGroup("#AABBCC", QStringList{QStringLiteral("error")}, false, true)});
        QCoreApplication::processEvents();
        {
            const auto formats = layoutFormats();
            if (!check(formats.size() == 1 && formats.first().start == 8
                           && formats.first().length == 5,
                       "whole-word keyword matched adjacent to a non-ASCII letter")) return false;
        }

        // 同起点时长匹配优先，其次靠前的分组优先
        setBody(QStringLiteral("error"));
        highlighter.setRules(QJsonArray{
            keywordGroup("#111111", QStringList{QStringLiteral("err"), QStringLiteral("error")},
                         true, false),
            keywordGroup("#222222", QStringList{QStringLiteral("error")}, true, false)});
        QCoreApplication::processEvents();
        {
            const auto formats = layoutFormats();
            if (!check(formats.size() == 1 && formats.first().start == 0
                           && formats.first().length == 5
                           && formats.first().format.foreground().color() == QColor("#111111"),
                       "keyword priority (longest/earliest group) was not preserved")) return false;
        }

        // 缓存键包含片段种类：同一文本从普通正文改成 ANSI 后不能复用旧命中
        setBody(QStringLiteral("error"));
        const QJsonArray cacheRules{
            keywordGroup("#ABCDEF", QStringList{QStringLiteral("error")}, true, false)};
        highlighter.setRules(cacheRules);
        QCoreApplication::processEvents();
        if (!check(layoutFormats().size() == 1, "keyword highlight baseline failed")) return false;
        {
            QTextCursor cursor(editor.document());
            cursor.setPosition(0);
            cursor.setPosition(5, QTextCursor::KeepAnchor);
            QTextCharFormat ansiFormat;
            RxText::markBody(&ansiFormat, RxText::Ansi);
            ansiFormat.setForeground(QColor("#C50F1F"));
            cursor.mergeCharFormat(ansiFormat);
        }
        highlighter.refresh();
        QCoreApplication::processEvents();
        if (!check(layoutFormats().isEmpty(),
                   "keyword cache reused a span after the fragment kind changed")) return false;
        const quint64 unchangedPaints = highlighter.paintCount();
        highlighter.setRules(cacheRules);
        if (!check(highlighter.paintCount() == unchangedPaints,
                   "unchanged keyword rules triggered a repaint")) return false;
    }

    {
        // ---- 只着色可见块；屏外追加不打断；滚动/可见处插入后更新 ----
        QPlainTextEdit editor;
        editor.resize(360, 140);
        editor.show();
        QCoreApplication::processEvents();
        KeywordHighlighter highlighter(&editor);
        QTextCharFormat plainFormat;
        RxText::markBody(&plainFormat, RxText::Plain);
        QTextCursor cursor(editor.document());
        for (int i = 0; i < 200; ++i) {
            if (i > 0) {
                cursor.insertBlock();
            }
            cursor.insertText(QStringLiteral("error line %1").arg(i), plainFormat);
        }
        QCoreApplication::processEvents();
        highlighter.setRules(QJsonArray{
            keywordGroup("#0A0B0C", QStringList{QStringLiteral("error")}, false, false)});
        QCoreApplication::processEvents();
        QTextDocument *document = editor.document();
        if (!check(editor.verticalScrollBar()->maximum() > 0
                       && !document->firstBlock().layout()->formats().isEmpty()
                       && document->lastBlock().layout()->formats().isEmpty(),
                   "keyword highlight did not paint only the visible blocks")) return false;
        editor.verticalScrollBar()->setValue(0);
        QCoreApplication::processEvents();
        const quint64 paintsBeforeAppend = highlighter.paintCount();

        // 追加到已着色块之后（带 beginAppend/endAppend）：不应触发重着色
        const int appendStart = document->characterCount() - 1;
        highlighter.beginAppend(appendStart);
        highlighter.beginAppend(appendStart);
        {
            QTextCursor appendCursor(document);
            appendCursor.movePosition(QTextCursor::End);
            appendCursor.insertBlock();
            appendCursor.insertText(QStringLiteral("error appended"), plainFormat);
        }
        highlighter.endAppend();
        highlighter.endAppend();
        QCoreApplication::processEvents();
        if (!check(highlighter.paintCount() == paintsBeforeAppend
                       && document->lastBlock().layout()->formats().isEmpty(),
                   "appending beyond painted blocks interrupted keyword painting")) return false;

        // 滚动到末尾：新块进入可见范围，应被着色；离开范围的旧块格式应清除
        editor.verticalScrollBar()->setValue(editor.verticalScrollBar()->maximum());
        QCoreApplication::processEvents();
        if (!check(highlighter.paintCount() > paintsBeforeAppend
                       && !document->lastBlock().layout()->formats().isEmpty()
                       && document->firstBlock().layout()->formats().isEmpty(),
                   "keyword highlight did not follow the visible range after scrolling")) return false;

        // 在可见块内插入文本（不是追加到已着色范围之后）应刷新命中
        const int visibleBlockPosition =
            editor.cursorForPosition(QPoint(0, 0)).block().position();
        {
            QTextCursor insertCursor(document);
            insertCursor.setPosition(visibleBlockPosition);
            insertCursor.insertText(QStringLiteral("error "), plainFormat);
        }
        QCoreApplication::processEvents();
        {
            const QTextBlock block = document->findBlock(visibleBlockPosition);
            const auto formats = block.layout()->formats();
            if (!check(formats.size() == 2 && formats.at(0).start == 0
                           && formats.at(1).start == 6
                           && formats.at(0).length == 5 && formats.at(1).length == 5,
                       "keyword highlight did not refresh after a visible-range insertion"))
                return false;
        }
    }

    qInfo() << "search/highlight regression tests passed";
    return true;
}

} // namespace

int main(int argc, char *argv[])
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication application(argc, argv);
    {
        QTemporaryDir directory;
        if (!check(directory.isValid(), "cannot create log test directory")) {
            return 1;
        }
        const QString path = directory.filePath("receive.log");
        AsyncLogWriter writer(path);
        writer.start();
        QByteArray expected;
        for (int index = 0; index < 1000; ++index) {
            const QByteArray line = QStringLiteral("中文😀 %1\r\n").arg(index).toUtf8();
            expected.append(line);
            if (!check(writer.write(line), "async log rejected a small write")) {
                writer.closeAndWait();
                return 1;
            }
        }
        if (!check(writer.closeAndWait() && writer.errorMessage().isEmpty(),
                   "async log did not drain before closing")) {
            return 1;
        }
        QFile saved(path);
        if (!check(saved.open(QIODevice::ReadOnly) && saved.readAll() == expected,
                   "async log changed UTF-8/CRLF bytes or lost queued data")) {
            return 1;
        }
        AsyncLogWriter overflow(directory.filePath("overflow.log"));
        if (!check(!overflow.write(QByteArray(AsyncLogWriter::MaxPendingBytes + 1, 'x'))
                       && !overflow.errorMessage().isEmpty(),
                   "async log queue overflow was not bounded and reported")) {
            return 1;
        }
        AsyncLogWriter invalid(path + "\\not-a-directory.log");
        invalid.start();
        if (!check(invalid.wait(5000) && !invalid.errorMessage().isEmpty(),
                   "async log did not report an invalid destination")) {
            return 1;
        }
    }
    bool valid = false;
    const QByteArray evenHex = EncodingUtils::parseHex("01 ab FF", &valid);
    if (!check(valid && evenHex == QByteArray::fromHex("01abff"), "even HEX parsing failed")) {
        return 1;
    }

    const QByteArray oddHex = EncodingUtils::parseHex("ABC", &valid);
    if (!check(valid && oddHex == QByteArray::fromHex("ab0c"), "odd HEX normalization failed")) {
        return 1;
    }

    EncodingUtils::parseHex("01-GG", &valid);
    if (!check(!valid, "invalid HEX was accepted")) {
        return 1;
    }

    const QString utf8Text = QStringLiteral("Quectel 串口");
    if (!check(EncodingUtils::decode(EncodingUtils::encode(utf8Text, "UTF-8"), "UTF-8") == utf8Text,
               "UTF-8 round trip failed")) {
        return 1;
    }

    const QString gbkText = QStringLiteral("串口测试");
    if (!check(EncodingUtils::decode(EncodingUtils::encode(gbkText, "GBK"), "GBK") == gbkText,
               "GBK round trip failed")) {
        return 1;
    }

    if (!check(EncodingUtils::normalizeLineEndings("a\nb\r\nc\r", "\r\n") == "a\r\nb\r\nc\r\n",
               "line ending normalization failed")) {
        return 1;
    }

    if (!check(XmodemSession::crc16ForTest("123456789") == 0x31C3,
               "XMODEM CRC16 validation failed")) {
        return 1;
    }

    // 分包保护：尾部不完整的多字节序列要留给下一批
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("abc"), "UTF-8") == 3,
               "ASCII length should be complete")) {
        return 1;
    }
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("\xe4\xb8\xb2"), "UTF-8") == 3,
               "complete UTF-8 length rejected")) {
        return 1;
    }
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("\xe4\xb8"), "UTF-8") == 0,
               "partial 3-byte UTF-8 should keep both bytes")) {
        return 1;
    }
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("a\xe4\xb8\xb2\xe4\xb8"), "UTF-8") == 4,
               "trailing partial UTF-8 after text not detected")) {
        return 1;
    }
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("\xf0\x9f\x98"), "UTF-8") == 0,
               "partial 4-byte UTF-8 should keep 3 bytes")) {
        return 1;
    }
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("\xb4\xae\x41"), "GBK") == 3,
               "GBK complete pair with ASCII rejected")) {
        return 1;
    }
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("\xb4\xae"), "GBK") == 2,
               "GBK high-valued trail byte was incorrectly retained as a lead byte")) {
        return 1;
    }
    if (!check(EncodingUtils::safeDecodeLength(QByteArray("\xb4\xae\xb4"), "GBK") == 2,
               "trailing GBK lead byte not held back")) {
        return 1;
    }

    // 转义序列分包：只有 ESC / ESC[ 片段算没写完
    if (!check(EncodingUtils::incompleteCsiStart(QByteArray("abc\x1b")) == 3,
               "bare ESC tail not detected")) {
        return 1;
    }
    if (!check(EncodingUtils::incompleteCsiStart(QByteArray("abc\x1b[")) == 3,
               "ESC-bracket tail not detected")) {
        return 1;
    }
    if (!check(EncodingUtils::incompleteCsiStart(QByteArray("abc\x1b[12")) == 3,
               "partial CSI tail not detected")) {
        return 1;
    }
    if (!check(EncodingUtils::incompleteCsiStart(QByteArray("abc\x1b[31m")) == -1,
               "complete CSI reported as partial")) {
        return 1;
    }
    if (!check(EncodingUtils::incompleteCsiStart(QByteArray("abc[12")) == -1,
               "digits without ESC reported as partial")) {
        return 1;
    }

    {
        SerialReceiveQueue queue;
        bool scheduled = false;
        QByteArray expected;
        expected.reserve(10000);
        for (int index = 0; index < 10000; ++index) {
            const QByteArray byte(1, char(index & 0x7f));
            const bool shouldSchedule = queue.enqueue(byte, index, 0.0);
            if (index == 0) {
                scheduled = shouldSchedule;
            } else if (!check(!shouldSchedule,
                              "receive queue scheduled more than one dispatch for a burst")) {
                return 1;
            }
            expected.append(byte);
        }
        if (!check(scheduled, "receive queue did not schedule its first dispatch")) {
            return 1;
        }

        QByteArray received;
        int batchCount = 0;
        SerialReceiveQueue::Batch batch;
        do {
            batch = queue.takeNext();
            received.append(batch.data);
            ++batchCount;
        } while (batch.hasMore);
        if (!check(received == expected && batchCount == 1,
                   "receive queue did not coalesce a small burst in order")) {
            return 1;
        }
    }

    {
        // 到达时刻分段：批次被 64 KiB 切开后，每一批的时间戳仍必须落在「该批最后一个字节」上，
        // 与 python take_chunks 的 prefix_ts 一致，否则后面几批的时间戳会整段偏晚。
        SerialReceiveQueue queue;
        constexpr qsizetype total = SerialReceiveQueue::MaxBatchBytes * 2;        const double secondsPerByte = 0.001; // 1ms/byte，便于按字节数直接核对
        const qint64 endTimestampMs = 1000000;
        if (!check(queue.enqueue(QByteArray(total, 'a'), endTimestampMs, secondsPerByte),
                   "timestamped burst was not enqueued")) {
            return 1;
        }
        const SerialReceiveQueue::Batch first = queue.takeNext();
        const SerialReceiveQueue::Batch second = queue.takeNext();
        const qint64 expectedFirstMs = endTimestampMs
            - qRound64(double(SerialReceiveQueue::MaxBatchBytes) * secondsPerByte * 1000.0);
        if (!check(first.data.size() == SerialReceiveQueue::MaxBatchBytes
                       && first.stamps.size() == 1 && first.stamps.first().offset == 0
                       && first.stamps.first().timestampMs == expectedFirstMs,
                   "split batch did not rebase its arrival timestamp")) {
            return 1;
        }
        if (!check(second.data.size() == SerialReceiveQueue::MaxBatchBytes
                       && second.stamps.size() == 1 && second.stamps.first().offset == 0
                       && second.stamps.first().timestampMs == endTimestampMs,
                   "second batch lost the original arrival timestamp")) {
            return 1;
        }
        if (!check(first.hasMore && !second.hasMore,
                   "timestamped burst reported wrong hasMore flags")) {
            return 1;
        }
    }

    {
        SerialReceiveQueue queue;

        const QByteArray oversized(SerialReceiveQueue::MaxPendingBytes + 512, 'x');
        if (!check(queue.enqueue(oversized, 10000, 0.0),
                   "receive queue did not schedule after the previous burst drained")) {
            return 1;
        }
        QByteArray receivedOversized;
        quint64 droppedBytes = 0;
        SerialReceiveQueue::Batch oversizedBatch;
        do {
            oversizedBatch = queue.takeNext();
            receivedOversized.append(oversizedBatch.data);
            droppedBytes += oversizedBatch.droppedBytes;
        } while (oversizedBatch.hasMore);
        if (!check(receivedOversized == oversized.right(SerialReceiveQueue::MaxPendingBytes)
                       && droppedBytes == 512,
                   "receive queue did not cap memory and report dropped oldest bytes")) {
            return 1;
        }
    }

    {
        TerminalView view;
        view.setDisplayLimit(2 * 1024 * 1024);
        const QString stream(1024 * 1024, QLatin1Char('x'));
        QElapsedTimer timer;
        timer.start();
        view.appendTerminalText(stream);
        const qint64 elapsedMs = timer.elapsed();
        if (!check(view.toPlainText() == stream,
                   "terminal batch insert changed a large plain-text stream")) {
            return 1;
        }
        if (!check(elapsedMs < 5000,
                   "terminal batch insert took more than 5 seconds for 1 Mi-character input")) {
            return 1;
        }
        qInfo() << "terminal 1 Mi-character batch:" << elapsedMs << "ms";

        view.resetTerminal();
        view.appendTerminalText(QStringLiteral("prompt> \x1b[31"));
        view.appendTerminalText(QStringLiteral("mERROR\x1b[0m error\r\n"));
        if (!check(view.toPlainText() == QStringLiteral("prompt> ERROR error\n"),
                   "terminal batching changed split ANSI/CRLF handling")) {
            return 1;
        }
        view.setKeywordGroups(QJsonArray{QJsonObject{
            {"enabled", true}, {"case_sensitive", false}, {"whole_word", true},
            {"color", "#123456"}, {"texts", QJsonArray{"error"}}
        }});
        // 语义：带 ANSI 颜色的片段保留设备颜色，只有未着色的正文才叠加关键字颜色。
        bool ansiKeptColor = false;
        bool keywordColored = false;
        for (const auto &range : view.document()->firstBlock().layout()->formats()) {
            if (range.start == 8 && range.length == 5
                && range.format.foreground().color() == QColor("#C50F1F")) {
                ansiKeptColor = true;
            }
            if (range.start == 14 && range.length == 5
                && range.format.foreground().color() == QColor("#123456")) {
                keywordColored = true;
            }
        }
        {
            // 设备颜色是字符级格式；关键字着色是 layout 级叠加格式，两者分开校验
            QTextCursor cursor(view.document());
            cursor.setPosition(8);
            cursor.setPosition(13, QTextCursor::KeepAnchor);
            ansiKeptColor =
                cursor.charFormat().foreground().color() == QColor("#C50F1F");
        }
        if (!check(ansiKeptColor && keywordColored && view.extraSelections().isEmpty(),
                   "ansi segment should keep device color while plain text gets keyword color")) {
            return 1;
        }

        view.resetTerminal();
        view.setDisplayLimit(128);
        view.appendTerminalText(QString(256, QLatin1Char('y')));
        if (!check(view.toPlainText() == QString(128, QLatin1Char('y')),
                   "terminal display did not enforce its configured size limit")) {
            return 1;
        }

        view.resetTerminal();
        view.setDisplayLimit(64 * 1024);
        view.resize(480, 180);
        view.show();
        QApplication::processEvents();
        QString initialLines;
        for (int index = 0; index < 100; ++index) {
            initialLines += QStringLiteral("line-%1\r\n").arg(index, 3, 10, QLatin1Char('0'));
        }
        view.setFollowOutput(true);
        view.appendTerminalText(initialLines);
        QApplication::processEvents();
        QScrollBar *scrollBar = view.verticalScrollBar();
        scrollBar->setValue(qMin(20, scrollBar->maximum()));
        QApplication::processEvents();
        const QString anchorLine = view.cursorForPosition(QPoint(1, 1)).block().text();
        const int savedScrollValue = scrollBar->value();
        view.setFollowOutput(false);
        QString newLines;
        for (int index = 100; index < 120; ++index) {
            newLines += QStringLiteral("line-%1\r\n").arg(index, 3, 10, QLatin1Char('0'));
        }
        view.appendTerminalText(newLines);
        QApplication::processEvents();
        const QString restoredAnchorLine = view.cursorForPosition(QPoint(1, 1)).block().text();
        if (!check(restoredAnchorLine == anchorLine
                       && qAbs(scrollBar->value() - savedScrollValue) <= 1,
                   "terminal output followed the bottom while follow mode was disabled")) {
            return 1;
        }

        view.resetTerminal();
        view.setMaximumBlockCount(50);
        QString cappedInitialLines;
        for (int index = 0; index < 40; ++index) {
            cappedInitialLines += QStringLiteral("row-%1\r\n").arg(index, 2, 10, QLatin1Char('0'));
        }
        view.setFollowOutput(true);
        view.appendTerminalText(cappedInitialLines);
        QApplication::processEvents();
        scrollBar->setValue(scrollBar->maximum());
        QApplication::processEvents();
        const QString cappedAnchorLine = view.cursorForPosition(QPoint(1, 1)).block().text();
        const int cappedSavedScroll = scrollBar->value();
        const int blocksBeforeAppend = view.blockCount();
        view.setFollowOutput(false);
        QString cappedNewLines;
        for (int index = 40; index < 60; ++index) {
            cappedNewLines += QStringLiteral("row-%1\r\n").arg(index, 2, 10, QLatin1Char('0'));
        }
        view.appendTerminalText(cappedNewLines);
        QApplication::processEvents();
        const int expectedDroppedBlocks = qMax(0, blocksBeforeAppend + 20 - view.blockCount());
        if (!check(view.cursorForPosition(QPoint(1, 1)).block().text() == cappedAnchorLine
                       && scrollBar->value()
                           == qMax(0, cappedSavedScroll - expectedDroppedBlocks),
                   "terminal manual scroll followed output after maximum block trimming")) {
            return 1;
        }
        view.close();
    }

    {
        SerialController serial;
        if (!check(!serial.setBaudRate(4000000),
                   "baud-rate change should fail while the serial port is closed")) {
            return 1;
        }
    }

    // ---- Easycom V1.1 接收导出 / 发送历史 / 撤销栈 / 双击保护回归 ----
    {
        QString raw = QStringLiteral("a");
        raw.append(QChar(0x2029));
        raw.append(QLatin1Char('b'));
        raw.append(QChar(0x2028));
        raw.append(QLatin1Char('c'));
        raw.append(QChar(0x00A0));
        raw.append(QLatin1Char('d'));
        raw.append(QChar(0xFDD0));
        raw.append(QLatin1Char('e'));
        raw.append(QChar(0xFDD1));
        if (!check(ReceiveTextExport::plainTextFromRaw(raw) == QStringLiteral("a\nb\nc d\ne\n"),
                   "raw Qt text was not restored like toPlainText/export")) {
            return 1;
        }
        const QDateTime fixed(QDate(2026, 12, 30), QTime(15, 4, 5));
        if (!check(ReceiveTextExport::suggestedFileName(
                           QStringLiteral("COM3"), QStringLiteral("dev/note"), fixed)
                       == QStringLiteral("COM3_dev_note_20261230150405.txt"),
                   "export default filename did not follow port_note_timestamp")) {
            return 1;
        }
        if (!check(ReceiveTextExport::suggestedFileName(QString(), QString(), fixed)
                       == QStringLiteral("COM_20261230150405.txt"),
                   "export default filename did not fall back to COM")) {
            return 1;
        }
    }
    {
        QTemporaryDir directory;
        if (!check(directory.isValid(), "cannot create export test directory")) {
            return 1;
        }
        const QString target = directory.filePath(QStringLiteral("snapshot.txt"));
        ReceiveTextExporter exporter;
        QVector<int> busyEvents;
        bool finishedCalled = false;
        QString finishedError = QStringLiteral("sentinel");
        exporter.setBusyHandler([&busyEvents](bool busy) { busyEvents.append(busy ? 1 : 0); });
        exporter.setFinishedHandler([&](const QString &error) {
            finishedCalled = true;
            finishedError = error;
        });
        QString snapshot = QStringLiteral("第一行\n第二行");
        if (!check(exporter.start(snapshot, target), "export did not start")) {
            return 1;
        }
        if (!check(exporter.isBusy(), "export did not report busy while writing")) {
            return 1;
        }
        snapshot = QStringLiteral("mutated after snapshot");
        exporter.waitForFinished();
        if (!check(!exporter.isBusy(), "export stayed busy after waitForFinished")) {
            return 1;
        }
        if (!check(finishedCalled && finishedError.isEmpty(),
                   "successful export reported an error")) {
            return 1;
        }
        if (!check(busyEvents.size() == 2 && busyEvents.at(0) == 1 && busyEvents.at(1) == 0,
                   "export busy handler did not toggle around background write")) {
            return 1;
        }
        QFile saved(target);
        const QByteArray expected =
            ReceiveTextExport::toExportBytes(QStringLiteral("第一行\n第二行"));
        if (!check(saved.open(QIODevice::ReadOnly) && saved.readAll() == expected,
                   "export did not write the pre-dialog snapshot with platform newlines")) {
            return 1;
        }
        finishedCalled = false;
        finishedError.clear();
        if (!check(exporter.start(QStringLiteral("data"),
                                  directory.filePath(QStringLiteral("missing/sub/file.txt"))),
                   "failing export did not start")) {
            return 1;
        }
        exporter.waitForFinished();
        if (!check(finishedCalled && !finishedError.isEmpty() && !exporter.isBusy(),
                   "export failure was not reported with an error message")) {
            return 1;
        }
    }
    {
        // 历史索引状态机：↑ 向旧、↓ 向新或草稿；首项等于草稿时只占一步。
        if (!check(HistoryNavigation::nextIndex(2, -1, 1, false) == 0,
                   "history up did not select newest")) {
            return 1;
        }
        if (!check(HistoryNavigation::nextIndex(2, -1, 1, true) == 1,
                   "history did not skip duplicate draft/first entry")) {
            return 1;
        }
        if (!check(HistoryNavigation::nextIndex(1, -1, 1, true) == -1,
                   "single duplicate history entry should stay on draft")) {
            return 1;
        }
        if (!check(HistoryNavigation::nextIndex(2, 1, 1, false) == 1,
                   "history up went past oldest entry")) {
            return 1;
        }
        if (!check(HistoryNavigation::nextIndex(2, 0, -1, false) == -1,
                   "history down did not return to draft")) {
            return 1;
        }
        if (!check(HistoryNavigation::nextIndex(0, -1, 1, false) == -1,
                   "empty history produced an index")) {
            return 1;
        }

        QJsonArray history;
        const QJsonObject older{{QStringLiteral("text"), QStringLiteral("older")},
                                {QStringLiteral("hex"), false},
                                {QStringLiteral("crlf"), true}};
        const QJsonObject newer{{QStringLiteral("text"), QStringLiteral("newer")},
                                {QStringLiteral("hex"), true},
                                {QStringLiteral("crlf"), false}};
        history.append(older);
        history.append(newer);
        SendHistoryNavigator navigator;
        navigator.setHistory(&history);
        const QJsonObject draft{{QStringLiteral("text"), QStringLiteral("my draft")},
                                {QStringLiteral("hex"), false},
                                {QStringLiteral("crlf"), false}};
        QJsonObject applied;
        if (!check(navigator.active() && navigator.navigate(1, draft, &applied)
                       && applied == older,
                   "send history up did not restore newest entry")) {
            return 1;
        }
        if (!check(navigator.navigate(1, draft, &applied) && applied == newer,
                   "send history up did not restore older entry")) {
            return 1;
        }
        if (!check(!navigator.navigate(1, draft, &applied) && navigator.index() == 1,
                   "send history up did not stop at oldest entry")) {
            return 1;
        }
        if (!check(navigator.navigate(-1, draft, &applied) && applied == older,
                   "send history down did not move to newer entry")) {
            return 1;
        }
        if (!check(navigator.navigate(-1, draft, &applied) && applied == draft,
                   "send history down did not restore draft with HEX/CRLF")) {
            return 1;
        }
        if (!check(!navigator.navigate(-1, draft, &applied) && navigator.index() == -1,
                   "send history down did not stop at draft")) {
            return 1;
        }

        QJsonArray duplicateFirst;
        duplicateFirst.append(draft);
        duplicateFirst.append(newer);
        SendHistoryNavigator duplicateNavigator;
        duplicateNavigator.setHistory(&duplicateFirst);
        if (!check(duplicateNavigator.navigate(1, draft, &applied) && applied == newer,
                   "duplicate draft/first send history entry was not collapsed")) {
            return 1;
        }

        navigator.reset();
        history = QJsonArray();
        if (!check(!navigator.navigate(-1, draft, &applied) && navigator.index() == -1,
                   "reverse navigation after clearing history wrote back the old draft")) {
            return 1;
        }
        if (!check(!navigator.active(), "cleared and reset history navigator remained active")) {
            return 1;
        }
    }
    {
        // 发送输入框方向键边界：多行中间行优先光标移动，单行/首末行才交给历史回调。
        SendInputEdit editor;
        int historyCalls = 0;
        bool lastHistoryUp = false;
        editor.setHistoryHandler([&](bool up) {
            ++historyCalls;
            lastHistoryUp = up;
            return true;
        });
        editor.setPlainText(QStringLiteral("only line"));
        QKeyEvent singleUp(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
        QApplication::sendEvent(&editor, &singleUp);
        if (!check(historyCalls == 1 && lastHistoryUp && singleUp.isAccepted()
                       && editor.toPlainText() == QStringLiteral("only line"),
                   "single-line up did not switch history")) {
            return 1;
        }
        QKeyEvent singleDown(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
        QApplication::sendEvent(&editor, &singleDown);
        if (!check(historyCalls == 2 && !lastHistoryUp && singleDown.isAccepted(),
                   "single-line down did not switch history")) {
            return 1;
        }

        editor.setPlainText(QStringLiteral("first\nsecond\nthird"));
        QTextCursor cursor = editor.textCursor();
        cursor.setPosition(editor.document()->findBlockByNumber(1).position());
        editor.setTextCursor(cursor);
        historyCalls = 0;
        QKeyEvent middleUp(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
        QApplication::sendEvent(&editor, &middleUp);
        if (!check(historyCalls == 0 && editor.textCursor().blockNumber() == 0,
                   "multi-line up in the middle did not move the cursor first")) {
            return 1;
        }
        cursor = editor.textCursor();
        cursor.setPosition(editor.document()->findBlockByNumber(1).position());
        editor.setTextCursor(cursor);
        QKeyEvent middleDown(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
        QApplication::sendEvent(&editor, &middleDown);
        if (!check(historyCalls == 0 && editor.textCursor().blockNumber() == 2,
                   "multi-line down in the middle did not move the cursor first")) {
            return 1;
        }
        QKeyEvent lastDown(QEvent::KeyPress, Qt::Key_Down, Qt::NoModifier);
        QApplication::sendEvent(&editor, &lastDown);
        if (!check(historyCalls == 1 && !lastHistoryUp
                       && editor.textCursor().blockNumber() == 2,
                   "last-line down did not hand over to history")) {
            return 1;
        }
        cursor = editor.textCursor();
        cursor.movePosition(QTextCursor::Start);
        editor.setTextCursor(cursor);
        QKeyEvent firstUp(QEvent::KeyPress, Qt::Key_Up, Qt::NoModifier);
        QApplication::sendEvent(&editor, &firstUp);
        if (!check(historyCalls == 2 && lastHistoryUp,
                   "first-line up did not hand over to history")) {
            return 1;
        }
    }
    {
        // 程序性替换保留撤销栈：发送文本框与检索单行框都不能把撤销历史清掉。
        SendInputEdit editor;
        editor.setPlainText(QStringLiteral("draft"));
        QTextCursor undoBaselineCursor = editor.textCursor();
        undoBaselineCursor.movePosition(QTextCursor::End);
        editor.setTextCursor(undoBaselineCursor);
        editor.insertPlainText(QStringLiteral(" typed"));
        if (!check(editor.document()->isUndoAvailable(),
                   "cannot create send undo baseline")) {
            return 1;
        }
        replacePlainTextPreservingUndo(&editor, QStringLiteral("history entry"));
        if (!check(editor.toPlainText() == QStringLiteral("history entry")
                       && editor.document()->isUndoAvailable(),
                   "send history replacement cleared the undo stack")) {
            return 1;
        }
        editor.undo();
        if (!check(editor.toPlainText() == QStringLiteral("draft typed"),
                   "send undo did not restore pre-navigation text")) {
            return 1;
        }

        QLineEdit searchEdit;
        searchEdit.setText(QStringLiteral("draft"));
        searchEdit.setCursorPosition(searchEdit.text().size());
        searchEdit.insert(QStringLiteral(" typed"));
        if (!check(searchEdit.isUndoAvailable(), "cannot create search undo baseline")) {
            return 1;
        }
        replaceLineEditTextPreservingUndo(&searchEdit, QStringLiteral("history entry"));
        if (!check(searchEdit.text() == QStringLiteral("history entry")
                       && searchEdit.isUndoAvailable(),
                   "search history replacement cleared the undo stack")) {
            return 1;
        }
        searchEdit.undo();
        if (!check(searchEdit.text() == QStringLiteral("draft typed"),
                   "search undo did not restore pre-navigation text")) {
            return 1;
        }
    }
    {
        // 清空历史按钮只响应鼠标左键双击，单击/程序化 click 不触发。
        DoubleClickButton button;
        int actions = 0;
        button.setDoubleClickHandler([&actions]() { ++actions; });
        const QPointF local(1, 1);
        QMouseEvent press(QEvent::MouseButtonPress, local, local, Qt::LeftButton,
                          Qt::LeftButton, Qt::NoModifier);
        QMouseEvent release(QEvent::MouseButtonRelease, local, local, Qt::LeftButton,
                            Qt::NoButton, Qt::NoModifier);
        QMouseEvent doubleClick(QEvent::MouseButtonDblClick, local, local, Qt::LeftButton,
                                Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(&button, &press);
        QApplication::sendEvent(&button, &release);
        button.click();
        if (!check(actions == 0, "single/programmatic click triggered destructive history clear")) {
            return 1;
        }
        QApplication::sendEvent(&button, &press);
        QApplication::sendEvent(&button, &release);
        QApplication::sendEvent(&button, &doubleClick);
        QApplication::sendEvent(&button, &release);
        if (!check(actions == 1, "left double click did not trigger history clear once")) {
            return 1;
        }
        QApplication::sendEvent(&button, &doubleClick);
        if (!check(actions == 1,
                   "double click without a fresh first press triggered history clear")) {
            return 1;
        }
    }
    {
        // r.b 文本转储解析：命令回显/提示符忽略，地址连续才写入；损坏/缺行必须报错。
        if (!check(flashJamCrc32(QByteArray("123456789")) == 0x340BC6D9u,
                   "JAMCRC implementation failed standard check vector")) {
            return 1;
        }
        FlashDumpParser parser(0x08000000u, 32);
        if (!check(parser.parseLine(QByteArray("r.b 8000000 4194304")).kind
                       == FlashDumpParser::Kind::Ignored,
                   "flash parser accepted command echo")) {
            return 1;
        }
        if (!check(parser.parseLine(QByteArray("\x1b[32mBoot > \x1b[0m")).kind
                       == FlashDumpParser::Kind::Ignored,
                   "flash parser accepted ANSI prompt")) {
            return 1;
        }
        FlashDumpParser glued(0x08000000u, 16);
        if (!check(glued.parseLine(QByteArray(
                           "r.b 8000000 4194304 08000000: 00 11 22 33 44 55 66 77 88 99 AA BB CC DD EE FF")).kind
                       == FlashDumpParser::Kind::Data
                       && glued.complete(),
                   "flash parser missed first line glued to command echo")) {
            return 1;
        }
        FlashDumpParser bootPromptGlued(0x08000000u, 16);
        if (!check(bootPromptGlued.parseLine(QByteArray(
                           "Boot >08000000: 00 00 17 00 55 07 00 08 D1 07 00 08 D3 07 00 08")).kind
                       == FlashDumpParser::Kind::Data
                       && bootPromptGlued.complete(),
                   "flash parser missed first line glued directly to Boot > prompt")) {
            return 1;
        }
        const auto first = parser.parseLine(
            QByteArray("08000000: 00 11 22 33 44 55 66 77 88 99 AA BB CC DD EE FF"));
        const auto second = parser.parseLine(
            QByteArray("08000010: 10 20 30 40 50 60 70 80 90 A0 B0 C0 D0 E0 F0 00"));
        if (!check(first.kind == FlashDumpParser::Kind::Data && first.data.size() == 16
                       && second.kind == FlashDumpParser::Kind::Data && second.data.size() == 16
                       && parser.complete() && parser.receivedBytes() == 32
                       && first.data.at(0) == '\0' && first.data.at(2) == '\x22'
                       && second.data.at(15) == '\0',
                   "flash parser did not decode 4 MiB HEX line format")) {
            return 1;
        }
        // 相同旧地址重复输出不会重复写入。
        if (!check(parser.parseLine(QByteArray("08000000: 00 11 22 33 44 55 66 77 88 99 AA BB CC DD EE FF")).kind
                       == FlashDumpParser::Kind::Ignored,
                   "flash parser duplicated completed data")) {
            return 1;
        }
        FlashDumpParser gap(0x08000000u, 32);
        if (!check(gap.parseLine(QByteArray("08000010: 10 20 30 40 50 60 70 80 90 A0 B0 C0 D0 E0 F0 00")).kind
                       == FlashDumpParser::Kind::Error,
                   "flash parser did not reject missing first line")) {
            return 1;
        }
        FlashDumpParser invalid(0x08000000u, 32);
        if (!check(invalid.parseLine(QByteArray("08000000: 00 11 GG 33 44 55 66 77 88 99 AA BB CC DD EE FF")).kind
                       == FlashDumpParser::Kind::Error,
                   "flash parser did not reject invalid byte token")) {
            return 1;
        }
        FlashDumpParser shortRange(0x08000000u, 4);
        if (!check(shortRange.parseLine(QByteArray("08000000: 00 11 22 33 44 55 66 77")).kind
                       == FlashDumpParser::Kind::Error,
                   "flash parser did not reject data beyond requested range")) {
            return 1;
        }
        FlashDumpParser partial(0x08000000u, 8);
        if (!check(partial.parseLine(QByteArray("08000000: 00 11 22 33")).kind
                       == FlashDumpParser::Kind::Data
                       && partial.parseLine(QByteArray("08000004: 44 55 66 77")).kind
                           == FlashDumpParser::Kind::Data
                       && partial.complete(),
                   "flash parser did not accept shorter contiguous lines")) {
            return 1;
        }
    }
    {
        // 模拟设备完整输出 4 MiB 文本转储：首行粘 Boot >，任意 4093 字节串口分片，
        // 经过与正式导出相同的 FlashDumpFile 解析/写入路径，逐字节核对生成的 bin。
        QTemporaryDir directory;
        if (!check(directory.isValid(), "flash e2e temp directory")) {
            return 1;
        }
        const QString path = directory.filePath(QStringLiteral("flash.bin"));
        constexpr quint32 Start = 0x08000000u;
        constexpr quint64 Length = 4194304ULL;
        FlashDumpFile dump(path, Start, Length);
        QString error;
        if (!check(dump.open(&error), "flash e2e output file open")) {
            return 1;
        }
        QByteArray expected;
        expected.reserve(static_cast<qsizetype>(Length));
        QByteArray text;
        bool feedFailed = false;
        const auto feedPiece = [&](const QByteArray &piece) {
            if (feedFailed) {
                return;
            }
            if (dump.feed(piece, &error) == FlashDumpFile::FeedResult::Error) {
                feedFailed = true;
            }
        };
        for (quint32 offset = 0; offset < Length; offset += 16) {
            QByteArray line;
            if (offset == 0) {
                line.append("Boot >");
            }
            line.append(QByteArray::number(Start + offset, 16).rightJustified(8, '0').toUpper());
            line.append(": ");
            for (int dataIndex = 0; dataIndex < 16; ++dataIndex) {
                const char value = static_cast<char>((offset + dataIndex) * 73 + 19);
                expected.append(value);
                line.append(QByteArray::number(static_cast<unsigned char>(value), 16)
                                .rightJustified(2, '0').toUpper());
                line.append(dataIndex == 15 ? "\r\n" : " ");
            }
            text.append(line);
            while (text.size() >= 4093) {
                feedPiece(text.left(4093));
                text.remove(0, 4093);
            }
        }
        text.append("Boot >\r\n");
        while (!text.isEmpty()) {
            const int take = qMin(4093, text.size());
            feedPiece(text.left(take));
            text.remove(0, take);
        }
        const bool committed = !feedFailed && dump.complete()
            && dump.receivedBytes() == Length && dump.commit(&error);
        if (!check(committed, "flash e2e 4 MiB chunked dump failed")) {
            std::fprintf(stderr, "feedFailed=%d complete=%d received=%llu error=%s\n",
                         int(feedFailed), int(dump.complete()),
                         static_cast<unsigned long long>(dump.receivedBytes()),
                         error.toUtf8().constData());
            return 1;
        }
        QFile result(path);
        if (!check(result.open(QIODevice::ReadOnly) && result.size() == static_cast<qint64>(Length)
                       && result.readAll() == expected
                       && dump.crc32() == flashJamCrc32(expected),
                   "flash e2e 4 MiB bin differs from injected bytes")) {
            return 1;
        }
        // 未收齐/取消时不能覆盖已有文件。
        const QString existing = directory.filePath(QStringLiteral("existing.bin"));
        {
            QFile old(existing);
            if (!check(old.open(QIODevice::WriteOnly) && old.write("keep-me") == 7, "flash cancel fixture")) {
                return 1;
            }
        }
        FlashDumpFile cancelled(existing, Start, Length);
        if (!check(cancelled.open(&error), "flash cancel output open")) {
            return 1;
        }
        cancelled.feed(QByteArray("Boot >08000000: 00 11 22 33\r\n"), &error);
        cancelled.cancel();
        QFile old(existing);
        if (!check(old.open(QIODevice::ReadOnly) && old.readAll() == QByteArray("keep-me"),
                   "cancelled flash export overwrote existing file")) {
            return 1;
        }
    }
    if (!runSearchAndHighlightTests()) {
        return 1;
    }

    qInfo() << "core encoding tests passed";
    return 0;
}
