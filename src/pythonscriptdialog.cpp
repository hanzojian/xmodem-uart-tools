#include "pythonscriptdialog.h"

#include "appconfig.h"

#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QProcessEnvironment>
#include <QPushButton>
#include <QScrollBar>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QTextCursor>
#include <QTextDocument>
#include <QTimer>
#include <QVBoxLayout>
#include <utility>

#ifdef Q_OS_WIN
#  include <windows.h>
#endif

#ifdef Q_OS_WIN
// Assign at CreateProcess time so launchers/venvs cannot spawn a child before we
// attach the job. Closing its last handle also stops orphaned script descendants.
struct PythonScriptDialog::WindowsJob {
    HANDLE handle = nullptr;
    LPPROC_THREAD_ATTRIBUTE_LIST attributes = nullptr;
    bool initialized = false;
    STARTUPINFOEXW info{};

    ~WindowsJob()
    {
        if (handle) CloseHandle(handle);
        if (initialized) DeleteProcThreadAttributeList(attributes);
        if (attributes) HeapFree(GetProcessHeap(), 0, attributes);
    }

    bool prepare()
    {
        handle = CreateJobObjectW(nullptr, nullptr);
        if (!handle) return false;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(handle, JobObjectExtendedLimitInformation,
                                     &limits, sizeof(limits))) return false;
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        if (!size) return false;
        attributes = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, size));
        if (!attributes || !InitializeProcThreadAttributeList(attributes, 1, 0, &size)) return false;
        initialized = true;
        return UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                         &handle, sizeof(handle), nullptr, nullptr);
    }
};
#endif

namespace {
QStringList discoverInterpreters()
{
    QStringList results;
    QSet<QString> seen;
    const auto add = [&](const QString &path) {
        const QFileInfo file(path);
        if (path.isEmpty() || !file.isAbsolute() || !file.isFile() || !file.isExecutable()) return;
        const QString clean = QDir::cleanPath(file.absoluteFilePath());
#ifdef Q_OS_WIN
        const QString key = clean.toCaseFolded();
        // The Store stub is not an installed interpreter and can launch the Store.
        if (key.contains(QStringLiteral("/microsoft/windowsapps/"))) return;
#else
        const QString &key = clean;
#endif
        // Preserve actual path (a venv path must not be replaced by its base interpreter).
        if (!seen.contains(key)) {
            seen.insert(key);
            results.append(QDir::toNativeSeparators(clean));
        }
    };
    const QString active = qEnvironmentVariable("VIRTUAL_ENV");
    const QString conda = qEnvironmentVariable("CONDA_PREFIX");
#ifdef Q_OS_WIN
    if (!active.isEmpty()) add(QDir(active).filePath(QStringLiteral("Scripts/python.exe")));
    if (!conda.isEmpty()) add(QDir(conda).filePath(QStringLiteral("python.exe")));
    for (const QString &hive : {QStringLiteral("HKEY_CURRENT_USER"), QStringLiteral("HKEY_LOCAL_MACHINE")}) {
        for (const auto view : {QSettings::Registry64Format, QSettings::Registry32Format}) {
            QSettings registry(hive + QStringLiteral("\\Software\\Python"), view);
            // PEP 514: <company>/<tag>/InstallPath. No interpreter is executed during discovery.
            for (const QString &company : registry.childGroups()) {
                registry.beginGroup(company);
                for (const QString &tag : registry.childGroups()) {
                    if (tag == QStringLiteral("2") || tag.startsWith(QStringLiteral("2."))) continue;
                    registry.beginGroup(tag + QStringLiteral("/InstallPath"));
                    const QString executable = registry.value(QStringLiteral("ExecutablePath")).toString();
                    const QString home = registry.value(QStringLiteral(".")).toString();
                    add(executable);
                    if (executable.isEmpty() && !home.isEmpty()) {
                        add(QDir(home).filePath(QStringLiteral("python.exe")));
                    }
                    registry.endGroup();
                }
                registry.endGroup();
            }
        }
    }
    const QString path = qEnvironmentVariable("PATH");
    for (const QString &dir : path.split(QDir::listSeparator(), Qt::SkipEmptyParts)) {
        if (!QDir::isAbsolutePath(dir) || dir.startsWith(QStringLiteral("\\\\"))) continue;
        add(QDir(dir).filePath(QStringLiteral("python.exe")));
        add(QDir(dir).filePath(QStringLiteral("python3.exe")));
    }
    const QString local = qEnvironmentVariable("LOCALAPPDATA");
    for (const QString &root : {local.isEmpty() ? QString() : QDir(local).filePath(QStringLiteral("Programs/Python")),
                                qEnvironmentVariable("ProgramFiles"), qEnvironmentVariable("ProgramFiles(x86)")}) {
        if (root.isEmpty()) continue;
        const QDir dir(root);
        for (const QString &child : dir.entryList({QStringLiteral("Python3*")}, QDir::Dirs, QDir::Name | QDir::Reversed)) {
            add(dir.filePath(child + QStringLiteral("/python.exe")));
        }
    }
    for (const QString &name : {QStringLiteral("miniconda3"), QStringLiteral("anaconda3"), QStringLiteral("miniforge3")}) {
        add(QDir::home().filePath(name + QStringLiteral("/python.exe")));
    }
#else
    if (!active.isEmpty()) add(QDir(active).filePath(QStringLiteral("bin/python")));
    if (!conda.isEmpty()) add(QDir(conda).filePath(QStringLiteral("bin/python")));
    add(QStandardPaths::findExecutable(QStringLiteral("python3")));
#endif
    return results;
}
} // namespace

