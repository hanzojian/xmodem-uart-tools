#pragma once

#include <QByteArray>
#include <QSaveFile>
#include <QString>
#include <QtGlobal>

// 与设备 Boot 的 `crc 1 <addr> <len>` 一致：CRC-32/JAMCRC（反射多项式 0xEDB88320，
// 初值 0xFFFFFFFF，最终不异或）。已知测试向量 "123456789" => 0x340BC6D9。
class FlashJamCrc final
{
public:
    void update(const QByteArray &data);
    quint32 value() const { return m_crc; }

private:
    quint32 m_crc = 0xFFFFFFFFu;
};

quint32 flashJamCrc32(const QByteArray &data);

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

    FlashDumpParser() = default;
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

// 把任意分片的串口原始文本转储解析并原子写入 .bin；解析失败/取消时不提交目标文件。
class FlashDumpFile final
{
public:
    enum class FeedResult { NeedMore, Complete, Error };

    FlashDumpFile(const QString &filePath, quint32 startAddress, quint64 byteLength);
    ~FlashDumpFile();

    bool open(QString *error = nullptr);
    FeedResult feed(const QByteArray &chunk, QString *error = nullptr);
    bool commit(QString *error = nullptr);
    void cancel();

    quint64 receivedBytes() const { return m_parser.receivedBytes(); }
    quint64 byteLength() const { return m_parser.byteLength(); }
    bool complete() const { return m_parser.complete(); }
    quint32 crc32() const { return m_crc.value(); }

private:
    QSaveFile m_file;
    FlashDumpParser m_parser;
    FlashJamCrc m_crc;
    QByteArray m_pending;
    bool m_opened = false;
    bool m_committed = false;
};
