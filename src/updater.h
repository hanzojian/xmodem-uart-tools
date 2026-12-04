#pragma once

#include <QByteArray>
#include <QNetworkAccessManager>
#include <QObject>
#include <QString>
#include <QUrl>

struct UpdateRelease
{
    QString version;
    QString notes;
    QUrl url;
    qint64 size = 0;
    QByteArray sha256;
};

class Updater : public QObject
{
    Q_OBJECT

public:
    explicit Updater(QObject *parent = nullptr);

    // testOrigin 仅由显式测试命令传入，且限 127.0.0.1 及同端口。
    void checkLatest(const QString &repository, const QString &currentVersion,
                     const QUrl &testOrigin = {});
    void download(const UpdateRelease &release, const QString &targetZip);

signals:
    void checkFailed(const QString &message);
    void upToDate(const QString &currentVersion);
    void updateAvailable(const UpdateRelease &release);
    void downloadProgress(qint64 received, qint64 total);
    void downloadFinished(const QString &zipPath);
    void downloadFailed(const QString &message);

private:
    void parseRelease(const QByteArray &payload);
    bool allowedUrl(const QUrl &url, bool download) const;

    QNetworkAccessManager m_network;
    QString m_currentVersion;
    QString m_repository;
    QUrl m_testOrigin;
    bool m_busy = false;
};
