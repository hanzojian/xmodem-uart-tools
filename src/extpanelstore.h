#pragma once

// 扩展命令面板的持久化边界（移植自 Easycom V1.1 config/command_store.py）。
//
// 磁盘格式：
//   index.json      {"current": id, "next_id": n, "files": [{"id": 1, "note": ""}]}
//   cmd_<id>.json   [{"id": "stable", "text": "", "note": "", "hex": false, "crlf": true}]
//
// 兼容性：
// - 旧版 index.json 没有 next_id 时按 1 处理；旧版只有 text/hex/crlf 的行按
//   legacy-<序号> 赋予稳定 ID，note 缺省为空串。新增字段会被旧版读取器忽略。
// - 损坏的文件只报告错误，绝不覆盖：损坏时返回 Corrupt，由面板提示并重试。
//
// 并发：
// - 本文件是 header-only（无需修改 CMake）。所有写操作都在 index.json 对应的
//   QLockFile 锁内完成读-改-写，再用 QSaveFile 原子替换；
// - saveRows 以稳定行 ID 做三方合并（基线 / 本地编辑 / 磁盘最新），保留其他窗口
//   新增的行、采用本地删除与本地排序。面板只负责维护“基线快照”。

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLockFile>
#include <QSaveFile>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QVector>

#include <cmath>
#include <functional>
#include <utility>

namespace ExtPanel {

constexpr int MaxConfigs = 99;
constexpr int MaxRows = 99;

struct ConfigEntry {
    int id = 1;
    QString note;
};

struct RowData {
    QString id;
    QString text;
    QString note;
    bool hex = false;
    bool crlf = true;

    bool operator==(const RowData &other) const
    {
        return id == other.id && text == other.text && note == other.note
            && hex == other.hex && crlf == other.crlf;
    }
    bool operator!=(const RowData &other) const { return !(*this == other); }
};

class Store
{
public:
    enum class Status {
        Ok,
        Corrupt,
        IoError,
        Busy,
        ProfilesFull,
        RowsFull,
        ConfigDeleted,
    };

    struct Index {
        int current = 1;
        int nextId = 1;
        QVector<ConfigEntry> files;
    };

    struct IndexResult {
        Status status = Status::Ok;
        Index index;
        QString error;
        bool ok() const { return status == Status::Ok; }
    };

    struct RowsResult {
        Status status = Status::Ok;
        QVector<RowData> rows;
        QString error;
        bool ok() const { return status == Status::Ok; }
    };

    struct SaveResult {
        Status status = Status::Ok;
        QVector<RowData> merged;
        QString error;
        bool ok() const { return status == Status::Ok; }
    };

    explicit Store(const QString &directory)
        : m_dir(QDir(directory).absolutePath()),
          m_indexPath(QDir(m_dir).filePath(QStringLiteral("index.json")))
    {
        QDir().mkpath(m_dir);
    }

    QString directory() const { return m_dir; }
    QString indexPath() const { return m_indexPath; }
    QString configFilePath(int id) const
    {
        return QDir(m_dir).filePath(QStringLiteral("cmd_%1.json").arg(id));
    }

    // 读取并校验索引；索引丢失但目录里已有 cmd_*.json 时视为损坏（不能当成新配置覆盖）。
    IndexResult readIndex() const { return parseIndexFile(); }

    // 首次运行时在锁内落盘默认索引。已有命令行文件但索引缺失时不重建，保留原始数据。
    IndexResult ensureIndex() const
    {
        Status lockStatus = Status::Ok;
        QString lockError;
        LockGuard guard(lockPath(), 12, lockStatus, lockError);
        if (!guard.locked()) {
            IndexResult result;
            result.status = lockStatus;
            result.error = lockError;
            return result;
        }
        IndexResult result = parseIndexFile();
        if (!result.ok() || QFileInfo::exists(m_indexPath)) {
            return result;
        }
        QString error;
        if (!writeIndex(result.index, &error)) {
            result.status = Status::IoError;
            result.error = error;
        }
        return result;
    }

