#pragma once

#include <QByteArray>
#include <QString>
#include <QtGlobal>

// 解析 Boot > 下 r.b 命令输出的文本 HEX 转储：
//   08000000: FF FF FF ...（每行 1~16 字节，地址必须连续）
// 命令回显、提示符和其它非数据行会被忽略；格式错误或地址不连续时中止，不能生成损坏的固件镜像。
class FlashDumpParser final
{
public:
    enum class Kind { Ignored, Data, Error };
    struct ParsedLine {
        Kind kind = Kind::Ignored;
        QByteArray data;
        QString error;
    };

    FlashDumpParser(quint32 startAddress, quint64 byteLength);

    ParsedLine parseLine(QByteArray line);
    quint64 receivedBytes() const { return m_receivedBytes; }
    quint32 nextAddress() const;
    quint64 byteLength() const { return m_length; }
    bool complete() const { return m_receivedBytes >= m_length; }

private:
    quint32 m_startAddress = 0;
    quint64 m_length = 0;
    quint64 m_receivedBytes = 0;
};
