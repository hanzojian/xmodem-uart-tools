#include "commandstore.h"

#include "shareddata.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QJsonValue>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <limits>

namespace {

bool strictInt(const QJsonValue &value, int *out)
{
    if (!value.isDouble()) {
        return false;
    }
    const double number = value.toDouble();
    if (!std::isfinite(number) || std::floor(number) != number
        || number < std::numeric_limits<int>::min()
        || number > std::numeric_limits<int>::max()) {
        return false;
    }
    *out = static_cast<int>(number);
    return true;
}

// Python bool(value) 的对应语义（旧命令文件可能把字段写成非布尔值）。
bool jsonTruthy(const QJsonValue &value)
{
    switch (value.type()) {
    case QJsonValue::Bool:
        return value.toBool();
    case QJsonValue::Double:
        return value.toDouble() != 0.0;
    case QJsonValue::String:
        return !value.toString().isEmpty();
    case QJsonValue::Array:
        return !value.toArray().isEmpty();
    case QJsonValue::Object:
        return !value.toObject().isEmpty();
    case QJsonValue::Null:
    case QJsonValue::Undefined:
        break;
    }
    return false;
}

QString legacyRowId(int index)
{
    return QStringLiteral("legacy-%1").arg(index);
}

bool hasCommandFiles(const QString &directory)
{
    const QStringList candidates =
        QDir(directory).entryList(QStringList{QStringLiteral("cmd_*.json")}, QDir::Files);
    return !candidates.isEmpty();
}

QJsonObject indexToJson(const CommandIndex &index)
{
    QJsonArray files;
    for (const CommandProfile &profile : index.files) {
        files.append(QJsonObject{{QStringLiteral("id"), profile.id},
                                 {QStringLiteral("note"), profile.note}});
    }
    QJsonObject root{{QStringLiteral("current"), index.current},
                     {QStringLiteral("files"), files}};
    if (index.nextId.has_value()) {
        root.insert(QStringLiteral("next_id"), *index.nextId);
    }
    return root;
}

QJsonArray rowsToJson(const QVector<CommandRow> &rows)
{
    QJsonArray items;
    for (const CommandRow &row : rows) {
        items.append(QJsonObject{{QStringLiteral("id"), row.id},
                                 {QStringLiteral("text"), row.text},
                                 {QStringLiteral("hex"), row.hex},
                                 {QStringLiteral("crlf"), row.crlf},
                                 {QStringLiteral("note"), row.note}});
    }
    return items;
}

} // namespace

CommandStore::CommandStore(const QString &directory)
    : m_directory(QDir::cleanPath(directory)),
      m_indexPath(QDir(m_directory).filePath(QStringLiteral("index.json")))
{
    QDir().mkpath(m_directory);
}

QString CommandStore::rowsPath(int configId) const
{
    return QDir(m_directory).filePath(QStringLiteral("cmd_%1.json").arg(configId));
}

QString CommandStore::newRowId()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces).remove(QLatin1Char('-'));
}

CommandRow CommandStore::newRow()
{
    CommandRow row;
    row.id = newRowId();
    return row;
}

CommandStore::IndexResult CommandStore::readIndex() const
{
    IndexResult result;
    QFile file(m_indexPath);
    if (!file.exists()) {
        // 索引丢失时不能把已有命令当成新建配置覆盖。
        if (hasCommandFiles(m_directory)) {
            result.status = Status::Invalid;
            result.error = QStringLiteral("command index missing");
            return result;
        }
        result.status = Status::Ok;
        result.index.current = 1;
        result.index.files.append(CommandProfile{1, QString()});
        result.index.nextId.reset();
        return result;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        result.status = Status::IoError;
        result.error = QStringLiteral("无法读取命令索引: %1").arg(file.errorString());
        return result;
    }
    const QByteArray raw = file.readAll();
    const bool readOk = file.error() == QFileDevice::NoError;
    const QString readError = file.errorString();
    file.close();
    if (!readOk) {
        result.status = Status::IoError;
        result.error = QStringLiteral("无法读取命令索引: %1").arg(readError);
        return result;
    }

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(raw, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        result.status = Status::Invalid;
        result.error = QStringLiteral("invalid command index");
        return result;
    }
    const QJsonObject root = document.object();
    const QJsonValue filesValue = root.value(QStringLiteral("files"));
    if (!filesValue.isArray() || filesValue.toArray().isEmpty()) {
        result.status = Status::Invalid;
        result.error = QStringLiteral("invalid command index");
        return result;
    }

    QVector<CommandProfile> profiles;
    QSet<int> seen;
    const QJsonArray files = filesValue.toArray();
    for (const QJsonValue &value : files) {
        if (!value.isObject()) {
            result.status = Status::Invalid;
            result.error = QStringLiteral("invalid command index");
            return result;
        }
        const QJsonObject item = value.toObject();
        int id = 0;
        if (!strictInt(item.value(QStringLiteral("id")), &id) || id < 1 || seen.contains(id)) {
            result.status = Status::Invalid;
            result.error = QStringLiteral("invalid or duplicate command config id");
            return result;
        }
        seen.insert(id);
        CommandProfile profile;
        profile.id = id;
        const QJsonValue noteValue = item.value(QStringLiteral("note"));
        if (noteValue.isUndefined()) {
            profile.note.clear();
        } else if (noteValue.isString()) {
            profile.note = noteValue.toString();
        } else {
            result.status = Status::Invalid;
            result.error = QStringLiteral("invalid command note");
            return result;
        }
        profiles.append(profile);
    }

    std::optional<int> nextId;
    if (root.contains(QStringLiteral("next_id"))) {
        int value = 0;
        if (!strictInt(root.value(QStringLiteral("next_id")), &value)) {
            result.status = Status::Invalid;
            result.error = QStringLiteral("invalid next command id");
            return result;
        }
        nextId = value;
    }

    // 与上游一致：current 不在 files 中时回退到第一份配置。
    int current = profiles.first().id;
    int requestedCurrent = 0;
    if (strictInt(root.value(QStringLiteral("current")), &requestedCurrent)
        && seen.contains(requestedCurrent)) {
        current = requestedCurrent;
    }

    result.status = Status::Ok;
    result.index.current = current;
    result.index.files = profiles;
    result.index.nextId = nextId;
    return result;
}

