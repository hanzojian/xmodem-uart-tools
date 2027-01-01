#pragma once

#include <QJsonArray>
#include <QString>

// 关键字配置的保存结果。Busy 表示锁被其他窗口短暂占用，可稍后重试；
// Conflict 表示磁盘上的最新分组与本次编辑所基于的版本不同，latest 为最新内容。
struct KeywordSaveResult
{
    enum class Status { Saved, Conflict, Busy, Error };

    Status status = Status::Error;
    QJsonArray latest;
    QString error;
};

// 锁内读取最新 color_text.json 并校验基线：
// - 磁盘内容等于 expected 或 draft 时允许写入（draft 已保存过则不重复写）；
// - 其他变化返回 Conflict 和 latest，由调用方询问用户是否覆盖；
// - 文件缺失/损坏（损坏前先备份 .bak）时按 expected 基线重建；
// - 锁被占用返回 Busy，其他 I/O 错误返回 Error。
KeywordSaveResult saveKeywordGroupsChecked(const QString &path, const QJsonArray &draft,
                                           const QJsonArray &expected);