PythonScriptDialog::PythonScriptDialog(AppConfig *config, StartCheck startCheck, QWidget *parent)
    : ThemedDialog(parent, QStringLiteral("Python 脚本压测")), m_config(config),
      m_startCheck(std::move(startCheck))
{
    setWindowModality(Qt::WindowModal);
    resize(720, 500);
    auto *form = new QFormLayout;
    const auto addPath = [this, form](const QString &label, const QString &name,
                                     QLineEdit *&edit, QPushButton *&browse) {
        auto *row = new QHBoxLayout;
        edit = new QLineEdit(this);
        edit->setObjectName(name);
        browse = new QPushButton(QStringLiteral("浏览…"), this);
        row->addWidget(edit, 1);
        row->addWidget(browse);
        form->addRow(label, row);
    };
    auto *interpreterRow = new QHBoxLayout;
    m_interpreters = new QComboBox(this);
    m_interpreters->setObjectName(QStringLiteral("pythonStressInterpreters"));
    m_interpreters->setEditable(true);
    m_interpreters->setInsertPolicy(QComboBox::NoInsert);
    m_interpreters->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_interpreter = m_interpreters->lineEdit();
    m_interpreter->setObjectName(QStringLiteral("pythonStressInterpreter"));
    m_discover = new QPushButton(QStringLiteral("重新搜索"), this);
    m_discover->setObjectName(QStringLiteral("pythonStressDiscover"));
    m_interpreterBrowse = new QPushButton(QStringLiteral("浏览…"), this);
    interpreterRow->addWidget(m_interpreters, 1);
    interpreterRow->addWidget(m_discover);
    interpreterRow->addWidget(m_interpreterBrowse);
    form->addRow(QStringLiteral("Python 解释器"), interpreterRow);
    addPath(QStringLiteral("脚本文件"), QStringLiteral("pythonStressScript"),
            m_script, m_scriptBrowse);
    m_interpreter->setText(m_config->value("python_stress_interpreter").toString());
    connect(m_discover, &QPushButton::clicked, this, &PythonScriptDialog::refreshInterpreters);
    refreshInterpreters();
    setObjectName(QStringLiteral("pythonScriptDialog"));
    m_script->setText(m_config->value("python_stress_script").toString());
    contentLayout()->addLayout(form);

    auto *help = new QLabel(QStringLiteral(
        "仅运行信任的脚本。脚本自行打开串口；同一个 COM 口不能共用，其他调试口可以继续接收。"
        "相对路径与日志以脚本目录为基准。停止脚本可能中断尚未写完的日志。"), this);
    help->setWordWrap(true);
    contentLayout()->addWidget(help);

    m_console = new QPlainTextEdit(this);
    m_console->setObjectName(QStringLiteral("pythonStressConsole"));
    m_console->setReadOnly(true);
    m_console->setUndoRedoEnabled(false);
    m_console->setLineWrapMode(QPlainTextEdit::NoWrap);
    m_console->setMaximumBlockCount(5000);
    contentLayout()->addWidget(m_console, 1);

    auto *buttons = new QHBoxLayout;
    m_status = new QLabel(QStringLiteral("未运行"), this);
    m_status->setObjectName(QStringLiteral("pythonStressStatus"));
    m_status->setWordWrap(true);
    m_start = new QPushButton(QStringLiteral("运行脚本"), this);
    m_start->setObjectName(QStringLiteral("pythonStressStart"));
    m_stop = new QPushButton(QStringLiteral("停止"), this);
    m_stop->setObjectName(QStringLiteral("pythonStressStop"));
    m_start->setAutoDefault(false);
    m_stop->setAutoDefault(false);
    buttons->addWidget(m_status, 1);
    buttons->addWidget(m_start);
    buttons->addWidget(m_stop);
    contentLayout()->addLayout(buttons);

    m_process = new QProcess(this);
    m_process->setProcessChannelMode(QProcess::MergedChannels);
    m_stopTimer = new QTimer(this);
    m_stopTimer->setSingleShot(true);
    m_stopTimer->setInterval(1500);
    connect(m_stopTimer, &QTimer::timeout, this, [this]() {
        if (m_process->state() == QProcess::NotRunning) return;
#ifdef Q_OS_WIN
        if (m_job && TerminateJobObject(m_job->handle, 1)) return;
#endif
        m_process->kill();
    });
    connect(m_process, &QProcess::readyReadStandardOutput, this, &PythonScriptDialog::readOutput);
    connect(m_process, &QProcess::started, this, [this]() {
        m_process->closeWriteChannel(); // No interactive stdin; a script cannot hang on a hidden prompt.
        if (m_stopping) {
            m_process->terminate();
        } else {
            m_status->setText(QStringLiteral("运行中（PID %1）").arg(m_process->processId()));
        }
    });
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            finish(QStringLiteral("无法启动 Python：%1").arg(m_process->errorString()));
        } else if (error != QProcess::Crashed) {
            appendOutput(QStringLiteral("\n[工具] 进程通信错误：%1\n").arg(m_process->errorString()));
        }
    });
    connect(m_process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        if (m_stopping) {
            finish(QStringLiteral("已停止"));
        } else if (status != QProcess::NormalExit) {
            finish(QStringLiteral("Python 进程异常退出"));
        } else {
            finish(QStringLiteral("脚本已退出（退出码 %1）").arg(code));
        }
    });
    connect(m_start, &QPushButton::clicked, this, &PythonScriptDialog::startScript);
    connect(m_stop, &QPushButton::clicked, this, &PythonScriptDialog::stopScript);
    connect(m_interpreterBrowse, &QPushButton::clicked, this, [this]() {
#ifdef Q_OS_WIN
        const QString filter = QStringLiteral("可执行文件 (*.exe)");
#else
        const QString filter = QString();
#endif
        const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("选择 Python 解释器"),
                                                          m_interpreter->text(), filter);
        if (!path.isEmpty()) m_interpreter->setText(QDir::toNativeSeparators(path));
    });
    connect(m_scriptBrowse, &QPushButton::clicked, this, [this]() {
        const QString path = QFileDialog::getOpenFileName(this, QStringLiteral("选择 Python 脚本"),
                                                          m_script->text(), QStringLiteral("Python 脚本 (*.py)"));
        if (!path.isEmpty()) m_script->setText(QDir::toNativeSeparators(path));
    });
    setRunning(false);
}

