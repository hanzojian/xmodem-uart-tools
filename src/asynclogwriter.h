#pragma once

#include <QByteArray>
#include <QMutex>
#include <QThread>
#include <QWaitCondition>

class AsyncLogWriter final : public QThread
{
    Q_OBJECT

public:
    static constexpr qsizetype MaxPendingBytes = 8 * 1024 * 1024;

    explicit AsyncLogWriter(const QString &path);
    bool write(const QByteArray &payload);
    bool closeAndWait(unsigned long timeoutMs = 5000);
    QString errorMessage() const;

signals:
    void failed(const QString &message);

protected:
    void run() override;

private:
    void fail(const QString &message);

    QString m_path;
    mutable QMutex m_mutex;
    QWaitCondition m_ready;
    QByteArray m_pending;
    QString m_error;
    bool m_closing = false;
};
