#include "shareddata.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QLockFile>
#include <QSaveFile>
#include <QThread>
#include <QTimer>

#include <utility>

namespace SharedData {

namespace {

constexpr unsigned long kLockPollMs = 4;

QString readError(const QString &path, const QFile &file)
{
    return QStringLiteral("无法读取 %1: %2").arg(path, file.errorString());
}

QString writeErrorText(const QString &path, const QString &detail)
{
    return detail.isEmpty() ? QStringLiteral("写入失败: %1").arg(path)
                            : QStringLiteral("写入失败: %1: %2").arg(path, detail);
}

} // namespace

// ---------- JsonLock ----------

JsonLock::~JsonLock()
{
    unlock();
}

JsonLock::JsonLock(JsonLock &&other) noexcept
    : m_lockFile(other.m_lockFile),
      m_timedOut(other.m_timedOut),
      m_error(std::move(other.m_error))
{
    other.m_lockFile = nullptr;
    other.m_timedOut = false;
}

JsonLock &JsonLock::operator=(JsonLock &&other) noexcept
{
    if (this != &other) {
        unlock();
        m_lockFile = other.m_lockFile;
        m_timedOut = other.m_timedOut;
        m_error = std::move(other.m_error);
        other.m_lockFile = nullptr;
        other.m_timedOut = false;
    }
    return *this;
}

bool JsonLock::lock(const QString &dataPath, const LockOptions &options)
{
    unlock();
    m_timedOut = false;
    m_error.clear();
    if (dataPath.isEmpty()) {
        m_error = QStringLiteral("不能锁定空路径");
        return false;
    }
    const QFileInfo info(dataPath);
    if (!QDir().mkpath(info.absolutePath())) {
        m_error = QStringLiteral("无法创建目录: %1").arg(info.absolutePath());
        return false;
    }

    auto *lockFile = new QLockFile(dataPath + QStringLiteral(".lock"));
    lockFile->setStaleLockTime(options.staleLockMs);
    QElapsedTimer elapsed;
    elapsed.start();
    for (;;) {
        if (lockFile->tryLock(0)) {
            m_lockFile = lockFile;
            return true;
        }
        const QLockFile::LockError code = lockFile->error();
        if (code != QLockFile::LockFailedError) {
            m_error = QStringLiteral("无法锁定 %1 (error %2)")
                          .arg(info.fileName())
                          .arg(static_cast<int>(code));
            delete lockFile;
            return false;
        }
        // 短暂竞争时避免 QLockFile 默认的长退避：每 4ms 重试一次（对齐上游）。
        if (elapsed.elapsed() >= qMax(0, options.timeoutMs)) {
            m_timedOut = true;
            m_error = QStringLiteral("%1 正在写入").arg(info.fileName());
            delete lockFile;
            return false;
        }
        QThread::msleep(kLockPollMs);
    }
}

void JsonLock::unlock()
{
    if (m_lockFile != nullptr) {
        m_lockFile->unlock();
        delete m_lockFile;
        m_lockFile = nullptr;
    }
}

QString JsonLock::lockPath() const
{
    return m_lockFile != nullptr ? m_lockFile->fileName() : QString();
}

// ---------- 原子写 ----------

bool atomicWriteFile(const QString &path, const QByteArray &payload,
                     QString *error, const WriteOptions &options)
{
    if (path.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("写入路径为空");
        }
        return false;
    }
    const QFileInfo info(path);
    if (!QDir().mkpath(info.absolutePath())) {
        if (error != nullptr) {
            *error = writeErrorText(path, QStringLiteral("无法创建目录 %1").arg(info.absolutePath()));
        }
        return false;
    }

    const int attempts = qMax(1, options.attempts);
    int delay = qMax(0, options.firstRetryDelayMs);
    const int maxDelay = qMax(delay, options.maxRetryDelayMs);
    QString lastError;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        QSaveFile file(path);
        if (!file.open(QIODevice::WriteOnly)) {
            lastError = file.errorString();
        } else {
            const qint64 written = file.write(payload);
            if (written != payload.size()) {
                lastError = file.errorString().isEmpty() ? QStringLiteral("写入不完整")
                                                         : file.errorString();
                file.cancelWriting();
            } else if (file.commit()) {
                if (error != nullptr) {
                    error->clear();
                }
                return true;
            } else {
                lastError = file.errorString();
                // Windows 下其他进程短暂打开旧文件时替换会失败；丢弃临时文件后重试。
                file.cancelWriting();
            }
        }
        if (attempt + 1 < attempts) {
            QThread::msleep(static_cast<unsigned long>(delay));
            delay = qMin(delay * 2, maxDelay);
        }
    }
    if (error != nullptr) {
        *error = writeErrorText(path, lastError);
    }
    return false;
}

