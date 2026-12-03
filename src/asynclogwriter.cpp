#include "asynclogwriter.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMutexLocker>

AsyncLogWriter::AsyncLogWriter(const QString &path)
    : m_path(path)
{
}

bool AsyncLogWriter::write(const QByteArray &payload)
{
    QMutexLocker lock(&m_mutex);
    if (m_closing || !m_error.isEmpty()) {
        return false;
    }
    if (payload.size() > MaxPendingBytes - m_pending.size()) {
        m_error = QStringLiteral("自动保存写入队列已满");
        m_closing = true;
        m_ready.wakeOne();
        return false;
    }
    m_pending.append(payload);
    m_ready.wakeOne();
    return true;
}

bool AsyncLogWriter::closeAndWait(unsigned long timeoutMs)
{
    {
        QMutexLocker lock(&m_mutex);
        m_closing = true;
        m_ready.wakeOne();
    }
    return wait(timeoutMs);
}

QString AsyncLogWriter::errorMessage() const
{
    const QMutexLocker lock(&m_mutex);
    return m_error;
}

void AsyncLogWriter::fail(const QString &message)
{
    {
        QMutexLocker lock(&m_mutex);
        m_error = message;
        m_pending.clear();
        m_closing = true;
    }
    emit failed(message);
}

void AsyncLogWriter::run()
{
    if (!QDir().mkpath(QFileInfo(m_path).absolutePath())) {
        fail(QStringLiteral("无法创建日志目录: %1").arg(QFileInfo(m_path).absolutePath()));
        return;
    }
    QFile file(m_path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Append)) {
        fail(file.errorString());
        return;
    }
    QElapsedTimer flushTimer;
    flushTimer.start();
    bool dirty = false;
    for (;;) {
        QByteArray payload;
        bool closing = false;
        {
            QMutexLocker lock(&m_mutex);
            if (m_pending.isEmpty() && !m_closing) {
                m_ready.wait(&m_mutex, 250);
            }
            payload.swap(m_pending);
            closing = m_closing;
        }
        if (!payload.isEmpty()) {
            if (file.write(payload) != payload.size()) {
                fail(file.errorString());
                return;
            }
            dirty = true;
        }
        if (dirty && (closing || payload.size() >= 64 * 1024 || flushTimer.elapsed() >= 250)) {
            if (!file.flush()) {
                fail(file.errorString());
                return;
            }
            dirty = false;
            flushTimer.restart();
        }
        if (closing) {
            return;
        }
    }
}
