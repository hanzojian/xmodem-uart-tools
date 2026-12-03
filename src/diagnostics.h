#pragma once

#include <QString>
#include <QtGlobal>

// 对齐 python utils/diagnostics.py：有界、低频的运行诊断。
// 文件为 <目录>/runtime.log 与 runtime.log.1，各最多 FileBytes；只记录启动/退出、
// 连接与断连、串口异常、重连阶段、接收积压、自动保存失败和 Qt 告警，不记录收发载荷。
namespace Diagnostics {

constexpr qint64 FileBytes = 512 * 1024;
constexpr int QueueRecords = 256;
constexpr int RecordBytes = 16 * 1024;
constexpr int RepeatIntervalMs = 30 * 1000;

// 只初始化一次；重复调用直接返回。fileBytes 供回归测试压小上限。
void initialize(const QString &directory, qint64 fileBytes = FileBytes);
void shutdown();

// key 非空时同类事件首次记录，后续最多每 RepeatIntervalMs 汇总一次。
void event(const QString &level, const QString &message,
           const QString &key = QString());
void recover(const QString &key);

// 写盘失败只上报一次；返回空表示没有新的失败。
QString takeFailure();

} // namespace Diagnostics