    // 读取某份配置的命令行；文件不存在视为空列表。旧行没有 id 时得到 legacy-<序号>。
    RowsResult readRows(int id) const
    {
        RowsResult result;
        QJsonDocument document;
        Status status = Status::Ok;
        QString error;
        bool missing = false;
        if (!readJsonFile(configFilePath(id), document, status, error, missing)) {
            if (missing) {
                return result;
            }
            result.status = status;
            result.error = error;
            return result;
        }
        if (!document.isArray()) {
            result.status = Status::Corrupt;
            result.error = QStringLiteral("invalid command list");
            return result;
        }
        const QJsonArray array = document.array();
        if (array.size() > MaxRows) {
            result.status = Status::Corrupt;
            result.error = QStringLiteral("command list exceeds %1 rows").arg(MaxRows);
            return result;
        }
        QSet<QString> seen;
        result.rows.reserve(array.size());
        for (int index = 0; index < array.size(); ++index) {
            if (!array.at(index).isObject()) {
                result.status = Status::Corrupt;
                result.error = QStringLiteral("invalid command list");
                result.rows.clear();
                return result;
            }
            const QJsonObject item = array.at(index).toObject();
            RowData row;
            if (item.contains(QStringLiteral("id"))) {
                if (!item.value(QStringLiteral("id")).isString()) {
                    result.status = Status::Corrupt;
                    result.error = QStringLiteral("invalid command row id");
                    result.rows.clear();
                    return result;
                }
                row.id = item.value(QStringLiteral("id")).toString();
            } else {
                // 旧文件没有行 ID。各窗口首次保存前也得到同一个稳定标识。
                row.id = QStringLiteral("legacy-%1").arg(index);
            }
            if (item.contains(QStringLiteral("text")) && !item.value(QStringLiteral("text")).isString()) {
                result.status = Status::Corrupt;
                result.error = QStringLiteral("invalid command row");
                result.rows.clear();
                return result;
            }
            row.text = item.value(QStringLiteral("text")).toString();
            if (item.contains(QStringLiteral("note")) && !item.value(QStringLiteral("note")).isString()) {
                result.status = Status::Corrupt;
                result.error = QStringLiteral("invalid command row note");
                result.rows.clear();
                return result;
            }
            row.note = item.value(QStringLiteral("note")).toString();
            row.hex = item.value(QStringLiteral("hex")).toBool(false);
            row.crlf = item.contains(QStringLiteral("crlf"))
                ? item.value(QStringLiteral("crlf")).toBool(false)
                : true;
            if (row.id.isEmpty() || seen.contains(row.id)) {
                result.status = Status::Corrupt;
                result.error = QStringLiteral("duplicate command row id");
                result.rows.clear();
                return result;
            }
            seen.insert(row.id);
            result.rows.append(row);
        }
        return result;
    }

    // 锁定并原子地修改索引。mutator 返回非 Ok 时整体中止且不写盘。
    using Mutator = std::function<Status(Index &index, QString &error, bool &changed)>;
    IndexResult mutateIndex(int lockTimeoutMs, const Mutator &mutator) const
    {
        IndexResult result;
        Status lockStatus = Status::Ok;
        QString lockError;
        LockGuard guard(lockPath(), lockTimeoutMs, lockStatus, lockError);
        if (!guard.locked()) {
            result.status = lockStatus;
            result.error = lockError;
            return result;
        }
        IndexResult loaded = parseIndexFile();
        if (!loaded.ok()) {
            result.status = loaded.status;
            result.error = loaded.error;
            return result;
        }
        Index index = loaded.index;
        bool changed = false;
        QString error;
        const Status status = mutator(index, error, changed);
        if (status != Status::Ok) {
            result.status = status;
            result.error = error;
            return result;
        }
        if (changed) {
            if (!writeIndex(index, &error)) {
                result.status = Status::IoError;
                result.error = error;
                return result;
            }
        }
        result.index = index;
        return result;
    }