bool atomicWriteJson(const QString &path, const QJsonDocument &document,
                     QString *error, const WriteOptions &options)
{
    return atomicWriteFile(path, document.toJson(QJsonDocument::Indented), error, options);
}

bool atomicWriteJsonObject(const QString &path, const QJsonObject &object,
                           QString *error, const WriteOptions &options)
{
    return atomicWriteJson(path, QJsonDocument(object), error, options);
}

bool atomicWriteJsonArray(const QString &path, const QJsonArray &array,
                          QString *error, const WriteOptions &options)
{
    return atomicWriteJson(path, QJsonDocument(array), error, options);
}

bool atomicWriteJsonValue(const QString &path, const QJsonValue &value,
                          QString *error, const WriteOptions &options)
{
    if (value.isObject()) {
        return atomicWriteJsonObject(path, value.toObject(), error, options);
    }
    if (value.isArray()) {
        return atomicWriteJsonArray(path, value.toArray(), error, options);
    }
    if (error != nullptr) {
        *error = QStringLiteral("JSON 顶层必须是对象或数组: %1").arg(path);
    }
    return false;
}

// ---------- 损坏备份与读改写 ----------

QString backupPathFor(const QString &path, const QByteArray &raw)
{
    const QByteArray digest = QCryptographicHash::hash(raw, QCryptographicHash::Sha256).toHex();
    return path + QLatin1Char('.') + QString::fromLatin1(digest.left(16)) + QStringLiteral(".bak");
}

bool backupCorruptFile(const QString &path, const QByteArray &raw,
                       QString *backupPath, QString *error)
{
    const QString backup = backupPathFor(path, raw);
    QFile existing(backup);
    if (existing.exists()) {
        // 重试同一份损坏数据时复用既有备份；内容不一致必须中止，不能覆盖原备份。
        if (!existing.open(QIODevice::ReadOnly)) {
            if (error != nullptr) {
                *error = readError(backup, existing);
            }
            return false;
        }
        const QByteArray previous = existing.readAll();
        const bool readOk = existing.error() == QFileDevice::NoError;
        existing.close();
        if (!readOk) {
            if (error != nullptr) {
                *error = QStringLiteral("读取损坏配置备份失败: %1").arg(backup);
            }
            return false;
        }
        if (previous != raw) {
            if (error != nullptr) {
                *error = QStringLiteral("备份内容不匹配: %1").arg(backup);
            }
            return false;
        }
        if (backupPath != nullptr) {
            *backupPath = backup;
        }
        return true;
    }
    if (!atomicWriteFile(backup, raw, error)) {
        return false;
    }
    if (backupPath != nullptr) {
        *backupPath = backup;
    }
    return true;
}

ReadResult readJsonForUpdate(const QString &path)
{
    ReadResult result;
    QFile file(path);
    if (!file.exists()) {
        result.status = ReadStatus::Missing;
        return result;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        if (!QFileInfo::exists(path)) {
            // 刚被删除：按缺失处理，可以安全重建。
            result.status = ReadStatus::Missing;
            return result;
        }
        result.status = ReadStatus::IoError;
        result.error = readError(path, file);
        return result;
    }
    result.raw = file.readAll();
    const bool readOk = file.error() == QFileDevice::NoError;
    const QString openError = file.errorString();
    file.close();
    if (!readOk) {
        result.status = ReadStatus::IoError;
        result.error = QStringLiteral("无法读取 %1: %2").arg(path, openError);
        result.raw.clear();
        return result;
    }

    QJsonParseError parseError;
    result.document = QJsonDocument::fromJson(result.raw, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        // 空文件、截断文件、非 JSON 内容：先备份原始字节，再由调用方决定重建。
        result.status = ReadStatus::Corrupt;
        result.error = QStringLiteral("%1 格式损坏: %2").arg(path, parseError.errorString());
        QString backupError;
        if (!backupCorruptFile(path, result.raw, &result.backupPath, &backupError)) {
            result.status = ReadStatus::IoError;
            result.error = QStringLiteral("配置文件损坏且无法备份: %1").arg(backupError);
            result.backupPath.clear();
        }
        return result;
    }
    result.status = ReadStatus::Ok;
    return result;
}

