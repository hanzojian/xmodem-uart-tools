#pragma once

#include "themeddialog.h"

#include <QProcess>
#include <QStringConverter>
#include <functional>
#include <memory>

class AppConfig;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QTimer;

// Python owns its serial ports; the tool only manages its process and console.
class PythonScriptDialog final : public ThemedDialog
{
    Q_OBJECT

public:
    using StartCheck = std::function<QString()>;
    explicit PythonScriptDialog(AppConfig *config, StartCheck startCheck, QWidget *parent);
    ~PythonScriptDialog() override;
    bool isRunning() const { return m_active; }
    void done(int result) override;

private:
    void refreshInterpreters();
    void startScript();
    void stopScript();
    void finish(const QString &status);
    void readOutput();
    void appendOutput(const QString &text);
    void setRunning(bool running);

#ifdef Q_OS_WIN
    struct WindowsJob;
    std::unique_ptr<WindowsJob> m_job;
#endif
    AppConfig *m_config;
    StartCheck m_startCheck;
    QProcess *m_process = nullptr;
    QTimer *m_stopTimer = nullptr;
    QComboBox *m_interpreters = nullptr;
    QLineEdit *m_interpreter = nullptr;
    QPushButton *m_discover = nullptr;
    QLineEdit *m_script = nullptr;
    QPushButton *m_interpreterBrowse = nullptr;
    QPushButton *m_scriptBrowse = nullptr;
    QPushButton *m_start = nullptr;
    QPushButton *m_stop = nullptr;
    QPlainTextEdit *m_console = nullptr;
    QLabel *m_status = nullptr;
    QStringDecoder m_decoder{QStringDecoder::Utf8};
    bool m_active = false;
    bool m_stopping = false;
};
