#include "serialreceivequeue.h"

#include <QtMath>

#include <algorithm>

bool SerialReceiveQueue::enqueue(const QByteArray &data, qint64 timestampMs,
                                 double secondsPerByte)
{
    if (data.isEmpty()) {
        return false;
    }

    const std::lock_guard<std::mutex> lock(m_mutex);
    const qsizetype pendingBytes = m_data.size() - m_offset;
    const qsizetype incomingDrop = std::max<qsizetype>(0, data.size() - MaxPendingBytes);
    const qsizetype incomingBytes = data.size() - incomingDrop;
    const qsizetype queuedLimit = MaxPendingBytes - incomingBytes;
    const qsizetype queuedDrop = std::max<qsizetype>(0, pendingBytes - queuedLimit);

    m_offset += queuedDrop;
    m_droppedBytes += static_cast<quint64>(queuedDrop + incomingDrop);
    compact();
    // 段尾即本段最后一个字节；到达时刻对应段尾，行时间戳由调用方回推
    m_chunks.push_back({m_data.size(), timestampMs, secondsPerByte});
    m_data.append(data.constData() + incomingDrop, incomingBytes);

    const bool scheduleDispatch = !m_dispatchPending;
    m_dispatchPending = true;
    return scheduleDispatch;
}

SerialReceiveQueue::Batch SerialReceiveQueue::takeNext()
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    Batch batch;
    const qsizetype pendingBytes = m_data.size() - m_offset;
    const qsizetype batchBytes = std::min(pendingBytes, MaxBatchBytes);
    if (batchBytes > 0) {
        const qsizetype batchStart = m_offset;
        const qsizetype batchEnd = batchStart + batchBytes;
        batch.data = m_data.mid(batchStart, batchBytes);
        // 从覆盖本批起点的段开始（更早的段已被取走或丢弃）
        qsizetype first = 0;
        for (qsizetype index = 0; index < qsizetype(m_chunks.size()); ++index) {
            if (m_chunks.at(index).offset <= batchStart) {
                first = index;
            } else {
                break;
            }
        }
        for (qsizetype index = first; index < qsizetype(m_chunks.size()); ++index) {
            const Chunk &chunk = m_chunks.at(index);
            if (chunk.offset >= batchEnd) {
                break;
            }
            const qsizetype chunkEnd = (index + 1 < qsizetype(m_chunks.size()))
                ? m_chunks.at(index + 1).offset
                : m_data.size();
            qint64 timestampMs = chunk.timestampMs;
            if (chunkEnd > batchEnd) {
                // 本批把这段切开：时间戳只保留到本批结尾，与 python take_chunks 的
                // prefix_ts = ts_read - len(suffix) * sec_per_byte 一致；后续批次仍用原段尾时刻
                timestampMs -= qRound64(double(chunkEnd - batchEnd) * chunk.secondsPerByte * 1000.0);
            }
            SerialReceiveStamp stamp;
            stamp.offset = std::max(chunk.offset, batchStart) - batchStart;
            stamp.timestampMs = timestampMs;
            stamp.secondsPerByte = chunk.secondsPerByte;
            batch.stamps.append(stamp);
        }
        m_offset = batchEnd;
    }

    batch.droppedBytes = m_droppedBytes;
    m_droppedBytes = 0;
    batch.hasMore = m_offset < m_data.size();
    if (batch.hasMore) {
        compact();
    } else {
        m_data.clear();
        m_offset = 0;
        m_chunks.clear();
        m_dispatchPending = false;
    }
    return batch;
}

qsizetype SerialReceiveQueue::pendingBytes() const
{
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_data.size() - m_offset;
}

void SerialReceiveQueue::compact()
{
    if (m_offset == m_data.size()) {
        m_data.clear();
        m_offset = 0;
        m_chunks.clear();
        return;
    }
    if (m_offset > 0 && m_offset * 2 >= m_data.size()) {
        m_data.remove(0, m_offset);
        for (Chunk &chunk : m_chunks) {
            chunk.offset -= m_offset;
        }
        m_offset = 0;
    }
    // 丢掉完全落在已取走区域的段，保留仍然覆盖当前位置的那一段
    while (m_chunks.size() > 1 && m_chunks.at(1).offset <= 0) {
        m_chunks.pop_front();
    }
    if (!m_chunks.empty() && m_chunks.front().offset < 0) {
        m_chunks.front().offset = 0;
    }
}
