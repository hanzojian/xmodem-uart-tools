#include "flashdump.h"

#include <QByteArray>
#include <QList>

namespace {

bool isHexDigit(char value)
{
    return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f')
        || (value >= 'A' && value <= 'F');
}

bool isHexText(const QByteArray &text)
{
    if (text.isEmpty()) {
        return false;
    }
    for (const char value : text) {
        if (!isHexDigit(value)) {
            return false;
        }
    }
    return true;
}

QByteArray stripAnsi(QByteArray line)
{
    QByteArray clean;
    clean.reserve(line.size());
    for (qsizetype index = 0; index < line.size(); ++index) {
        if (line.at(index) == '\x1b' && index + 1 < line.size() && line.at(index + 1) == '[') {
            index += 2;
            while (index < line.size()) {
                const unsigned char code = static_cast<unsigned char>(line.at(index));
                if (code >= 0x40 && code <= 0x7e) {
                    break;
                }
                ++index;
            }
            continue;
        }
        clean.append(line.at(index));
    }
    return clean;
}

} // namespace

FlashDumpParser::FlashDumpParser(quint32 startAddress, quint64 byteLength)
    : m_startAddress(startAddress), m_length(byteLength)
{
}

quint32 FlashDumpParser::nextAddress() const
{
    return static_cast<quint32>(m_startAddress + m_receivedBytes);
}

FlashDumpParser::ParsedLine FlashDumpParser::parseLine(QByteArray line)
{
    ParsedLine result;
    if (complete()) {
        return result;
    }
    line = stripAnsi(line);
    while (!line.isEmpty() && (line.endsWith('\r') || line.endsWith('\n'))) {
        line.chop(1);
    }
    const QByteArray trimmed = line.trimmed();
    if (trimmed.isEmpty()) {
        return result;
    }
    const int colon = trimmed.indexOf(':');
    if (colon <= 0) {
        return result;
    }
    const QByteArray addressText = trimmed.left(colon).trimmed();
    // 8 位以内的纯十六进制地址才可能是转储行，其它带冒号的启动文本一律忽略。
    if (addressText.size() > 8 || !isHexText(addressText)) {
        return result;
    }
    bool addressOk = false;
    const quint64 address = addressText.toULongLong(&addressOk, 16);
    if (!addressOk) {
        return result;
    }
    const QList<QByteArray> tokens = trimmed.mid(colon + 1).simplified().split(' ');
    if (tokens.isEmpty() || tokens.size() > 16) {
        result.kind = Kind::Error;
        result.error = QStringLiteral("Flash HEX 行字节数无效（应为 1~16 字节）");
        return result;
    }
    QByteArray payload;
    payload.reserve(tokens.size());
    for (const QByteArray &token : tokens) {
        if (token.size() != 2 || !isHexText(token)) {
            result.kind = Kind::Error;
            result.error = QStringLiteral("Flash HEX 行包含非法字节: %1")
                               .arg(QString::fromLatin1(token));
            return result;
        }
        bool byteOk = false;
        const int value = token.toInt(&byteOk, 16);
        if (!byteOk || value < 0 || value > 0xff) {
            result.kind = Kind::Error;
            result.error = QStringLiteral("Flash HEX 行字节转换失败");
            return result;
        }
        payload.append(static_cast<char>(value));
    }

    const quint64 expected = static_cast<quint64>(m_startAddress) + m_receivedBytes;
    if (address < expected) {
        // 重复/滞后的旧地址不写入第二次，避免同一行重传破坏二进制内容。
        return result;
    }
    if (address != expected) {
        result.kind = Kind::Error;
        result.error = QStringLiteral("Flash 数据地址不连续：期望 0x%1，收到 0x%2")
                           .arg(nextAddress(), 8, 16, QLatin1Char('0'))
                           .arg(address, 8, 16, QLatin1Char('0'));
        return result;
    }
    if (m_receivedBytes + static_cast<quint64>(payload.size()) > m_length) {
        result.kind = Kind::Error;
        result.error = QStringLiteral("Flash 数据超过请求长度（%1 字节）").arg(m_length);
        return result;
    }
    m_receivedBytes += static_cast<quint64>(payload.size());
    result.kind = Kind::Data;
    result.data = payload;
    return result;
}
