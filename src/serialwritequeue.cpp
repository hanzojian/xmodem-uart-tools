#include "serialwritequeue.h"

#include <utility>

bool SerialWriteQueue::enqueue(const QByteArray &data, bool echo, bool forceHex)
{
    if (data.isEmpty()) {
        return false;
    }
    // 空队列允许一条任意大小的包；只有非空时才执行预算检查。
    if (!m_jobs.empty()
        && (itemCount() >= MaxItems || m_pendingBytes > MaxBytes - data.size())) {
        return false;
    }

    Job job;
    job.id = m_nextId++;
    job.data = data;
    job.echo = echo ? data : QByteArray();
    job.forceHex = forceHex;
    m_jobs.push_back(std::move(job));
    m_pendingBytes += data.size();
    return true;
}

bool SerialWriteQueue::head(Job *job) const
{
    if (m_jobs.empty()) {
        return false;
    }
    if (job != nullptr) {
        *job = m_jobs.front();
    }
    return true;
}

bool SerialWriteQueue::takeHead(quint64 id)
{
    if (m_jobs.empty() || m_jobs.front().id != id) {
        return false;
    }
    m_pendingBytes -= m_jobs.front().data.size();
    m_jobs.pop_front();
    return true;
}

void SerialWriteQueue::clear()
{
    m_jobs.clear();
    m_pendingBytes = 0;
}
