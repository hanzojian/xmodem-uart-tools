#include "appconfig.h"

#include "shareddata.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QMetaObject>
#include <QThread>

namespace {

// 对齐上游 AppConfig：锁被其他实例占用时 50ms 后重试，其他错误 1s 后重试。
constexpr int BusyRetryDelayMs = 50;
constexpr int ErrorRetryDelayMs = 1000;

} // namespace

AppConfig::AppConfig(QObject *parent)
    : AppConfig(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("auto-gen")), parent)
{
}

AppConfig::AppConfig(const QString &configRoot, QObject *parent)
    : QObject(parent),
      m_configRoot(configRoot.isEmpty()
                       ? QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("auto-gen"))
                       : QDir::cleanPath(configRoot)),
      m_configPath(QDir(m_configRoot).filePath(QStringLiteral("app.json"))),
      m_values(defaults())
{
    initialize();
}

AppConfig::~AppConfig() = default;

void AppConfig::initialize()
{
    m_retry.setSingleShot(true);
    connect(&m_retry, &QTimer::timeout, this, [this]() {
        bool shouldFlush = false;
        {
            const QMutexLocker locker(&m_mutex);
            // 定时器到期：清除“已排队”标志，并使更早的启动/停止请求失效。
            m_retryScheduled = false;
            ++m_retryToken;
            shouldFlush = !m_paused && !m_pending.isEmpty();
        }
        if (shouldFlush) {
            flushPending(0);
        }
    });
    load();
    if (!m_lastBackupPath.isEmpty()) {
        emit corruptBackupCreated(m_lastBackupPath);
    }
}

QVariant AppConfig::value(const QString &key, const QVariant &fallback) const
{
    const QMutexLocker locker(&m_mutex);
    const QJsonValue stored = m_values.value(key);
    return stored.isUndefined() ? fallback : stored.toVariant();
}

void AppConfig::setValue(const QString &key, const QVariant &value)
{
    setValues(QVariantMap{{key, value}});
}

void AppConfig::setValues(const QVariantMap &changes)
{
    if (changes.isEmpty()) {
        return;
    }
    bool shouldFlush = false;
    {
        const QMutexLocker locker(&m_mutex);
        for (auto it = changes.constBegin(); it != changes.constEnd(); ++it) {
            const QJsonValue incoming = QJsonValue::fromVariant(it.value());
            // 只把本窗口真正改动的键放入 pending；写盘时再与磁盘最新内容合并。
            if (m_values.value(it.key()) != incoming) {
                m_pending.insert(it.key(), incoming);
            }
            m_values.insert(it.key(), incoming);
        }
        shouldFlush = !m_paused && !m_retryScheduled;
    }
    if (shouldFlush) {
        flushPending(0);
    }
}

void AppConfig::saveSendOptions(bool hexEnabled, bool crlfEnabled)
{
    setValues(QVariantMap{{QStringLiteral("send_hex"), hexEnabled},
                          {QStringLiteral("send_crlf"), crlfEnabled}});
}

QString AppConfig::configRoot() const
{
    return m_configRoot;
}

QString AppConfig::configPath() const
{
    return m_configPath;
}

QString AppConfig::lastError() const
{
    const QMutexLocker locker(&m_mutex);
    return m_lastError;
}

QString AppConfig::lastBackupPath() const
{
    const QMutexLocker locker(&m_mutex);
    return m_lastBackupPath;
}

bool AppConfig::hasPendingChanges() const
{
    const QMutexLocker locker(&m_mutex);
    return !m_pending.isEmpty();
}

bool AppConfig::isPersistencePaused() const
{
    const QMutexLocker locker(&m_mutex);
    return m_paused;
}

QJsonObject AppConfig::snapshot() const
{
    const QMutexLocker locker(&m_mutex);
    return m_values;
}

