#pragma once

#include <QByteArray>
#include <QString>

namespace EncodingUtils {

QByteArray encode(const QString &text, const QString &encoding);
QString decode(const QByteArray &data, const QString &encoding);
QByteArray parseHex(const QString &text, bool *ok = nullptr);
QString formatHex(const QByteArray &data);
QString normalizeLineEndings(const QString &text, const QString &lineEnding);

// 多字节编码被串口分包时，尾部不完整的序列要留到下一批再解码，否则会解出替换字符。
// 返回值是本次可以安全解码的字节数（<= data.size()）。
int safeDecodeLength(const QByteArray &data, const QString &encoding);
// 尾部若是一个没写完的 CSI 转义序列（\x1b 或 \x1b[0-9;? 片段），返回它的起始下标，否则 -1。
// 只检查最后 limit 个字节，避免误判正文里的 ESC。
int incompleteCsiStart(const QByteArray &data, int limit = 32);

}