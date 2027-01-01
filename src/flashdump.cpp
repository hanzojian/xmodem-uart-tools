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

void FlashJamCrc::update(const QByteArray &data)
{
    for (const char raw : data) {
        m_crc ^= static_cast<unsigned char>(raw);
        for (int bit = 0; bit < 8; ++bit) {
            m_crc = (m_crc & 1u) ? ((m_crc >> 1) ^ 0xEDB88320u) : (m_crc >> 1);
        }
    }
}

quint32 flashJamCrc32(const QByteArray &data)
{
    FlashJamCrc crc;
    crc.update(data);
    return crc.value();
}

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
    // 地址通常位于行首；有些 BOOT 把命令回显和第一行数据连在同一行，
    // 因此在行内寻找前面有空白分隔的 8 位 HEX 地址 + 冒号。
    int colon = -1;
    int addressStart = -1;
    for (int candidate = trimmed.indexOf(':'); candidate >= 0;
         candidate = trimmed.indexOf(':', candidate + 1)) {
        int end = candidate;
        while (end > 0 && (trimmed.at(end - 1) == ' ' || trimmed.at(end - 1) == '\t')) {
            --end;
        }
        const int start = end - 8;
        if (start < 0) {
            continue;
        }
        // 实际 BOOT 输出首行是 `Boot >08000000: ...`，提示符和地址之间没有空白；
        // 只要前一个字符不是 HEX 数字，就可以把后 8 位识别为独立地址。
        if (start > 0 && isHexDigit(trimmed.at(start - 1))) {
            continue;
        }
        if (!isHexText(trimmed.mid(start, 8))) {
            continue;
        }
        colon = candidate;
        addressStart = start;
        break;
    }
    if (colon < 0 || addressStart < 0) {
        return result;
    }
    const QByteArray addressText = trimmed.mid(addressStart, 8);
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

FlashDumpFile::FlashDumpFile(const QString &filePath, quint32 startAddress, quint64 byteLength)
    : m_file(filePath), m_parser(startAddress, byteLength)
{
}

FlashDumpFile::~FlashDumpFile()
{
    if (m_opened && !m_committed) {
        m_file.cancelWriting();
    }
}

bool FlashDumpFile::open(QString *error)
{
    if (m_opened) {
        return true;
    }
    if (!m_file.open(QIODevice::WriteOnly)) {
        if (error != nullptr) {
            *error = m_file.errorString();
        }
        return false;
    }
    m_opened = true;
    return true;
}

FlashDumpFile::FeedResult FlashDumpFile::feed(const QByteArray &chunk, QString *error)
{
    if (!m_opened || m_committed || chunk.isEmpty()) {
        if (chunk.isEmpty() && m_opened && !m_committed) {
            return m_parser.complete() ? FeedResult::Complete : FeedResult::NeedMore;
        }
        if (error != nullptr) {
            *error = QStringLiteral("Flash 输出文件未打开或已提交");
        }
        return FeedResult::Error;
    }
    m_pending.append(chunk);
    for (;;) {
        int splitAt = -1;
        int separatorLength = 1;
        for (int index = 0; index < m_pending.size(); ++index) {
            const char value = m_pending.at(index);
            if (value == '\r' || value == '\n') {
                splitAt = index;
                if (value == '\r' && index + 1 < m_pending.size()
                    && m_pending.at(index + 1) == '\n') {
                    separatorLength = 2;
                }
                break;
            }
        }
        if (splitAt < 0) {
            break;
        }
        const QByteArray line = m_pending.left(splitAt);
        m_pending.remove(0, splitAt + separatorLength);
        const FlashDumpParser::ParsedLine parsed = m_parser.parseLine(line);
        if (parsed.kind == FlashDumpParser::Kind::Error) {
            if (error != nullptr) {
                *error = parsed.error;
            }
            return FeedResult::Error;
        }
        if (parsed.kind == FlashDumpParser::Kind::Data) {
            m_crc.update(parsed.data);
            if (m_file.write(parsed.data) != parsed.data.size()) {
                if (error != nullptr) {
                    *error = m_file.errorString();
                }
                return FeedResult::Error;
            }
        }
    }
    return m_parser.complete() ? FeedResult::Complete : FeedResult::NeedMore;
}

bool FlashDumpFile::commit(QString *error)
{
    if (!m_opened || m_committed) {
        return false;
    }
    if (!m_parser.complete()) {
        if (error != nullptr) {
            *error = QStringLiteral("Flash 数据尚未收齐，不能提交");
        }
        return false;
    }
    if (!m_file.commit()) {
        if (error != nullptr) {
            *error = m_file.errorString();
        }
        return false;
    }
    m_committed = true;
    return true;
}

void FlashDumpFile::cancel()
{
    if (m_opened && !m_committed) {
        m_file.cancelWriting();
    }
}
