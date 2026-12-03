#pragma once

#include <QJsonObject>
#include <QString>
#include <QVariant>

class AppConfig final
{
public:
    AppConfig();

    QVariant value(const QString &key, const QVariant &fallback = {}) const;
    void setValue(const QString &key, const QVariant &value);
    QString configRoot() const;

private:
    void load();
    void save() const;
    static QJsonObject defaults();

    QString m_configRoot;
    QString m_configPath;
    QJsonObject m_values;
};