#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QMutex>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>

class QFileSystemWatcher;
class QLockFile;
class QTimer;

// 跨进程共享 JSON 的底层设施：
//  - JsonLock：整段读-改-写期间持有 <文件>.lock（QLockFile），支持短暂等待；
//  - atomicWrite*：同目录临时文件 + 原子替换，Windows 短暂占用时退避重试；
//  - readJsonForUpdate：只读文件；损坏时先把原始字节备份到带内容摘要的 .bak；
//  - SharedJson：保留进程内快照，基于锁内最新内容提交并通知界面；
//  - SharedDataWatcher：监听目录（兼容文件首次创建与原子替换），防抖 + 周期补查。
namespace SharedData {

struct WriteOptions {
    int attempts = 6;
    int firstRetryDelayMs = 15;
    int maxRetryDelayMs = 100;
};

struct LockOptions {
    int timeoutMs = 0;      // 0 = 只尝试一次；>0 = 在预算内每 4ms 重试
    int staleLockMs = 30000; // 与 QLockFile 默认值一致，用于进程崩溃后的陈旧锁回收
};

class JsonLock final
{
public:
    JsonLock() = default;
    ~JsonLock();
    JsonLock(const JsonLock &) = delete;
    JsonLock &operator=(const JsonLock &) = delete;
    JsonLock(JsonLock &&other) noexcept;
    JsonLock &operator=(JsonLock &&other) noexcept;

    // dataPath 为受保护的数据文件（如 auto-gen/app.json），锁文件为 dataPath + ".lock"。
    // 返回 false 时：timedOut() == true 表示其他实例正在写，可稍后重试；
    //             timedOut() == false 表示目录/锁文件本身的真实 IO 错误。
    bool lock(const QString &dataPath, const LockOptions &options = {});
    void unlock();
    bool isLocked() const { return m_lockFile != nullptr; }
    bool timedOut() const { return m_timedOut; }
    QString errorString() const { return m_error; }
    QString lockPath() const;

private:
    void reset();
    QLockFile *m_lockFile = nullptr;
    bool m_timedOut = false;
    QString m_error;
};

enum class ReadStatus {
    Ok,      // 文件存在且是合法 JSON（顶层类型由调用方校验）
    Missing, // 文件不存在，可重建
    Corrupt, // JSON 解析失败；原始字节已成功备份到 backupPath
    IoError  // 读取失败，或文件损坏但备份失败/备份不匹配：调用方必须中止写入
};

struct ReadResult {
    ReadStatus status = ReadStatus::IoError;
    QByteArray raw;
    QJsonDocument document;
    QString backupPath;
    QString error;
    bool ok() const { return status == ReadStatus::Ok || status == ReadStatus::Missing; }
};

// 损坏备份文件名：<文件名>.<sha256(raw) 前 16 位十六进制>.bak，与上游一致。
QString backupPathFor(const QString &path, const QByteArray &raw);

// 把损坏内容原样备份。同名备份已存在时：内容相同则复用，不同则失败且绝不覆盖。
// 备份写入本身是原子的，并带占用重试。
bool backupCorruptFile(const QString &path, const QByteArray &raw,
                       QString *backupPath = nullptr, QString *error = nullptr);

// 只读，不修改目标文件。Corrupt 时已完成 .bak 备份；备份失败则返回 IoError。
ReadResult readJsonForUpdate(const QString &path);

bool atomicWriteFile(const QString &path, const QByteArray &payload,
                     QString *error = nullptr, const WriteOptions &options = {});
bool atomicWriteJson(const QString &path, const QJsonDocument &document,
                     QString *error = nullptr, const WriteOptions &options = {});
bool atomicWriteJsonObject(const QString &path, const QJsonObject &object,
                           QString *error = nullptr, const WriteOptions &options = {});
bool atomicWriteJsonArray(const QString &path, const QJsonArray &array,
                          QString *error = nullptr, const WriteOptions &options = {});
// 顶层必须是对象或数组；其他类型返回 false。
bool atomicWriteJsonValue(const QString &path, const QJsonValue &value,
                          QString *error = nullptr, const WriteOptions &options = {});

// 共享 JSON 快照。归一化/默认值构造与上游 SharedJson 对应：
// 读文件失败或格式不对时保留旧快照（reload 返回 false），不修改磁盘。
class SharedJson : public QObject
{
    Q_OBJECT
public:
    using DefaultFactory = std::function<QJsonValue()>;
    // 返回 false 表示数据不合法（按损坏处理）；normalized 为归一化后的对象/数组。
    using Normalizer = std::function<bool(const QJsonValue &input, QJsonValue *normalized, QString *error)>;
    // latest：锁内读到的最新值（缺失/损坏时为默认值）。
    // 返回 false 表示放弃本次写入（如版本冲突）；返回 true 时 updated 必须是对象或数组。
    using Updater = std::function<bool(const QJsonValue &latest, QJsonValue *updated, QString *error)>;

