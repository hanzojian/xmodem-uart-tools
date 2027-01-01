#include "uartstore.h"

#include "shareddata.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonParseError>

bool updateUartHistoryFields(const QString &path, const QString &port,
                             const QJsonObject &fields, QString *error)
{
    if (port.isEmpty()) {
        if (error) {
            *error = QStringLiteral("串口为空");
        }
        return false;
    }
    QDir().mkpath(QFileInfo(path).absolutePath());
    SharedData::JsonLock lock;
    SharedData::LockOptions options;
    options.timeoutMs = 50;
    if (!lock.lock(path, options)) {
        if (error) {
            *error = lock.errorString();
        }
        return false;
    }
    const SharedData::ReadResult read = SharedData::readJsonForUpdate(path);
    QJsonObject history;
    switch (read.status) {
    case SharedData::ReadStatus::Missing:
    case SharedData::ReadStatus::Corrupt:
        // 损坏文件已由 readJsonForUpdate 备份为 .bak，允许按当前字段重建条目。
        break;
    case SharedData::ReadStatus::Ok:
        if (read.document.isObject()) {
            history = read.document.object();
        } else {
            QString backupPath;
            QString backupError;
            if (!SharedData::backupCorruptFile(path, read.raw, &backupPath, &backupError)) {
                if (error) {
                    *error = backupError;
                }
                return false;
            }
        }
        break;
    case SharedData::ReadStatus::IoError:
    default:
        if (error) {
            *error = read.error;
        }
        return false;
    }
    // 只合并本次修改的字段：其他窗口写入的备注/参数不能被本地旧快照覆盖。
    QJsonObject entry = history.value(port).toObject();
    for (auto it = fields.constBegin(); it != fields.constEnd(); ++it) {
        entry.insert(it.key(), it.value());
    }
    history.remove(port);
    history.insert(port, entry);
    while (history.size() > 64) {
        history.remove(history.keys().first());
    }
    return SharedData::atomicWriteJsonObject(path, history, error);
}

bool readUartHistoryEntry(const QString &path, const QString &port, QJsonObject *entry,
                          QString *error)
{
    if (entry) {
        *entry = QJsonObject();
    }
    QFile file(path);
    if (!file.exists()) {
        return true;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        if (error) {
            *error = file.errorString();
        }
        return false;
    }
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        if (error) {
            *error = QStringLiteral("串口历史格式无效");
        }
        return false;
    }
    if (entry && !port.isEmpty()) {
        *entry = document.object().value(port).toObject();
    }
    return true;
}
