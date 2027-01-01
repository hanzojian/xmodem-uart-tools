#include "xmodemdialog.h"

#include "appconfig.h"
#include "windowtitlebar.h"

#include <QComboBox>
#include <QCheckBox>
#include <QCloseEvent>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QMessageBox>
#include <QVBoxLayout>

namespace {
// 擦除长度向上对齐的粒度：实测擦除耗时与长度近似成正比（写入态约 0.6MB/s），
// 多擦的区间纯属浪费。64KB 对齐在省时的同时给设备可能追加的尾部数据留了余量。
constexpr qint64 EraseAlign = 0x10000;
}

XmodemDialog::XmodemDialog(AppConfig *config, QWidget *parent)
    : QDialog(parent), m_config(config)
{
    setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint);
    setObjectName("xmodemDialog");
    setWindowTitle(QStringLiteral("XMODEM 烧录"));
    // 对齐 python XmodemDialog：760x220
    resize(760, 220);
    setModal(false);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);
    root->addWidget(new WindowTitleBar(this, QStringLiteral("XMODEM 烧录配置"), true));
    auto *content = new QWidget(this);
    content->setObjectName("xmodemContent");
    auto *contentLayout = new QVBoxLayout(content);
    contentLayout->setContentsMargins(12, 10, 12, 10);
    contentLayout->setSpacing(8);
    root->addWidget(content, 1);

    // 对齐 python XmodemPanel._build_ui：QGroupBox("XMODEM 烧录") 内用 QGridLayout
    // （文件整行、地址/擦除同一行、固件列表整行 + 删除、进度条整行、按钮右对齐）
    auto *group = new QGroupBox(QStringLiteral("XMODEM 烧录"), content);
    auto *grid = new QGridLayout(group);
    grid->setContentsMargins(8, 6, 8, 6);
    grid->setHorizontalSpacing(8);
    grid->setVerticalSpacing(6);
    // 标签列/按钮列不拉伸，输入框列拉伸：各行右边缘因此完全对齐
    grid->setColumnStretch(0, 0);
    grid->setColumnStretch(1, 1);
    grid->setColumnStretch(2, 0);
    grid->setColumnStretch(3, 1);
    grid->setColumnStretch(4, 0);
    const auto makeLabel = [this](const QString &text) {
        return new QLabel(text, this);
    };
    const auto makeField = [this](QLineEdit *edit) {
        edit->setFixedHeight(28);
        return edit;
    };

    m_fileEdit = makeField(new QLineEdit(this));
    m_fileEdit->setObjectName(QStringLiteral("firmwarePathEdit"));
    m_fileEdit->setPlaceholderText(QStringLiteral("选择固件文件..."));
    auto *browseButton = new QPushButton(QStringLiteral("Browse"), this);
    browseButton->setFixedHeight(28);
    browseButton->setFixedWidth(80);
    grid->addWidget(makeLabel(QStringLiteral("烧录文件:")), 0, 0);
    grid->addWidget(m_fileEdit, 0, 1, 1, 3);
    grid->addWidget(browseButton, 0, 4);

    m_addressEdit = makeField(new QLineEdit(QStringLiteral("0x8000000"), this));
    m_addressEdit->setObjectName(QStringLiteral("startAddressEdit"));
    m_eraseLengthEdit = makeField(new QLineEdit(QStringLiteral("0x377000"), this));
    m_eraseLengthEdit->setObjectName(QStringLiteral("eraseLengthEdit"));
    m_eraseLengthEdit->setToolTip(
        QStringLiteral("选择固件后会自动按文件大小向上对齐到 64KB；擦除耗时与长度成正比，无需多擦"));
    grid->addWidget(makeLabel(QStringLiteral("地址:")), 1, 0);
    grid->addWidget(m_addressEdit, 1, 1);
    grid->addWidget(makeLabel(QStringLiteral("擦除大小:")), 1, 2);
    grid->addWidget(m_eraseLengthEdit, 1, 3);
    m_aicFastBaudCheck = new QCheckBox(QStringLiteral("AIC 高速"), this);
    m_aicFastBaudCheck->setObjectName(QStringLiteral("aicFastBaudCheck"));
    m_aicFastBaudCheck->setToolTip(QStringLiteral(
        "仅适用于支持所选速率的 AIC BOOT；连接初始波特率必须为 921600"));
    m_aicFastBaudCheck->setChecked(
        m_config->value(QStringLiteral("xmodem_aic_fast_baud"), false).toBool());
    m_aicFastBaudCombo = new QComboBox(this);
    m_aicFastBaudCombo->setObjectName(QStringLiteral("aicFastBaudCombo"));
    m_aicFastBaudCombo->setFixedSize(96, 28);
    m_aicFastBaudCombo->setToolTip(QStringLiteral(
        "目标芯片和 USB 转串口适配器都必须支持所选波特率"));
    for (const qint32 baudRate : {2000000, 4000000, 5000000}) {
        m_aicFastBaudCombo->addItem(
            QStringLiteral("%1 Mbps").arg(baudRate / 1000000), baudRate);
    }
    const int savedBaudIndex = m_aicFastBaudCombo->findData(
        m_config->value(QStringLiteral("xmodem_aic_fast_baud_rate"), 4000000).toInt());
    m_aicFastBaudCombo->setCurrentIndex(savedBaudIndex >= 0
        ? savedBaudIndex : m_aicFastBaudCombo->findData(4000000));
    if (savedBaudIndex < 0) {
        m_config->setValue(QStringLiteral("xmodem_aic_fast_baud_rate"), 4000000);
    }
    auto *fastBaudOptions = new QWidget(this);
    auto *fastBaudLayout = new QHBoxLayout(fastBaudOptions);
    fastBaudLayout->setContentsMargins(0, 0, 0, 0);
    fastBaudLayout->setSpacing(4);
    fastBaudLayout->addWidget(m_aicFastBaudCheck);
    fastBaudLayout->addWidget(m_aicFastBaudCombo);
    m_aicFastBaudCombo->setEnabled(m_aicFastBaudCheck->isChecked());
    grid->addWidget(fastBaudOptions, 1, 4);

    m_historyCombo = new QComboBox(this);
    m_historyCombo->setObjectName("historyCombo");
    m_historyCombo->setFixedHeight(28);
    m_historyCombo->setToolTip(QStringLiteral("最近使用的烧录固件"));
    // 忽略内容宽度：否则一条长路径会把整个对话框撑宽，各列宽度也会被带偏
    m_historyCombo->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    auto *removeHistoryButton = new QPushButton(QStringLiteral("删除"), this);
    removeHistoryButton->setFixedHeight(28);
    removeHistoryButton->setFixedWidth(80);
    grid->addWidget(makeLabel(QStringLiteral("固件列表:")), 2, 0);
    grid->addWidget(m_historyCombo, 2, 1, 1, 3);
    grid->addWidget(removeHistoryButton, 2, 4);

    m_progress = new QProgressBar(this);
    m_progress->setRange(0, 100);
    m_progress->setFormat("0%");
    m_progress->setFixedHeight(22);
    grid->addWidget(m_progress, 3, 0, 1, 5);

    auto *buttons = new QHBoxLayout;
    buttons->setContentsMargins(0, 0, 0, 0);
    buttons->setSpacing(6);
    buttons->addStretch();
    m_bootButton = new QPushButton(QStringLiteral("BOOT"), this);
    m_startButton = new QPushButton(QStringLiteral("开始烧录"), this);
    // 设备已自行进入 XMODEM 接收态（在 BOOT 里手动敲了 x 地址 长度）时用它：
    // 只按 XMODEM 协议传文件，不会重新触发 BOOT，也不会再发地址命令。
    m_transferButton = new QPushButton(QStringLiteral("开始传输文件"), this);
    m_transferButton->setToolTip(QStringLiteral(
        "设备已经进入 XMODEM 接收状态（串口里能看到 Receiving XModem 和连续的 C）时使用：\n"
        "只传输固件文件，不触发 BOOT、不发送地址/擦除命令。"));
    m_flashButton = new QPushButton(QStringLiteral("导出整片Flash"), this);
    m_flashButton->setObjectName("exportFlashButton");
    m_flashButton->setToolTip(QStringLiteral(
        "自动进入 BOOT 并发送 r.b 8000000 4194304，读取 0x08000000 起 4 MiB，\n"
        "校验 HEX 地址连续后保存为 .bin。勾选 AIC 高速且当前为 921600 时会先切速、\n"
        "读取后恢复；仅适用于支持 r.b 且整片 Flash 为 4 MiB 的设备。"));
    m_stopButton = new QPushButton(QStringLiteral("停止"), this);
    for (QPushButton *button : {m_bootButton, m_startButton, m_transferButton, m_flashButton, m_stopButton}) {
        button->setFixedHeight(28);
    }
    m_stopButton->setEnabled(false);
    buttons->addWidget(m_bootButton);
    buttons->addWidget(m_startButton);
    buttons->addWidget(m_transferButton);
    buttons->addWidget(m_flashButton);
    buttons->addWidget(m_stopButton);
    grid->addLayout(buttons, 4, 0, 1, 5);
    contentLayout->addWidget(group);

    setStyleSheet(R"(
        QDialog#xmodemDialog, QWidget#xmodemContent { background: #2b2b2b; color: #d0d0d0; }
        QLabel { color: #d0d0d0; }
        QGroupBox {
            border: 1px solid #50555b; border-radius: 4px;
            margin-top: 9px; padding-top: 6px;
        }
        QGroupBox::title {
            subcontrol-origin: margin; subcontrol-position: top left;
            left: 8px; padding: 0 4px; color: #d0d0d0;
        }
        QLineEdit, QComboBox, QPlainTextEdit {
            background: #161616; color: #d0d0d0; border: 1px solid #50555b;
            border-radius: 4px; padding: 4px 6px;
        }
        QProgressBar {
            min-height: 22px; color: #ffffff; background: #161616;
            border: 1px solid #50555b; border-radius: 4px; text-align: center;
        }
        QProgressBar::chunk { background: #28734b; border-radius: 3px; }
        /* min-height 是内容盒高度：18 + padding 8 + border 2 = 28，与输入框等高 */
        QPushButton {
            min-height: 18px; color: #d6d9dd; background: #383c41;
            border: 1px solid #50555b; border-radius: 4px; padding: 4px 10px;
        }
        QPushButton:hover { background: #42474d; border-color: #747b84; }
        QPushButton:disabled { color: #777d84; }
        /* 关闭按钮必须与主窗口标题栏的圆点一致：上面的 QPushButton 规则会把它撑大 */
        QPushButton#windowCloseButton {
            min-width: 20px; max-width: 20px; min-height: 20px; max-height: 20px;
            padding: 0; border: none; background: transparent;
        }
        QComboBox QAbstractItemView {
            background: #161616; color: #d0d0d0; border: 1px solid #50555b;
            selection-background-color: #2a82da; outline: none;
        }
        QComboBox QAbstractItemView::item { min-height: 22px; padding-left: 6px; }
        QScrollBar:vertical { background: transparent; width: 9px; margin: 2px; }
        QScrollBar::handle:vertical { background: #5b6168; min-height: 24px; border-radius: 4px; }
    )");

    connect(browseButton, &QPushButton::clicked, this, &XmodemDialog::browseFirmware);
    connect(removeHistoryButton, &QPushButton::clicked, this, &XmodemDialog::removeSelectedHistory);
    connect(m_bootButton, &QPushButton::clicked, this, &XmodemDialog::bootRequested);
    connect(m_aicFastBaudCheck, &QCheckBox::toggled, this, [this](bool enabled) {
        m_config->setValue(QStringLiteral("xmodem_aic_fast_baud"), enabled);
        m_aicFastBaudCombo->setEnabled(enabled);
    });
    connect(m_aicFastBaudCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int index) {
        m_config->setValue(QStringLiteral("xmodem_aic_fast_baud_rate"),
                            m_aicFastBaudCombo->itemData(index).toInt());
    });
    connect(m_startButton, &QPushButton::clicked, this, [this]() {
        bool addressOk = false;
        bool eraseOk = false;
        const quint32 address = m_addressEdit->text().trimmed().toUInt(&addressOk, 0);
        const quint32 eraseLength = m_eraseLengthEdit->text().trimmed().toUInt(&eraseOk, 0);
        const QString path = filePath();
        if (path.isEmpty() || !QFileInfo(path).isFile()) {
            QMessageBox::warning(this, QStringLiteral("提示"), QStringLiteral("请选择有效的固件文件"));
            return;
        }
        if (!addressOk || !eraseOk) {
            QMessageBox::warning(this, QStringLiteral("提示"),
                                 QStringLiteral("地址或擦除大小格式错误，支持十六进制(0x)或十进制"));
            return;
        }
        rememberFirmware(path);
        emit burnRequested(path, address, eraseLength, m_aicFastBaudCheck->isChecked(),
                   m_aicFastBaudCombo->currentData().toInt());
    });
    connect(m_transferButton, &QPushButton::clicked, this, [this]() {
        const QString path = filePath();
        if (path.isEmpty() || !QFileInfo(path).isFile()) {
            QMessageBox::warning(this, QStringLiteral("提示"), QStringLiteral("请选择有效的固件文件"));
            return;
        }
        bool addressOk = false;
        const quint32 address = m_addressEdit->text().trimmed().toUInt(&addressOk, 0);
        if (!addressOk) {
            QMessageBox::warning(this, QStringLiteral("提示"),
                                 QStringLiteral("运行地址格式错误，支持十六进制(0x)或十进制"));
            return;
        }
        rememberFirmware(path);
        emit transferRequested(path, address);
    });
    connect(m_flashButton, &QPushButton::clicked, this, [this]() {
        constexpr quint32 startAddress = 0x08000000u;
        constexpr quint64 byteLength = 4194304ULL;
        QString directory = m_config->value(QStringLiteral("flash_export_dir")).toString();
        if (directory.isEmpty() || !QFileInfo(directory).isDir()) {
            directory = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
        }
        if (directory.isEmpty() || !QFileInfo(directory).isDir()) {
            directory = QDir::homePath();
        }
        const QString suggested = QDir(directory).filePath(
            QStringLiteral("flash_%1.bin").arg(QDateTime::currentDateTime().toString(
                QStringLiteral("yyyyMMdd_HHmmss"))));
        QString filePath = QFileDialog::getSaveFileName(
            this, QStringLiteral("导出整片 Flash"), suggested,
            QStringLiteral("BIN Files (*.bin);;All Files (*.*)"));
        if (filePath.isEmpty()) {
            return;
        }
        if (QFileInfo(filePath).suffix().isEmpty()) {
            filePath += QStringLiteral(".bin");
        }
        m_config->setValue(QStringLiteral("flash_export_dir"), QFileInfo(filePath).absolutePath());
        emit flashExportRequested(filePath, startAddress, byteLength,
                                  m_aicFastBaudCheck->isChecked(),
                                  m_aicFastBaudCombo->currentData().toInt());
    });
    connect(m_stopButton, &QPushButton::clicked, this, &XmodemDialog::stopRequested);
    connect(m_historyCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
        // 对齐 python _on_history_selected：第 0 项是占位，不覆盖已填写的路径
        if (index <= 0) {
            return;
        }
        const QString path = m_historyCombo->itemData(index).toString();
        if (!path.isEmpty()) {
            m_fileEdit->setText(path);
        }
    });
    // 换固件即刷新擦除长度：这个值只与固件大小有关，留旧的会白等擦除。
    connect(m_fileEdit, &QLineEdit::textChanged, this, &XmodemDialog::applySuggestedEraseLength);
    loadHistory();
}

QString XmodemDialog::filePath() const
{
    return m_fileEdit->text().trimmed();
}

bool XmodemDialog::parseValues(quint32 *startAddress, quint32 *eraseLength, QString *error) const
{
    bool addressOk = false;
    bool eraseOk = false;
    const quint32 address = m_addressEdit->text().trimmed().toUInt(&addressOk, 0);
    const quint32 length = m_eraseLengthEdit->text().trimmed().toUInt(&eraseOk, 0);
    if (!addressOk || !eraseOk) {
        if (error) *error = QStringLiteral("地址或擦除大小格式错误");
        return false;
    }
    if (startAddress) *startAddress = address;
    if (eraseLength) *eraseLength = length;
    return true;
}

void XmodemDialog::setBusy(bool busy)
{
    m_bootButton->setEnabled(!busy);
    m_startButton->setEnabled(!busy);
    m_transferButton->setEnabled(!busy);
    m_flashButton->setEnabled(!busy);
    m_stopButton->setEnabled(busy);
    m_fileEdit->setEnabled(!busy);
    m_addressEdit->setEnabled(!busy);
    m_eraseLengthEdit->setEnabled(!busy);
    m_aicFastBaudCheck->setEnabled(!busy);
    m_aicFastBaudCombo->setEnabled(!busy && m_aicFastBaudCheck->isChecked());
    m_historyCombo->setEnabled(!busy);
}

void XmodemDialog::setProgress(int percent, qint64 sent, qint64 total)
{
    // 对齐 python set_progress：百分比钳制到 0..100
    percent = qBound(0, percent, 100);
    m_progress->setValue(percent);
    if (total > 0) {
        m_progress->setFormat(QStringLiteral("%1% (%2/%3 MB)")
            .arg(percent)
            .arg(sent / 1024.0 / 1024.0, 0, 'f', 2)
            .arg(total / 1024.0 / 1024.0, 0, 'f', 2));
    } else {
        m_progress->setFormat(QStringLiteral("%1%").arg(percent));
    }
}

void XmodemDialog::resetProgress()
{
    setProgress(0, 0, 0);
}

void XmodemDialog::browseFirmware()
{
    // 对齐 python _on_browse：当前路径有效时从它所在目录开始浏览
    QString initial;
    const QString current = m_fileEdit->text().trimmed();
    if (QFileInfo(current).isFile()) {
        initial = QFileInfo(current).absolutePath();
    }
    const QString selected = QFileDialog::getOpenFileName(this, QStringLiteral("选择固件文件"),
                                                           initial, QStringLiteral("BIN Files (*.bin);;All Files (*.*)"));
    if (!selected.isEmpty()) {
        m_fileEdit->setText(selected);
        rememberFirmware(selected);
    }
}

void XmodemDialog::applySuggestedEraseLength(const QString &path)
{
    const qint64 size = QFileInfo(path).size();
    if (size <= 0) {
        return;
    }
    // 实测擦除耗时与长度近似成正比，多擦的区间是纯浪费，故按固件大小向上对齐。
    const qint64 aligned = ((size + EraseAlign - 1) / EraseAlign) * EraseAlign;
    m_eraseLengthEdit->setText(QStringLiteral("0x") + QString::number(aligned, 16).toUpper());
}

void XmodemDialog::loadHistory()
{
    const QString path = QDir(m_config->configRoot()).filePath("xmodem-history/recent_firmwares.json");
    QFile file(path);
    if (file.open(QIODevice::ReadOnly)) {
        const QJsonArray items = QJsonDocument::fromJson(file.readAll()).array();
        for (const QJsonValue &value : items) {
            const QString item = value.toString();
            if (QFileInfo(item).isFile() && !m_recentFiles.contains(item)) m_recentFiles.append(item);
            if (m_recentFiles.size() >= 20) break;
        }
    }
    refreshHistory();
}

void XmodemDialog::saveHistory() const
{
    const QString path = QDir(m_config->configRoot()).filePath("xmodem-history/recent_firmwares.json");
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile file(path);
    if (file.open(QIODevice::WriteOnly)) {
        QJsonArray items;
        for (const QString &item : m_recentFiles) items.append(item);
        file.write(QJsonDocument(items).toJson(QJsonDocument::Indented));
        file.commit();
    }
}

void XmodemDialog::refreshHistory(const QString &selected)
{
    const QSignalBlocker blocker(m_historyCombo);
    m_historyCombo->clear();
    m_historyCombo->addItem(QStringLiteral("-- 最近固件 --"), "");
    int selectedIndex = 0;
    for (int index = 0; index < m_recentFiles.size(); ++index) {
        const QString path = m_recentFiles.at(index);
        m_historyCombo->addItem(QStringLiteral("%1  (%2)").arg(QFileInfo(path).fileName(), QFileInfo(path).absolutePath()), path);
        if (path == selected) selectedIndex = index + 1;
    }
    m_historyCombo->setCurrentIndex(selectedIndex);
}

void XmodemDialog::removeSelectedHistory()
{
    // 对齐 python _remove_selected_history：只删除下拉里选中的那条（第 0 项是占位）
    const int index = m_historyCombo->currentIndex();
    if (index <= 0) {
        return;
    }
    const QString path = m_historyCombo->itemData(index).toString();
    if (path.isEmpty()) {
        return;
    }
    m_recentFiles.removeAll(path);
    saveHistory();
    refreshHistory();
}

void XmodemDialog::rememberFirmware(const QString &path)
{
    m_recentFiles.removeAll(path);
    m_recentFiles.prepend(path);
    while (m_recentFiles.size() > 20) m_recentFiles.removeLast();
    saveHistory();
    refreshHistory(path);
}

void XmodemDialog::closeEvent(QCloseEvent *event)
{
    if (m_stopButton->isEnabled()) {
        QMessageBox::warning(this, QStringLiteral("提示"),
                             QStringLiteral("操作进行中，请先停止操作"));
        event->ignore();
        return;
    }
    QDialog::closeEvent(event);
}
