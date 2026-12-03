#pragma once

#include <QByteArray>
#include <QVector>
#include <QtTypes>

#include <deque>
#include <mutex>

// 一段接收数据的到达时刻与线路时间，用于把「读到数据的时刻」细化到每一行。
// 语义与 python 版 SerialWorker 的 (data, ts_read, sec_per_byte) 一致：
// timestampMs 是该段最后一个字节到达的墙上时间，行时间戳按「行尾到段尾的字节数 × 每字节线路时间」回推。
struct SerialReceiveStamp {
    qsizetype offset = 0;        // 相对本批数据的起始字节偏移
    qint64 timestampMs = 0;      // 该段最后一个字节到达的墙上时间（epoch 毫秒）
    double secondsPerByte = 0.0; // 每字节线路时间（按波特率与帧格式估算，0 表示未知）
};

class SerialReceiveQueue final
{
public:
    static constexpr qsizetype MaxPendingBytes = 8 * 1024 * 1024;
    static constexpr qsizetype MaxBatchBytes = 64 * 1024;

    struct Batch {
        QByteArray data;
        QVector<SerialReceiveStamp> stamps;
        quint64 droppedBytes = 0;
        bool hasMore = false;
    };

    bool enqueue(const QByteArray &data, qint64 timestampMs, double secondsPerByte);
    Batch takeNext();
    // 尚未被 UI 取走的字节数（对齐 python pending_received_bytes）：用于接收积压告警
    qsizetype pendingBytes() const;

private:
    // offset 是相对 m_data 起点的绝对偏移；该段覆盖到下一段起点（最后一段到 m_data 末尾）
    struct Chunk {
        qsizetype offset = 0;
        qint64 timestampMs = 0;
        double secondsPerByte = 0.0;
    };

    void compact();

    mutable std::mutex m_mutex;
    QByteArray m_data;
    qsizetype m_offset = 0;
    quint64 m_droppedBytes = 0;
    bool m_dispatchPending = false;
    std::deque<Chunk> m_chunks;
};
