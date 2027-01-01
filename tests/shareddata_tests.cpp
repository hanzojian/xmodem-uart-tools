// 共享数据 / AppConfig / CommandStore / AsyncLogWriter 核心回归。
// 独立可执行文件（Qt6::Core）：覆盖跨进程锁、Windows 占用重试、原子替换、损坏备份、
// 多实例合并、暂停/取消/丢弃、99x99 限制、索引缺失与重复保护等。
#include "appconfig.h"
#include "asynclogwriter.h"
#include "commandstore.h"
#include "keywordstore.h"
#include "shareddata.h"
#include "uartstore.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QSet>
#include <QTemporaryDir>
#include <QThread>

#include <atomic>
#include <cstdio>
#include <functional>
#include <thread>
#include <utility>
#include <vector>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace {

int g_checks = 0;
int g_failures = 0;

bool check(bool condition, const QString &message)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        qCritical().noquote() << "[FAIL]" << message;
        std::fprintf(stderr, "[test-failure] %s\n", qUtf8Printable(message));
    }
    return condition;
}

QByteArray readAll(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    return file.readAll();
}

bool writeRaw(const QString &path, const QByteArray &bytes)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    const bool ok = file.write(bytes) == bytes.size();
    file.flush();
    file.close();
    return ok;
}

QJsonObject readJsonObject(const QString &path)
{
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(readAll(path), &error);
    return error.error == QJsonParseError::NoError ? document.object() : QJsonObject();
}

QJsonArray readJsonArray(const QString &path)
{
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(readAll(path), &error);
    return error.error == QJsonParseError::NoError ? document.array() : QJsonArray();
}

#ifdef Q_OS_WIN
// 文件被独占打开时外部读句柄打不开，只能通过持有的 HANDLE 校验磁盘原内容未被改写。
QByteArray readViaHandle(HANDLE handle)
{
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    if (!SetFilePointerEx(handle, zero, nullptr, FILE_BEGIN)) {
        return {};
    }
    QByteArray data;
    char buffer[4096];
    DWORD read = 0;
    while (ReadFile(handle, buffer, sizeof(buffer), &read, nullptr) && read > 0) {
        data.append(buffer, static_cast<int>(read));
    }
    return data;
}
#endif

void processEventsFor(int ms)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QThread::msleep(2);
    }
    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
}

bool waitUntil(const std::function<bool()> &predicate, int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    for (;;) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (predicate()) {
            return true;
        }
        if (timer.elapsed() >= timeoutMs) {
            return false;
        }
        QThread::msleep(2);
    }
}

QJsonObject rowJson(const CommandRow &row)
{
    return QJsonObject{{QStringLiteral("id"), row.id},
                       {QStringLiteral("text"), row.text},
                       {QStringLiteral("hex"), row.hex},
                       {QStringLiteral("crlf"), row.crlf},
                       {QStringLiteral("note"), row.note}};
}

bool writeRows(const QString &path, const QVector<CommandRow> &rows)
{
    QJsonArray array;
    for (const CommandRow &row : rows) {
        array.append(rowJson(row));
    }
    QString error;
    const bool ok = SharedData::atomicWriteJsonArray(path, array, &error);
    if (!ok) {
        qCritical().noquote() << "writeRows failed:" << error;
    }
    return ok;
}

CommandRow makeRow(const QString &id, const QString &text, bool hex = false, bool crlf = true,
                   const QString &note = QString())
{
    CommandRow row;
    row.id = id;
    row.text = text;
    row.hex = hex;
    row.crlf = crlf;
    row.note = note;
    return row;
}

// ---------------------------------------------------------------- SharedData

void testJsonLock()
{
    QTemporaryDir dir;
    if (!check(dir.isValid(), QStringLiteral("lock test: temporary dir"))) {
        return;
    }
    const QString path = dir.filePath(QStringLiteral("data.json"));

    SharedData::JsonLock held;
    check(held.lock(path), QStringLiteral("JsonLock: first lock succeeds"));
    check(held.isLocked(), QStringLiteral("JsonLock: isLocked after lock"));
    check(held.lockPath() == path + QStringLiteral(".lock"),
          QStringLiteral("JsonLock: lock file is <data>.lock"));

    SharedData::JsonLock contender;
    check(!contender.lock(path), QStringLiteral("JsonLock: second lock in same process is refused"));
    check(contender.timedOut() && !contender.errorString().isEmpty(),
          QStringLiteral("JsonLock: contention reports timeout + message"));

    QElapsedTimer elapsed;
    elapsed.start();
    SharedData::JsonLock waiter;
    check(!waiter.lock(path, SharedData::LockOptions{80, 30000}),
          QStringLiteral("JsonLock: waiter times out while lock held"));
    check(waiter.timedOut() && elapsed.elapsed() >= 60,
          QStringLiteral("JsonLock: waiter respects timeout budget"));

    held.unlock();
    check(!held.isLocked(), QStringLiteral("JsonLock: unlock releases"));
    check(waiter.lock(path, SharedData::LockOptions{500, 30000}),
          QStringLiteral("JsonLock: lock succeeds after release"));

    SharedData::JsonLock moved(std::move(waiter));
    check(moved.isLocked() && !waiter.isLocked(),
          QStringLiteral("JsonLock: move transfers ownership"));
    moved.unlock();

    // 删除前的锁文件由 QLockFile 自己管理；释放后其他实例可立即重新锁定。
    SharedData::JsonLock again;
    check(again.lock(path, SharedData::LockOptions{100, 30000}),
          QStringLiteral("JsonLock: relock after move/unlock"));
}

