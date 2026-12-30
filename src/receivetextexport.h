#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QFileInfo>
#include <QObject>
#include <QSaveFile>
#include <QString>
#include <QThread>

#include <functional>
#include <utility>

// 对齐 Easycom V1.1 gui/text_export.py + utils/file_logger.py 的手动导出：
// 在文件对话框打开前由调用方抓取显示快照，写入在后台线程完成，界面线程只处理结果。
// 本文件保持 header-only，避免引入新的 CMake 源文件依赖。
namespace ReceiveTextExport {

inline QString sanitizeFileNamePart(QString value)
{
    value = value.trimmed();
    const QString invalid = QStringLiteral("<>:\"/\\|?*");
    for (const QChar character : invalid) {
        value.replace(character, QLatin1Char('_'));
    }
    return value;
}

// QTextDocument::toRawText() 用 U+2029 表示段落分隔；还原成与 toPlainText 可见内容
// 一致的纯文本，并复原不间断空格与 Qt 内部占位换行（对齐 python write_export）。
inline QString plainTextFromRaw(const QString &raw)
{
    QString text = raw;
    text.replace(QChar(0x2029), QLatin1Char('\n'));
    text.replace(QChar(0x2028), QLatin1Char('\n'));
    text.replace(QChar(0x00A0), QLatin1Char(' '));
    text.replace(QChar(0xFDD0), QLatin1Char('\n'));
    text.replace(QChar(0xFDD1), QLatin1Char('\n'));
    return text;
}

// 导出文件沿用原有 QIODevice::Text 的平台换行规则（Windows 为 CRLF），UTF-8 无 BOM。
inline QByteArray toExportBytes(const QString &text)
{
    QString output = text;
#ifdef Q_OS_WIN
    output.replace(QLatin1Char('\n'), QStringLiteral("\r\n"));
#endif
    return output.toUtf8();
}

// 写入同目录临时文件，完整写入后再替换目标；失败时目标文件保持原样。
inline bool writeTextFile(const QString &path, const QString &text, QString *errorMessage = nullptr)
{
    if (errorMessage != nullptr) {
        errorMessage->clear();
    }
    if (path.isEmpty()) {
        if (errorMessage != nullptr) {
            *errorMessage = QStringLiteral("保存路径为空");
        }
        return false;
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        if (errorMessage != nullptr) {
            *errorMessage = file.errorString();
        }
        return false;
    }
    const QByteArray bytes = toExportBytes(text);
    if (file.write(bytes) != bytes.size()) {
        const QString error = file.errorString();
        file.cancelWriting();
        if (errorMessage != nullptr) {
            *errorMessage = error;
        }
        return false;
    }
    if (!file.commit()) {
        if (errorMessage != nullptr) {
            *errorMessage = file.errorString();
        }
        return false;
    }
    return true;
}

inline QString suggestedFileName(const QString &portName, const QString &note,
                                 const QDateTime &now = QDateTime::currentDateTime())
{
    QString portPart = sanitizeFileNamePart(portName);
    if (portPart.isEmpty()) {
        portPart = QStringLiteral("COM");
    }
    const QString notePart = sanitizeFileNamePart(note);
    const QString stamp = now.toString(QStringLiteral("yyyyMMddHHmmss"));
    if (notePart.isEmpty()) {
        return QStringLiteral("%1_%2.txt").arg(portPart, stamp);
    }
    return QStringLiteral("%1_%2_%3.txt").arg(portPart, notePart, stamp);
}

} // namespace ReceiveTextExport

// 后台导出器：一次只写一份快照；完成回调在对象所在线程（界面线程）触发。
class ReceiveTextExporter final : public QObject
{
public:
    using BusyHandler = std::function<void(bool)>;
    using FinishedHandler = std::function<void(const QString &)>;

    explicit ReceiveTextExporter(QObject *parent = nullptr) : QObject(parent) {}

    ~ReceiveTextExporter() override
    {
        // 对象销毁时只等待，不再回调可能已经析构的界面对象。
        m_busyHandler = nullptr;
        m_finishedHandler = nullptr;
        waitForFinished();
    }

    ReceiveTextExporter(const ReceiveTextExporter &) = delete;
    ReceiveTextExporter &operator=(const ReceiveTextExporter &) = delete;

    bool isBusy() const { return m_worker != nullptr; }

    void setBusyHandler(BusyHandler handler) { m_busyHandler = std::move(handler); }
    void setFinishedHandler(FinishedHandler handler) { m_finishedHandler = std::move(handler); }

    // 调用方传入的 text 即点击保存时抓取的显示快照；工作线程持有副本，不受后续接收/清屏影响。
    bool start(const QString &text, const QString &path)
    {
        if (m_worker != nullptr || path.isEmpty()) {
            return false;
        }
        auto *worker = new Worker(text, path, this);
        m_worker = worker;
        if (m_busyHandler != nullptr) {
            m_busyHandler(true);
        }
        connect(worker, &QThread::finished, this, [this, worker]() { complete(worker); });
        worker->start();
        return true;
    }

    // 关闭窗口时等待当前快照写完，并同步触发完成回调（失败提示仍会显示）。
    void waitForFinished()
    {
        if (m_worker == nullptr) {
            return;
        }
        Worker *worker = m_worker;
        worker->wait();
        complete(worker);
    }

private:
    class Worker final : public QThread
    {
    public:
        Worker(const QString &text, const QString &path, QObject *parent)
            : QThread(parent), m_text(text), m_path(path)
        {
        }

        QString errorMessage() const { return m_error; }

    protected:
        void run() override
        {
            QString error;
            if (!ReceiveTextExport::writeTextFile(m_path, m_text, &error)) {
                m_error = error;
            }
        }

    private:
        QString m_text;
        QString m_path;
        QString m_error;
    };

    void complete(Worker *worker)
    {
        if (m_worker != worker) {
            return;
        }
        m_worker = nullptr;
        const QString error = worker->errorMessage();
        worker->wait();
        worker->deleteLater();
        if (m_busyHandler != nullptr) {
            m_busyHandler(false);
        }
        if (m_finishedHandler != nullptr) {
            m_finishedHandler(error);
        }
    }

    Worker *m_worker = nullptr;
    BusyHandler m_busyHandler;
    FinishedHandler m_finishedHandler;
};
