#include "keywordstore.h"

#include "shareddata.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>

KeywordSaveResult saveKeywordGroupsChecked(const QString &path, const QJsonArray &draft,
                                           const QJsonArray &expected)
{
    KeywordSaveResult result;
    QDir().mkpath(QFileInfo(path).absolutePath());
    SharedData::JsonLock lock;
    SharedData::LockOptions options;
    options.timeoutMs = 12;
    if (!lock.lock(path, options)) {
        result.status = lock.timedOut() ? KeywordSaveResult::Status::Busy
                                        : KeywordSaveResult::Status::Error;
        result.error = lock.errorString();
        return result;
    }

    const SharedData::ReadResult read = SharedData::readJsonForUpdate(path);
    QJsonArray latest;
    switch (read.status) {
    case SharedData::ReadStatus::Missing:
    case SharedData::ReadStatus::Corrupt:
        // 缺失按当前基线处理；损坏时 readJsonForUpdate 已生成 .bak，允许按基线重建。
        latest = expected;
        break;
    case SharedData::ReadStatus::Ok:
        if (!read.document.isArray()) {
            QString backupPath;
            QString backupError;
            if (!SharedData::backupCorruptFile(path, read.raw, &backupPath, &backupError)) {
                result.error = backupError;
                return result;
            }
            latest = expected;
        } else {
            latest = read.document.array();
        }
        break;
    case SharedData::ReadStatus::IoError:
    default:
        result.error = read.error;
        return result;
    }

    if (latest != expected && latest != draft) {
        result.status = KeywordSaveResult::Status::Conflict;
        result.latest = latest;
        return result;
    }
    if (latest != draft) {
        QString writeError;
        if (!SharedData::atomicWriteJsonArray(path, draft, &writeError)) {
            result.error = writeError;
            return result;
        }
    }
    result.status = KeywordSaveResult::Status::Saved;
    result.latest = draft;
    return result;
}