void testAtomicWrite()
{
    QTemporaryDir dir;
    if (!check(dir.isValid(), QStringLiteral("atomic write test: temporary dir"))) {
        return;
    }

    const QString nested = dir.filePath(QStringLiteral("a/b/c.json"));
    check(SharedData::atomicWriteJsonObject(nested, QJsonObject{{QStringLiteral("v"), 1}}),
          QStringLiteral("atomic write: creates nested directories"));
    check(readJsonObject(nested).value(QStringLiteral("v")).toInt() == 1,
          QStringLiteral("atomic write: JSON content round trip"));

    // 目录无法创建（父路径是普通文件）时必须失败并给出错误。
    const QString blocker = dir.filePath(QStringLiteral("blocker"));
    check(writeRaw(blocker, "x"), QStringLiteral("atomic write: create blocker file"));
    QString error;
    SharedData::WriteOptions quick;
    quick.attempts = 2;
    quick.firstRetryDelayMs = 5;
    quick.maxRetryDelayMs = 10;
    check(!SharedData::atomicWriteFile(blocker + QStringLiteral("/x.json"), "{}", &error, quick),
          QStringLiteral("atomic write: fails when directory cannot be created"));
    check(!error.isEmpty(), QStringLiteral("atomic write: reports directory failure"));

#ifdef Q_OS_WIN
    const QString target = dir.filePath(QStringLiteral("busy.json"));
    check(writeRaw(target, "{\"v\":1}"), QStringLiteral("atomic retry: seed target"));
    // 不授予 FILE_SHARE_DELETE：模拟其他进程短暂持有旧文件，QSaveFile 无法替换目标。
    HANDLE handle = CreateFileW(reinterpret_cast<LPCWSTR>(target.utf16()), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (check(handle != INVALID_HANDLE_VALUE,
              QStringLiteral("atomic retry: open target without delete sharing"))) {
        SharedData::WriteOptions options;
        options.attempts = 2;
        options.firstRetryDelayMs = 5;
        options.maxRetryDelayMs = 10;
        QString writeError;
        check(!SharedData::atomicWriteFile(target, "{\"v\":2}", &writeError, options),
              QStringLiteral("atomic retry: bounded failure while target is held"));
        check(!writeError.isEmpty(), QStringLiteral("atomic retry: reports error after attempts"));
        check(readAll(target) == "{\"v\":1}",
              QStringLiteral("atomic retry: failed write preserves the old complete file"));

        std::atomic<bool> finished{false};
        bool writeOk = false;
        std::thread worker([&]() {
            writeOk = SharedData::atomicWriteFile(target, "{\"v\":3}", nullptr,
                                                  SharedData::WriteOptions{20, 15, 60});
            finished = true;
        });
        QThread::msleep(120);
        CloseHandle(handle);
        worker.join();
        check(finished && writeOk, QStringLiteral("atomic retry: succeeds after handle released"));
        check(readAll(target) == "{\"v\":3}",
              QStringLiteral("atomic retry: new content written after transient occupation"));
    }
#endif
}

void testReadForUpdateAndBackup()
{
    QTemporaryDir dir;
    if (!check(dir.isValid(), QStringLiteral("read-for-update test: temporary dir"))) {
        return;
    }
    const QString path = dir.filePath(QStringLiteral("app.json"));

    SharedData::ReadResult missing = SharedData::readJsonForUpdate(path);
    check(missing.status == SharedData::ReadStatus::Missing && missing.ok(),
          QStringLiteral("readForUpdate: missing file is rebuildable Missing"));
    check(!QFile::exists(path), QStringLiteral("readForUpdate: missing file is not created"));

    const QByteArray valid = "{\"theme\":\"light\"}";
    check(writeRaw(path, valid), QStringLiteral("readForUpdate: seed valid file"));
    SharedData::ReadResult ok = SharedData::readJsonForUpdate(path);
    check(ok.status == SharedData::ReadStatus::Ok
              && ok.document.object().value(QStringLiteral("theme")).toString() == "light",
          QStringLiteral("readForUpdate: valid object parsed"));

    const QByteArray corrupt = "{\"theme\":\"light\",";
    check(writeRaw(path, corrupt), QStringLiteral("readForUpdate: seed corrupt file"));
    SharedData::ReadResult broken = SharedData::readJsonForUpdate(path);
    const QString expectedBackup = SharedData::backupPathFor(path, corrupt);
    const QString digest = QString::fromLatin1(
        QCryptographicHash::hash(corrupt, QCryptographicHash::Sha256).toHex().left(16));
    check(broken.status == SharedData::ReadStatus::Corrupt,
          QStringLiteral("readForUpdate: truncated JSON detected as Corrupt"));
    check(broken.backupPath == expectedBackup,
          QStringLiteral("readForUpdate: backup name uses sha256 digest prefix"));
    check(expectedBackup.endsWith(QStringLiteral("app.json.") + digest + QStringLiteral(".bak")),
          QStringLiteral("readForUpdate: backup name pattern app.json.<digest>.bak"));
    check(readAll(expectedBackup) == corrupt,
          QStringLiteral("readForUpdate: backup contains the exact raw corrupt bytes"));
    check(readAll(path) == corrupt,
          QStringLiteral("readForUpdate: read must not modify the target file"));

    SharedData::ReadResult brokenAgain = SharedData::readJsonForUpdate(path);
    check(brokenAgain.status == SharedData::ReadStatus::Corrupt
              && brokenAgain.backupPath == expectedBackup,
          QStringLiteral("readForUpdate: retry reuses the existing identical backup"));
    check(readAll(expectedBackup) == corrupt,
          QStringLiteral("readForUpdate: retry does not rewrite/duplicate backup"));

    // 同名备份内容不匹配：必须失败且不能覆盖原备份或目标文件。
    const QByteArray otherCorrupt = "{\"theme\":";
    const QString otherBackup = SharedData::backupPathFor(path, otherCorrupt);
    check(writeRaw(path, otherCorrupt), QStringLiteral("readForUpdate: seed second corrupt payload"));
    check(writeRaw(otherBackup, "different backup content"),
          QStringLiteral("readForUpdate: seed conflicting backup"));
    SharedData::ReadResult mismatch = SharedData::readJsonForUpdate(path);
    check(mismatch.status == SharedData::ReadStatus::IoError,
          QStringLiteral("readForUpdate: mismatched existing backup aborts (IoError)"));
    check(mismatch.backupPath.isEmpty(),
          QStringLiteral("readForUpdate: failed backup is not reported as success"));
    check(readAll(otherBackup) == "different backup content",
          QStringLiteral("readForUpdate: mismatched backup is never overwritten"));
    check(readAll(path) == otherCorrupt,
          QStringLiteral("readForUpdate: target unchanged after backup mismatch"));

    // 空文件同样视为损坏：备份空内容后允许重建。
    check(writeRaw(path, QByteArray()), QStringLiteral("readForUpdate: seed empty file"));
    SharedData::ReadResult empty = SharedData::readJsonForUpdate(path);
    check(empty.status == SharedData::ReadStatus::Corrupt
              && QFile::exists(SharedData::backupPathFor(path, QByteArray()))
              && empty.backupPath == SharedData::backupPathFor(path, QByteArray()),
          QStringLiteral("readForUpdate: empty file is backed up before rebuild"));

#ifdef Q_OS_WIN
    // 文件被独占时是 IoError（不可重建），不能当成 Missing/Corrupt。
    const QString lockedPath = dir.filePath(QStringLiteral("locked.json"));
    check(writeRaw(lockedPath, "{\"a\":1}"), QStringLiteral("readForUpdate: seed locked file"));
    HANDLE handle = CreateFileW(reinterpret_cast<LPCWSTR>(lockedPath.utf16()), GENERIC_READ,
                               0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (check(handle != INVALID_HANDLE_VALUE,
              QStringLiteral("readForUpdate: open file exclusively"))) {
        SharedData::ReadResult locked = SharedData::readJsonForUpdate(lockedPath);
        check(locked.status == SharedData::ReadStatus::IoError,
              QStringLiteral("readForUpdate: unreadable file reports IoError, not corrupt/missing"));
        check(!locked.ok(), QStringLiteral("readForUpdate: IoError is not rebuildable"));
        CloseHandle(handle);
    }
#endif
}

void testSharedJson()
{
    QTemporaryDir dir;
    if (!check(dir.isValid(), QStringLiteral("SharedJson test: temporary dir"))) {
        return;
    }

    const auto defaults = []() {
        return QJsonValue(QJsonObject{{QStringLiteral("n"), 0},
                                      {QStringLiteral("log"), QJsonArray()}});
    };
    const auto normalize = [](const QJsonValue &input, QJsonValue *normalized, QString *error) {
        if (!input.isObject() || !input.toObject().value(QStringLiteral("n")).isDouble()) {
            if (error != nullptr) {
                *error = QStringLiteral("bad shared object");
            }
            return false;
        }
        *normalized = input;
        return true;
    };
    const auto appendLog = [](const QString &entry, bool bumpN) {
        return [entry, bumpN](const QJsonValue &latest, QJsonValue *updated, QString *error) {
            Q_UNUSED(error);
            QJsonObject object = latest.toObject();
            if (bumpN) {
                object.insert(QStringLiteral("n"), object.value(QStringLiteral("n")).toInt() + 1);
            }
            QJsonArray log = object.value(QStringLiteral("log")).toArray();
            log.append(entry);
            object.insert(QStringLiteral("log"), log);
            *updated = object;
            return true;
        };
    };

    const QString path = dir.filePath(QStringLiteral("shared.json"));
    SharedData::SharedJson a(path, defaults, normalize);
    int aChanged = 0;
    QObject::connect(&a, &SharedData::SharedJson::changed, [&aChanged]() { ++aChanged; });
    check(a.data().toObject().value(QStringLiteral("n")).toInt() == 0,
          QStringLiteral("SharedJson: missing file exposes defaults"));
    check(!QFile::exists(path), QStringLiteral("SharedJson: reload does not create the file"));
    check(aChanged == 0, QStringLiteral("SharedJson: initial load does not emit changed"));

    // b 在 a 修改之前创建，持有旧快照；之后的更新必须基于锁内最新内容。
    SharedData::SharedJson b(path, defaults, normalize);

    check(a.update(appendLog(QStringLiteral("a"), true)),
          QStringLiteral("SharedJson: update creates missing file from defaults"));
    check(a.data().toObject().value(QStringLiteral("n")).toInt() == 1
              && aChanged == 1,
          QStringLiteral("SharedJson: update refreshes snapshot and emits once"));
    check(readJsonObject(path).value(QStringLiteral("n")).toInt() == 1,
          QStringLiteral("SharedJson: update writes to disk"));

    check(b.update(appendLog(QStringLiteral("b"), true)),
          QStringLiteral("SharedJson: stale instance update succeeds"));
    QJsonObject merged = readJsonObject(path);
    check(merged.value(QStringLiteral("n")).toInt() == 2,
          QStringLiteral("SharedJson: second instance bumped latest n (no lost update)"));
    check(merged.value(QStringLiteral("log")).toArray()
              == QJsonArray{QStringLiteral("a"), QStringLiteral("b")},
          QStringLiteral("SharedJson: second instance kept first instance's log entry"));

    // a 的快照仍是旧的 n=1 / log=[a]；只追加日志不能把 n 回退成 1。
    check(a.update(appendLog(QStringLiteral("a2"), false)),
          QStringLiteral("SharedJson: stale instance appends without bump"));
    merged = readJsonObject(path);
    check(merged.value(QStringLiteral("n")).toInt() == 2
              && merged.value(QStringLiteral("log")).toArray()
                  == QJsonArray{QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("a2")},
          QStringLiteral("SharedJson: read-modify-write never loses another instance's updates"));

    // 无变化更新不写盘、不通知。
    const int changedBefore = aChanged;
    check(a.update([](const QJsonValue &latest, QJsonValue *updated, QString *error) {
              Q_UNUSED(error);
              *updated = latest;
              return true;
          }),
          QStringLiteral("SharedJson: no-op update returns true"));
    check(aChanged == changedBefore, QStringLiteral("SharedJson: no-op update emits no changed"));

    // 更新函数拒绝：不写盘、快照不变、lastError 有说明。
    const QJsonObject beforeReject = readJsonObject(path);
    check(!a.update([](const QJsonValue &, QJsonValue *, QString *error) {
              if (error != nullptr) {
                *error = QStringLiteral("conflict");
              }
              return false;
          }),
          QStringLiteral("SharedJson: updater can abort the transaction"));
    check(a.lastError() == QStringLiteral("conflict")
              && readJsonObject(path) == beforeReject,
          QStringLiteral("SharedJson: aborted update leaves disk and snapshot untouched"));

    // 损坏文件：reload 保留快照并返回 false；update 先备份再重建。
    const QByteArray corrupt = "{broken";
    check(writeRaw(path, corrupt), QStringLiteral("SharedJson: seed corrupt shared file"));
    const QJsonObject snapshotBefore = a.data().toObject();
    check(!a.reload(), QStringLiteral("SharedJson: reload rejects corrupt JSON"));
    check(a.data().toObject() == snapshotBefore,
          QStringLiteral("SharedJson: corrupt reload keeps last valid snapshot"));
    check(a.update(appendLog(QStringLiteral("rebuilt"), false)),
          QStringLiteral("SharedJson: update rebuilds corrupt file after backup"));
    check(readAll(SharedData::backupPathFor(path, corrupt)) == corrupt,
          QStringLiteral("SharedJson: corrupt raw bytes backed up before rebuild"));
    merged = readJsonObject(path);
    check(merged.value(QStringLiteral("n")).toInt() == 0
              && merged.value(QStringLiteral("log")).toArray()
                  == QJsonArray{QStringLiteral("rebuilt")},
          QStringLiteral("SharedJson: rebuild starts from defaults plus this update"));

    // 归一化失败同样按损坏处理：备份原始字节后用默认值重建。
    const QString arrayPath = dir.filePath(QStringLiteral("array.json"));
    check(writeRaw(arrayPath, "[]"), QStringLiteral("SharedJson: seed normalized-invalid file"));
    SharedData::SharedJson arrayStore(arrayPath, defaults, normalize);
    check(!arrayStore.lastError().isEmpty(),
          QStringLiteral("SharedJson: invalid shape keeps defaults and reports error"));
    check(arrayStore.update(appendLog(QStringLiteral("x"), true)),
          QStringLiteral("SharedJson: update recovers normalized-invalid file"));
    check(readAll(SharedData::backupPathFor(arrayPath, "[]")) == "[]",
          QStringLiteral("SharedJson: normalized-invalid raw bytes backed up"));
    check(readJsonObject(arrayPath).value(QStringLiteral("n")).toInt() == 1,
          QStringLiteral("SharedJson: recovered file uses defaults as base"));

    // 锁被占用：update 返回 false、标记 busy、不写盘。
    const QString busyPath = dir.filePath(QStringLiteral("busy-shared.json"));
    SharedData::SharedJson busyStore(busyPath, defaults, normalize);
    check(busyStore.update(appendLog(QStringLiteral("seed"), false)),
          QStringLiteral("SharedJson: seed busy-store file"));
    const QByteArray busyBefore = readAll(busyPath);
    {
        SharedData::JsonLock blocker;
        check(blocker.lock(busyPath), QStringLiteral("SharedJson: hold lock on shared file"));
        check(!busyStore.update(appendLog(QStringLiteral("blocked"), false)),
              QStringLiteral("SharedJson: update fails while lock is held"));
        check(busyStore.lastUpdateTimedOut(),
              QStringLiteral("SharedJson: lock contention is reported as timeout"));
        check(readAll(busyPath) == busyBefore,
              QStringLiteral("SharedJson: busy update leaves disk untouched"));
    }
    check(busyStore.update(appendLog(QStringLiteral("after-release"), false)),
          QStringLiteral("SharedJson: update succeeds after lock release"));
    check(readJsonObject(busyPath).value(QStringLiteral("log")).toArray().size() == 2,
          QStringLiteral("SharedJson: post-release update applied"));

    // reload 对缺失文件的处理：回到默认值并通知。
    const QString gonePath = dir.filePath(QStringLiteral("gone.json"));
    SharedData::SharedJson gone(gonePath, defaults, normalize);
    check(writeRaw(gonePath, "{\"n\":5,\"log\":[\"z\"]}"),
          QStringLiteral("SharedJson: seed reload file"));
    int goneChanged = 0;
    QObject::connect(&gone, &SharedData::SharedJson::changed, [&goneChanged]() { ++goneChanged; });
    check(gone.reload() && gone.data().toObject().value(QStringLiteral("n")).toInt() == 5
              && goneChanged == 1,
          QStringLiteral("SharedJson: reload picks up valid external change"));
    check(gone.reload() && goneChanged == 1,
          QStringLiteral("SharedJson: identical reload does not notify"));
    check(QFile::remove(gonePath), QStringLiteral("SharedJson: remove reload file"));
    check(gone.reload() && gone.data().toObject().value(QStringLiteral("n")).toInt() == 0
              && goneChanged == 2,
          QStringLiteral("SharedJson: reload after deletion falls back to defaults"));
}

void testWatcher()
{
    QTemporaryDir dir;
    if (!check(dir.isValid(), QStringLiteral("watcher test: temporary dir"))) {
        return;
    }
    const QString root = dir.path();
    const QString cmdDir = QDir(root).filePath(QStringLiteral("cmd"));

    {
        SharedData::SharedDataWatcher watcher;
        int calls = 0;
        int refreshSignals = 0;
        QStringList seenFiles;
        QObject::connect(&watcher, &SharedData::SharedDataWatcher::refreshed,
                         [&refreshSignals](const QString &) { ++refreshSignals; });
        auto refresh = [&]() {
            ++calls;
            QStringList files;
            const QStringList names =
                QDir(cmdDir).entryList(QStringList{QStringLiteral("*.json")}, QDir::Files);
            for (const QString &name : names) {
                files.append(name);
            }
            files.sort();
            seenFiles = files;
            return true;
        };
        watcher.addDirectory(cmdDir, refresh);
        watcher.start(10, 60);
        check(watcher.isActive(), QStringLiteral("watcher: active after start"));
        check(calls == 1 && refreshSignals == 1,
              QStringLiteral("watcher: initial full scan refreshes once (missing dir)"));
        check(QDir(root).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty(),
              QStringLiteral("watcher: watching missing directory does not create it"));

        // 目录首次创建：通过父目录通知被发现并改为监听目录本身。
        check(QDir().mkpath(cmdDir), QStringLiteral("watcher: create watched directory"));
        check(waitUntil([&]() { return calls >= 2; }, 3000),
              QStringLiteral("watcher: notices directory creation through parent watcher"));

        const QString fileA = QDir(cmdDir).filePath(QStringLiteral("a.json"));
        QString error;
        check(SharedData::atomicWriteJsonObject(fileA, QJsonObject{{QStringLiteral("v"), 1}}, &error),
              QStringLiteral("watcher: create first JSON file"));
        check(waitUntil([&]() { return seenFiles.contains(QStringLiteral("a.json")); }, 3000),
              QStringLiteral("watcher: notices first JSON file creation"));

        check(SharedData::atomicWriteJsonObject(fileA, QJsonObject{{QStringLiteral("v"), 2}}, &error),
              QStringLiteral("watcher: atomically replace JSON file"));
        check(waitUntil([&]() { return readJsonObject(fileA).value(QStringLiteral("v")).toInt() == 2
                                       && calls >= 3; }, 3000),
              QStringLiteral("watcher: notices atomic replacement of JSON file"));

        // 回调失败后必须在下一次补查重试，而不是把失败当成功记住版本。
        watcher.stop();
        int failCalls = 0;
        SharedData::SharedDataWatcher retryWatcher;
        retryWatcher.addDirectory(cmdDir, [&failCalls]() {
            ++failCalls;
            return failCalls >= 3;
        });
        retryWatcher.start(5, 30);
        check(retryWatcher.isActive(), QStringLiteral("watcher: retry watcher active"));
        check(waitUntil([&]() { return failCalls >= 3; }, 3000),
              QStringLiteral("watcher: failed refresh is retried on fallback scans"));
        QThread::msleep(150);
        processEventsFor(20);
        check(failCalls == 3,
              QStringLiteral("watcher: successful refresh stops further forced retries"));
        retryWatcher.stop();
    }

    // 防抖合并：快速连续替换只触发有限次刷新，且看到最新内容。
    {
        const QString coalesceDir = QDir(root).filePath(QStringLiteral("coalesce"));
        check(QDir().mkpath(coalesceDir), QStringLiteral("watcher debounce: create dir"));
        SharedData::SharedDataWatcher watcher;
        int calls = 0;
        int lastValue = -1;
        watcher.addDirectory(coalesceDir, [&]() {
            ++calls;
            lastValue = readJsonObject(QDir(coalesceDir).filePath(QStringLiteral("data.json")))
                            .value(QStringLiteral("v")).toInt(-1);
            return true;
        });
        watcher.start(80, 3000);
        check(calls == 1, QStringLiteral("watcher debounce: initial scan"));
        for (int i = 1; i <= 8; ++i) {
            check(SharedData::atomicWriteJsonObject(QDir(coalesceDir).filePath(QStringLiteral("data.json")),
                                                    QJsonObject{{QStringLiteral("v"), i}}),
                  QStringLiteral("watcher debounce: rapid write %1").arg(i));
        }
        check(waitUntil([&]() { return lastValue == 8; }, 3000),
              QStringLiteral("watcher debounce: refresh sees the final value"));
        processEventsFor(140);
        check(calls >= 2 && calls <= 3,
              QStringLiteral("watcher debounce: burst coalesced into one refresh (calls=%1)").arg(calls));
        watcher.stop();
        const int callsAfterStop = calls;
        check(!watcher.isActive(), QStringLiteral("watcher: stop deactivates"));
        check(SharedData::atomicWriteJsonObject(QDir(coalesceDir).filePath(QStringLiteral("data.json")),
                                                QJsonObject{{QStringLiteral("v"), 99}}),
              QStringLiteral("watcher debounce: write after stop"));
        processEventsFor(160);
        check(calls == callsAfterStop,
              QStringLiteral("watcher: stopped watcher performs no further refreshes"));
    }
}

// ---------------------------------------------------------------- AppConfig

void testAppConfigBasicsAndCorruption()
{
    QTemporaryDir dir;
    if (!check(dir.isValid(), QStringLiteral("AppConfig test: temporary dir"))) {
        return;
    }

    // 首次运行：创建默认配置，旧接口保持兼容。
    {
        const QString root = dir.filePath(QStringLiteral("fresh"));
        AppConfig config(root);
        check(config.configRoot() == QDir::cleanPath(root),
              QStringLiteral("AppConfig: custom config root kept"));
        check(config.configPath() == QDir(root).filePath(QStringLiteral("app.json")),
              QStringLiteral("AppConfig: config path is <root>/app.json"));
        check(QFileInfo::exists(config.configPath()),
              QStringLiteral("AppConfig: first run writes app.json"));
        check(readJsonObject(config.configPath()) == AppConfig::defaults(),
              QStringLiteral("AppConfig: first run file equals defaults"));
        check(config.value(QStringLiteral("theme"), QStringLiteral("x")).toString() == QStringLiteral("dark"),
              QStringLiteral("AppConfig: value() reads loaded defaults"));
        check(config.value(QStringLiteral("missing_key"), 42).toInt() == 42,
              QStringLiteral("AppConfig: value() returns fallback for missing key"));
        check(!config.hasPendingChanges() && !config.isPersistencePaused()
                  && config.lastError().isEmpty(),
              QStringLiteral("AppConfig: clean state after load"));
        check(config.lastBackupPath().isEmpty(),
              QStringLiteral("AppConfig: no backup for a fresh config"));
    }

    // 截断的 JSON：重建前备份原始字节到带摘要的 .bak。
    {
        const QString root = dir.filePath(QStringLiteral("corrupt"));
        const QString path = QDir(root).filePath(QStringLiteral("app.json"));
        const QByteArray corrupt = "{\"theme\": \"light\", \"font_size\": 14";
        check(writeRaw(path, corrupt), QStringLiteral("AppConfig corrupt: seed file"));
        AppConfig config(root);
        const QString backup = SharedData::backupPathFor(path, corrupt);
        check(config.lastBackupPath() == backup,
              QStringLiteral("AppConfig corrupt: reports digest backup path"));
        check(readAll(backup) == corrupt,
              QStringLiteral("AppConfig corrupt: backup holds exact corrupt bytes"));
        check(readJsonObject(path) == AppConfig::defaults(),
              QStringLiteral("AppConfig corrupt: defaults rebuilt after backup"));
        check(config.value(QStringLiteral("theme")).toString() == QStringLiteral("dark"),
              QStringLiteral("AppConfig corrupt: in-memory defaults after rebuild"));

        // 再次损坏同一内容（同一摘要）：复用原备份，不覆盖。
        check(writeRaw(path, corrupt), QStringLiteral("AppConfig corrupt: seed same corruption again"));
        AppConfig again(root);
        check(again.lastBackupPath() == backup && readAll(backup) == corrupt,
              QStringLiteral("AppConfig corrupt: identical digest backup reused"));
    }

    // 合法 JSON 但不是对象（数组）：同样要备份后再重建。
    {
        const QString root = dir.filePath(QStringLiteral("non-object"));
        const QString path = QDir(root).filePath(QStringLiteral("app.json"));
        const QByteArray array = "[1, 2, 3]";
        check(writeRaw(path, array), QStringLiteral("AppConfig non-object: seed array file"));
        AppConfig config(root);
        check(config.lastBackupPath() == SharedData::backupPathFor(path, array)
                  && readAll(config.lastBackupPath()) == array,
              QStringLiteral("AppConfig non-object: array content backed up with digest"));
        check(readJsonObject(path) == AppConfig::defaults(),
              QStringLiteral("AppConfig non-object: defaults rebuilt"));
    }

    // 损坏且同名备份内容不匹配：备份与读取都必须失败，绝不覆盖任何一方。
    {
        const QString root = dir.filePath(QStringLiteral("backup-conflict"));
        const QString path = QDir(root).filePath(QStringLiteral("app.json"));
        const QByteArray corrupt = "{\"theme\": \"light\"";
        const QString backup = SharedData::backupPathFor(path, corrupt);
        check(writeRaw(path, corrupt), QStringLiteral("AppConfig backup conflict: seed corrupt file"));
        check(writeRaw(backup, "conflicting backup"), QStringLiteral("AppConfig backup conflict: seed wrong backup"));
        AppConfig config(root);
        check(!config.lastError().isEmpty(),
              QStringLiteral("AppConfig backup conflict: load records backup failure"));
        check(readAll(path) == corrupt,
              QStringLiteral("AppConfig backup conflict: corrupt original is not overwritten"));
        check(readAll(backup) == "conflicting backup",
              QStringLiteral("AppConfig backup conflict: existing backup is not overwritten"));
        check(config.value(QStringLiteral("theme")).toString() == QStringLiteral("dark"),
              QStringLiteral("AppConfig backup conflict: in-memory defaults only"));
        config.setValue(QStringLiteral("theme"), QStringLiteral("light"));
        check(config.hasPendingChanges() && !config.lastError().isEmpty(),
              QStringLiteral("AppConfig backup conflict: save keeps pending and reports failure"));
        check(readAll(path) == corrupt && readAll(backup) == "conflicting backup",
              QStringLiteral("AppConfig backup conflict: failed save writes nothing"));
    }

    // 保存过程中发现文件被其他进程破坏：先备份再基于本窗口快照重建，并通知备份路径。
    {
        const QString root = dir.filePath(QStringLiteral("corrupt-on-save"));
        AppConfig config(root);
        config.setValue(QStringLiteral("theme"), QStringLiteral("light"));
        const QString path = config.configPath();
        const QByteArray corrupt = "{\"theme\":";
        check(writeRaw(path, corrupt), QStringLiteral("AppConfig corrupt-on-save: corrupt file externally"));
        int backupSignals = 0;
        QObject::connect(&config, &AppConfig::corruptBackupCreated,
                         [&backupSignals](const QString &backup) {
                             if (QFile::exists(backup)) {
                                 ++backupSignals;
                             }
                         });
        config.setValue(QStringLiteral("font_size"), 15);
        const QString backup = SharedData::backupPathFor(path, corrupt);
        check(config.lastBackupPath() == backup && readAll(backup) == corrupt,
              QStringLiteral("AppConfig corrupt-on-save: corrupt bytes backed up before rebuild"));
        check(backupSignals == 1,
              QStringLiteral("AppConfig corrupt-on-save: backup notification emitted once"));
        const QJsonObject disk = readJsonObject(path);
        check(disk.value(QStringLiteral("theme")).toString() == QStringLiteral("light")
                  && disk.value(QStringLiteral("font_size")).toInt() == 15,
              QStringLiteral("AppConfig corrupt-on-save: rebuild keeps window snapshot + pending"));
        check(!config.hasPendingChanges() && config.lastError().isEmpty(),
              QStringLiteral("AppConfig corrupt-on-save: save completes after rebuild"));
    }
}

void testAppConfigMergeAndBusy()
{
    QTemporaryDir dir;
    if (!check(dir.isValid(), QStringLiteral("AppConfig merge test: temporary dir"))) {
        return;
    }

    // 两个实例交错保存：各自只提交本窗口改动的键，互不覆盖。
    {
        const QString root = dir.filePath(QStringLiteral("merge"));
        AppConfig a(root);
        AppConfig b(root);
        a.setValue(QStringLiteral("theme"), QStringLiteral("light"));
        b.setValue(QStringLiteral("font_size"), 14);
        QJsonObject disk = readJsonObject(a.configPath());
        check(disk.value(QStringLiteral("theme")).toString() == QStringLiteral("light"),
              QStringLiteral("AppConfig merge: first window theme kept"));
        check(disk.value(QStringLiteral("font_size")).toInt() == 14,
              QStringLiteral("AppConfig merge: stale second window merged instead of overwriting"));
        check(!a.hasPendingChanges() && !b.hasPendingChanges(),
              QStringLiteral("AppConfig merge: both flushes clear pending"));
        check(b.value(QStringLiteral("theme")).toString() == QStringLiteral("dark"),
              QStringLiteral("AppConfig merge: other window's key not injected into memory snapshot"));

        a.setValue(QStringLiteral("encoding"), QStringLiteral("GBK"));
        disk = readJsonObject(a.configPath());
        check(disk.value(QStringLiteral("theme")).toString() == QStringLiteral("light")
                  && disk.value(QStringLiteral("font_size")).toInt() == 14
                  && disk.value(QStringLiteral("encoding")).toString() == QStringLiteral("GBK"),
              QStringLiteral("AppConfig merge: third save keeps keys from both windows"));

        // 批量提交一次写盘，且保留磁盘上的未知扩展键。
        AppConfig c(root);
        c.setValues(QVariantMap{{QStringLiteral("send_hex"), true},
                                {QStringLiteral("send_crlf"), false}});
        disk = readJsonObject(c.configPath());
        check(disk.value(QStringLiteral("send_hex")).toBool() == true
                  && disk.value(QStringLiteral("send_crlf")).toBool() == false
                  && disk.value(QStringLiteral("theme")).toString() == QStringLiteral("light"),
              QStringLiteral("AppConfig merge: setValues saves multiple keys together"));
        c.saveSendOptions(true, true);
        disk = readJsonObject(c.configPath());
        check(disk.value(QStringLiteral("send_hex")).toBool() == true
                  && disk.value(QStringLiteral("send_crlf")).toBool() == true,
              QStringLiteral("AppConfig merge: saveSendOptions commits both send flags"));
    }
    {
        const QString root = dir.filePath(QStringLiteral("unknown"));
        const QString path = QDir(root).filePath(QStringLiteral("app.json"));
        check(writeRaw(path, "{\"theme\":\"light\",\"custom_key\":\"keep\",\"nested\":{\"a\":1}}"),
              QStringLiteral("AppConfig unknown keys: seed file"));
        AppConfig config(root);
        config.setValue(QStringLiteral("font_size"), 16);
        const QJsonObject disk = readJsonObject(path);
        check(disk.value(QStringLiteral("theme")).toString() == QStringLiteral("light")
                  && disk.value(QStringLiteral("custom_key")).toString() == QStringLiteral("keep")
                  && disk.value(QStringLiteral("nested")).toObject().value(QStringLiteral("a")).toInt() == 1
                  && disk.value(QStringLiteral("font_size")).toInt() == 16,
              QStringLiteral("AppConfig unknown keys: non-default extension keys survive save"));
    }

    // 锁被其他实例占用：不阻塞、不写盘、保留 pending，并在锁释放后自动重试成功。
    {
        const QString root = dir.filePath(QStringLiteral("busy"));
        AppConfig config(root);
        SharedData::JsonLock blocker;
        if (!check(blocker.lock(config.configPath()),
                   QStringLiteral("AppConfig busy: acquire external index lock"))) {
            return;
        }
        const QByteArray before = readAll(config.configPath());
        config.setValue(QStringLiteral("theme"), QStringLiteral("light"));
        check(config.hasPendingChanges(),
              QStringLiteral("AppConfig busy: setValue keeps pending while lock is held"));
        check(!config.lastError().isEmpty(),
              QStringLiteral("AppConfig busy: lastError explains contention"));
        check(readAll(config.configPath()) == before,
              QStringLiteral("AppConfig busy: held lock prevents any write"));
        check(!config.flushPending(40),
              QStringLiteral("AppConfig busy: explicit flush with budget still fails while held"));
        check(config.hasPendingChanges(),
              QStringLiteral("AppConfig busy: failed flush retains pending"));
        blocker.unlock();
        check(waitUntil([&]() { return !config.hasPendingChanges(); }, 3000),
              QStringLiteral("AppConfig busy: retry timer saves after lock release"));
        check(readJsonObject(config.configPath()).value(QStringLiteral("theme")).toString()
                  == QStringLiteral("light"),
              QStringLiteral("AppConfig busy: retried value persisted"));
        check(config.lastError().isEmpty(), QStringLiteral("AppConfig busy: error cleared after success"));
    }

    // 显式等待预算：flushPending(1500) 在另一线程释放锁后成功，避免关闭确认误报失败。
    {
        const QString root = dir.filePath(QStringLiteral("wait"));
        AppConfig config(root);
        std::atomic<bool> lockAcquired{false};
        std::thread releaser([&config, &lockAcquired]() {
            SharedData::JsonLock blocker;
            if (blocker.lock(config.configPath())) {
                lockAcquired.store(true);
                QThread::msleep(120);
                blocker.unlock();
            }
        });
        for (int spin = 0; !lockAcquired.load() && spin < 5000; ++spin) {
            QThread::msleep(1);
        }
        if (!check(lockAcquired.load(),
                   QStringLiteral("AppConfig wait: hold lock for waiter test"))) {
            releaser.join();
            return;
        }
        config.setValue(QStringLiteral("font_size"), 18);
        QElapsedTimer elapsed;
        elapsed.start();
        const bool saved = config.flushPending(1500);
        releaser.join();
        check(saved && !config.hasPendingChanges(),
              QStringLiteral("AppConfig wait: flushPending waits for transient lock and saves "
                             "(saved=%1 pending=%2 elapsed=%3ms error=%4)")
                  .arg(saved).arg(config.hasPendingChanges()).arg(elapsed.elapsed())
                  .arg(config.lastError()));
        check(elapsed.elapsed() >= 80,
              QStringLiteral("AppConfig wait: flushPending actually waited for the lock"));
        check(readJsonObject(config.configPath()).value(QStringLiteral("font_size")).toInt() == 18,
              QStringLiteral("AppConfig wait: waited save persisted value (disk font_size=%1)")
                  .arg(readJsonObject(config.configPath()).value(QStringLiteral("font_size")).toInt()));
    }
}

void testAppConfigPauseCancelDiscard()
{
    QTemporaryDir dir;
    if (!check(dir.isValid(), QStringLiteral("AppConfig pause test: temporary dir"))) {
        return;
    }
    const QString root = dir.filePath(QStringLiteral("pause"));
    AppConfig config(root);
    const QString path = config.configPath();

    // 暂停期间 setValue 只更新内存/pending，不写盘；恢复后立即补写。
    config.setPersistencePaused(true);
    check(config.isPersistencePaused(), QStringLiteral("AppConfig pause: paused flag set"));
    config.setValue(QStringLiteral("theme"), QStringLiteral("light"));
    check(config.hasPendingChanges(), QStringLiteral("AppConfig pause: change staged while paused"));
    check(readJsonObject(path).value(QStringLiteral("theme")).toString() == QStringLiteral("dark"),
          QStringLiteral("AppConfig pause: paused change not written"));
    check(config.value(QStringLiteral("theme")).toString() == QStringLiteral("light"),
          QStringLiteral("AppConfig pause: value() reflects staged local change"));
    processEventsFor(120);
    check(readJsonObject(path).value(QStringLiteral("theme")).toString() == QStringLiteral("dark"),
          QStringLiteral("AppConfig pause: no automatic flush while paused"));
    config.setPersistencePaused(false);
    check(waitUntil([&]() { return !config.hasPendingChanges(); }, 3000),
          QStringLiteral("AppConfig pause: resuming with pending schedules an immediate save"));
    check(readJsonObject(path).value(QStringLiteral("theme")).toString() == QStringLiteral("light"),
          QStringLiteral("AppConfig pause: resumed save persisted"));

    // 关闭确认：暂停 + 锁被占用 → flushPending 失败，用户取消后恢复重试。
    config.setPersistencePaused(true);
    SharedData::JsonLock blocker;
    if (!check(blocker.lock(path), QStringLiteral("AppConfig close-confirm: hold lock"))) {
        return;
    }
    config.setValue(QStringLiteral("font_size"), 16);
    check(!config.flushPending(0),
          QStringLiteral("AppConfig close-confirm: close flush reports failure while busy"));
    check(config.hasPendingChanges() && !config.lastError().isEmpty(),
          QStringLiteral("AppConfig close-confirm: pending and error visible to the dialog"));
    blocker.unlock();
    processEventsFor(160);
    check(config.hasPendingChanges(),
          QStringLiteral("AppConfig close-confirm: paused state does not auto-save after failure"));
    check(readJsonObject(path).value(QStringLiteral("font_size")).toInt() != 16,
          QStringLiteral("AppConfig close-confirm: failed close flush wrote nothing"));
    // 明确 flush（例如用户重试关闭）在暂停时仍允许写盘。
    check(config.flushPending(0),
          QStringLiteral("AppConfig close-confirm: explicit flush works while paused"));
    check(!config.hasPendingChanges()
              && readJsonObject(path).value(QStringLiteral("font_size")).toInt() == 16,
          QStringLiteral("AppConfig close-confirm: explicit paused flush persisted value"));
    // 取消关闭：恢复持久化，之后编辑照常保存。
    config.setPersistencePaused(false);
    config.setValue(QStringLiteral("font_size"), 17);
    check(!config.hasPendingChanges()
              && readJsonObject(path).value(QStringLiteral("font_size")).toInt() == 17,
          QStringLiteral("AppConfig close-confirm: resumed config saves new edits immediately"));

    // 用户明确选择放弃：pending 被丢弃且恢复后也不会写盘。
    config.setPersistencePaused(true);
    config.setValue(QStringLiteral("theme"), QStringLiteral("dark"));
    check(config.hasPendingChanges(), QStringLiteral("AppConfig discard: staged change"));
    config.discardPendingChanges();
    check(!config.hasPendingChanges(), QStringLiteral("AppConfig discard: clears pending"));
    config.setPersistencePaused(false);
    processEventsFor(120);
    check(readJsonObject(path).value(QStringLiteral("theme")).toString() == QStringLiteral("light"),
          QStringLiteral("AppConfig discard: discarded change never reaches disk"));
    check(config.value(QStringLiteral("theme")).toString() == QStringLiteral("light"),
          QStringLiteral("AppConfig discard: explicitly discarded value not added to disk"));
}

void testAppConfigThreads()
{
    QTemporaryDir dir;
    if (!check(dir.isValid(), QStringLiteral("AppConfig threads test: temporary dir"))) {
        return;
    }
    const QString root = dir.filePath(QStringLiteral("threads"));
    AppConfig config(root);

    constexpr int ThreadCount = 4;
    constexpr int PerThread = 30;
    std::atomic<int> readBackFailures{0};
    std::vector<std::thread> workers;
    workers.reserve(ThreadCount);
    for (int thread = 0; thread < ThreadCount; ++thread) {
        workers.emplace_back([&config, &readBackFailures, thread]() {
            for (int index = 0; index < PerThread; ++index) {
                config.setValue(QStringLiteral("thread_%1_%2").arg(thread).arg(index), index);
                const QVariant readBack =
                    config.value(QStringLiteral("thread_%1_%2").arg(thread).arg(index));
                if (readBack.toInt() != index) {
                    ++readBackFailures;
                }
            }
        });
    }
    for (std::thread &worker : workers) {
        worker.join();
    }
    check(readBackFailures.load() == 0,
          QStringLiteral("AppConfig threads: value() sees own write from every worker"));
    check(config.flushPending(3000),
          QStringLiteral("AppConfig threads: final flush succeeds after workers join"));
    check(!config.hasPendingChanges(), QStringLiteral("AppConfig threads: no pending left"));

    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    const QJsonObject disk = readJsonObject(config.configPath());
    int found = 0;
    for (int thread = 0; thread < ThreadCount; ++thread) {
        for (int index = 0; index < PerThread; ++index) {
            const QJsonValue value =
                disk.value(QStringLiteral("thread_%1_%2").arg(thread).arg(index));
            if (value.isDouble() && value.toInt() == index) {
                ++found;
            }
        }
    }
    check(found == ThreadCount * PerThread,
          QStringLiteral("AppConfig threads: all %1 keys persisted (found %2)")
              .arg(ThreadCount * PerThread).arg(found));
    check(disk.value(QStringLiteral("theme")).toString() == QStringLiteral("dark")
              && disk.value(QStringLiteral("font_size")).toInt() == 11,
          QStringLiteral("AppConfig threads: defaults not corrupted by concurrent writers"));
    check(disk == config.snapshot(),
          QStringLiteral("AppConfig threads: final snapshot matches disk"));
}

void testAppConfigUnreadableFile()
{
#ifdef Q_OS_WIN
    QTemporaryDir dir;
    if (!check(dir.isValid(), QStringLiteral("AppConfig unreadable test: temporary dir"))) {
        return;
    }
    const QString root = dir.filePath(QStringLiteral("locked"));
    const QString path = QDir(root).filePath(QStringLiteral("app.json"));
    const QByteArray seed = "{\"theme\":\"light\",\"custom\":\"keep\"}";
    check(writeRaw(path, seed), QStringLiteral("AppConfig unreadable: seed config"));

    HANDLE handle = CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()),
                                GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (!check(handle != INVALID_HANDLE_VALUE,
               QStringLiteral("AppConfig unreadable: open app.json exclusively"))) {
        return;
    }

    AppConfig config(root);
    check(readViaHandle(handle) == seed,
          QStringLiteral("AppConfig unreadable: incomplete/unreadable config is not overwritten on load"));
    check(!config.lastError().isEmpty(),
          QStringLiteral("AppConfig unreadable: load failure is recorded"));
    config.setValue(QStringLiteral("font_size"), 15);
    check(config.hasPendingChanges(),
          QStringLiteral("AppConfig unreadable: save failure keeps pending"));
    check(readViaHandle(handle) == seed,
          QStringLiteral("AppConfig unreadable: save never overwrites unreadable config"));
    check(QDir(root).entryList(QStringList{QStringLiteral("*.bak")}, QDir::Files).isEmpty(),
          QStringLiteral("AppConfig unreadable: IO failure does not create a bogus corrupt backup"));

    CloseHandle(handle);
    check(waitUntil([&]() { return !config.hasPendingChanges(); }, 5000),
          QStringLiteral("AppConfig unreadable: retry saves after file becomes readable"));
    const QJsonObject disk = readJsonObject(path);
    check(disk.value(QStringLiteral("theme")).toString() == QStringLiteral("light")
              && disk.value(QStringLiteral("custom")).toString() == QStringLiteral("keep")
              && disk.value(QStringLiteral("font_size")).toInt() == 15,
          QStringLiteral("AppConfig unreadable: retry merges pending into original complete config"));
    check(config.lastError().isEmpty(),
          QStringLiteral("AppConfig unreadable: error cleared after retry success"));
#endif
}

// ---------------------------------------------------------------- CommandStore

void testCommandStoreIndex()
{
    QTemporaryDir dir;
    if (!check(dir.isValid(), QStringLiteral("CommandStore index test: temporary dir"))) {
        return;
    }

    // 1) 默认索引只读；显式 updateIndex() 才落盘。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("fresh"));
        CommandStore store(cmdDir);
        const CommandStore::IndexResult read = store.readIndex();
        check(read.ok() && read.index.current == 1 && read.index.files.size() == 1
                  && read.index.files.first().id == 1 && read.index.files.first().note.isEmpty()
                  && !read.index.nextId.has_value(),
              QStringLiteral("CommandStore: fresh index is default {1} without next_id"));
        check(!QFile::exists(store.indexPath()) && !QFile::exists(store.rowsPath(1)),
              QStringLiteral("CommandStore: readIndex creates no files"));
        const CommandStore::IndexResult created = store.updateIndex();
        check(created.ok() && QFile::exists(store.indexPath()) && QFile::exists(store.rowsPath(1)),
              QStringLiteral("CommandStore: updateIndex materializes default index + cmd_1"));
        check(readJsonArray(store.rowsPath(1)).isEmpty(),
              QStringLiteral("CommandStore: cmd_1.json starts as empty array"));
    }

    // 2) 新增配置跳过孤立命令文件，不覆盖它的内容。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("add"));
        CommandStore store(cmdDir);
        store.updateIndex();
        const QString orphanPath = store.rowsPath(2);
        const QByteArray orphan = "[{\"id\":\"orphan\",\"text\":\"keep me\"}]";
        check(writeRaw(orphanPath, orphan), QStringLiteral("CommandStore add: seed orphan cmd_2.json"));

        CommandStore::IndexUpdate add;
        add.add = true;
        const CommandStore::IndexResult added = store.updateIndex(add);
        check(added.ok() && added.index.current == 3 && added.index.files.size() == 2
                  && added.index.files.at(1).id == 3 && added.index.files.at(1).note.isEmpty(),
              QStringLiteral("CommandStore add: skips existing orphan and allocates id 3"));
        check(readAll(orphanPath) == orphan,
              QStringLiteral("CommandStore add: orphan cmd_2.json content untouched"));
        check(QFile::exists(store.rowsPath(3)) && readJsonArray(store.rowsPath(3)).isEmpty(),
              QStringLiteral("CommandStore add: new cmd_3.json created empty"));
        const QJsonObject indexDisk = readJsonObject(store.indexPath());
        check(indexDisk.value(QStringLiteral("current")).toInt() == 3
                  && indexDisk.value(QStringLiteral("files")).toArray().size() == 2,
              QStringLiteral("CommandStore add: index.json persisted current/files"));

        const CommandStore::IndexResult addedAgain = store.updateIndex(add);
        check(addedAgain.ok() && addedAgain.index.current == 4
                  && addedAgain.index.files.size() == 3
                  && addedAgain.index.files.at(2).id == 4,
              QStringLiteral("CommandStore add: subsequent id increments past max"));

        // 重命名不改变 current；选择只改变 current。
        CommandStore::IndexUpdate rename;
        rename.rename = qMakePair(3, QStringLiteral("配置三"));
        const CommandStore::IndexResult renamed = store.updateIndex(rename);
        check(renamed.ok() && renamed.index.files.at(1).note == QStringLiteral("配置三")
                  && renamed.index.current == 4,
              QStringLiteral("CommandStore rename: updates note without changing current"));
        check(readJsonObject(store.indexPath()).value(QStringLiteral("files")).toArray()
                  .at(1).toObject().value(QStringLiteral("note")).toString()
                  == QStringLiteral("配置三"),
              QStringLiteral("CommandStore rename: persisted"));

        CommandStore::IndexUpdate select;
        select.select = 1;
        const CommandStore::IndexResult selected = store.updateIndex(select);
        check(selected.ok() && selected.index.current == 1,
              QStringLiteral("CommandStore select: changes current"));
        check(readJsonObject(store.indexPath()).value(QStringLiteral("current")).toInt() == 1,
              QStringLiteral("CommandStore select: persisted"));

        // 无效的 rename/select/remove 在当前索引存在时只是只读，不改写。
        const QByteArray indexBefore = readAll(store.indexPath());
        CommandStore::IndexUpdate noop;
        noop.rename = qMakePair(99, QStringLiteral("nope"));
        noop.select = 99;
        const CommandStore::IndexResult noopResult = store.updateIndex(noop);
        check(noopResult.ok() && noopResult.index == selected.index
                  && readAll(store.indexPath()) == indexBefore,
              QStringLiteral("CommandStore: no-op update leaves index.json untouched"));
        CommandStore::IndexUpdate removeMissing;
        removeMissing.removeId = 99;
        const CommandStore::IndexResult removeResult = store.updateIndex(removeMissing);
        check(removeResult.ok() && removeResult.index == selected.index,
              QStringLiteral("CommandStore: removing unknown id is a no-op"));
    }

    // 3) 99 份配置上限；删除不回收编号；删除最后一份时换新编号重置。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("limit"));
        CommandStore store(cmdDir);
        int addedCount = 0;
        for (int i = 1; i < CommandStore::MaxConfigs; ++i) {
            CommandStore::IndexUpdate add;
            add.add = true;
            const CommandStore::IndexResult result = store.updateIndex(add);
            if (result.ok()) {
                ++addedCount;
            } else {
                check(false, QStringLiteral("CommandStore limit: add %1 failed (%2)")
                                 .arg(i).arg(result.error));
                break;
            }
        }
        CommandStore::IndexResult state = store.readIndex();
        check(addedCount == 98 && state.ok()
                  && state.index.files.size() == CommandStore::MaxConfigs,
              QStringLiteral("CommandStore limit: can create 99 configs"));
        const QByteArray indexBefore = readAll(store.indexPath());

        CommandStore::IndexUpdate overflow;
        overflow.add = true;
        const CommandStore::IndexResult full = store.updateIndex(overflow);
        check(full.status == CommandStore::Status::ProfilesFull,
              QStringLiteral("CommandStore limit: 100th config rejected with ProfilesFull"));
        check(!QFile::exists(store.rowsPath(100)),
              QStringLiteral("CommandStore limit: rejected add creates no command file"));
        check(readAll(store.indexPath()) == indexBefore,
              QStringLiteral("CommandStore limit: rejected add leaves index unchanged"));

        CommandStore::IndexUpdate remove;
        remove.removeId = 50;
        const CommandStore::IndexResult removed = store.updateIndex(remove);
        check(removed.ok() && removed.index.files.size() == CommandStore::MaxConfigs - 1
                  && removed.index.nextId.has_value() && *removed.index.nextId == 100
                  && removed.index.current == 51,
              QStringLiteral("CommandStore remove: records next_id=100 and does not reuse id"));
        check(!QFile::exists(store.rowsPath(50)),
              QStringLiteral("CommandStore remove: deleted command file removed"));
        check(readJsonObject(store.indexPath()).value(QStringLiteral("next_id")).toInt() == 100,
              QStringLiteral("CommandStore remove: next_id persisted"));

        CommandStore::IndexUpdate reAdd;
        reAdd.add = true;
        const CommandStore::IndexResult reAdded = store.updateIndex(reAdd);
        check(reAdded.ok() && reAdded.index.files.size() == CommandStore::MaxConfigs
                  && reAdded.index.current == 100 && QFile::exists(store.rowsPath(100)),
              QStringLiteral("CommandStore remove: next add uses 100, deleted id 50 not reused"));
        bool has50 = false;
        for (const CommandProfile &profile : reAdded.index.files) {
            has50 = has50 || profile.id == 50;
        }
        check(!has50, QStringLiteral("CommandStore remove: id 50 stays unused"));

        // 重置最后一份配置：换用新编号，旧命令文件删除。
        const QString singleDir = dir.filePath(QStringLiteral("reset"));
        CommandStore single(singleDir);
        single.updateIndex();
        check(writeRows(single.rowsPath(1), {makeRow(QStringLiteral("a"), QStringLiteral("AT"))}),
              QStringLiteral("CommandStore reset: seed cmd_1 rows"));
        CommandStore::IndexUpdate reset;
        reset.removeId = 1;
        const CommandStore::IndexResult resetted = single.updateIndex(reset);
        check(resetted.ok() && resetted.index.files.size() == 1
                  && resetted.index.files.first().id == 2 && resetted.index.current == 2
                  && resetted.index.nextId.has_value() && *resetted.index.nextId == 3,
              QStringLiteral("CommandStore reset: last config replaced by fresh id 2, next_id 3"));
        check(!QFile::exists(single.rowsPath(1)) && QFile::exists(single.rowsPath(2))
                  && single.readRows(2).rows.isEmpty(),
              QStringLiteral("CommandStore reset: old cmd_1 removed, new cmd_2 empty"));
    }
}

