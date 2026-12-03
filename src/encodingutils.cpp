#include "encodingutils.h"

#include <QStringConverter>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace {

#ifdef Q_OS_WIN
QByteArray encodeCodePage(const QString &text, unsigned int codePage)
{
    const int size = WideCharToMultiByte(codePage, 0, reinterpret_cast<const wchar_t *>(text.utf16()),
                                         text.size(), nullptr, 0, "?", nullptr);
    QByteArray output(size, Qt::Uninitialized);
    if (size > 0) {
        WideCharToMultiByte(codePage, 0, reinterpret_cast<const wchar_t *>(text.utf16()),
                            text.size(), output.data(), size, "?", nullptr);
    }
    return output;
}

QString decodeCodePage(const QByteArray &data, unsigned int codePage)
{
    const int size = MultiByteToWideChar(codePage, 0, data.constData(), data.size(), nullptr, 0);
    QString output(size, Qt::Uninitialized);
    if (size > 0) {
        MultiByteToWideChar(codePage, 0, data.constData(), data.size(),
                            reinterpret_cast<wchar_t *>(output.data()), size);
    }
    return output;
}
#endif

}

QByteArray EncodingUtils::encode(const QString &text, const QString &encoding)
{
    if (encoding.compare("ASCII", Qt::CaseInsensitive) == 0) {
        return text.toLatin1();
    }
#ifdef Q_OS_WIN
    if (encoding.compare("GBK", Qt::CaseInsensitive) == 0) {
        return encodeCodePage(text, 936);
    }
#endif
    return text.toUtf8();
}

QString EncodingUtils::decode(const QByteArray &data, const QString &encoding)
{
    if (encoding.compare("ASCII", Qt::CaseInsensitive) == 0) {
        return QString::fromLatin1(data);
    }
#ifdef Q_OS_WIN
    if (encoding.compare("GBK", Qt::CaseInsensitive) == 0) {
        return decodeCodePage(data, 936);
    }
#endif
    return QString::fromUtf8(data);
}

QByteArray EncodingUtils::parseHex(const QString &text, bool *ok)
{
    QString cleaned;
    cleaned.reserve(text.size());
    for (const QChar character : text) {
        if (character.isSpace()) {
            continue;
        }
        if (!character.isDigit()
            && !(character.toLower() >= QLatin1Char('a') && character.toLower() <= QLatin1Char('f'))) {
            if (ok) {
                *ok = false;
            }
            return {};
        }
        cleaned.append(character);
    }
    if (cleaned.size() % 2 != 0) {
        cleaned.insert(cleaned.size() - 1, QLatin1Char('0'));
    }
    if (ok) {
        *ok = true;
    }
    return QByteArray::fromHex(cleaned.toLatin1());
}

QString EncodingUtils::formatHex(const QByteArray &data)
{
    return QString::fromLatin1(data.toHex(' ').toUpper());
}

QString EncodingUtils::normalizeLineEndings(const QString &text, const QString &lineEnding)
{
    QString normalized = text;
    normalized.replace("\r\n", "\n");
    normalized.replace('\r', '\n');
    return normalized.replace("\n", lineEnding);
}

int EncodingUtils::safeDecodeLength(const QByteArray &data, const QString &encoding)
{
    const int size = data.size();
    if (size <= 0 || encoding.compare("ASCII", Qt::CaseInsensitive) == 0) {
        return size;
    }
    const auto byteAt = [&data](int index) {
        return static_cast<unsigned char>(data.at(index));
    };
    if (encoding.compare("GBK", Qt::CaseInsensitive) == 0) {
        // 尾字节也可能落在首字节范围，必须从字符边界扫描而不能仅判断最后一个字节。
        for (int index = 0; index < size; ++index) {
            if (byteAt(index) < 0x81 || byteAt(index) > 0xFE) {
                continue;
            }
            if (index + 1 == size) {
                return index;
            }
            const unsigned char trail = byteAt(index + 1);
            if (trail >= 0x40 && trail <= 0xFE && trail != 0x7F) {
                ++index;
            }
        }
        return size;
    }
    // UTF-8：从尾部数连续字节，判断前导字节声明的长度是否已凑齐。
    int start = size - 1;
    while (start >= 0 && byteAt(start) >= 0x80 && byteAt(start) <= 0xBF) {
        --start;
    }
    if (start < 0) {
        return size;
    }
    const unsigned char lead = byteAt(start);
    int expected = 0;
    if (lead >= 0xC2 && lead <= 0xDF) {
        expected = 1;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
        expected = 2;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        expected = 3;
    }
    if (expected == 0) {
        return size;
    }
    return (size - start - 1) < expected ? start : size;
}

int EncodingUtils::incompleteCsiStart(const QByteArray &data, int limit)
{
    const int size = data.size();
    if (size <= 0) {
        return -1;
    }
    if (static_cast<unsigned char>(data.at(size - 1)) == 0x1b) {
        return size - 1;
    }
    int index = size - 1;
    int parameters = 0;
    const int stop = qMax(0, size - limit);
    while (index >= stop && parameters < 15) {
        const char value = data.at(index);
        if ((value >= '0' && value <= '9') || value == ';' || value == '?') {
            ++parameters;
            --index;
            continue;
        }
        break;
    }
    // 形如 ESC '[' 加 0..15 个参数字符才算没写完的序列（完整序列如 ESC[31m 不在此列）
    if (index >= 1 && data.at(index) == '['
        && static_cast<unsigned char>(data.at(index - 1)) == 0x1b) {
        return index - 1;
    }
    return -1;
}