#include "asynclogwriter.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMutexLocker>

namespace {

// Windows 下日志文件可能被其他进程（杀毒、编辑器、实时查看工具）短暂独占打开；
// 打开失败时在约 500ms 内退避重试，避免一次占用就永久停掉自动保存。
constexpr int OpenRetryCount = 20;
constexpr unsigned long OpenRetryDelayMs = 25;

} // namespace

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

void AsyncLogWriter::requestClose()
{
    QMutexLocker lock(&m_mutex);
    m_closing = true;
    m_ready.wakeOne();
}

bool AsyncLogWriter::closeAndWait(unsigned long timeoutMs)
{
    requestClose();
    return wait(timeoutMs);
}

QString AsyncLogWriter::errorMessage() const
{
    const QMutexLocker lock(&m_mutex);
    return m_error;
}

bool AsyncLogWriter::isFinished() const
{
    return !isRunning();
}

qsizetype AsyncLogWriter::pendingBytes() const
{
    const QMutexLocker lock(&m_mutex);
    return m_pending.size();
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

bool AsyncLogWriter::openWithRetry(QFile &file, QString *error)
{
    for (int attempt = 0; attempt < OpenRetryCount; ++attempt) {
        if (file.open(QIODevice::WriteOnly | QIODevice::Append)) {
            return true;
        }
        if (error != nullptr) {
            *error = file.errorString();
        }
        bool closing = false;
        {
            const QMutexLocker lock(&m_mutex);
            closing = m_closing;
        }
        // 已经请求关闭时不再等待占用结束，直接报告最后一次错误。
        if (closing || attempt + 1 >= OpenRetryCount) {
            return false;
        }
        msleep(OpenRetryDelayMs);
    }
    return false;
}

void AsyncLogWriter::run()
{
    if (!QDir().mkpath(QFileInfo(m_path).absolutePath())) {
        fail(QStringLiteral("无法创建日志目录: %1").arg(QFileInfo(m_path).absolutePath()));
        return;
    }
    QFile file(m_path);
    QString openError;
    if (!openWithRetry(file, &openError)) {
        fail(openError.isEmpty() ? QStringLiteral("无法打开日志文件: %1").arg(m_path) : openError);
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
            // 关闭前确保所有已出队数据都已落盘；QFile 析构时会关闭句柄。
            if (dirty && !file.flush()) {
                fail(file.errorString());
            }
            file.close();
            return;
        }
    }
}