PythonScriptDialog::~PythonScriptDialog()
{
    disconnect(m_process, nullptr, this, nullptr);
#ifdef Q_OS_WIN
    m_job.reset();
#endif
    if (m_process->state() != QProcess::NotRunning) {
        m_process->kill();
        m_process->waitForFinished(2000);
    }
}

void PythonScriptDialog::done(int result)
{
    if (m_active) {
        m_status->setText(QStringLiteral("脚本尚未退出，请先停止或等待结束"));
        return;
    }
    ThemedDialog::done(result);
}

void PythonScriptDialog::refreshInterpreters()
{
    if (m_active) return;
    const QString current = m_interpreter->text().trimmed();
    m_interpreters->clear();
    m_interpreters->addItems(discoverInterpreters());
    const QFileInfo previous(current);
    if (previous.isAbsolute() && previous.isFile() && previous.isExecutable()) {
        m_interpreters->setCurrentText(QDir::toNativeSeparators(previous.absoluteFilePath()));
    } else if (m_interpreters->count() > 0) {
        m_interpreters->setCurrentIndex(0);
    }
    m_interpreter->setPlaceholderText(m_interpreters->count() == 0
        ? QStringLiteral("未找到 Python；请安装 Python 3 或点击浏览")
        : QStringLiteral("选择已安装脚本依赖的 Python"));
}