void AppConfig::load()
{
    const QMutexLocker locker(&m_mutex);
    QString error;
    QString backupPath;
    SharedData::JsonLock lock;
    SharedData::LockOptions options;
    options.timeoutMs = 0;
    if (lock.lock(m_configPath, options)) {
        const SharedData::ReadResult read = SharedData::readJsonForUpdate(m_configPath);
        bool usable = false;
        bool existed = false;
        QJsonObject loaded;
        switch (read.status) {
        case SharedData::ReadStatus::Missing:
            // 首次运行：下面会把默认值落盘。
            usable = true;
            break;
        case SharedData::ReadStatus::Ok:
            if (read.document.isObject()) {
                usable = true;
                existed = true;
                loaded = read.document.object();
            } else {
                // 合法 JSON 但不是对象（null/数组/数字等）：按损坏处理，先备份再重建。
                QString backup;
                if (SharedData::backupCorruptFile(m_configPath, read.raw, &backup, &error)) {
                    usable = true;
                    backupPath = backup;
                }
            }
            break;
        case SharedData::ReadStatus::Corrupt:
            // readJsonForUpdate 已把原始字节备份到带摘要的 .bak。
            usable = true;
            backupPath = read.backupPath;
            break;
        case SharedData::ReadStatus::IoError:
            // 读取失败或备份失败：保留默认值在内存中，绝不写盘覆盖。
            error = read.error;
            break;
        }
        if (usable) {
            QJsonObject merged = defaults();
            for (auto it = loaded.constBegin(); it != loaded.constEnd(); ++it) {
                merged.insert(it.key(), it.value());
            }
            m_values = merged;
            if (!backupPath.isEmpty()) {
                m_lastBackupPath = backupPath;
            }
            if (!existed || merged != loaded) {
                QString writeError;
                if (!SharedData::atomicWriteJsonObject(m_configPath, merged, &writeError)) {
                    error = writeError;
                }
            }
        }
    } else {
        // 只读目录或锁暂时不可用：仍尽量恢复已有偏好，但不写盘，避免覆盖其他实例。
        error = lock.errorString();
        QFile file(m_configPath);
        if (file.open(QIODevice::ReadOnly)) {
            QJsonParseError parseError;
            const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
            if (parseError.error == QJsonParseError::NoError && document.isObject()) {
                QJsonObject merged = defaults();
                const QJsonObject loaded = document.object();
                for (auto it = loaded.constBegin(); it != loaded.constEnd(); ++it) {
                    merged.insert(it.key(), it.value());
                }
                m_values = merged;
            }
        }
    }
    m_lastError = error;
}

bool AppConfig::flushLocked(int timeoutMs, bool *busy, QString *error)
{
    *busy = false;
    error->clear();
    SharedData::JsonLock lock;
    SharedData::LockOptions options;
    options.timeoutMs = qMax(0, timeoutMs);
    if (!lock.lock(m_configPath, options)) {
        *busy = lock.timedOut();
        *error = lock.errorString();
        return false;
    }

    const SharedData::ReadResult read = SharedData::readJsonForUpdate(m_configPath);
    bool usable = false;
    bool existed = false;
    QJsonObject latest;
    QString backupPath;
    switch (read.status) {
    case SharedData::ReadStatus::Missing:
        usable = true;
        break;
    case SharedData::ReadStatus::Ok:
        if (read.document.isObject()) {
            usable = true;
            existed = true;
            latest = read.document.object();
        } else {
            QString backup;
            QString backupError;
            if (SharedData::backupCorruptFile(m_configPath, read.raw, &backup, &backupError)) {
                usable = true;
                backupPath = backup;
            } else {
                *error = QStringLiteral("配置文件损坏且无法备份: %1").arg(backupError);
            }
        }
        break;
    case SharedData::ReadStatus::Corrupt:
        usable = true;
        backupPath = read.backupPath;
        break;
    case SharedData::ReadStatus::IoError:
        *error = read.error;
        break;
    }
    if (!usable) {
        return false;
    }
    if (!backupPath.isEmpty()) {
        m_lastBackupPath = backupPath;
    }

    // 只提交本窗口真正改动的键：先以磁盘最新内容为基线，再叠加 pending。
    // 文件缺失或刚重建时，以本窗口当前快照为基线，保留本窗口此前的偏好。
    const QJsonObject base = existed ? latest : m_values;
    QJsonObject updated = defaults();
    for (auto it = base.constBegin(); it != base.constEnd(); ++it) {
        updated.insert(it.key(), it.value());
    }
    for (auto it = m_pending.constBegin(); it != m_pending.constEnd(); ++it) {
        updated.insert(it.key(), it.value());
    }
    if (!existed || updated != latest) {
        QString writeError;
        if (!SharedData::atomicWriteJsonObject(m_configPath, updated, &writeError)) {
            *error = writeError;
            return false;
        }
    }
    m_pending = QJsonObject();
    return true;
}