CommandStore::IndexResult CommandStore::updateIndex()
{
    return updateIndex(IndexUpdate{}, 12);
}

CommandStore::IndexResult CommandStore::updateIndex(const IndexUpdate &change, int lockTimeoutMs)
{
    // 首次展开只需要读取现有索引，不与正在保存命令的窗口争锁。
    if (change.isEmpty() && QFile::exists(m_indexPath)) {
        return readIndex();
    }

    SharedData::JsonLock lock;
    SharedData::LockOptions options;
    options.timeoutMs = qMax(0, lockTimeoutMs);
    if (!lock.lock(m_indexPath, options)) {
        IndexResult result;
        result.status = lock.timedOut() ? Status::Busy : Status::IoError;
        result.error = lock.errorString();
        return result;
    }

    IndexResult read = readIndex();
    if (!read.ok()) {
        // 索引损坏/缺失保护：不创建、不写回任何文件。
        return read;
    }
    CommandIndex index = read.index;
    const bool indexExists = QFile::exists(m_indexPath);

    QVector<int> ids;
    ids.reserve(index.files.size());
    int maxId = 0;
    for (const CommandProfile &profile : index.files) {
        ids.append(profile.id);
        maxId = qMax(maxId, profile.id);
    }
    // 不复用已删除的编号，避免迟到的写入改到新建配置。
    int nextId = qMax(maxId + 1, index.nextId.value_or(1));
    const bool add = change.add;
    const bool removeRequested = change.removeId.has_value() && ids.contains(*change.removeId);
    if (add || (removeRequested && ids.size() == 1)) {
        // 先前写索引失败时可能留下孤立命令文件，始终跳过已有文件。
        while (QFile::exists(rowsPath(nextId))) {
            ++nextId;
        }
    }

    QString writeError;
    if (add) {
        if (index.files.size() >= MaxConfigs) {
            IndexResult result;
            result.status = Status::ProfilesFull;
            result.error = QStringLiteral("扩展命令配置数量已达上限 %1").arg(MaxConfigs);
            return result;
        }
        if (!SharedData::atomicWriteJsonArray(rowsPath(nextId), QJsonArray(), &writeError)) {
            IndexResult result;
            result.status = Status::IoError;
            result.error = writeError;
            return result;
        }
        index.files.append(CommandProfile{nextId, QString()});
        index.current = nextId;
    } else if (removeRequested) {
        const int position = ids.indexOf(*change.removeId);
        index.files.removeAt(position);
        if (index.files.isEmpty()) {
            // 重置也换用新编号：旧窗口未提交的名称和命令不能写到新配置。
            if (!SharedData::atomicWriteJsonArray(rowsPath(nextId), QJsonArray(), &writeError)) {
                IndexResult result;
                result.status = Status::IoError;
                result.error = writeError;
                return result;
            }
            index.files.append(CommandProfile{nextId, QString()});
            ++nextId;
        }
        index.current = index.files.at(qMin(position, index.files.size() - 1)).id;
        index.nextId = nextId;
    } else if (change.rename.has_value() && ids.contains(change.rename->first)) {
        index.files[ids.indexOf(change.rename->first)].note = change.rename->second;
    } else if (change.select.has_value() && ids.contains(*change.select)) {
        index.current = *change.select;
    } else if (indexExists) {
        // 无效操作（例如目标已删除）：只返回当前索引，不重写。
        IndexResult result;
        result.status = Status::Ok;
        result.index = index;
        return result;
    }

    if (!SharedData::atomicWriteJsonObject(m_indexPath, indexToJson(index), &writeError)) {
        IndexResult result;
        result.status = Status::IoError;
        result.error = writeError;
        return result;
    }

    // 默认配置首次落盘（仅当索引已存在/已写完，且没有 cmd_1.json）。
    if (!add && !change.removeId.has_value() && ids == QVector<int>{1}
        && !QFile::exists(rowsPath(1))) {
        if (!SharedData::atomicWriteJsonArray(rowsPath(1), QJsonArray(), &writeError)) {
            IndexResult result;
            result.status = Status::IoError;
            result.error = writeError;
            return result;
        }
    }
    if (removeRequested) {
        bool stillPresent = false;
        for (const CommandProfile &profile : std::as_const(index.files)) {
            if (profile.id == *change.removeId) {
                stillPresent = true;
                break;
            }
        }
        if (!stillPresent) {
            QFile::remove(rowsPath(*change.removeId));
        }
    }

    IndexResult result;
    result.status = Status::Ok;
    result.index = index;
    return result;
}

