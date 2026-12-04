#include "updater.h"
#include "updateversion.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTimer>
#include <memory>

namespace {
constexpr qint64 MetadataLimit = 1024 * 1024;
constexpr qint64 PackageLimit = 256 * 1024 * 1024;
constexpr qint64 ChunkSize = 128 * 1024;

QNetworkRequest requestFor(const QUrl &url, bool download)
{
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, QByteArrayLiteral("uart-tool-cpp-updater"));
    request.setRawHeader("Accept", download ? "application/octet-stream" : "application/vnd.github+json");
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::UserVerifiedRedirectPolicy);
    request.setMaximumRedirectsAllowed(5);
    request.setTransferTimeout(20000);
    return request;
}

struct DownloadState
{
    QCryptographicHash hash{QCryptographicHash::Sha256};
    qint64 received = 0;
    QString error;
};
} // namespace

Updater::Updater(QObject *parent) : QObject(parent) {}

bool Updater::allowedUrl(const QUrl &url, bool download) const
{
    if (!url.isValid() || !url.userInfo().isEmpty() || url.hasFragment()) {
        return false;
    }
    if (!m_testOrigin.isEmpty()) {
        return url.scheme() == m_testOrigin.scheme() && url.host() == m_testOrigin.host()
            && url.port(80) == m_testOrigin.port(80);
    }
    if (url.scheme() != QStringLiteral("https") || url.port(443) != 443) {
        return false;
    }
    const QString host = url.host();
    if (!download) {
        return host == QStringLiteral("api.github.com");
    }
    if (host == QStringLiteral("github.com")) {
        return url.path().startsWith(QStringLiteral("/%1/releases/download/").arg(m_repository), Qt::CaseInsensitive);
    }
    return host == QStringLiteral("release-assets.githubusercontent.com")
        || host == QStringLiteral("objects.githubusercontent.com");
}

void Updater::checkLatest(const QString &repository, const QString &currentVersion, const QUrl &testOrigin)
{
    if (m_busy) {
        return;
    }
    static const QRegularExpression repoPattern(QStringLiteral("^[A-Za-z0-9-]+/[A-Za-z0-9_.-]+$"));
    const QString name = repository.section(QLatin1Char('/'), 1);
    if (!repoPattern.match(repository).hasMatch() || name == QStringLiteral(".") || name == QStringLiteral("..")) {
        emit checkFailed(QStringLiteral("更新源必须是 GitHub 的 owner/repo。"));
        return;
    }
    if (!testOrigin.isEmpty() && (!testOrigin.isValid() || testOrigin.scheme() != QStringLiteral("http")
        || testOrigin.host() != QStringLiteral("127.0.0.1") || testOrigin.port() <= 0
        || !testOrigin.path().isEmpty() || !testOrigin.userInfo().isEmpty()
        || testOrigin.hasQuery() || testOrigin.hasFragment())) {
        emit checkFailed(QStringLiteral("测试源必须是 http://127.0.0.1:<端口>。"));
        return;
    }
    m_repository = repository;
    m_currentVersion = currentVersion;
    m_testOrigin = testOrigin;
    if (!m_testOrigin.isEmpty()) {
        m_network.setProxy(QNetworkProxy::NoProxy);
    }
    QUrl url = m_testOrigin.isEmpty() ? QUrl(QStringLiteral("https://api.github.com")) : m_testOrigin;
    url.setPath(QStringLiteral("/repos/%1/releases/latest").arg(repository));
    m_busy = true;
    auto *reply = m_network.get(requestFor(url, false));
    reply->setReadBufferSize(ChunkSize);
    auto data = std::make_shared<QByteArray>();
    auto consume = [reply, data] {
        data->append(reply->readAll());
        return data->size() <= MetadataLimit;
    };
    connect(reply, &QNetworkReply::redirected, this, [this, reply](const QUrl &destination) {
        if (allowedUrl(reply->url().resolved(destination), false)) reply->redirectAllowed();
        else reply->abort();
    });
    connect(reply, &QIODevice::readyRead, this, [reply, consume] { if (!consume()) reply->abort(); });
    QTimer::singleShot(60000, reply, [reply] { if (!reply->isFinished()) reply->abort(); });
    connect(reply, &QNetworkReply::finished, this, [this, reply, data, consume] {
        m_busy = false;
        reply->deleteLater();
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (reply->error() != QNetworkReply::NoError || status != 200) {
            if (status == 404) emit checkFailed(QStringLiteral("更新源尚无公开正式发行版（HTTP 404）。"));
            else if (status == 403 || status == 429) emit checkFailed(QStringLiteral("GitHub 请求受限，请稍后重试。"));
            else emit checkFailed(QStringLiteral("检查更新失败：%1").arg(reply->errorString()));
        } else if (!consume()) {
            emit checkFailed(QStringLiteral("发行版信息超过大小限制。"));
        } else {
            parseRelease(*data);
        }
    });
}