void testCommandStoreGuardAndInvalid()
{
    QTemporaryDir dir;
    if (!check(dir.isValid(), QStringLiteral("CommandStore guard test: temporary dir"))) {
        return;
    }

    // 索引缺失但已有命令文件：所有写入口都必须拒绝，不能覆盖或新建任何文件。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("missing-index"));
        CommandStore store(cmdDir);
        const QByteArray rows = "[{\"id\":\"r1\",\"text\":\"AT+RST\",\"hex\":false,\"crlf\":true}]";
        check(writeRaw(store.rowsPath(1), rows),
              QStringLiteral("CommandStore guard: seed cmd_1.json without index"));
        const CommandStore::IndexResult read = store.readIndex();
        check(read.status == CommandStore::Status::Invalid
                  && read.error.contains(QStringLiteral("missing")),
              QStringLiteral("CommandStore guard: missing index with cmd files is Invalid"));
        CommandStore::IndexUpdate add;
        add.add = true;
        check(store.updateIndex(add).status == CommandStore::Status::Invalid,
              QStringLiteral("CommandStore guard: add rejected when index missing"));
        CommandStore::IndexUpdate select;
        select.select = 1;
        check(store.updateIndex(select).status == CommandStore::Status::Invalid,
              QStringLiteral("CommandStore guard: select rejected when index missing"));
        check(store.updateIndex().status == CommandStore::Status::Invalid,
              QStringLiteral("CommandStore guard: no-op update rejected when index missing"));
        check(!QFile::exists(store.indexPath()),
              QStringLiteral("CommandStore guard: no index.json created from existing cmd files"));
        check(readAll(store.rowsPath(1)) == rows,
              QStringLiteral("CommandStore guard: cmd_1.json content untouched"));
        check(QDir(cmdDir).entryList(QStringList{QStringLiteral("cmd_*.json")}, QDir::Files).size() == 1,
              QStringLiteral("CommandStore guard: no extra command files created"));

        const CommandStore::SaveResult save = store.saveRows(
            1, {makeRow(QStringLiteral("r1"), QStringLiteral("AT+RST"))},
            {makeRow(QStringLiteral("r1"), QStringLiteral("CHANGED"))});
        check(save.status == CommandStore::Status::Invalid,
              QStringLiteral("CommandStore guard: saveRows rejected when index missing"));
        check(readAll(store.rowsPath(1)) == rows,
              QStringLiteral("CommandStore guard: saveRows never overwrites cmd_1.json without index"));
    }

    // 索引中 id 重复：拒绝读取与所有写入，已有命令文件保持不变。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("duplicate-index"));
        CommandStore store(cmdDir);
        const QByteArray index =
            "{\"current\":1,\"files\":[{\"id\":1,\"note\":\"a\"},{\"id\":1,\"note\":\"b\"},"
            "{\"id\":2,\"note\":\"\"}]}";
        const QByteArray rows1 = "[{\"id\":\"a\",\"text\":\"cmd-1\"}]";
        const QByteArray rows2 = "[{\"id\":\"b\",\"text\":\"cmd-2\"}]";
        check(writeRaw(store.indexPath(), index), QStringLiteral("CommandStore dup: seed duplicate index"));
        check(writeRaw(store.rowsPath(1), rows1), QStringLiteral("CommandStore dup: seed cmd_1"));
        check(writeRaw(store.rowsPath(2), rows2), QStringLiteral("CommandStore dup: seed cmd_2"));
        check(store.readIndex().status == CommandStore::Status::Invalid,
              QStringLiteral("CommandStore dup: duplicate config ids rejected"));
        CommandStore::IndexUpdate add;
        add.add = true;
        check(store.updateIndex(add).status == CommandStore::Status::Invalid,
              QStringLiteral("CommandStore dup: add rejected"));
        CommandStore::IndexUpdate select;
        select.select = 2;
        check(store.updateIndex(select).status == CommandStore::Status::Invalid,
              QStringLiteral("CommandStore dup: select rejected"));
        const CommandStore::SaveResult save = store.saveRows(
            1, {makeRow(QStringLiteral("a"), QStringLiteral("cmd-1"))},
            {makeRow(QStringLiteral("a"), QStringLiteral("changed"))});
        check(save.status == CommandStore::Status::Invalid,
              QStringLiteral("CommandStore dup: saveRows rejected"));
        check(readAll(store.indexPath()) == index && readAll(store.rowsPath(1)) == rows1
                  && readAll(store.rowsPath(2)) == rows2,
              QStringLiteral("CommandStore dup: invalid index and command files untouched"));
        check(QDir(cmdDir).entryList(QStringList{QStringLiteral("cmd_*.json")}, QDir::Files).size() == 2,
              QStringLiteral("CommandStore dup: no command files added"));
    }

    // 多种损坏索引形态：一律 Invalid，且写入口不触碰 cmd_1.json。
    {
        const QList<QByteArray> invalidIndexes = {
            QByteArray("not json"),
            QByteArray("null"),
            QByteArray("[]"),
            QByteArray("{\"current\":1}"),
            QByteArray("{\"current\":1,\"files\":[]}"),
            QByteArray("{\"current\":1,\"files\":{}}"),
            QByteArray("{\"current\":1,\"files\":[1]}"),
            QByteArray("{\"current\":1,\"files\":[{\"id\":0,\"note\":\"\"}]}"),
            QByteArray("{\"current\":1,\"files\":[{\"id\":\"1\",\"note\":\"\"}]}"),
            QByteArray("{\"current\":1,\"files\":[{\"id\":1,\"note\":5}]}"),
            QByteArray("{\"current\":1,\"files\":[{\"id\":1}],\"next_id\":\"x\"}"),
            QByteArray("{\"current\":1,\"files\":[{\"id\":1}],\"next_id\":1.5}"),
        };
        const QString cmdDir = dir.filePath(QStringLiteral("invalid-index"));
        CommandStore store(cmdDir);
        const QByteArray rows = "[{\"id\":\"keep\",\"text\":\"keep me\"}]";
        check(writeRaw(store.rowsPath(1), rows), QStringLiteral("CommandStore invalid: seed cmd_1"));
        int caseIndex = 0;
        for (const QByteArray &index : invalidIndexes) {
            ++caseIndex;
            check(writeRaw(store.indexPath(), index),
                  QStringLiteral("CommandStore invalid: seed index case %1").arg(caseIndex));
            const CommandStore::IndexResult read = store.readIndex();
            check(read.status == CommandStore::Status::Invalid,
                  QStringLiteral("CommandStore invalid: case %1 rejected by readIndex").arg(caseIndex));
            CommandStore::IndexUpdate add;
            add.add = true;
            check(store.updateIndex(add).status == CommandStore::Status::Invalid,
                  QStringLiteral("CommandStore invalid: case %1 rejects add").arg(caseIndex));
            const CommandStore::SaveResult save = store.saveRows(
                1, {makeRow(QStringLiteral("keep"), QStringLiteral("keep me"))},
                {makeRow(QStringLiteral("keep"), QStringLiteral("changed"))});
            check(save.status == CommandStore::Status::Invalid,
                  QStringLiteral("CommandStore invalid: case %1 rejects saveRows").arg(caseIndex));
            check(readAll(store.indexPath()) == index && readAll(store.rowsPath(1)) == rows,
                  QStringLiteral("CommandStore invalid: case %1 leaves files untouched").arg(caseIndex));
        }
        check(QDir(cmdDir).entryList(QStringList{QStringLiteral("cmd_*.json")}, QDir::Files).size() == 1,
              QStringLiteral("CommandStore invalid: invalid index never creates new command files"));
    }

    // updateIndex 锁被占用：Busy，不创建索引/命令文件。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("index-busy"));
        CommandStore store(cmdDir);
        store.updateIndex();
        const QByteArray before = readAll(store.indexPath());
        SharedData::JsonLock blocker;
        if (check(blocker.lock(store.indexPath()),
                  QStringLiteral("CommandStore busy: hold index lock"))) {
            CommandStore::IndexUpdate add;
            add.add = true;
            const CommandStore::IndexResult busy = store.updateIndex(add, 0);
            check(busy.status == CommandStore::Status::Busy,
                  QStringLiteral("CommandStore busy: updateIndex reports Busy"));
            check(readAll(store.indexPath()) == before && !QFile::exists(store.rowsPath(2)),
                  QStringLiteral("CommandStore busy: no files changed while index locked"));
        }
    }
}