void PythonScriptDialog::startScript()
{
    if (m_active) return;
    const QString blocked = m_startCheck ? m_startCheck() : QString();
    if (!blocked.isEmpty()) {
        m_status->setText(blocked);
        appendOutput(QStringLiteral("[工具] 未启动：%1\n").arg(blocked));
        return;
    }
    const QFileInfo interpreter(m_interpreter->text().trimmed());
    const QFileInfo script(m_script->text().trimmed());
    if (!interpreter.isAbsolute() || !interpreter.isFile() || !interpreter.isExecutable()) {
        m_status->setText(QStringLiteral("请选择有效的 Python 解释器（绝对路径）"));
        return;
    }
    if (!script.isAbsolute() || !script.isFile() || !script.isReadable()
        || script.suffix().compare(QStringLiteral("py"), Qt::CaseInsensitive) != 0) {
        m_status->setText(QStringLiteral("请选择可读取的 .py 脚本（绝对路径）"));
        return;
    }

#ifdef Q_OS_WIN
    m_job = std::make_unique<WindowsJob>();
    if (!m_job->prepare()) {
        const unsigned long error = GetLastError();
        m_job.reset();
        m_status->setText(QStringLiteral("无法建立 Python 进程组（Windows 错误 %1）").arg(error));
        return;
    }
    m_process->setCreateProcessArgumentsModifier([this](QProcess::CreateProcessArguments *args) {
        auto &info = m_job->info;
        info.StartupInfo = *args->startupInfo;
        info.StartupInfo.cb = sizeof(info);
        info.lpAttributeList = m_job->attributes;
        args->startupInfo = &info.StartupInfo;
        args->flags |= CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT;
    });
#endif
    m_config->setValue("python_stress_interpreter", interpreter.absoluteFilePath());
    m_config->setValue("python_stress_script", script.absoluteFilePath());
    m_console->clear();
    m_decoder.resetState();
    m_stopping = false;
    setRunning(true);
    m_status->setText(QStringLiteral("正在启动…"));
    appendOutput(QStringLiteral("[工具] 工作目录：%1\n").arg(script.absolutePath()));
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("PYTHONIOENCODING"), QStringLiteral("utf-8"));
    m_process->setProcessEnvironment(environment);
    m_process->setWorkingDirectory(script.absolutePath());
    // Direct execution, not a shell command; spaces and '&' in the file name are literal.
    m_process->start(interpreter.absoluteFilePath(),
                     {QStringLiteral("-u"), script.absoluteFilePath()});
}

void PythonScriptDialog::stopScript()
{
    if (!m_active || m_stopping) return;
    m_stopping = true;
    m_stop->setEnabled(false);
    m_status->setText(QStringLiteral("正在停止…"));
    m_stopTimer->start();
    if (m_process->state() == QProcess::Running) m_process->terminate();
}

void PythonScriptDialog::finish(const QString &status)
{
    m_stopTimer->stop();
#ifdef Q_OS_WIN
    m_job.reset();
#endif
    readOutput();
    appendOutput(QStringLiteral("\n[工具] %1\n").arg(status));
    m_status->setText(status);
    m_stopping = false;
    setRunning(false);
}

void PythonScriptDialog::readOutput()
{
    appendOutput(m_decoder.decode(m_process->readAllStandardOutput()));
}

void PythonScriptDialog::appendOutput(const QString &text)
{
    if (text.isEmpty()) return;
    // Also bound a single line without '\n', which maximumBlockCount alone cannot cap.
    constexpr int MaxChars = 1024 * 1024;
    constexpr int TailChars = MaxChars * 3 / 4;
    auto *bar = m_console->verticalScrollBar();
    const bool follow = bar->value() == bar->maximum();
    const int scroll = bar->value();
    QTextCursor cursor(m_console->document());
    cursor.movePosition(QTextCursor::End);
    cursor.insertText(text.right(MaxChars));
    const int length = m_console->document()->characterCount() - 1;
    if (length > MaxChars) {
        cursor.setPosition(0);
        cursor.setPosition(length - TailChars, QTextCursor::KeepAnchor);
        cursor.removeSelectedText();
    }
    bar->setValue(follow ? bar->maximum() : scroll);
}

void PythonScriptDialog::setRunning(bool running)
{
    m_active = running;
    m_interpreters->setEnabled(!running);
    m_discover->setEnabled(!running);
    m_interpreterBrowse->setEnabled(!running);
    m_script->setEnabled(!running);
    m_scriptBrowse->setEnabled(!running);
    m_start->setEnabled(!running);
    m_stop->setEnabled(running);
}
