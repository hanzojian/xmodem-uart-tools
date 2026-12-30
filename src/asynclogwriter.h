#pragma once

#include <QByteArray>
#include <QMutex>
#include <QThread>
#include <QWaitCondition>

class QFile;

class AsyncLogWriter final : public QThread
{
    Q_OBJECT

public:
    static constexpr qsizetype MaxPendingBytes = 8 * 1024 * 1024;

    explicit AsyncLogWriter(const QString &path);
    // 追加到队列；关闭已请求、队列满或已出错时返回 false。
    bool write(const QByteArray &payload);
    // 请求停止接收新数据并冲刷剩余队列（非阻塞，可在任意线程调用）。
    void requestClose();
    // 请求关闭并等待后台线程退出。返回 true 表示线程已在超时内结束（不代表无错误，
    // 失败原因通过 errorMessage()/failed 信号给出）；返回 false 表示仍在收尾，
    // 调用方必须保留对象直到 finished 后再释放（见 mainwindow 的 deleteLater 处理）。
    bool closeAndWait(unsigned long timeoutMs = 5000);
    QString errorMessage() const;
    bool isFinished() const;
    qsizetype pendingBytes() const;
    QString path() const { return m_path; }

signals:
    void failed(const QString &message);

protected:
    void run() override;

private:
    void fail(const QString &message);
    bool openWithRetry(QFile &file, QString *error);

    QString m_path;
    mutable QMutex m_mutex;
    QWaitCondition m_ready;
    QByteArray m_pending;
    QString m_error;
    bool m_closing = false;
};
