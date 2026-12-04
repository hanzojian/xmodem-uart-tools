#pragma once

#include <QString>

// 在线升级的纯逻辑（不依赖网络/界面），便于单元测试。
namespace UpdateVersion {

// 解析 "1.2" / "1.2.3"；缺失的段按 0 补齐。格式非法返回 false。
bool parse(const QString &version, int parts[3]);

// a 是否比 b 新（逐段整数比较，1.10 > 1.9）。
bool isNewer(const QString &candidate, const QString &current);

// GitHub Release 标签通常带前导 v。
QString normalizeTag(const QString &tag);

// 本工程的发行包命名（与 release.ps1 产出的 ZIP 同名）。
QString releaseAssetName(const QString &version);

} // namespace UpdateVersion
