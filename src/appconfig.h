#pragma once

#include <QJsonObject>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariant>
#include <QVariantMap>

// 应用设置（auto-gen/app.json）。
//
// 旧接口 value()/setValue()/configRoot() 保持兼容。持久化语义对齐 Easycom V1.1：
//  - 每次保存只提交本窗口真正改动的键：锁内重新读取最新文件，把 pending 合并进去再原子写，
//    不会用本窗口旧快照覆盖其他窗口已经保存的偏好；
//  - 文件损坏时先把原始字节备份为 app.json.<sha256 前 16 位>.bak，再重建默认值；
//    读取失败/备份失败时中止写入，绝不静默覆盖不完整配置；
//  - 锁被其他实例短暂占用时 setValue 不阻塞，pending 留给重试定时器（50ms）；
//  - 关闭流程：setPersistencePaused(true) 停用自动提交/重试，再 flushPending(预算)；
//    失败时由主窗口弹“放弃/取消”，取消后 setPersistencePaused(false) 恢复；
//    用户明确放弃时调用 discardPendingChanges()。
class AppConfig final : public QObject
{
    Q_OBJECT

public:
    // 默认配置目录：<applicationDirPath>/auto-gen
    explicit AppConfig(QObject *parent = nullptr);
    // 指定配置目录（测试/独立配置根目录）；配置文件为 <configRoot>/app.json
    explicit AppConfig(const QString &configRoot, QObject *parent = nullptr);
    ~AppConfig() override;

    // ---- 兼容旧接口 ----
    QVariant value(const QString &key, const QVariant &fallback = {}) const;
    void setValue(const QString &key, const QVariant &value);
    QString configRoot() const;

    // ---- 新增接口（线程安全；可从任意线程调用） ----
    // 一次提交多个键：同一次保存只写盘一次，避免中间状态被其他窗口读到。
    void setValues(const QVariantMap &changes);
    void saveSendOptions(bool hexEnabled, bool crlfEnabled);

    // 把待写改动提交到磁盘。timeoutMs 为等待其他实例释放锁的预算（0 = 只尝试一次）。
    // 返回 false 时 pending 保留、lastError() 有原因；未暂停时会自动安排重试（占用 50ms，其他错误 1s）。
    bool flushPending(int timeoutMs = 0);
    bool hasPendingChanges() const;

    // 暂停/恢复自动提交与重试（确认框运行嵌套事件循环期间使用）。显式 flushPending 在暂停时仍可写。
    // 恢复时若仍有 pending，会立即安排一次重试。
    void setPersistencePaused(bool paused);
    bool isPersistencePaused() const;
    // 丢弃 pending 并停止重试，同时把内存快照回退到磁盘上的已保存内容：
    // 仅在用户明确选择“放弃未保存的修改并关闭窗口”时调用。
    void discardPendingChanges();

    QString lastError() const;
    // 最近一次损坏重建前生成的 .bak 路径；没有则为空。
    QString lastBackupPath() const;
    QString configPath() const;
    // 当前进程内快照（包含尚未落盘的本地改动）。
    QJsonObject snapshot() const;

    static QJsonObject defaults();

signals:
    // 有 pending 的改动成功落盘后发出（在释放内部锁之后）。
    void saved();
    // 非锁占用类失败（读取/备份/磁盘错误）时发出；锁被占用时仅保留 pending 并静默重试。
    void saveFailed(const QString &message);
    // 保存过程中遇到损坏文件并成功生成 .bak 后发出。
    void corruptBackupCreated(const QString &backupPath);

private:
    void initialize();
    void load();
    bool flushLocked(int timeoutMs, bool *busy, QString *error, QString *backupPath);
    // 定时器的启动/停止只在其拥有线程执行；token 用于丢弃过期的排队请求。
    void applyStartRetry(quint64 token, int delayMs);
    void applyStopRetry(quint64 token);

    QString m_configRoot;
    QString m_configPath;
    mutable QMutex m_mutex;
    QJsonObject m_values;
    QJsonObject m_pending;
    bool m_paused = false;
    bool m_retryScheduled = false;
    quint64 m_retryToken = 0;
    QTimer m_retry;
    QString m_lastError;
    QString m_lastBackupPath;
};