bool AppConfig::flushPending(int timeoutMs)
{
    bool savedOk = false;
    bool busy = false;
    QString error;
    QString backupPath;
    quint64 stopToken = 0;
    quint64 startToken = 0;
    int retryDelay = 0;
    {
        const QMutexLocker locker(&m_mutex);
        if (m_pending.isEmpty()) {
            m_lastError.clear();
            return true;
        }
        const QString previousBackup = m_lastBackupPath;
        savedOk = flushLocked(timeoutMs, &busy, &error);
        if (m_lastBackupPath != previousBackup) {
            backupPath = m_lastBackupPath;
        }
        if (savedOk) {
            m_lastError.clear();
            m_retryScheduled = false;
            stopToken = ++m_retryToken;
        } else {
            m_lastError = error.isEmpty() ? QStringLiteral("保存应用设置失败") : error;
            if (!m_paused) {
                m_retryScheduled = true;
                startToken = ++m_retryToken;
                retryDelay = busy ? BusyRetryDelayMs : ErrorRetryDelayMs;
            }
        }
    }

    if (savedOk) {
        applyStopRetry(stopToken);
        if (!backupPath.isEmpty()) {
            emit corruptBackupCreated(backupPath);
        }
        emit saved();
        return true;
    }
    if (!backupPath.isEmpty()) {
        emit corruptBackupCreated(backupPath);
    }
    if (!busy) {
        // 锁被占用属于正常竞争，只静默重试；真实错误才通知界面。
        emit saveFailed(error.isEmpty() ? QStringLiteral("保存应用设置失败") : error);
    }
    if (startToken != 0) {
        applyStartRetry(startToken, retryDelay);
    }
    return false;
}

void AppConfig::setPersistencePaused(bool paused)
{
    quint64 token = 0;
    bool start = false;
    {
        const QMutexLocker locker(&m_mutex);
        if (m_paused == paused) {
            return;
        }
        m_paused = paused;
        if (paused) {
            m_retryScheduled = false;
            token = ++m_retryToken;
        } else if (!m_pending.isEmpty()) {
            m_retryScheduled = true;
            token = ++m_retryToken;
            start = true;
        }
    }
    if (paused) {
        applyStopRetry(token);
    } else if (start) {
        applyStartRetry(token, 0);
    }
}

void AppConfig::discardPendingChanges()
{
    quint64 token = 0;
    {
        const QMutexLocker locker(&m_mutex);
        m_pending = QJsonObject();
        m_retryScheduled = false;
        token = ++m_retryToken;
        m_lastError.clear();
        // 丢弃后 value() 不应继续返回未落盘的改动：尽力把内存快照回退到磁盘内容。
        QFile file(m_configPath);
        if (file.open(QIODevice::ReadOnly)) {
            QJsonParseError parseError;
            const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
            if (parseError.error == QJsonParseError::NoError && document.isObject()) {
                QJsonObject loaded = defaults();
                const QJsonObject object = document.object();
                for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
                    loaded.insert(it.key(), it.value());
                }
                m_values = loaded;
            }
        }
    }
    applyStopRetry(token);
}

void AppConfig::applyStartRetry(quint64 token, int delayMs)
{
    if (QThread::currentThread() == thread()) {
        const QMutexLocker locker(&m_mutex);
        if (m_retryScheduled && m_retryToken == token && !m_paused) {
            m_retry.start(qMax(0, delayMs));
        }
        return;
    }
    // 其他线程只投递请求：QTimer 只能在拥有线程启动；token 防止过期请求覆盖新状态。
    QMetaObject::invokeMethod(
        this,
        [this, token, delayMs]() {
            const QMutexLocker locker(&m_mutex);
            if (m_retryScheduled && m_retryToken == token && !m_paused) {
                m_retry.start(qMax(0, delayMs));
            }
        },
        Qt::QueuedConnection);
}

void AppConfig::applyStopRetry(quint64 token)
{
    if (QThread::currentThread() == thread()) {
        const QMutexLocker locker(&m_mutex);
        if (m_retryToken == token) {
            m_retry.stop();
        }
        return;
    }
    QMetaObject::invokeMethod(
        this,
        [this, token]() {
            const QMutexLocker locker(&m_mutex);
            if (m_retryToken == token) {
                m_retry.stop();
            }
        },
        Qt::QueuedConnection);
}

QJsonObject AppConfig::defaults()
{
    return {
        {"theme", "dark"},
        {"font_size", 11},
        // 0 = 未配置，启动时按屏幕 60% x 70% 自适应（对齐 python config/defaults.py）
        {"window_width", 0},
        {"window_height", 0},
        {"window_maximized", false},
        {"window_pin_top", false},
        {"encoding", "UTF-8"},
        {"tx_encoding", "UTF-8"},
        {"send_hex", false},
        {"send_crlf", true},
        {"tx_echo_enabled", true},
        {"auto_save_enabled", false},
        {"ts_color_dark", "#00CC00"},
        {"ts_color_light", "#008C00"},
        {"buffer_size_mb", 64},
        {"keep_awake", false},
        {"scroll_mode", "manual"},
        {"auto_reconnect", false},
        {"auto_save_dir", "auto-gen/uart-log"},
        {"ts_enabled", false},
        {"ts_format", "yyyy-MM-dd hh:mm:ss.xxx"},
        {"tx_line_ending", "\r\n"},
        {"ext_cmd_enabled", false},
    };
}
