#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPair>
#include <QSet>
#include <QString>
#include <QVector>

#include <optional>

// 扩展命令的索引与命令行（对齐 Easycom V1.1 config/command_store.py）。
//  - index.json：{"current": id, "files": [{"id": 1, "note": ""}], 可选 "next_id"}；
//  - cmd_<id>.json：命令行数组，每行 {"id","text","hex","crlf","note"}；旧文件无 id 时按
//    "legacy-<下标>" 生成稳定标识；
//  - 所有写操作共用 index.json.lock，保证索引增删、编号分配、命令行合并的原子性；
//  - 上限 EXT_CMD_MAX_CONFIGS = 99、EXT_CMD_MAX_ROWS = 99（与上游一致）。
// 错误用返回值表达（C++ 不使用异常）；调用方按 Status 决定重试/提示。

struct CommandProfile {
    int id = 1;
    QString note;

    bool operator==(const CommandProfile &other) const
    {
        return id == other.id && note == other.note;
    }
    bool operator!=(const CommandProfile &other) const { return !(*this == other); }
};

struct CommandIndex {
    int current = 1;
    QVector<CommandProfile> files;
    // 仅当索引中存在 next_id 或执行过删除时才有值，写回时保持与上游一致的字段集合。
    std::optional<int> nextId;

    bool operator==(const CommandIndex &other) const
    {
        return current == other.current && files == other.files && nextId == other.nextId;
    }
    bool operator!=(const CommandIndex &other) const { return !(*this == other); }
};

struct CommandRow {
    QString id;
    QString text;
    bool hex = false;
    bool crlf = true;
    QString note;

    bool operator==(const CommandRow &other) const
    {
        return id == other.id && text == other.text && hex == other.hex
            && crlf == other.crlf && note == other.note;
    }
    bool operator!=(const CommandRow &other) const { return !(*this == other); }
};

class CommandStore final
{
public:
    static constexpr int MaxConfigs = 99;
    static constexpr int MaxRows = 99;

    enum class Status {
        Ok,
        Busy,          // 未能在锁等待预算内取得索引锁：保留本地编辑，稍后重试
        NotFound,      // saveRows 的目标配置已不存在（其他窗口删除/重置）
        ProfilesFull,  // 已达到 99 份配置上限
        RowsFull,      // 合并后的命令行超过 99 行；latest 带回磁盘最新内容
        Invalid,       // 索引/命令文件损坏、索引缺失但已有命令文件、id/行 id 非法或重复
        IoError,       // 读写/锁文件本身的错误
    };

    struct IndexResult {
        Status status = Status::IoError;
        CommandIndex index;
        QString error;
        bool ok() const { return status == Status::Ok; }
    };

    struct RowsResult {
        Status status = Status::IoError;
        QVector<CommandRow> rows;
        QString error;
        bool ok() const { return status == Status::Ok; }
    };

    struct SaveResult {
        Status status = Status::IoError;
        QVector<CommandRow> rows;   // 合并后写回/应显示的内容
        QVector<CommandRow> latest; // 合并前磁盘上的最新内容（RowsFull 时用于提示/回退）
        QString error;
        bool ok() const { return status == Status::Ok; }
    };

    struct IndexUpdate {
        std::optional<int> select;
        std::optional<int> removeId;
        std::optional<QPair<int, QString>> rename;
        bool add = false;

        bool isEmpty() const { return !select && !removeId && !rename && !add; }
    };

    struct MergeResult {
        bool rowsFull = false;
        QVector<CommandRow> rows; // rowsFull 时为磁盘最新 rows
    };

    explicit CommandStore(const QString &directory);

    QString directory() const { return m_directory; }
    QString indexPath() const { return m_indexPath; }
    QString rowsPath(int configId) const;

    // 只读校验索引。索引不存在且没有任何 cmd_*.json 时返回默认索引；
    // 索引不存在但已有命令文件、非法 JSON、id 重复等一律返回 Invalid（不修改任何文件）。
    IndexResult readIndex() const;

    // 仅修改指定项目；current 是下次启动的默认值，不控制已打开的窗口。
    // 默认等待 12ms（对齐上游 update_index 的短暂锁预算）；无实际变化时只读不写。
    IndexResult updateIndex();
    IndexResult updateIndex(const IndexUpdate &change, int lockTimeoutMs = 12);

    // 只读解析命令文件；旧文件没有行 id 时使用 "legacy-<下标>"。损坏/重复行 id 返回 Invalid。
    RowsResult readRows(int configId) const;

    // 按稳定行 id 合并本窗口修改（base=编辑起点快照，edited=当前界面内容）与磁盘最新内容后写回。
    // 删除优先；未变化的字段保留其他窗口的修改。目标配置已不存在返回 NotFound；
    // 超过 99 行返回 RowsFull（磁盘保持不变，latest 为最新内容）。
    SaveResult saveRows(int configId, const QVector<CommandRow> &base,
                        const QVector<CommandRow> &edited, int lockTimeoutMs = 0);

    // 纯函数合并，规则与上游 _merge_rows 一致（供 UI 预览/测试）。
    static MergeResult mergeRows(const QVector<CommandRow> &base,
                                 const QVector<CommandRow> &edited,
                                 const QVector<CommandRow> &latest);

    // 新行稳定 id：无花括号的 32 位十六进制 UUID（与上游 uuid4().hex 一致）。
    static QString newRowId();
    static CommandRow newRow();

private:
    QString m_directory;
    QString m_indexPath;
};
