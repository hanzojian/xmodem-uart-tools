#include "diagnostics.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QWaitCondition>

#include <deque>
#include <functional>
#include <map>
#include <thread>

namespace {

using Diagnostics::QueueRecords;
using Diagnostics::RecordBytes;
using Diagnostics::RepeatIntervalMs;

struct RepeatState {
    qint64 lastMs = 0;
    int count = 0;
};

class DiagnosticWriter final
{
public:
    DiagnosticWriter(const QString &directory, qint64 fileBytes)
        : m_directory(directory), m_fileBytes(qMax<qint64>(4096, fileBytes))
    {
        m_thread = std::thread([this]() { run(); });
    }

    ~DiagnosticWriter() { close(); }

    void setFailure(const QString &message)
    {
        QMutexLocker lock(&m_mutex);
        if (m_failure.isEmpty()) {
            m_failure = message;
        }
        m_queue.clear();
    }

    void append(const QString &level, const QString &message, const QString &key)
    {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        QMutexLocker lock(&m_mutex);
        if (m_closing || !m_failure.isEmpty()) {
            return;
        }
        if (!key.isEmpty()) {
            auto iterator = m_repeats.find(key);
            if (iterator != m_repeats.end()) {
                iterator->second.count += 1;
                if (now - iterator->second.lastMs < RepeatIntervalMs) {
                    return;
                }
                // 已经攒了一段同类事件：先落一条汇总，再继续记录本次。
                pushLocked(encode(summaryText(key, iterator->second.count + 1)));
                iterator->second = RepeatState{now, 0};
                m_ready.wakeOne();
                return;
            }
            trimRepeatsLocked();
            m_repeats.insert({key, RepeatState{now, 0}});
        }
        pushLocked(encode(formatLine(level, message)));
        m_ready.wakeOne();
    }

    void recover(const QString &key)
    {
        QMutexLocker lock(&m_mutex);
        auto iterator = m_repeats.find(key);
        if (iterator == m_repeats.end()) {
            return;
        }
        const int count = iterator->second.count;
        m_repeats.erase(iterator);
        if (count > 0 && !m_closing && m_failure.isEmpty()) {
            pushLocked(encode(summaryText(key, count)));
            m_ready.wakeOne();
        }
    }

    bool takeFailure(QString *message)
    {
        QMutexLocker lock(&m_mutex);
        if (m_failure.isEmpty() || m_failureReported) {
            return false;
        }
        m_failureReported = true;
        *message = m_failure;
        return true;
    }

    void close()
    {
        {
            QMutexLocker lock(&m_mutex);
            if (m_closing) {
                return;
            }
            for (const auto &entry : m_repeats) {
                if (entry.second.count > 0 && m_failure.isEmpty()) {
                    pushLocked(encode(summaryText(entry.first, entry.second.count)));
                }
            }
            m_repeats.clear();
            m_closing = true;
            m_ready.wakeOne();
        }
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }

private:
    static QString formatLine(const QString &level, const QString &message)
    {
        const QString stamp =
            QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd hh:mm:ss.zzz"));
        // 用线程名替代 python 的 threadName；Qt 侧只有主线程与串口 I/O 线程
        return QStringLiteral("%1 %2 [%3] %4")
            .arg(stamp, level,
                 QString::number(quintptr(quint64(
                     std::hash<std::thread::id>{}(std::this_thread::get_id())))),
                 message);
    }

    static QString summaryText(const QString &key, int count)
    {
        return formatLine(QStringLiteral("WARNING"),
                          QStringLiteral("重复事件 %1: 省略 %2 次").arg(key).arg(count));
    }

    QByteArray encode(const QString &text) const
    {
        QString line = text;
        while (line.endsWith(QLatin1Char('\n'))) {
            line.chop(1);
        }
        line.append(QLatin1Char('\n'));
        QByteArray data = line.toUtf8();
        const int limit = int(qMin<qint64>(RecordBytes, m_fileBytes));
        if (data.size() > limit) {
            data.truncate(limit);
            // 按 UTF-8 边界截断，避免写入半个字符。
            while (!data.isEmpty() && (data.at(data.size() - 1) & 0xC0) == 0x80) {
                data.chop(1);
            }
            if (!data.isEmpty() && (data.at(data.size() - 1) & 0x80) != 0) {
                data.chop(1);
            }
            data.append(" ... [truncated]\n");
        }
        return data;
    }

    void pushLocked(const QByteArray &data)
    {
        if (m_queue.size() >= QueueRecords) {
            m_queue.pop_front();
            m_dropped += 1;
        }
        m_queue.push_back(data);
    }