void testCommandStoreRowsAndMerge()
{
    QTemporaryDir dir;
    if (!check(dir.isValid(), QStringLiteral("CommandStore merge test: temporary dir"))) {
        return;
    }

    // 旧文件（无 id、缺字段）读取：稳定 legacy id、默认值、类型校验。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("legacy"));
        CommandStore store(cmdDir);
        store.updateIndex();
        const QByteArray legacyRaw =
            "[{\"text\":\"AT\",\"hex\":false,\"crlf\":true},"
            "{\"text\":\"00 11\",\"hex\":1,\"crlf\":0,\"note\":\"hex\"}]";
        check(writeRaw(store.rowsPath(1), legacyRaw), QStringLiteral("CommandStore legacy: seed old rows"));
        const CommandStore::RowsResult legacy = store.readRows(1);
        check(legacy.ok() && legacy.rows.size() == 2
                  && legacy.rows.at(0).id == QStringLiteral("legacy-0")
                  && legacy.rows.at(1).id == QStringLiteral("legacy-1"),
              QStringLiteral("CommandStore legacy: deterministic legacy ids"));
        check(legacy.rows.at(0).note.isEmpty() && legacy.rows.at(0).crlf
                  && legacy.rows.at(1).hex && !legacy.rows.at(1).crlf
                  && legacy.rows.at(1).note == QStringLiteral("hex"),
              QStringLiteral("CommandStore legacy: truthiness/type normalization"));

        const CommandStore::SaveResult saved = store.saveRows(1, legacy.rows, legacy.rows);
        check(saved.ok() && saved.rows == legacy.rows,
              QStringLiteral("CommandStore legacy: saving unchanged snapshot succeeds"));
        check(readAll(store.rowsPath(1)) == legacyRaw,
              QStringLiteral("CommandStore legacy: saving unchanged snapshot rewrites nothing"));
        // 第一次真正修改时，旧行必须带着稳定的 legacy id 落盘（否则另一窗口会认成新行）。
        QVector<CommandRow> legacyEdited = legacy.rows;
        legacyEdited[0].text = QStringLiteral("AT+EDITED");
        const CommandStore::SaveResult legacySaved = store.saveRows(1, legacy.rows, legacyEdited);
        check(legacySaved.ok() && legacySaved.rows == legacyEdited,
              QStringLiteral("CommandStore legacy: first real save merges legacy rows by id"));
        const CommandStore::RowsResult reread = store.readRows(1);
        const QJsonArray legacyDisk = readJsonArray(store.rowsPath(1));
        check(reread.ok() && reread.rows == legacyEdited
                  && legacyDisk.size() == 2
                  && legacyDisk.at(0).toObject().value(QStringLiteral("id")).toString()
                      == QStringLiteral("legacy-0")
                  && legacyDisk.at(1).toObject().value(QStringLiteral("id")).toString()
                      == QStringLiteral("legacy-1"),
              QStringLiteral("CommandStore legacy: first real save persists legacy ids"));

        const QVector<QByteArray> badRows = {
            QByteArray("{\"id\":\"x\"}"),
            QByteArray("[1]"),
            QByteArray("[{\"id\":\"x\",\"text\":5}]"),
            QByteArray("[{\"id\":\"x\",\"note\":5}]"),
            QByteArray("[{\"id\":\"x\",\"text\":\"a\"},{\"id\":\"x\",\"text\":\"b\"}]"),
            QByteArray("[{\"id\":\"\",\"text\":\"a\"}]"),
            QByteArray("[{\"id\":5,\"text\":\"a\"}]"),
            QByteArray("not json"),
        };
        int badIndex = 0;
        for (const QByteArray &raw : badRows) {
            ++badIndex;
            check(writeRaw(store.rowsPath(1), raw),
                  QStringLiteral("CommandStore bad rows: seed case %1").arg(badIndex));
            const CommandStore::RowsResult bad = store.readRows(1);
            check(bad.status == CommandStore::Status::Invalid,
                  QStringLiteral("CommandStore bad rows: case %1 rejected").arg(badIndex));
            const CommandStore::SaveResult badSave =
                store.saveRows(1, {makeRow(QStringLiteral("x"), QStringLiteral("a"))},
                               {makeRow(QStringLiteral("x"), QStringLiteral("b"))});
            check(badSave.status == CommandStore::Status::Invalid,
                  QStringLiteral("CommandStore bad rows: case %1 blocks saveRows").arg(badIndex));
            check(readAll(store.rowsPath(1)) == raw,
                  QStringLiteral("CommandStore bad rows: case %1 untouched").arg(badIndex));
        }
        check(writeRaw(store.rowsPath(1), "[]"), QStringLiteral("CommandStore rows: seed empty array"));
        const CommandStore::RowsResult empty = store.readRows(1);
        check(empty.ok() && empty.rows.isEmpty(),
              QStringLiteral("CommandStore rows: empty array parses to empty rows"));
        const CommandStore::RowsResult absent = store.readRows(42);
        check(absent.ok() && absent.rows.isEmpty(),
              QStringLiteral("CommandStore rows: missing cmd file parses to empty rows"));
    }

    // 合并规则 1：本地编辑、删除、新增（默认顺序）。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("merge-basic"));
        CommandStore store(cmdDir);
        store.updateIndex();
        const QVector<CommandRow> base = {makeRow(QStringLiteral("a"), QStringLiteral("AT")),
                                          makeRow(QStringLiteral("b"), QStringLiteral("ATI")),
                                          makeRow(QStringLiteral("c"), QStringLiteral("AT+GMR"))};
        check(writeRows(store.rowsPath(1), base), QStringLiteral("CommandStore merge: seed base rows"));
        const QVector<CommandRow> edited = {
            makeRow(QStringLiteral("a"), QStringLiteral("AT+NEW"), true),
            makeRow(QStringLiteral("d"), QStringLiteral("AT+D"), false, false, QStringLiteral("new"))};
        const CommandStore::SaveResult result = store.saveRows(1, base, edited);
        check(result.ok(), QStringLiteral("CommandStore merge: saveRows succeeds"));
        check(result.latest == base, QStringLiteral("CommandStore merge: latest is pre-merge disk rows"));
        check(result.rows == edited, QStringLiteral("CommandStore merge: result keeps edits/deletes/new rows"));
        check(store.readRows(1).rows == edited, QStringLiteral("CommandStore merge: merged rows persisted"));
    }

    // 合并规则 2：并发窗口的新增/修改与本地修改合并，双方都不丢。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("merge-concurrent"));
        CommandStore store(cmdDir);
        store.updateIndex();
        const QVector<CommandRow> base = {makeRow(QStringLiteral("a"), QStringLiteral("A0")),
                                          makeRow(QStringLiteral("b"), QStringLiteral("B0"))};
        const QVector<CommandRow> latestOnDisk = {makeRow(QStringLiteral("a"), QStringLiteral("A0")),
                                                  makeRow(QStringLiteral("b"), QStringLiteral("B1")),
                                                  makeRow(QStringLiteral("x"), QStringLiteral("X0"))};
        check(writeRows(store.rowsPath(1), latestOnDisk),
              QStringLiteral("CommandStore concurrent: seed latest disk rows"));
        const QVector<CommandRow> edited = {makeRow(QStringLiteral("a"), QStringLiteral("A1")),
                                            makeRow(QStringLiteral("b"), QStringLiteral("B0"))};
        const CommandStore::SaveResult result = store.saveRows(1, base, edited);
        const QVector<CommandRow> expected = {makeRow(QStringLiteral("a"), QStringLiteral("A1")),
                                              makeRow(QStringLiteral("b"), QStringLiteral("B1")),
                                              makeRow(QStringLiteral("x"), QStringLiteral("X0"))};
        check(result.ok() && result.rows == expected,
              QStringLiteral("CommandStore concurrent: local edit merged with remote edit + new row"));
        check(store.readRows(1).rows == expected,
              QStringLiteral("CommandStore concurrent: merged result persisted (no lost update)"));
    }

    // 合并规则 3：远端删除优先，本地对已删除行的修改不会把它写回。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("merge-delete"));
        CommandStore store(cmdDir);
        store.updateIndex();
        const QVector<CommandRow> base = {makeRow(QStringLiteral("a"), QStringLiteral("A")),
                                          makeRow(QStringLiteral("b"), QStringLiteral("B"))};
        check(writeRows(store.rowsPath(1), {makeRow(QStringLiteral("a"), QStringLiteral("A"))}),
              QStringLiteral("CommandStore delete: seed remote-deleted state"));
        const QVector<CommandRow> edited = {makeRow(QStringLiteral("a"), QStringLiteral("A")),
                                            makeRow(QStringLiteral("b"), QStringLiteral("B-local"))};
        const CommandStore::SaveResult result = store.saveRows(1, base, edited);
        check(result.ok() && result.rows == QVector<CommandRow>{makeRow(QStringLiteral("a"), QStringLiteral("A"))},
              QStringLiteral("CommandStore delete: remote deletion wins over local edit"));
        check(store.readRows(1).rows.size() == 1,
              QStringLiteral("CommandStore delete: deleted row not resurrected on disk"));
    }

    // 合并规则 4：本地新行 id 与远端新行 id 冲突时保留远端内容。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("merge-collision"));
        CommandStore store(cmdDir);
        store.updateIndex();
        check(writeRows(store.rowsPath(1), {makeRow(QStringLiteral("x"), QStringLiteral("remote"))}),
              QStringLiteral("CommandStore collision: seed remote row"));
        const CommandStore::SaveResult result = store.saveRows(
            1, {}, {makeRow(QStringLiteral("x"), QStringLiteral("local"))});
        check(result.ok() && result.rows.size() == 1
                  && result.rows.first().text == QStringLiteral("remote"),
              QStringLiteral("CommandStore collision: remote row not overwritten by colliding new id"));
        check(store.readRows(1).rows.first().text == QStringLiteral("remote"),
              QStringLiteral("CommandStore collision: persisted remote content"));
    }

    // 合并规则 5：本地重排时采用本地顺序，同时保留远端新增行在末尾。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("merge-order"));
        CommandStore store(cmdDir);
        store.updateIndex();
        const QVector<CommandRow> base = {makeRow(QStringLiteral("a"), QStringLiteral("A")),
                                          makeRow(QStringLiteral("b"), QStringLiteral("B"))};
        check(writeRows(store.rowsPath(1), {makeRow(QStringLiteral("a"), QStringLiteral("A")),
                                            makeRow(QStringLiteral("b"), QStringLiteral("B")),
                                            makeRow(QStringLiteral("c"), QStringLiteral("C"))}),
              QStringLiteral("CommandStore order: seed latest with remote new row"));
        const QVector<CommandRow> edited = {base.at(1), base.at(0)};
        const CommandStore::SaveResult result = store.saveRows(1, base, edited);
        const QVector<CommandRow> expected = {makeRow(QStringLiteral("b"), QStringLiteral("B")),
                                              makeRow(QStringLiteral("a"), QStringLiteral("A")),
                                              makeRow(QStringLiteral("c"), QStringLiteral("C"))};
        check(result.ok() && result.rows == expected,
              QStringLiteral("CommandStore order: local reorder applied, remote new row appended"));
    }

    // 合并规则 6：字段级合并 —— 只覆盖本窗口改动过的字段。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("merge-fields"));
        CommandStore store(cmdDir);
        store.updateIndex();
        const CommandRow baseRow = makeRow(QStringLiteral("a"), QStringLiteral("A"));
        const CommandRow latestRow = makeRow(QStringLiteral("a"), QStringLiteral("A-latest"), true, true,
                                             QStringLiteral("latest-note"));
        check(writeRows(store.rowsPath(1), {latestRow}),
              QStringLiteral("CommandStore fields: seed latest row with remote changes"));
        const CommandRow editedRow = makeRow(QStringLiteral("a"), QStringLiteral("A"), false, false,
                                             QStringLiteral("local-note"));
        const CommandStore::SaveResult result =
            store.saveRows(1, {baseRow}, {editedRow});
        const CommandRow expected = makeRow(QStringLiteral("a"), QStringLiteral("A-latest"), true, false,
                                            QStringLiteral("local-note"));
        check(result.ok() && result.rows == QVector<CommandRow>{expected},
              QStringLiteral("CommandStore fields: unchanged text/hex keep remote, changed crlf/note override"));
    }

    // 合并规则 7：99 行上限。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("merge-limit"));
        CommandStore store(cmdDir);
        store.updateIndex();
        QVector<CommandRow> many;
        for (int i = 0; i < CommandStore::MaxRows; ++i) {
            many.append(makeRow(QStringLiteral("r%1").arg(i), QStringLiteral("cmd %1").arg(i)));
        }
        check(writeRows(store.rowsPath(1), many), QStringLiteral("CommandStore limit: seed 99 rows"));
        const QVector<CommandRow> edited = many.mid(0, CommandStore::MaxRows - 1);
        QVector<CommandRow> editedWithNew = edited;
        editedWithNew.append(makeRow(QStringLiteral("extra"), QStringLiteral("extra")));
        const CommandStore::SaveResult full =
            store.saveRows(1, edited, editedWithNew);
        check(full.status == CommandStore::Status::RowsFull,
              QStringLiteral("CommandStore limit: merged rows over 99 rejected with RowsFull"));
        check(full.latest == many,
              QStringLiteral("CommandStore limit: RowsFull returns latest disk rows"));
        check(store.readRows(1).rows == many,
              QStringLiteral("CommandStore limit: disk unchanged after RowsFull"));

        // 删一行再加一行，合并后仍为 99：允许。
        QVector<CommandRow> replace = many.mid(1);
        replace.append(makeRow(QStringLiteral("extra"), QStringLiteral("extra")));
        const CommandStore::SaveResult replaced = store.saveRows(1, many, replace);
        check(replaced.ok() && replaced.rows.size() == CommandStore::MaxRows
                  && replaced.rows.last().id == QStringLiteral("extra")
                  && store.readRows(1).rows == replace,
              QStringLiteral("CommandStore limit: delete one + add one stays at 99 and succeeds"));
    }

    // saveRows 的 Busy / NotFound 保护。
    {
        const QString cmdDir = dir.filePath(QStringLiteral("save-guards"));
        CommandStore store(cmdDir);
        store.updateIndex();
        check(writeRows(store.rowsPath(1), {makeRow(QStringLiteral("a"), QStringLiteral("A"))}),
              QStringLiteral("CommandStore save guard: seed rows"));
        const QByteArray rowsBefore = readAll(store.rowsPath(1));
        {
            SharedData::JsonLock blocker;
            if (check(blocker.lock(store.indexPath()),
                      QStringLiteral("CommandStore save guard: hold index lock"))) {
                const CommandStore::SaveResult busy = store.saveRows(
                    1, {makeRow(QStringLiteral("a"), QStringLiteral("A"))},
                    {makeRow(QStringLiteral("a"), QStringLiteral("changing"))});
                check(busy.status == CommandStore::Status::Busy,
                      QStringLiteral("CommandStore save guard: Busy when index lock is held"));
                check(readAll(store.rowsPath(1)) == rowsBefore,
                      QStringLiteral("CommandStore save guard: busy save writes nothing"));
            }
        }
        CommandStore::IndexUpdate remove;
        remove.removeId = 1;
        const CommandStore::IndexResult removed = store.updateIndex(remove);
        check(removed.ok() && removed.index.files.first().id == 2,
              QStringLiteral("CommandStore save guard: reset to id 2"));
        const CommandStore::SaveResult gone = store.saveRows(
            1, {makeRow(QStringLiteral("a"), QStringLiteral("A"))},
            {makeRow(QStringLiteral("a"), QStringLiteral("late"))});
        check(gone.status == CommandStore::Status::NotFound,
              QStringLiteral("CommandStore save guard: stale window save returns NotFound"));
        check(!QFile::exists(store.rowsPath(1)),
              QStringLiteral("CommandStore save guard: NotFound save never recreates cmd_1.json"));
    }

    // 新行 id 生成器形态：32 位十六进制且不重复。
    {
        const QString first = CommandStore::newRowId();
        const QString second = CommandStore::newRowId();
        check(first.size() == 32 && second.size() == 32 && first != second,
              QStringLiteral("CommandStore newRowId: unique 32-hex identifiers"));
        bool allHex = true;
        for (const QChar character : first) {
            allHex = allHex && QStringLiteral("0123456789abcdef").contains(character);
        }
        check(allHex, QStringLiteral("CommandStore newRowId: lowercase hex characters"));
        const CommandRow row = CommandStore::newRow();
        check(row.id.size() == 32 && row.text.isEmpty() && !row.hex && row.crlf && row.note.isEmpty(),
              QStringLiteral("CommandStore newRow: defaults match a new editable row"));
    }
}

