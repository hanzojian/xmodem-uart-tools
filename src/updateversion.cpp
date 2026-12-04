#include "updateversion.h"

#include <QRegularExpression>
#include <QStringList>

namespace UpdateVersion {

bool parse(const QString &version, int parts[3])
{
    static const QRegularExpression pattern(
        QStringLiteral("^([0-9]{1,5})\\.([0-9]{1,5})(?:\\.([0-9]{1,5}))?$"));
    const QRegularExpressionMatch match = pattern.match(version.trimmed());
    if (!match.hasMatch()) {
        return false;
    }
    parts[0] = match.captured(1).toInt();
    parts[1] = match.captured(2).toInt();
    parts[2] = match.captured(3).isEmpty() ? 0 : match.captured(3).toInt();
    return true;
}

bool isNewer(const QString &candidate, const QString &current)
{
    int a[3] = {0, 0, 0};
    int b[3] = {0, 0, 0};
    if (!parse(candidate, a) || !parse(current, b)) {
        return false;
    }
    for (int index = 0; index < 3; ++index) {
        if (a[index] != b[index]) {
            return a[index] > b[index];
        }
    }
    return false;
}

QString normalizeTag(const QString &tag)
{
    const QString trimmed = tag.trimmed();
    return trimmed.startsWith(QLatin1Char('v'), Qt::CaseInsensitive) ? trimmed.mid(1) : trimmed;
}

QString releaseAssetName(const QString &version)
{
    // release.ps1 生成的包名：uart-tool-cpp-v<版本>.zip
    return QStringLiteral("uart-tool-cpp-v%1.zip").arg(version);
}

} // namespace UpdateVersion