    void trimRepeatsLocked()
    {
        if (m_repeats.size() < 128) {
            return;
        }
        const auto oldest = m_repeats.begin();
        const int count = oldest->second.count;
        const QString key = oldest->first;
        m_repeats.erase(oldest);
        if (count > 0) {
            pushLocked(encode(summaryText(key, count)));
        }
    }

    void write(const std::deque<QByteArray> &batch)
    {
        if (!QDir().mkpath(m_directory)) {
            setFailure(QStringLiteral("无法创建诊断日志目录: %1").arg(m_directory));
            return;
        }
        const QString currentPath = QDir(m_directory).filePath(QStringLiteral("runtime.log"));
        const QString oldPath = QDir(m_directory).filePath(QStringLiteral("runtime.log.1"));
        // 收紧旧版本留下的超大文件，始终保持两份文件的总上限。
        for (const QString &path : {currentPath, oldPath}) {
            QFileInfo info(path);
            if (!info.exists() || info.size() <= m_fileBytes) {
                continue;
            }
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly)) {
                continue;
            }
            file.seek(file.size() - m_fileBytes);
            const QByteArray tail = file.readAll();
            file.close();
            const int newline = tail.indexOf('\n');
            QFile rewritten(path);
            if (rewritten.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                rewritten.write(newline >= 0 ? tail.mid(newline + 1) : QByteArray());
            }
        }
        for (const QByteArray &data : batch) {
            QFileInfo currentInfo(currentPath);
            const qint64 size = currentInfo.exists() ? currentInfo.size() : 0;
            if (size + data.size() > m_fileBytes) {
                QFile::remove(oldPath);
                QFile::rename(currentPath, oldPath);
            }
            // 每批关闭句柄：数据落到操作系统，恢复默认设置时不会残留文件占用。
            QFile file(currentPath);
            if (!file.open(QIODevice::WriteOnly | QIODevice::Append)) {
                setFailure(file.errorString());
                return;
            }
            file.write(data);
        }
    }

    void run()
    {
        for (;;) {
            std::deque<QByteArray> batch;
            bool closing = false;
            {
                QMutexLocker lock(&m_mutex);
                if (m_queue.empty() && !m_closing) {
                    m_ready.wait(&m_mutex, 1000);
                }
                batch.swap(m_queue);
                if (m_dropped > 0) {
                    batch.push_back(encode(summaryText(
                        QStringLiteral("诊断队列溢出，丢弃旧记录"), m_dropped)));
                    m_dropped = 0;
                }
                closing = m_closing;
            }
            if (!batch.empty()) {
                write(batch);
            }
            if (closing) {
                return;
            }
        }
    }

    QString m_directory;
    qint64 m_fileBytes;
    QMutex m_mutex;
    QWaitCondition m_ready;
    std::deque<QByteArray> m_queue;
    std::map<QString, RepeatState> m_repeats;
    QString m_failure;
    int m_dropped = 0;
    bool m_failureReported = false;
    bool m_closing = false;
    std::thread m_thread;
};

QMutex g_mutex;
DiagnosticWriter *g_writer = nullptr;

} // namespace

void Diagnostics::initialize(const QString &directory, qint64 fileBytes)
{
    QMutexLocker lock(&g_mutex);
    if (g_writer != nullptr) {
        return;
    }
    g_writer = new DiagnosticWriter(directory, fileBytes);
}

void Diagnostics::shutdown()
{
    DiagnosticWriter *writer = nullptr;
    {
        QMutexLocker lock(&g_mutex);
        writer = g_writer;
        g_writer = nullptr;
    }
    if (writer != nullptr) {
        writer->close();
        delete writer;
    }
}

void Diagnostics::event(const QString &level, const QString &message, const QString &key)
{
    DiagnosticWriter *writer = nullptr;
    {
        QMutexLocker lock(&g_mutex);
        writer = g_writer;
    }
    if (writer != nullptr) {
        writer->append(level, message, key);
    }
}

void Diagnostics::recover(const QString &key)
{
    DiagnosticWriter *writer = nullptr;
    {
        QMutexLocker lock(&g_mutex);
        writer = g_writer;
    }
    if (writer != nullptr) {
        writer->recover(key);
    }
}

QString Diagnostics::takeFailure()
{
    DiagnosticWriter *writer = nullptr;
    {
        QMutexLocker lock(&g_mutex);
        writer = g_writer;
    }
    QString message;
    if (writer != nullptr && writer->takeFailure(&message)) {
        return message;
    }
    return QString();
}