// ---------- SharedJson ----------

SharedJson::SharedJson(const QString &path, DefaultFactory defaults, Normalizer normalize,
                       QObject *parent)
    : QObject(parent),
      m_path(path),
      m_defaults(std::move(defaults)),
      m_normalize(std::move(normalize))
{
    m_data = m_defaults ? m_defaults() : QJsonValue(QJsonObject());
    reload();
}

QJsonValue SharedJson::data() const
{
    const QMutexLocker locker(&m_mutex);
    return m_data;
}

QString SharedJson::lastError() const
{
    const QMutexLocker locker(&m_mutex);
    return m_lastError;
}

bool SharedJson::lastUpdateTimedOut() const
{
    const QMutexLocker locker(&m_mutex);
    return m_lastUpdateTimedOut;
}

void SharedJson::setError(const QString &error) const
{
    const QMutexLocker locker(&m_mutex);
    m_lastError = error;
    m_lastUpdateTimedOut = false;
}

void SharedJson::setData(const QJsonValue &data)
{
    bool didChange = false;
    {
        const QMutexLocker locker(&m_mutex);
        if (m_data != data) {
            m_data = data;
            didChange = true;
        }
    }
    if (didChange) {
        emit changed();
    }
}

bool SharedJson::reload()
{
    QJsonValue value;
    QFile file(m_path);
    if (!file.exists()) {
        value = m_defaults ? m_defaults() : QJsonValue(QJsonObject());
    } else {
        if (!file.open(QIODevice::ReadOnly)) {
            if (!QFileInfo::exists(m_path)) {
                value = m_defaults ? m_defaults() : QJsonValue(QJsonObject());
            } else {
                setError(readError(m_path, file));
                return false;
            }
        } else {
            const QByteArray raw = file.readAll();
            const bool readOk = file.error() == QFileDevice::NoError;
            const QString openError = file.errorString();
            file.close();
            if (!readOk) {
                setError(QStringLiteral("无法读取 %1: %2").arg(m_path, openError));
                return false;
            }
            QJsonParseError parseError;
            const QJsonDocument document = QJsonDocument::fromJson(raw, &parseError);
            if (parseError.error != QJsonParseError::NoError) {
                setError(QStringLiteral("%1 格式损坏: %2").arg(m_path, parseError.errorString()));
                return false;
            }
            if (document.isObject()) {
                value = document.object();
            } else if (document.isArray()) {
                value = document.array();
            } else {
                setError(QStringLiteral("%1 顶层必须是对象或数组").arg(m_path));
                return false;
            }
            if (m_normalize) {
                QJsonValue normalized;
                QString normalizeError;
                if (!m_normalize(value, &normalized, &normalizeError)) {
                    setError(normalizeError.isEmpty()
                                 ? QStringLiteral("%1 内容不合法").arg(m_path)
                                 : normalizeError);
                    return false;
                }
                value = normalized;
            }
        }
    }

    bool didChange = false;
    {
        const QMutexLocker locker(&m_mutex);
        if (m_data != value) {
            m_data = value;
            didChange = true;
        }
        m_lastError.clear();
        m_lastUpdateTimedOut = false;
    }
    if (didChange) {
        emit changed();
    }
    return true;
}

bool SharedJson::normalizeOrBackup(const QByteArray &raw, const QJsonValue &input,
                                   bool *existed, QJsonValue *value, QString *error)
{
    QJsonValue normalized = input;
    if (m_normalize) {
        QString normalizeError;
        if (!m_normalize(input, &normalized, &normalizeError)) {
            // 归一化失败与解析失败同等对待：先备份原始字节，再按默认值重建。
            QString backupPath;
            QString backupError;
            if (!backupCorruptFile(m_path, raw, &backupPath, &backupError)) {
                if (error != nullptr) {
                    *error = QStringLiteral("共享数据无法备份: %1").arg(backupError);
                }
                return false;
            }
            normalized = m_defaults ? m_defaults() : QJsonValue(QJsonObject());
            *existed = false;
        } else {
            *existed = true;
        }
    } else {
        *existed = true;
    }
    *value = normalized;
    return true;
}