    IndexResult selectConfig(int id) const
    {
        return mutateIndex(12, [id](Index &index, QString &, bool &changed) {
            for (const ConfigEntry &entry : std::as_const(index.files)) {
                if (entry.id == id) {
                    if (index.current != id) {
                        index.current = id;
                        changed = true;
                    }
                    return Status::Ok;
                }
            }
            return Status::Ok;
        });
    }

    IndexResult renameConfig(int id, const QString &note) const
    {
        return mutateIndex(12, [id, note](Index &index, QString &, bool &changed) {
            for (ConfigEntry &entry : index.files) {
                if (entry.id == id) {
                    if (entry.note != note) {
                        entry.note = note;
                        changed = true;
                    }
                    return Status::Ok;
                }
            }
            return Status::Ok;
        });
    }

    IndexResult addConfig() const
    {
        return mutateIndex(12, [this](Index &index, QString &error, bool &changed) {
            if (index.files.size() >= MaxConfigs) {
                return Status::ProfilesFull;
            }
            int nextId = qMax(maxConfigId(index.files) + 1, index.nextId);
            if (nextId < 1) {
                nextId = 1;
            }
            // 先前写索引失败时可能留下孤立命令文件，始终跳过已有文件。
            while (QFileInfo::exists(configFilePath(nextId))) {
                ++nextId;
            }
            if (!writeJsonAtomic(configFilePath(nextId), QJsonDocument(QJsonArray()), &error)) {
                return Status::IoError;
            }
            ConfigEntry entry;
            entry.id = nextId;
            index.files.append(entry);
            index.current = nextId;
            index.nextId = qMax(index.nextId, nextId + 1);
            changed = true;
            return Status::Ok;
        });
    }

    // 删除配置。只剩一份时换用从未用过的新编号并写入空命令文件（重置），
    // 这样旧窗口未提交的名称和命令不会写回新配置。
    IndexResult removeConfig(int id) const
    {
        IndexResult result;
        Status lockStatus = Status::Ok;
        QString lockError;
        LockGuard guard(lockPath(), 12, lockStatus, lockError);
        if (!guard.locked()) {
            result.status = lockStatus;
            result.error = lockError;
            return result;
        }
        IndexResult loaded = parseIndexFile();
        if (!loaded.ok()) {
            result.status = loaded.status;
            result.error = loaded.error;
            return result;
        }
        Index index = loaded.index;
        int position = -1;
        for (int i = 0; i < index.files.size(); ++i) {
            if (index.files.at(i).id == id) {
                position = i;
                break;
            }
        }
        if (position < 0) {
            result.index = index;
            return result;
        }
        index.files.removeAt(position);
        QString error;
        if (index.files.isEmpty()) {
            int nextId = qMax(index.nextId, id + 1);
            if (nextId < 1) {
                nextId = 1;
            }
            while (QFileInfo::exists(configFilePath(nextId))) {
                ++nextId;
            }
            if (!writeJsonAtomic(configFilePath(nextId), QJsonDocument(QJsonArray()), &error)) {
                result.status = Status::IoError;
                result.error = error;
                return result;
            }
            ConfigEntry entry;
            entry.id = nextId;
            index.files.append(entry);
            index.nextId = qMax(index.nextId, nextId + 1);
        }
        index.current = index.files.at(qBound(0, position, index.files.size() - 1)).id;
        if (!writeIndex(index, &error)) {
            result.status = Status::IoError;
            result.error = error;
            return result;
        }
        if (id != index.current) {
            QFile::remove(configFilePath(id));
        }
        result.index = index;
        return result;
    }