void Updater::parseRelease(const QByteArray &payload)
{
    const auto document = QJsonDocument::fromJson(payload);
    if (!document.isObject()) {
        emit checkFailed(QStringLiteral("GitHub 返回的版本信息无法解析。"));
        return;
    }
    const auto root = document.object();
    const QString tag = root.value(QStringLiteral("tag_name")).toString();
    const QString version = UpdateVersion::normalizeTag(tag);
    int parts[3]{};
    if (root.value(QStringLiteral("draft")).toBool() || root.value(QStringLiteral("prerelease")).toBool()
        || !UpdateVersion::parse(version, parts) || tag != QStringLiteral("v%1.%2.%3").arg(parts[0]).arg(parts[1]).arg(parts[2])) {
        emit checkFailed(QStringLiteral("发行版须使用 v主.次.修订 格式的正式标签。"));
        return;
    }
    if (!UpdateVersion::isNewer(version, m_currentVersion)) {
        emit upToDate(m_currentVersion);
        return;
    }
    const QString assetName = UpdateVersion::releaseAssetName(version);
    QJsonObject chosen;
    int matches = 0;
    for (const auto &value : root.value(QStringLiteral("assets")).toArray()) {
        const auto asset = value.toObject();
        if (asset.value(QStringLiteral("name")).toString() == assetName
            && asset.value(QStringLiteral("state")).toString() == QStringLiteral("uploaded")) {
            chosen = asset;
            ++matches;
        }
    }
    if (matches != 1) {
        emit checkFailed(QStringLiteral("V%1 缺少唯一的发行附件：%2").arg(version, assetName));
        return;
    }
    const qint64 size = chosen.value(QStringLiteral("size")).toInteger();
    const QString digest = chosen.value(QStringLiteral("digest")).toString();
    static const QRegularExpression digestPattern(QStringLiteral("^sha256:[0-9a-fA-F]{64}$"));
    if (size <= 0 || size > PackageLimit || !digestPattern.match(digest).hasMatch()) {
        emit checkFailed(QStringLiteral("附件缺少有效 SHA-256，或大小不符合限制。"));
        return;
    }
    const QUrl url(chosen.value(QStringLiteral("browser_download_url")).toString());
    const QString path = QStringLiteral("/%1/releases/download/%2/%3").arg(m_repository, tag, assetName);
    if (!allowedUrl(url, true) || url.hasQuery() || (m_testOrigin.isEmpty()
        && (url.host() != QStringLiteral("github.com") || url.path() != path))) {
        emit checkFailed(QStringLiteral("附件下载地址与更新源不符。"));
        return;
    }
    emit updateAvailable({version, root.value(QStringLiteral("body")).toString().trimmed(),
                          url, size, digest.mid(7).toLower().toLatin1()});
}

void Updater::download(const UpdateRelease &release, const QString &targetZip)
{
    if (m_busy) return;
    if (!allowedUrl(release.url, true) || release.size <= 0 || release.size > PackageLimit) {
        emit downloadFailed(QStringLiteral("无效的下载参数。"));
        return;
    }
    auto file = std::make_unique<QSaveFile>(targetZip);
    if (!file->open(QIODevice::WriteOnly)) {
        emit downloadFailed(QStringLiteral("无法创建临时下载文件：%1").arg(file->errorString()));
        return;
    }
    m_busy = true;
    auto *reply = m_network.get(requestFor(release.url, true));
    reply->setReadBufferSize(ChunkSize);
    auto *output = file.release();
    output->setParent(reply);
    auto data = std::make_shared<DownloadState>();
    auto consume = [reply, output, data, limit = release.size] {
        if (!data->error.isEmpty()) return false;
        while (reply->bytesAvailable() > 0) {
            const auto chunk = reply->read(ChunkSize);
            if (chunk.isEmpty()) break;
            if (chunk.size() > limit - data->received) {
                data->error = QStringLiteral("下载大小超过发行记录。 ");
                return false;
            }
            if (output->write(chunk) != chunk.size()) {
                data->error = QStringLiteral("写入下载文件失败：%1").arg(output->errorString());
                return false;
            }
            data->received += chunk.size();
            data->hash.addData(chunk);
        }
        return true;
    };
    connect(reply, &QNetworkReply::redirected, this, [this, reply, data](const QUrl &destination) {
        if (allowedUrl(reply->url().resolved(destination), true)) reply->redirectAllowed();
        else {
            data->error = QStringLiteral("已拒绝非受信任的附件重定向。");
            reply->abort();
        }
    });
    connect(reply, &QIODevice::readyRead, this, [this, reply, consume, data, limit = release.size] {
        if (!consume()) reply->abort();
        else emit downloadProgress(data->received, limit);
    });
    QTimer::singleShot(600000, reply, [reply] { if (!reply->isFinished()) reply->abort(); });
    connect(reply, &QNetworkReply::finished, this, [this, reply, output, consume, data, release, targetZip] {
        m_busy = false;
        reply->deleteLater();
        if (data->error.isEmpty() && (reply->error() != QNetworkReply::NoError
            || reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200)) {
            data->error = QStringLiteral("下载失败：%1").arg(reply->errorString());
        }
        if (consume() && data->received != release.size) data->error = QStringLiteral("下载大小与发行记录不符。");
        if (data->error.isEmpty() && data->hash.result().toHex() != release.sha256)
            data->error = QStringLiteral("SHA-256 校验失败，未保存更新包。");
        if (!data->error.isEmpty()) {
            output->cancelWriting();
            emit downloadFailed(data->error);
        } else if (!output->commit()) {
            emit downloadFailed(QStringLiteral("无法保存已校验更新包：%1").arg(output->errorString()));
        } else {
            emit downloadFinished(targetZip);
        }
    });
}
