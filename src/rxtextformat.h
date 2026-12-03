#pragma once

#include <QTextCharFormat>
#include <QTextFormat>

// 对齐 python gui/keyword_highlighter.py：接收正文的「文本种类」标记。
// 只有正文（普通文本 / ANSI 片段）参与关键字着色，时间戳、发送回显和系统消息不参与。
namespace RxText {

constexpr int KindProperty = QTextFormat::UserProperty + 1;

enum Kind {
    Other = 0,
    Plain = 1,
    Ansi = 2,
};

inline bool isBody(const QTextCharFormat &format)
{
    const QVariant value = format.property(KindProperty);
    if (!value.isValid()) {
        return false;
    }
    const int kind = value.toInt();
    return kind == Plain || kind == Ansi;
}

inline void markBody(QTextCharFormat *format, Kind kind = Plain)
{
    if (format != nullptr) {
        format->setProperty(KindProperty, int(kind));
    }
}

} // namespace RxText
