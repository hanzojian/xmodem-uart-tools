#pragma once

#include <QString>

// Windows 上无法替换正在运行的 EXE，因此把「解压 + 备份 + 替换 + 重启」交给一个
// 独立 PowerShell 助手：主程序退出后再动文件，失败时回滚并重启旧版本。
namespace UpdateInstall {

// 下载文件的初步检查；完整校验由安装助手执行。
bool looksLikeReleaseZip(const QString &zipPath, QString *error);

// 复制 ZIP 并启动助手；返回 true 后调用方应正常退出。expectedVersion 为
// X.Y.Z，sha256 为 64 个十六进制字符。helperDir 返回独立日志目录。
// 新版本收到 --ota-ready <absolute-marker-path> <token>，应在完成启动后将
// token（32 个 ASCII 小写十六进制字符，无换行/BOM）原子写入 marker。
bool launch(const QString &zipPath, const QString &installDir, const QString &exeName,
            const QString &expectedVersion, const QString &sha256, QString *error, QString *helperDir);

// 默认下载工作目录；助手本身使用单独的临时目录。
QString workRoot();

} // namespace UpdateInstall