bool SharedJson::readLatestForUpdate(QJsonValue *value, bool *existed, QString *error)
{
    *existed = false;
    const ReadResult read = readJsonForUpdate(m_path);
    if (read.status == ReadStatus::Missing) {
        *value = m_defaults ? m_defaults() : QJsonValue(QJsonObject());
        return true;
    }
    if (read.status == ReadStatus::Corrupt) {
        // readJsonForUpdate 已完成备份；用默认值作为重建基础。
        *value = m_defaults ? m_defaults() : QJsonValue(QJsonObject());
        return true;
    }
    if (read.status == ReadStatus::IoError) {
        if (error != nullptr) {
            *error = read.error;
        }
        return false;
    }

    if (read.document.isObject()) {
        return normalizeOrBackup(read.raw, QJsonValue(read.document.object()), existed, value, error);
    }
    if (read.document.isArray()) {
        return normalizeOrBackup(read.raw, QJsonValue(read.document.array()), existed, value, error);
    }
    // 合法 JSON 但顶层既不是对象也不是数组（例如 null/数字/字符串）：按损坏处理并备份。
    QString backupPath;
    QString backupError;
    if (!backupCorruptFile(m_path, read.raw, &backupPath, &backupError)) {
        if (error != nullptr) {
            *error = QStringLiteral("共享数据无法备份: %1").arg(backupError);
        }
        return false;
    }
    *value = m_defaults ? m_defaults() : QJsonValue(QJsonObject());
    return true;
}

bool SharedJson::update(const Updater &updater, int lockTimeoutMs)
{
    if (!updater) {
        setError(QStringLiteral("缺少更新函数"));
        return false;
    }
    QJsonValue updated;
    bool didChange = false;
    {
        const QMutexLocker locker(&m_mutex);
        m_lastUpdateTimedOut = false;
        JsonLock lock;
        LockOptions lockOptions;
        lockOptions.timeoutMs = qMax(0, lockTimeoutMs);
        if (!lock.lock(m_path, lockOptions)) {
            m_lastError = lock.errorString();
            m_lastUpdateTimedOut = lock.timedOut();
            return false;
        }
        QJsonValue latest;
        bool existed = false;
        QString error;
        if (!readLatestForUpdate(&latest, &existed, &error)) {
            m_lastError = error.isEmpty() ? QStringLiteral("读取共享数据失败: %1").arg(m_path) : error;
            return false;
        }
        if (!updater(latest, &updated, &error)) {
            m_lastError = error;
            return false;
        }
        if (!updated.isObject() && !updated.isArray()) {
            m_lastError = QStringLiteral("更新后的 JSON 顶层必须是对象或数组");
            return false;
        }
        if (!existed || updated != latest) {
            if (!atomicWriteJsonValue(m_path, updated, &error)) {
                m_lastError = error;
                return false;
            }
        }
        if (m_data != updated) {
            m_data = updated;
            didChange = true;
        }
        m_lastError.clear();
    }
    if (didChange) {
        emit changed();
    }
    return true;
}

// ---------- SharedDataWatcher ----------

SharedDataWatcher::SharedDataWatcher(QObject *parent)
    : QObject(parent),
      m_watcher(new QFileSystemWatcher(this)),
      m_pending(new QTimer(this)),
      m_fallback(new QTimer(this))
{
    m_pending->setSingleShot(true);
    connect(m_watcher, &QFileSystemWatcher::directoryChanged,
            this, &SharedDataWatcher::onDirectoryChanged);
    connect(m_pending, &QTimer::timeout, this, [this]() { checkNow(false); });
    connect(m_fallback, &QTimer::timeout, this, [this]() {
        if (!m_active) {
            return;
        }
        // 定时补查也消费已合并的通知，避免同一目录紧接着再扫描一次。
        m_pending->stop();
        checkNow(true);
    });
}

SharedDataWatcher::~SharedDataWatcher()
{
    stop();
}

void SharedDataWatcher::addDirectory(const QString &directory, Refresh refresh)
{
    const QString normalized = QDir::cleanPath(QFileInfo(directory).absoluteFilePath());
    for (Target &target : m_targets) {
        if (target.directory == normalized) {
            target.refresh = std::move(refresh);
            m_versions.remove(normalized);
            if (m_active) {
                checkNow(true);
            }
            return;
        }
    }
    m_targets.append(Target{normalized, std::move(refresh)});
    if (m_active) {
        checkNow(true);
    }
}

