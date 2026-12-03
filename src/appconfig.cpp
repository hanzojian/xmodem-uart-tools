#include "appconfig.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QSaveFile>

AppConfig::AppConfig()
    : m_configRoot(QDir(QCoreApplication::applicationDirPath()).filePath("auto-gen")),
      m_configPath(QDir(m_configRoot).filePath("app.json")),
      m_values(defaults())
{
    load();
}

QVariant AppConfig::value(const QString &key, const QVariant &fallback) const
{
    const QJsonValue stored = m_values.value(key);
    return stored.isUndefined() ? fallback : stored.toVariant();
}

void AppConfig::setValue(const QString &key, const QVariant &value)
{
    m_values.insert(key, QJsonValue::fromVariant(value));
    save();
}

QString AppConfig::configRoot() const
{
    return m_configRoot;
}

void AppConfig::load()
{
    QFile file(m_configPath);
    if (file.open(QIODevice::ReadOnly)) {
        const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
        if (document.isObject()) {
            const QJsonObject loaded = document.object();
            for (auto iterator = loaded.constBegin(); iterator != loaded.constEnd(); ++iterator) {
                m_values.insert(iterator.key(), iterator.value());
            }
        }
    }
    save();
}

void AppConfig::save() const
{
    QDir().mkpath(m_configRoot);
    QSaveFile file(m_configPath);
    if (!file.open(QIODevice::WriteOnly)) {
        return;
    }
    file.write(QJsonDocument(m_values).toJson(QJsonDocument::Indented));
    file.commit();
}

QJsonObject AppConfig::defaults()
{
    return {
        {"theme", "dark"},
        {"font_size", 11},
        // 0 = 未配置，启动时按屏幕 60% x 70% 自适应（对齐 python config/defaults.py）
        {"window_width", 0},
        {"window_height", 0},
        {"window_maximized", false},
        {"window_pin_top", false},
        {"encoding", "UTF-8"},
        {"tx_encoding", "UTF-8"},
        {"send_hex", false},
        {"send_crlf", true},
        {"tx_echo_enabled", true},
        {"auto_save_enabled", false},
        {"ts_color_dark", "#00CC00"},
        {"ts_color_light", "#008C00"},
        {"buffer_size_mb", 64},
        {"keep_awake", false},
        {"scroll_mode", "manual"},
        {"auto_reconnect", false},
        {"auto_save_dir", "auto-gen/uart-log"},
        {"ts_enabled", false},
        {"ts_format", "yyyy-MM-dd hh:mm:ss.xxx"},
        {"tx_line_ending", "\r\n"},
        {"ext_cmd_enabled", false},
    };
}