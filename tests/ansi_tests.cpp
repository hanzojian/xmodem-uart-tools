// 终端模式 ANSI 解析逐项验证：不需要串口硬件，直接驱动 TerminalView。
// 用法: uart-tool-receive-tests.exe --ansi
#include "terminalview.h"

#include <QApplication>
#include <QComboBox>
#include <QPlainTextEdit>
#include <QTextBlock>
#include <QTextCharFormat>
#include <QThread>

#include <functional>

namespace {

int g_pass = 0;
int g_fail = 0;

void checkCase(bool condition, const char *name, const QString &detail = QString())
{
    if (condition) {
        ++g_pass;
        qInfo("[ansi] PASS %s", name);
        return;
    }
    ++g_fail;
    qCritical("[ansi] FAIL %s  %s", name, detail.toUtf8().constData());
}

// 取某个字符的渲染格式（前景色/背景色/粗体）
QTextCharFormat formatAt(TerminalView &view, int position)
{
    // QTextCursor::charFormat() 返回的是光标「前一个字符」的格式，
    // 所以要先把光标放到目标字符之后，再向左选中它。
    QTextCursor cursor(view.document());
    cursor.setPosition(position);
    cursor.setPosition(position + 1, QTextCursor::KeepAnchor);
    return cursor.charFormat();
}

QString textOf(TerminalView &view)
{
    QString text = view.toPlainText();
    text.replace(QChar(0x2029), QLatin1Char('\n')); // Qt 段落分隔符
    return text;
}

void reset(TerminalView &view)
{
    view.resetTerminal();
    view.clear();
    QApplication::processEvents();
}

} // namespace