// ---------------------------------------------------------------- AsyncLogWriter

void testAsyncLogWriter()
{
    QTemporaryDir dir;
    if (!check(dir.isValid(), QStringLiteral("AsyncLogWriter test: temporary dir"))) {
        return;
    }

    // requestClose 非阻塞关闭，已入队数据全部落盘；关闭后拒绝新数据。
    {
        const QString path = dir.filePath(QStringLiteral("drain.log"));
        AsyncLogWriter writer(path);
        writer.start();
        QByteArray expected;
        for (int index = 0; index < 200; ++index) {
            const QByteArray line = QStringLiteral("中文😀 %1\r\n").arg(index).toUtf8();
            expected.append(line);
            check(writer.write(line), QStringLiteral("AsyncLogWriter: queued write %1").arg(index));
        }
        writer.requestClose();
        check(writer.wait(5000) && writer.isFinished(),
              QStringLiteral("AsyncLogWriter: requestClose drains and exits"));
        check(writer.errorMessage().isEmpty(), QStringLiteral("AsyncLogWriter: no error after drain"));
        check(writer.pendingBytes() == 0, QStringLiteral("AsyncLogWriter: pending queue emptied"));
        check(readAll(path) == expected,
              QStringLiteral("AsyncLogWriter: requestClose keeps UTF-8/CRLF bytes intact"));
        check(!writer.write("late"), QStringLiteral("AsyncLogWriter: rejects writes after requestClose"));
        check(writer.closeAndWait(1000),
              QStringLiteral("AsyncLogWriter: closeAndWait on finished writer returns true"));
    }

#ifdef Q_OS_WIN
    // Windows 下日志文件被其他进程短暂独占：打开阶段重试，而不是一次失败就停掉自动保存。
    {
        const QString path = dir.filePath(QStringLiteral("busy-open.log"));
        HANDLE handle = CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()),
                                    GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (!check(handle != INVALID_HANDLE_VALUE,
                   QStringLiteral("AsyncLogWriter busy: hold log file exclusively"))) {
            return;
        }
        AsyncLogWriter writer(path);
        writer.start();
        const QByteArray payload = QStringLiteral("重试后写入\r\n").toUtf8();
        check(writer.write(payload), QStringLiteral("AsyncLogWriter busy: queue payload while held"));
        std::thread releaser([handle]() {
            QThread::msleep(150);
            CloseHandle(handle);
        });
        QThread::msleep(700);
        releaser.join();
        check(writer.closeAndWait(5000) && writer.isFinished(),
              QStringLiteral("AsyncLogWriter busy: closes after handle release"));
        check(writer.errorMessage().isEmpty(),
              QStringLiteral("AsyncLogWriter busy: open retry succeeded: %1").arg(writer.errorMessage()));
        check(readAll(path) == payload,
              QStringLiteral("AsyncLogWriter busy: payload written after transient exclusive open"));
    }