CommandStore::RowsResult CommandStore::readRows(int configId) const
{
    RowsResult result;
    QFile file(rowsPath(configId));
    if (!file.exists()) {
        result.status = Status::Ok;
        return result;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        result.status = Status::IoError;
        result.error = QStringLiteral("无法读取命令文件: %1").arg(file.errorString());
        return result;
    }
    const QByteArray raw = file.readAll();
    const bool readOk = file.error() == QFileDevice::NoError;
    const QString readError = file.errorString();
    file.close();
    if (!readOk) {
        result.status = Status::IoError;
        result.error = QStringLiteral("无法读取命令文件: %1").arg(readError);
        return result;
    }

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(raw, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isArray()) {
        result.status = Status::Invalid;
        result.error = QStringLiteral("invalid command list");
        return result;
    }

    const QJsonArray items = document.array();
    QSet<QString> seen;
    result.rows.reserve(items.size());
    for (int index = 0; index < items.size(); ++index) {
        const QJsonValue value = items.at(index);
        if (!value.isObject()) {
            result.status = Status::Invalid;
            result.error = QStringLiteral("invalid command list");
            result.rows.clear();
            return result;
        }
        const QJsonObject item = value.toObject();
        CommandRow row;

        // 旧文件没有行 ID：各窗口在首次保存前也必须为同一行得到相同的标识。
        const QJsonValue idValue = item.value(QStringLiteral("id"));
        if (idValue.isUndefined()) {
            row.id = legacyRowId(index);
        } else if (idValue.isString()) {
            row.id = idValue.toString();
        } else {
            result.status = Status::Invalid;
            result.error = QStringLiteral("invalid command row");
            result.rows.clear();
            return result;
        }

        const QJsonValue textValue = item.value(QStringLiteral("text"));
        if (textValue.isUndefined()) {
            row.text.clear();
        } else if (textValue.isString()) {
            row.text = textValue.toString();
        } else {
            result.status = Status::Invalid;
            result.error = QStringLiteral("invalid command row");
            result.rows.clear();
            return result;
        }

        row.hex = jsonTruthy(item.value(QStringLiteral("hex")));
        const QJsonValue crlfValue = item.value(QStringLiteral("crlf"));
        row.crlf = crlfValue.isUndefined() ? true : jsonTruthy(crlfValue);

        const QJsonValue noteValue = item.value(QStringLiteral("note"));
        if (noteValue.isUndefined()) {
            row.note.clear();
        } else if (noteValue.isString()) {
            row.note = noteValue.toString();
        } else {
            result.status = Status::Invalid;
            result.error = QStringLiteral("invalid command row");
            result.rows.clear();
            return result;
        }

        if (row.id.isEmpty() || seen.contains(row.id)) {
            result.status = Status::Invalid;
            result.error = QStringLiteral("duplicate command row id");
            result.rows.clear();
            return result;
        }
        seen.insert(row.id);
        result.rows.append(row);
    }
    result.status = Status::Ok;
    return result;
}