    // 锁定索引 -> 校验配置仍存在 -> 读取磁盘最新行 -> 按稳定 ID 合并 -> 变化时原子写回。
    SaveResult saveRows(int id, const QVector<RowData> &base, const QVector<RowData> &edited) const
    {
        SaveResult result;
        Status lockStatus = Status::Ok;
        QString lockError;
        // 与 python 版一致：保存只在锁空闲时立即执行，忙时由面板稍后重试。
        LockGuard guard(lockPath(), 0, lockStatus, lockError);
        if (!guard.locked()) {
            result.status = lockStatus;
            result.error = lockError;
            return result;
        }
        IndexResult indexResult = parseIndexFile();
        if (!indexResult.ok()) {
            result.status = indexResult.status;
            result.error = indexResult.error;
            return result;
        }
        bool listed = false;
        for (const ConfigEntry &entry : std::as_const(indexResult.index.files)) {
            if (entry.id == id) {
                listed = true;
                break;
            }
        }
        if (!listed) {
            result.status = Status::ConfigDeleted;
            return result;
        }
        RowsResult latest = readRows(id);
        if (!latest.ok()) {
            result.status = latest.status;
            result.error = latest.error;
            return result;
        }
        QVector<RowData> merged;
        QString error;
        if (!mergeRows(base, edited, latest.rows, merged, error)) {
            result.status = Status::RowsFull;
            result.error = error;
            result.merged = latest.rows;
            return result;
        }
        if (merged != latest.rows) {
            QJsonArray array;
            for (const RowData &row : std::as_const(merged)) {
                array.append(rowToJson(row));
            }
            if (!writeJsonAtomic(configFilePath(id), QJsonDocument(array), &error)) {
                result.status = Status::IoError;
                result.error = error;
                return result;
            }
        }
        result.merged = merged;
        return result;
    }

    // 按稳定行 ID 合并本次修改。删除优先；HEX 与其转换后的文本一起保存；
    // 只有本地排序不同于默认顺序（拖动过）时才采用本地顺序，并保留其他窗口新增的行。
    static bool mergeRows(const QVector<RowData> &base, const QVector<RowData> &edited,
                          const QVector<RowData> &latest, QVector<RowData> &merged, QString &error)
    {
        QHash<QString, RowData> original;
        QHash<QString, RowData> local;
        for (const RowData &row : base) {
            original.insert(row.id, row);
        }
        for (const RowData &row : edited) {
            local.insert(row.id, row);
        }
        QStringList order;
        QHash<QString, RowData> byId;
        for (const RowData &item : latest) {
            const QString &key = item.id;
            const auto originalIt = original.constFind(key);
            if (originalIt == original.constEnd()) {
                // 其他窗口新增的行：保留。
                if (!byId.contains(key)) {
                    order.append(key);
                    byId.insert(key, item);
                }
                continue;
            }
            const auto localIt = local.constFind(key);
            if (localIt == local.constEnd()) {
                // 本地删除了这一行：删除优先。
                continue;
            }
            RowData row = item;
            const RowData &before = originalIt.value();
            const RowData &after = localIt.value();
            if (before.text != after.text || before.hex != after.hex) {
                row.text = after.text;
                row.hex = after.hex;
            }
            if (before.crlf != after.crlf) {
                row.crlf = after.crlf;
            }
            if (before.note != after.note) {
                row.note = after.note;
            }
            if (!byId.contains(key)) {
                order.append(key);
                byId.insert(key, row);
            }
        }
        // 本地新增的行。
        for (const RowData &item : edited) {
            if (original.contains(item.id) || byId.contains(item.id)) {
                continue;
            }
            if (byId.size() >= MaxRows) {
                error = QStringLiteral("merged command rows exceed %1").arg(MaxRows);
                return false;
            }
            order.append(item.id);
            byId.insert(item.id, item);
        }
        if (byId.size() > MaxRows) {
            error = QStringLiteral("merged command rows exceed %1").arg(MaxRows);
            return false;
        }
        QStringList localOrder;
        localOrder.reserve(edited.size());
        for (const RowData &row : edited) {
            localOrder.append(row.id);
        }
        QStringList defaultOrder;
        defaultOrder.reserve(edited.size());
        for (const RowData &row : base) {
            if (local.contains(row.id)) {
                defaultOrder.append(row.id);
            }
        }
        for (const RowData &row : edited) {
            if (!original.contains(row.id)) {
                defaultOrder.append(row.id);
            }
        }
        merged.clear();
        merged.reserve(byId.size());
        if (localOrder != defaultOrder) {
            QSet<QString> placed;
            for (const QString &key : std::as_const(localOrder)) {
                if (byId.contains(key) && !placed.contains(key)) {
                    merged.append(byId.value(key));
                    placed.insert(key);
                }
            }
            for (const QString &key : std::as_const(order)) {
                if (!placed.contains(key)) {
                    merged.append(byId.value(key));
                    placed.insert(key);
                }
            }
        } else {
            for (const QString &key : std::as_const(order)) {
                merged.append(byId.value(key));
            }
        }
        return true;
    }

private:
    class LockGuard
    {
    public:
        LockGuard(const QString &path, int timeoutMs, Status &status, QString &error)
            : m_lock(path)
        {
            QElapsedTimer elapsed;
            elapsed.start();
            for (;;) {
                if (m_lock.tryLock(0)) {
                    m_locked = true;
                    status = Status::Ok;
                    return;
                }
                if (m_lock.error() != QLockFile::LockFailedError) {
                    status = Status::IoError;
                    error = QStringLiteral("cannot lock index (%1)").arg(int(m_lock.error()));
                    return;
                }
                if (elapsed.elapsed() >= timeoutMs) {
                    status = Status::Busy;
                    error = QStringLiteral("index is being written");
                    return;
                }
                QThread::msleep(4);
            }
        }
        ~LockGuard()
        {
            if (m_locked) {
                m_lock.unlock();
            }
        }
        LockGuard(const LockGuard &) = delete;
        LockGuard &operator=(const LockGuard &) = delete;