int runAnsiTests()
{
    TerminalView view;
    view.setTerminalMode(true);
    view.resize(900, 600);
    view.show();
    QApplication::processEvents();

    // 1) 纯文本 + CRLF
    reset(view);
    view.appendTerminalText(QStringLiteral("abc\r\ndef"));
    checkCase(textOf(view) == QStringLiteral("abc\ndef"), "纯文本 + CRLF",
              textOf(view));

    // 2) 裸 \r：回到行首（后续文本插在行首，与 python 版一致）
    reset(view);
    view.appendTerminalText(QStringLiteral("a1\rb"));
    checkCase(textOf(view) == QStringLiteral("ba1"), "裸 CR 回到行首", textOf(view));

    // 3) 退格：只左移，后续字符覆盖
    reset(view);
    view.appendTerminalText(QStringLiteral("abc\bX"));
    checkCase(textOf(view) == QStringLiteral("abXc"), "退格左移后被覆盖", textOf(view));

    // 4) 制表符展开为 4 空格
    reset(view);
    view.appendTerminalText(QStringLiteral("a\tb"));
    checkCase(textOf(view) == QStringLiteral("a    b"), "制表符 4 空格", textOf(view));

    // 5) CSI nC / nD 左右移动
    reset(view);
    view.appendTerminalText(QStringLiteral("abcdef\x1b[2DXY"));
    checkCase(textOf(view) == QStringLiteral("abcdXYef"), "CSI 2D 左移后插入", textOf(view));

    // 6) CSI nA / nB 上下移动
    reset(view);
    view.appendTerminalText(QStringLiteral("top\r\nmid\r\nbot\x1b[2AT"));
    checkCase(textOf(view) == QStringLiteral("topT\nmid\nbot"), "CSI 2A 上移后插入",
              textOf(view));

    // 7) CSI nG 列定位
    reset(view);
    view.appendTerminalText(QStringLiteral("0123456789\x1b[4GX"));
    checkCase(textOf(view) == QStringLiteral("012X3456789"), "CSI 4G 列定位", textOf(view));

    // 8) CSI K 三种模式
    reset(view);
    view.appendTerminalText(QStringLiteral("abcdef\x1b[3D\x1b[K"));
    checkCase(textOf(view) == QStringLiteral("abc"), "CSI K 清到行尾", textOf(view));
    reset(view);
    view.appendTerminalText(QStringLiteral("abcdef\x1b[3D\x1b[1K"));
    checkCase(textOf(view) == QStringLiteral("def"), "CSI 1K 清到行首", textOf(view));
    reset(view);
    view.appendTerminalText(QStringLiteral("line1\r\nabcdef\x1b[3D\x1b[2K"));
    checkCase(textOf(view) == QStringLiteral("line1\n"), "CSI 2K 清整行", textOf(view));

    // 9) CSI J 三种模式
    reset(view);
    view.appendTerminalText(QStringLiteral("one\r\ntwo\r\nthree\x1b[2A\x1b[0J"));
    checkCase(textOf(view) == QStringLiteral("one"), "CSI 0J 清到末尾", textOf(view));
    reset(view);
    view.appendTerminalText(QStringLiteral("one\r\ntwo\r\nthree\x1b[2A\x1b[1J"));
    checkCase(textOf(view) == QStringLiteral("\ntwo\nthree"), "CSI 1J 清到开头（保留空首行）", textOf(view));
    reset(view);
    view.appendTerminalText(QStringLiteral("one\r\ntwo\x1b[2J"));
    checkCase(textOf(view).isEmpty(), "CSI 2J 清屏", textOf(view));

    // 10) CSI s / u 保存恢复光标
    reset(view);
    view.appendTerminalText(QStringLiteral("abcd\x1b[sEF\x1b[uGH"));
    checkCase(textOf(view) == QStringLiteral("abcdGHEF"), "CSI s/u 恢复光标位置（插入语义）", textOf(view));

    // 11) SGR 基本色 + 重置
    reset(view);
    view.appendTerminalText(QStringLiteral("\x1b[31mX\x1b[0mY"));
    const QTextCharFormat red = formatAt(view, 0);
    const QTextCharFormat plain = formatAt(view, 1);
    checkCase(red.foreground().color().name().compare(QStringLiteral("#c50f1f"),
                                                      Qt::CaseInsensitive) == 0,
              "SGR 31 红色前景", red.foreground().color().name());
    checkCase(!plain.hasProperty(QTextFormat::ForegroundBrush), "SGR 0 重置前景",
              plain.foreground().color().name());

    // 12) SGR 亮色 + 背景
    reset(view);
    view.appendTerminalText(QStringLiteral("\x1b[97mAB\x1b[44mCD\x1b[0m"));
    const QTextCharFormat brightAndBg = formatAt(view, 2);
    checkCase(brightAndBg.foreground().color().name().compare(QStringLiteral("#f2f2f2"),
                                                               Qt::CaseInsensitive) == 0,
              "SGR 97 亮白前景", brightAndBg.foreground().color().name());
    checkCase(brightAndBg.background().color().name().compare(QStringLiteral("#0037da"),
                                                              Qt::CaseInsensitive) == 0,
              "SGR 44 蓝色背景", brightAndBg.background().color().name());

    // 13) 256 色
    reset(view);
    view.appendTerminalText(QStringLiteral("\x1b[38;5;196mZ\x1b[0m"));
    const QTextCharFormat c256 = formatAt(view, 0);
    checkCase(c256.foreground().color().red() > 200 && c256.foreground().color().green() < 60,
              "SGR 38;5;196 索引色", c256.foreground().color().name());

    // 14) 真彩色
    reset(view);
    view.appendTerminalText(QStringLiteral("\x1b[38;2;10;200;30mT\x1b[0m"));
    const QTextCharFormat truecolor = formatAt(view, 0);
    checkCase(truecolor.foreground().color().green() > 180
                  && truecolor.foreground().color().red() < 60,
              "SGR 38;2;R;G;B 真彩", truecolor.foreground().color().name());

    // 15) 粗体
    reset(view);
    view.appendTerminalText(QStringLiteral("\x1b[1mB\x1b[22mN"));
    const QTextCharFormat bold = formatAt(view, 0);
    checkCase(bold.fontWeight() >= QFont::Bold, "SGR 1 粗体",
              QString::number(int(bold.fontWeight())));
    checkCase(formatAt(view, 1).fontWeight() == QFont::Normal, "SGR 22 取消粗体");

    // 16) 序列被拆成两批到达（跨 chunk 缓冲）
    reset(view);
    view.appendTerminalText(QStringLiteral("\x1b[3"));
    view.appendTerminalText(QStringLiteral("1mX"));
    checkCase(textOf(view) == QStringLiteral("X"), "跨批 CSI 不残留字符", textOf(view));
    const QTextCharFormat splitRed = formatAt(view, 0);
    checkCase(splitRed.foreground().color().name().compare(QStringLiteral("#c50f1f"),
                                                           Qt::CaseInsensitive) == 0,
              "跨批 CSI 着色生效", splitRed.foreground().color().name());

    // 17) 非 CSI 的 ESC 序列整体丢弃
    reset(view);
    view.appendTerminalText(QStringLiteral("\x1bMabc"));
    checkCase(textOf(view) == QStringLiteral("abc"), "ESC+M 丢弃", textOf(view));

    // 18) 未知 CSI 命令不破坏正文
    reset(view);
    view.appendTerminalText(QStringLiteral("AB\x1b[5X\x1b[12;34YCD"));
    checkCase(textOf(view) == QStringLiteral("ABCD"), "未知 CSI 被跳过", textOf(view));

    qInfo("[ansi] done: pass=%d fail=%d", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
