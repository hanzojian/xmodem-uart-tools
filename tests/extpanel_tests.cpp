#include "appconfig.h"
#include "extcommandpanel.h"

#include <QApplication>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTextEdit>

#include <cstdio>

namespace {
bool check(bool condition, const char *message)
{
    if (!condition) {
        std::fprintf(stderr, "[ext-panel-test-failure] %s\n", message);
    }
    return condition;
}

QJsonArray readRows(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly)
        ? QJsonDocument::fromJson(file.readAll()).array() : QJsonArray();
}
}

int main(int argc, char *argv[])
{
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication application(argc, argv);
    QTemporaryDir directory;
    if (!check(directory.isValid(), "temporary config directory")) {
        return 1;
    }
    AppConfig config(directory.filePath(QStringLiteral("config")));
    ExtCommandPanel panel(&config);
    panel.resize(520, 320);
    panel.show();
    QApplication::processEvents();

    const QString cmdDir = QDir(config.configRoot()).filePath(QStringLiteral("cmd"));
    const QString indexPath = QDir(cmdDir).filePath(QStringLiteral("index.json"));
    const QString rowsPath = QDir(cmdDir).filePath(QStringLiteral("cmd_1.json"));
    if (!check(QFile::exists(indexPath), "first run must persist a valid initial index")) {
        return 1;
    }
    auto *combo = panel.findChild<QComboBox *>(QStringLiteral("configCombo"));
    auto *send = panel.findChild<QPushButton *>(QStringLiteral("rowSendButton"));
    auto *input = panel.findChild<QLineEdit *>(QStringLiteral("extCmdInput"));
    if (!check(combo != nullptr && combo->count() == 1 && send != nullptr && input != nullptr,
               "initial configuration and row widgets")) {
        return 1;
    }

    const QPoint local = send->rect().center();
    QContextMenuEvent context(QContextMenuEvent::Mouse, local, send->mapToGlobal(local));
    QApplication::sendEvent(send, &context);
    QApplication::processEvents();
    auto *note = panel.findChild<QTextEdit *>(QStringLiteral("extCmdNote"));
    if (!check(note != nullptr, "right-click must open an inline command note editor")) {
        return 1;
    }
    note->setPlainText(QStringLiteral("检查启动日志"));
    QApplication::processEvents();
    if (!check(panel.flushPending(), "note edit must flush to disk")) {
        return 1;
    }
    QJsonArray rows = readRows(rowsPath);
    if (!check(rows.size() == 1 && rows.at(0).toObject().value(QStringLiteral("note")).toString()
                    == QStringLiteral("检查启动日志"),
               "note must persist separately from the command text")) {
        return 1;
    }

    note->setPlainText(QString());
    QApplication::processEvents();
    if (!check(panel.flushPending(), "empty note must flush")) {
        return 1;
    }
    rows = readRows(rowsPath);
    if (!check(rows.size() == 1 && rows.at(0).toObject().value(QStringLiteral("note")).toString().isEmpty(),
               "cleared note must persist as empty")) {
        return 1;
    }

    input->setText(QStringLiteral("AT+STATUS"));
    QApplication::processEvents();
    if (!check(panel.flushPending(), "command edit must flush")) {
        return 1;
    }
    rows = readRows(rowsPath);
    if (!check(rows.size() == 1 && rows.at(0).toObject().value(QStringLiteral("text")).toString()
                    == QStringLiteral("AT+STATUS"),
               "command text must persist")) {
        return 1;
    }
    std::printf("[ext-panel] initial index, inline note creation/clear and command persistence passed\n");
    return 0;
}