    SharedJson(const QString &path, DefaultFactory defaults, Normalizer normalize, QObject *parent = nullptr);

    QString path() const { return m_path; }
    QJsonValue data() const;
    QString lastError() const;

    // 无锁读取（读者只会看到完整的旧版或新版）；缺失时采用默认值。
    bool reload();

    // 可复用的跨进程“读-改-写”事务：持锁读取最新值（缺失/损坏重建前先备份），
    // 交给 updater 计算新值，原子写入；成功后更新快照并在锁外发出 changed()。
    // 失败时不写盘、不改快照；lastError() 给出原因（锁被占用时 also busy）。
    bool update(const Updater &updater, int lockTimeoutMs = 0);
    bool lastUpdateTimedOut() const;

    // 用已经提交的值刷新进程内快照（history 类在 flush 成功后调用）。
    void setData(const QJsonValue &data);

signals:
    void changed();

private:
    bool readLatestForUpdate(QJsonValue *value, bool *existed, QString *error);
    bool normalizeOrBackup(const QByteArray &raw, const QJsonValue &input,
                           bool *existed, QJsonValue *value, QString *error);
    void setError(const QString &error) const;

    QString m_path;
    DefaultFactory m_defaults;
    Normalizer m_normalize;
    mutable QMutex m_mutex;
    QJsonValue m_data;
    mutable QString m_lastError;
    mutable bool m_lastUpdateTimedOut = false;
};

// 可靠目录监听（对齐上游 SharedDataWatcher）：
//  - 监听目录本身；目录尚不存在时监听父目录，等它被首次创建；
//  - 目录通知去抖合并，定时器补查漏报，并兼容原子替换/首次创建；
//  - 回调返回 false 时不记录版本，下一次补查强制重读（文件被短暂占用时不会卡死）；
//  - 回调在拥有线程（通常是 GUI 线程）执行，只做读盘刷新，不要在回调里做重活。
class SharedDataWatcher : public QObject
{
    Q_OBJECT
public:
    using Refresh = std::function<bool()>; // 返回 false 表示本次读取失败，稍后重试

    explicit SharedDataWatcher(QObject *parent = nullptr);
    ~SharedDataWatcher() override;

    // directory 不需要事先存在；重复添加同一目录会替换回调。
    void addDirectory(const QString &directory, Refresh refresh);
    void start(int debounceMs = 15, int fallbackMs = 1000);
    void stop();
    bool isActive() const { return m_active; }
    // scanAll == true 时忽略脏目录集合，立即检查全部回调（并消费已合并的通知）。
    void checkNow(bool scanAll = false);

signals:
    void refreshed(const QString &directory);

private:
    struct Target {
        QString directory;
        Refresh refresh;
    };
    struct FileVersion {
        qint64 modifiedMs = 0;
        qint64 size = -1;
        bool operator==(const FileVersion &other) const
        {
            return modifiedMs == other.modifiedMs && size == other.size;
        }
    };

    void check(bool full);
    void onDirectoryChanged(const QString &name);

    QFileSystemWatcher *m_watcher = nullptr;
    QTimer *m_pending = nullptr;
    QTimer *m_fallback = nullptr;
    QVector<Target> m_targets;
    QSet<QString> m_dirty;
    QHash<QString, QHash<QString, FileVersion>> m_versions;
    int m_debounceMs = 15;
    bool m_active = false;
    bool m_checking = false;
    bool m_pendingCheck = false;
};

} // namespace SharedData