void SharedDataWatcher::start(int debounceMs, int fallbackMs)
{
    m_debounceMs = qMax(0, debounceMs);
    m_active = true;
    m_watcher->blockSignals(false);
    m_fallback->start(qMax(1, fallbackMs));
    // 首轮强制检查全部目录，建立版本并注册监听。
    checkNow(true);
}

void SharedDataWatcher::stop()
{
    m_active = false;
    m_fallback->stop();
    m_pending->stop();
    m_pendingCheck = false;
    m_watcher->blockSignals(true);
    const QStringList paths = m_watcher->directories();
    if (!paths.isEmpty()) {
        m_watcher->removePaths(paths);
    }
    m_dirty.clear();
    m_versions.clear();
}

void SharedDataWatcher::onDirectoryChanged(const QString &name)
{
    if (!m_active) {
        return;
    }
    m_dirty.insert(QDir::cleanPath(name));
    if (!m_pending->isActive()) {
        m_pending->start(m_debounceMs);
    }
}

void SharedDataWatcher::checkNow(bool scanAll)
{
    if (!m_active) {
        return;
    }
    if (scanAll) {
        m_pending->stop();
    }
    if (m_checking) {
        // 回调内部再次触发检查（例如刷新时同步保存引发目录通知）：合并后补一轮全量。
        m_pendingCheck = true;
        return;
    }
    m_checking = true;
    bool full = scanAll;
    for (;;) {
        check(full);
        if (!m_active || !m_pendingCheck) {
            break;
        }
        m_pendingCheck = false;
        full = true;
    }
    m_checking = false;
}

void SharedDataWatcher::check(bool full)
{
    const QSet<QString> dirty = m_dirty;
    m_dirty.clear();
    QSet<QString> watched;
    const QStringList watchedList = m_watcher->directories();
    for (const QString &name : watchedList) {
        watched.insert(QDir::cleanPath(name));
    }

    for (const Target &callback : m_targets) {
        if (!m_active) {
            return;
        }
        const QString &directory = callback.directory;
        const QString parent = QFileInfo(directory).absolutePath();
        if (!full && !dirty.contains(directory)) {
            // 父目录通知只需补查尚未开始独立监听的子目录。
            if (watched.contains(directory) || !dirty.contains(parent)) {
                continue;
            }
        }

        // 尚未保存过的历史目录可能不存在，先监听其父目录。
        const QFileInfo dirInfo(directory);
        const QString target = (dirInfo.exists() && dirInfo.isDir()) ? directory : parent;
        bool added = false;
        if (!watched.contains(target)) {
            added = m_watcher->addPath(target);
            if (added) {
                watched.insert(target);
            }
        }

        QHash<QString, FileVersion> version;
        bool scanFailed = false;
        if (target == directory) {
            if (!QFileInfo(directory).isDir()) {
                scanFailed = true;
            } else {
                const QDir dir(directory);
                const QStringList names = dir.entryList(QDir::Files);
                for (const QString &name : names) {
                    if (!name.endsWith(QStringLiteral(".json"))) {
                        continue;
                    }
                    const QFileInfo info(dir.filePath(name));
                    if (!info.exists()) {
                        // 扫描期间发生了删除/原子替换导致文件短暂消失：下次补查重读。
                        scanFailed = true;
                        break;
                    }
                    version.insert(name, FileVersion{info.lastModified().toMSecsSinceEpoch(), info.size()});
                }
            }
        }
        if (scanFailed) {
            // 失败时移除版本记录，下次补查即使元数据恰好相同也强制重读。
            m_versions.remove(directory);
            continue;
        }

        // 部分文件系统的修改时间精度不足，收到目录通知时仍要读最新内容。
        const bool forced = dirty.contains(directory) || (added && target == directory)
            || !m_versions.contains(directory) || m_versions.value(directory) != version;
        if (!forced) {
            continue;
        }
        bool ok = true;
        if (callback.refresh) {
            ok = callback.refresh();
        }
        if (!m_active) {
            // 回调内调用了 stop()：不再写版本/发通知。
            return;
        }
        if (!ok) {
            m_versions.remove(directory);
        } else {
            m_versions.insert(directory, version);
            emit refreshed(directory);
        }
    }
}

} // namespace SharedData