#endif
}

void testKeywordStore()
{
    QTemporaryDir dir;
    check(dir.isValid(), QStringLiteral("KeywordStore: temporary directory"));
    const QString path = dir.path() + QStringLiteral("/color-text/color_text.json");
    const QJsonArray base{QJsonObject{{QStringLiteral("color"), QStringLiteral("#FF0000")},
                                      {QStringLiteral("texts"), QJsonArray{}},
                                      {QStringLiteral("enabled"), false}}};
    const QJsonArray draft{QJsonObject{{QStringLiteral("color"), QStringLiteral("#FF0000")},
                                       {QStringLiteral("texts"), QJsonArray{QStringLiteral("error")}},
                                       {QStringLiteral("enabled"), true}}};
    const QJsonArray newer{draft.at(0), QJsonObject{{QStringLiteral("color"), QStringLiteral("#00FF00")},
                                                      {QStringLiteral("texts"), QJsonArray{QStringLiteral("warn")}},
                                                      {QStringLiteral("enabled"), true}}};

    // 缺失文件：按基线创建并写入草稿。
    KeywordSaveResult result = saveKeywordGroupsChecked(path, draft, base);
    check(result.status == KeywordSaveResult::Status::Saved,
          QStringLiteral("KeywordStore: missing file saves draft"));
    QJsonParseError parseError;
    const QJsonDocument written = QJsonDocument::fromJson(readAll(path), &parseError);
    check(parseError.error == QJsonParseError::NoError && written.array() == draft,
          QStringLiteral("KeywordStore: saved file matches draft"));

    // 其他窗口已写入不同内容：返回冲突与最新内容，不改写磁盘。
    result = saveKeywordGroupsChecked(path, base, base);
    check(result.status == KeywordSaveResult::Status::Conflict
              && result.latest == draft
              && QJsonDocument::fromJson(readAll(path)).array() == draft,
          QStringLiteral("KeywordStore: stale base reports conflict and preserves latest"));

    // 草稿与磁盘最新内容一致时不算冲突，也不需要重复写入。
    result = saveKeywordGroupsChecked(path, draft, base);
    check(result.status == KeywordSaveResult::Status::Saved,
          QStringLiteral("KeywordStore: draft equal to latest is accepted"));

    // 用户确认覆盖后以最新内容为新基线。
    result = saveKeywordGroupsChecked(path, newer, draft);
    check(result.status == KeywordSaveResult::Status::Saved
              && QJsonDocument::fromJson(readAll(path)).array() == newer,
          QStringLiteral("KeywordStore: confirmed overwrite saves newer draft"));

    // 损坏文件先备份再按基线重建。
    check(writeRaw(path, QByteArray("{not-json")), QStringLiteral("KeywordStore: write corrupt file"));
    result = saveKeywordGroupsChecked(path, draft, newer);
    check(result.status == KeywordSaveResult::Status::Saved
              && QJsonDocument::fromJson(readAll(path)).array() == draft,
          QStringLiteral("KeywordStore: corrupt file rebuilt after backup"));
    const QStringList backups = QDir(QFileInfo(path).absolutePath())
                                    .entryList({QStringLiteral("color_text.json.*.bak")}, QDir::Files);
    check(!backups.isEmpty(), QStringLiteral("KeywordStore: corrupt file leaves .bak backup"));

    // 顶层类型不是数组同样先备份再重建。
    check(writeRaw(path, QByteArray("{\"not\":\"array\"}")),
          QStringLiteral("KeywordStore: write wrong top-level type"));
    result = saveKeywordGroupsChecked(path, newer, draft);
    check(result.status == KeywordSaveResult::Status::Saved
              && QJsonDocument::fromJson(readAll(path)).array() == newer,
          QStringLiteral("KeywordStore: wrong top-level type replaced"));

    // 锁被占用：返回 Busy，调用方保留草稿稍后重试。
    SharedData::JsonLock held;
    check(held.lock(path, {}), QStringLiteral("KeywordStore: hold lock for busy case"));
    result = saveKeywordGroupsChecked(path, draft, newer);
    check(result.status == KeywordSaveResult::Status::Busy,
          QStringLiteral("KeywordStore: busy lock reports Busy"));
    held.unlock();
}