CommandStore::SaveResult CommandStore::saveRows(int configId, const QVector<CommandRow> &base,
                                                const QVector<CommandRow> &edited,
                                                int lockTimeoutMs)
{
    SaveResult result;
    SharedData::JsonLock lock;
    SharedData::LockOptions options;
    options.timeoutMs = qMax(0, lockTimeoutMs);
    if (!lock.lock(m_indexPath, options)) {
        result.status = lock.timedOut() ? Status::Busy : Status::IoError;
        result.error = lock.errorString();
        return result;
    }

    const IndexResult index = readIndex();
    if (!index.ok()) {
        result.status = index.status;
        result.error = index.error;
        return result;
    }
    bool exists = false;
    for (const CommandProfile &profile : index.index.files) {
        if (profile.id == configId) {
            exists = true;
            break;
        }
    }
    if (!exists) {
        // 其他窗口已删除/重置该配置：不能把旧窗口的内容写回。
        result.status = Status::NotFound;
        result.error = QStringLiteral("command config %1 no longer exists").arg(configId);
        return result;
    }

    const RowsResult latest = readRows(configId);
    if (!latest.ok()) {
        result.status = latest.status;
        result.error = latest.error;
        return result;
    }
    const MergeResult merged = mergeRows(base, edited, latest.rows);
    if (merged.rowsFull) {
        result.status = Status::RowsFull;
        result.latest = latest.rows;
        result.error = QStringLiteral("扩展命令行数超出上限 %1").arg(MaxRows);
        return result;
    }
    if (merged.rows != latest.rows) {
        QString writeError;
        if (!SharedData::atomicWriteJsonArray(rowsPath(configId), rowsToJson(merged.rows),
                                              &writeError)) {
            result.status = Status::IoError;
            result.error = writeError;
            return result;
        }
    }
    result.status = Status::Ok;
    result.rows = merged.rows;
    result.latest = latest.rows;
    return result;
}

CommandStore::MergeResult CommandStore::mergeRows(const QVector<CommandRow> &base,
                                                  const QVector<CommandRow> &edited,
                                                  const QVector<CommandRow> &latest)
{
    MergeResult result;
    // Python dict 语义：重复 id 时保留首次出现的位置、最后一次的值。
    QVector<QString> originalOrder;
    QHash<QString, CommandRow> original;
    for (const CommandRow &row : base) {
        if (!original.contains(row.id)) {
            originalOrder.append(row.id);
        }
        original.insert(row.id, row);
    }
    QVector<QString> localOrder;
    QHash<QString, CommandRow> local;
    for (const CommandRow &row : edited) {
        if (!local.contains(row.id)) {
            localOrder.append(row.id);
        }
        local.insert(row.id, row);
    }

    QVector<CommandRow> merged;
    QHash<QString, int> mergedIndex;
    const auto put = [&merged, &mergedIndex](const CommandRow &row) {
        const auto found = mergedIndex.constFind(row.id);
        if (found == mergedIndex.constEnd()) {
            mergedIndex.insert(row.id, merged.size());
            merged.append(row);
        } else {
            merged[found.value()] = row;
        }
    };

    for (const CommandRow &item : latest) {
        const QString &key = item.id;
        if (!original.contains(key)) {
            // 其他窗口新增的行（本地基线里没有）：保留最新内容。
            put(item);
        } else if (local.contains(key)) {
            const CommandRow &before = original.value(key);
            const CommandRow &after = local.value(key);
            CommandRow row = item;
            // HEX 与其转换后的文本一起保存；只有本窗口改过的字段才覆盖最新值。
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
            put(row);
        }
        // else：本地删除了该行（或基线里没有对应本地行）→ 删除优先。
        // 基线里存在但 latest 已删除且本地有修改的行不会进入 merged：远端删除优先。
    }

    for (const QString &key : localOrder) {
        if (!original.contains(key) && !mergedIndex.contains(key)) {
            if (merged.size() >= MaxRows) {
                result.rowsFull = true;
                result.rows = latest;
                return result;
            }
            put(local.value(key));
        }
    }

    // 仅在本窗口拖动排序时采用本地顺序，保留另一窗口新增的命令。
    // 默认顺序是保留下来的旧行加上末尾新行（新行也可能在首次保存前被拖动）。
    QVector<QString> defaultOrder;
    for (const QString &key : originalOrder) {
        if (local.contains(key)) {
            defaultOrder.append(key);
        }
    }
    for (const QString &key : localOrder) {
        if (!original.contains(key)) {
            defaultOrder.append(key);
        }
    }
    if (localOrder != defaultOrder) {
        QVector<CommandRow> ordered;
        QSet<QString> used;
        ordered.reserve(merged.size());
        for (const QString &key : localOrder) {
            const auto found = mergedIndex.constFind(key);
            if (found != mergedIndex.constEnd()) {
                ordered.append(merged.at(found.value()));
                used.insert(key);
            }
        }
        for (const CommandRow &row : merged) {
            if (!used.contains(row.id)) {
                ordered.append(row);
            }
        }
        result.rows = ordered;
    } else {
        result.rows = merged;
    }
    return result;
}
