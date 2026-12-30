#pragma once

#include <QByteArray>
#include <QtTypes>

#include <deque>

// 有序异步发送队列（纯数据结构，不涉及线程与串口）。
// 容量与「在写」语义对齐 Easycom SerialWorker.send：
// - 正在写出的队首保留在队列中，直到整包写完才移出；
// - pendingBytes 包含在写队首的全部字节；
// - 队列为空时允许接收一条超过预算的大包（可以大于 1 MiB）；
// - 队列非空时，再入队需同时满足：项数 < 1024 且 pendingBytes + 新包 <= 1 MiB。
// 本类自身不带锁，由 SerialController 用互斥量保护。
class SerialWriteQueue final
{
public:
    static constexpr qsizetype MaxItems = 1024;
    static constexpr qsizetype MaxBytes = 1024 * 1024;

    struct Job {
        quint64 id = 0;
        QByteArray data;
        QByteArray echo; // echo == true 时保存完整待回显数据，否则为空
        bool forceHex = false;
    };

    // 返回 false 表示空数据或队列已满；拒绝时不修改队列。
    bool enqueue(const QByteArray &data, bool echo, bool forceHex);
    // 查看队首；队列为空返回 false。job 可为空（只判断是否有数据）。
    bool head(Job *job) const;
    // 仅当队首 id 匹配时弹出并扣减对应字节数。
    bool takeHead(quint64 id);
    void clear();

    bool isEmpty() const { return m_jobs.empty(); }
    qsizetype itemCount() const { return static_cast<qsizetype>(m_jobs.size()); }
    qsizetype pendingBytes() const { return m_pendingBytes; }

private:
    std::deque<Job> m_jobs;
    qsizetype m_pendingBytes = 0;
    quint64 m_nextId = 1;
};