void testUartStore()
{
    QTemporaryDir dir;
    check(dir.isValid(), QStringLiteral("UartStore: temporary directory"));
    const QString path = dir.path() + QStringLiteral("/uart-history/history.json");
    QString error;
    check(updateUartHistoryFields(path, QStringLiteral("COM7"),
                                  QJsonObject{{QStringLiteral("note"), QStringLiteral("first")}},
                                  &error),
          QStringLiteral("UartStore: creates file and note"));
    check(updateUartHistoryFields(
              path, QStringLiteral("COM7"),
              QJsonObject{{QStringLiteral("baudrate"), 921600},
                          {QStringLiteral("bytesize"), 8},
                          {QStringLiteral("stopbits"), 1.0},
                          {QStringLiteral("parity"), QStringLiteral("N")}},
              &error),
          QStringLiteral("UartStore: merges config fields"));
    QJsonObject entry;
    check(readUartHistoryEntry(path, QStringLiteral("COM7"), &entry, &error)
              && entry.value(QStringLiteral("note")).toString() == QStringLiteral("first")
              && entry.value(QStringLiteral("baudrate")).toInt() == 921600
              && entry.value(QStringLiteral("parity")).toString() == QStringLiteral("N"),
          QStringLiteral("UartStore: note and config both preserved after partial updates"));

    // 备注和参数分别写入时都必须保留另一类字段（模拟两个窗口各自修改）。
    check(updateUartHistoryFields(path, QStringLiteral("COM7"),
                                  QJsonObject{{QStringLiteral("note"), QStringLiteral("renamed")}},
                                  &error),
          QStringLiteral("UartStore: update note"));
    check(updateUartHistoryFields(path, QStringLiteral("COM7"),
                                  QJsonObject{{QStringLiteral("baudrate"), 1500000}},
                                  &error),
          QStringLiteral("UartStore: update baudrate"));
    entry = QJsonObject();
    check(readUartHistoryEntry(path, QStringLiteral("COM7"), &entry, &error)
              && entry.value(QStringLiteral("note")).toString() == QStringLiteral("renamed")
              && entry.value(QStringLiteral("baudrate")).toInt() == 1500000
              && entry.value(QStringLiteral("bytesize")).toInt() == 8,
          QStringLiteral("UartStore: concurrent-style partial updates merge"));

    // 锁被占用时不覆盖磁盘内容。
    SharedData::JsonLock held;
    check(held.lock(path, {}), QStringLiteral("UartStore: hold lock"));
    check(!updateUartHistoryFields(
              path, QStringLiteral("COM7"),
              QJsonObject{{QStringLiteral("note"), QStringLiteral("blocked")}}, &error),
          QStringLiteral("UartStore: busy lock fails without writing"));
    held.unlock();
    entry = QJsonObject();
    check(readUartHistoryEntry(path, QStringLiteral("COM7"), &entry, &error)
              && entry.value(QStringLiteral("note")).toString() == QStringLiteral("renamed"),
          QStringLiteral("UartStore: failed write leaves old note"));

    // 超过 64 个端口时裁剪，避免历史无限增长。
    for (int index = 0; index < 70; ++index) {
        updateUartHistoryFields(path, QStringLiteral("COM%1").arg(100 + index),
                                QJsonObject{{QStringLiteral("note"), QStringLiteral("n")}},
                                &error);
    }
    const QJsonObject history = readJsonObject(path);
    check(history.size() <= 64, QStringLiteral("UartStore: caps port history at 64 entries"));
    check(!history.isEmpty(), QStringLiteral("UartStore: history remains readable after cap"));
}

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication application(argc, argv);
    testJsonLock();
    testAtomicWrite();
    testReadForUpdateAndBackup();
    testSharedJson();
    testWatcher();
    testAppConfigBasicsAndCorruption();
    testAppConfigMergeAndBusy();
    testAppConfigPauseCancelDiscard();
    testAppConfigThreads();
    testAppConfigUnreadableFile();
    testCommandStoreIndex();
    testCommandStoreGuardAndInvalid();
    testCommandStoreRowsAndMerge();
    testAsyncLogWriter();
    testKeywordStore();
    testUartStore();

    std::printf("shareddata tests: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