        bool locked() const { return m_locked; }

    private:
        QLockFile m_lock;
        bool m_locked = false;
    };

    QString lockPath() const { return m_indexPath + QStringLiteral(".lock"); }

    static int maxConfigId(const QVector<ConfigEntry> &files)
    {
        int maximum = 0;
        for (const ConfigEntry &entry : files) {
            maximum = qMax(maximum, entry.id);
        }
        return maximum;
    }

    static QJsonObject rowToJson(const RowData &row)
    {
        return QJsonObject{
            {QStringLiteral("id"), row.id},
            {QStringLiteral("text"), row.text},
            {QStringLiteral("note"), row.note},
            {QStringLiteral("hex"), row.hex},
            {QStringLiteral("crlf"), row.crlf},
        };
    }

    static bool readJsonFile(const QString &path, QJsonDocument &document, Status &status,
                             QString &error, bool &missing)
    {
        missing = false;
        status = Status::Ok;
        QFile file(path);
        if (!file.exists()) {
            missing = true;
            return false;
        }
        if (!file.open(QIODevice::ReadOnly)) {
            status = Status::IoError;
            error = file.errorString();
            return false;
        }
        const QByteArray raw = file.readAll();
        file.close();
        QJsonParseError parseError{};
        document = QJsonDocument::fromJson(raw, &parseError);
        if (parseError.error != QJsonParseError::NoError) {
            status = Status::Corrupt;
            error = parseError.errorString();
            return false;
        }
        return true;
    }

    static bool writeJsonAtomic(const QString &path, const QJsonDocument &document, QString *error)
    {
        const QByteArray payload = document.toJson(QJsonDocument::Indented);
        QString lastError;
        for (int attempt = 0; attempt < 3; ++attempt) {
            QSaveFile file(path);
            if (file.open(QIODevice::WriteOnly)) {
                const qint64 written = file.write(payload);
                if (written == payload.size() && file.commit()) {
                    return true;
                }
                lastError = file.errorString();
                if (written != payload.size()) {
                    file.cancelWriting();
                }
            } else {
                lastError = file.errorString();
            }
            if (attempt < 2) {
                QThread::msleep(5);
            }
        }
        if (error != nullptr) {
            *error = lastError;
        }
        return false;
    }

