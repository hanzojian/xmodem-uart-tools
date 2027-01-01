#pragma once

#include <QJsonObject>
#include <QString>

// 串口历史（auto-gen/uart-history/history.json）的单端口字段合并写入：
// - 锁内读取最新内容，只覆盖 fields 中给出的字段（备注/参数分别保存）；
// - 缺失/损坏时按当前字段重建（损坏内容先备份为 .bak，备份失败则中止写入）；
// - 超过 64 个端口时移除一个旧条目。
bool updateUartHistoryFields(const QString &path, const QString &port,
                             const QJsonObject &fields, QString *error);

// 只读读取指定端口的历史条目；文件不存在视为空条目。
bool readUartHistoryEntry(const QString &path, const QString &port, QJsonObject *entry,
                          QString *error);