    bool writeIndex(const Index &index, QString *error) const
    {
        QJsonArray files;
        for (const ConfigEntry &entry : std::as_const(index.files)) {
            files.append(QJsonObject{
                {QStringLiteral("id"), entry.id},
                {QStringLiteral("note"), entry.note},
            });
        }
        const QJsonObject root{
            {QStringLiteral("current"), index.current},
            {QStringLiteral("next_id"), index.nextId},
            {QStringLiteral("files"), files},
        };
        return writeJsonAtomic(m_indexPath, QJsonDocument(root), error);
    }

    IndexResult parseIndexFile() const
    {
        IndexResult result;
        QJsonDocument document;
        Status status = Status::Ok;
        QString error;
        bool missing = false;
        if (!readJsonFile(m_indexPath, document, status, error, missing)) {
            if (missing) {
                const QStringList existing = QDir(m_dir).entryList(
                    QStringList{QStringLiteral("cmd_*.json")}, QDir::Files);
                if (!existing.isEmpty()) {
                    result.status = Status::Corrupt;
                    result.error = QStringLiteral("command index missing");
                    return result;
                }
                Index index;
                index.current = 1;
                index.nextId = 1;
                index.files.append(ConfigEntry{});
                result.index = index;
                return result;
            }
            result.status = status;
            result.error = error;
            return result;
        }
        if (!document.isObject()) {
            result.status = Status::Corrupt;
            result.error = QStringLiteral("invalid command index");
            return result;
        }
        const QJsonObject root = document.object();
        const QJsonValue filesValue = root.value(QStringLiteral("files"));
        if (!filesValue.isArray() || filesValue.toArray().isEmpty()) {
            result.status = Status::Corrupt;
            result.error = QStringLiteral("invalid command index");
            return result;
        }
        const QJsonArray files = filesValue.toArray();
        if (files.size() > MaxConfigs) {
            result.status = Status::Corrupt;
            result.error = QStringLiteral("command profiles exceed %1").arg(MaxConfigs);
            return result;
        }
        Index index;
        QSet<int> seen;
        for (const QJsonValue &value : files) {
            if (!value.isObject()) {
                result.status = Status::Corrupt;
                result.error = QStringLiteral("invalid command index");
                return result;
            }
            const QJsonObject item = value.toObject();
            const QJsonValue idValue = item.value(QStringLiteral("id"));
            const double idNumber = idValue.toDouble(0);
            if (!idValue.isDouble() || idNumber < 1 || idNumber > 2147483647.0
                || std::floor(idNumber) != idNumber) {
                result.status = Status::Corrupt;
                result.error = QStringLiteral("invalid or duplicate command config id");
                return result;
            }
            const int id = int(idNumber);
            if (seen.contains(id)) {
                result.status = Status::Corrupt;
                result.error = QStringLiteral("invalid or duplicate command config id");
                return result;
            }
            seen.insert(id);
            QString note;
            if (item.contains(QStringLiteral("note"))) {
                if (!item.value(QStringLiteral("note")).isString()) {
                    result.status = Status::Corrupt;
                    result.error = QStringLiteral("invalid command note");
                    return result;
                }
                note = item.value(QStringLiteral("note")).toString();
            }
            ConfigEntry entry;
            entry.id = id;
            entry.note = note;
            index.files.append(entry);
        }
        if (root.contains(QStringLiteral("next_id"))) {
            const QJsonValue nextValue = root.value(QStringLiteral("next_id"));
            const double nextNumber = nextValue.toDouble(0);
            if (!nextValue.isDouble() || nextNumber < 0 || nextNumber > 2147483647.0
                || std::floor(nextNumber) != nextNumber) {
                result.status = Status::Corrupt;
                result.error = QStringLiteral("invalid next command id");
                return result;
            }
            index.nextId = qMax(1, int(nextNumber));
        }
        index.current = root.value(QStringLiteral("current")).toInt(0);
        bool currentSeen = false;
        for (const ConfigEntry &entry : std::as_const(index.files)) {
            if (entry.id == index.current) {
                currentSeen = true;
                break;
            }
        }
        if (!currentSeen) {
            index.current = index.files.first().id;
        }
        result.index = index;
        return result;
    }

    QString m_dir;
    QString m_indexPath;
};

} // namespace ExtPanel
