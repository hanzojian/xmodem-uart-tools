#include "extcommandpanel.h"

#include "appconfig.h"
#include "encodingutils.h"

#include <QComboBox>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMargins>
#include <QPushButton>
#include <QSaveFile>
#include <QScrollArea>
#include <QSet>
#include <QSignalBlocker>
#include <QStyle>
#include <QStyleOptionFrame>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cstdio>

namespace {
constexpr int MaxConfigs = 99;
constexpr int MaxRows = 99;
// python config/layout.py：EXT_CMD_ROW_HEIGHT = 32（行内控件统一按这个高度）
constexpr int RowHeight = 32;
constexpr int RowNumberWidth = 44;
// python EmojiButton：icon_side = max(12, 按钮宽 - 8)
constexpr int EmojiIconSide = RowHeight - 8;
// 全局 QSS 里 QLineEdit 的左右 padding（见 applyTheme），幽灵提示定位依赖此值
constexpr int RowInputPaddingX = 6;

// 以下 hex 处理与 python ExtCmdPanel 的同名静态方法逐条对应
QString hexClean(const QString &text)
{
    QString cleaned;
    for (const QChar character : text.toUpper()) {
        if (QStringLiteral("0123456789ABCDEF").contains(character)) {
            cleaned.append(character);
        }
    }
    return cleaned;
}

QString hexFormatPairs(const QString &text)
{
    const QString cleaned = hexClean(text);
    QStringList pairs;
    for (int index = 0; index < cleaned.size(); index += 2) {
        pairs.append(cleaned.mid(index, 2));
    }
    return pairs.join(QLatin1Char(' '));
}

QByteArray hexToBytesLenient(const QString &text)
{
    QString cleaned = hexClean(text);
    if (cleaned.isEmpty()) {
        return {};
    }
    if (cleaned.size() % 2 != 0) {
        cleaned.prepend(QLatin1Char('0'));
    }
    return QByteArray::fromHex(cleaned.toLatin1());
}

int mapHexCursorPos(const QString &rawText, const QString &normalizedText, int oldPos)
{
    oldPos = qBound(0, oldPos, rawText.size());
    int nibbleCount = hexClean(rawText.left(oldPos)).size();
    const int totalNibbles = hexClean(normalizedText).size();
    nibbleCount = qMin(nibbleCount, totalNibbles);
    if (nibbleCount <= 0) {
        return 0;
    }
    return nibbleCount + (nibbleCount - 1) / 2;
}

// 全局 QSS 的控件字号规则会盖掉控件上的 setFont，行尾幽灵提示需要与同行输入框（正文字号）
// 完全一致，因此用控件级样式表把字体族和字号一起钉住。
QString fontCssFor(const QFont &font)
{
    QStringList families;
    for (const QString &family : font.families()) {
        families.append(QStringLiteral("\"%1\"").arg(family));
    }
    QString css;
    if (!families.isEmpty()) {
        css += QStringLiteral("font-family: %1; ").arg(families.join(QStringLiteral(", ")));
    }
    if (font.pointSize() > 0) {
        css += QStringLiteral("font-size: %1pt; ").arg(font.pointSize());
    }
    return css;
}

// 只钉字体族（字号交给全局控件规则）——python 的 _cfg_combo 只设 font-family
QString fontFamilyCssFor(const QFont &font)
{
    QStringList families;
    for (const QString &family : font.families()) {
        families.append(QStringLiteral("\"%1\"").arg(family));
    }
    return families.isEmpty()
        ? QString()
        : QStringLiteral("font-family: %1; ").arg(families.join(QStringLiteral(", ")));
}
}

ExtCommandPanel::ExtCommandPanel(AppConfig *config, QWidget *parent)
    : QWidget(parent),
      m_config(config),
      m_commandDir(QDir(config->configRoot()).filePath("cmd"))
{
    QDir().mkpath(m_commandDir);
    buildUi();
    loadIndex();
}

void ExtCommandPanel::setDisplayFont(const QFont &font)
{
    m_displayFont = font;
    // 对齐 python set_display_font：配置文件下拉框同样跟随显示字体（否则它是 QComboBox 的
    // UI 字体 10pt，与下面命令行输入框的 Hack 11pt 不一致）
    if (m_configCombo != nullptr) {
        m_configCombo->setFont(font);
        if (m_configCombo->lineEdit() != nullptr) {
            m_configCombo->lineEdit()->setFont(font);
        }
        m_configCombo->setStyleSheet(
            QStringLiteral("QComboBox { %1}").arg(fontFamilyCssFor(font)));
    }
    for (RowWidgets &row : m_rows) {
        row.input->setFont(m_displayFont);
        syncGhostFont(row);
        updateRowCrlfGhost(row);
    }
}

void ExtCommandPanel::refreshLineEnding()
{
    // 对齐 python refresh_line_ending_ui
    for (RowWidgets &row : m_rows) {
        updateRowCrlfTooltip(row);
        updateRowCrlfGhost(row);
    }
}

void ExtCommandPanel::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    QTimer::singleShot(0, this, &ExtCommandPanel::updateAllRowGhosts);
}

void ExtCommandPanel::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    QTimer::singleShot(0, this, &ExtCommandPanel::updateAllRowGhosts);
}

QString ExtCommandPanel::txEncoding() const
{
    return m_config->value("tx_encoding", "UTF-8").toString();
}

QString ExtCommandPanel::lineEnding() const
{
    return m_config->value("tx_line_ending", "\r\n").toString();
}

QString ExtCommandPanel::lineEndingDisplay() const
{
    return QString(lineEnding()).replace("\r", "\\r").replace("\n", "\\n");
}

ExtCommandPanel::RowWidgets *ExtCommandPanel::rowFor(QWidget *container)
{
    for (RowWidgets &row : m_rows) {
        if (row.container == container) {
            return &row;
        }
    }
    return nullptr;
}

void ExtCommandPanel::setRowText(RowWidgets &row, const QString &text, int cursorPos)
{
    row.syncing = true;
    row.input->setText(text);
    // 对齐 python HEAD _set_row_text：程序性设置文本时光标回到开头，长指令从头显示而非尾部
    row.input->setCursorPosition(cursorPos < 0 ? 0 : qBound(0, cursorPos, text.size()));
    row.syncing = false;
}

void ExtCommandPanel::onRowTextChanged(RowWidgets &row)
{
    if (row.syncing) {
        return;
    }
    if (row.hex->isChecked()) {
        const QString raw = row.input->text();
        const int oldPos = row.input->cursorPosition();
        const QString normalized = hexFormatPairs(raw);
        if (normalized != raw) {
            setRowText(row, normalized, mapHexCursorPos(raw, normalized, oldPos));
        }
    }
    updateRowCrlfGhost(row);
    scheduleSave();
}

void ExtCommandPanel::onRowHexToggled(RowWidgets &row, bool checked)
{
    const QString text = row.input->text();
    if (checked) {
        if (!text.isEmpty()) {
            setRowText(row, EncodingUtils::formatHex(EncodingUtils::encode(text, txEncoding())));
        }
    } else if (!text.isEmpty()) {
        setRowText(row, EncodingUtils::decode(hexToBytesLenient(text), txEncoding()));
    }
    updateRowHexTooltip(row);
    updateRowCrlfGhost(row);
    scheduleSave();
}

void ExtCommandPanel::updateRowHexTooltip(RowWidgets &row)
{
    row.hex->setToolTip(row.hex->isChecked() ? QStringLiteral("HEX发送: 启用")
                                             : QStringLiteral("HEX发送: 禁用"));
}

void ExtCommandPanel::updateRowCrlfTooltip(RowWidgets &row)
{
    const QString text = QStringLiteral("追加%1: ").arg(lineEndingDisplay())
        + (row.crlf->isChecked() ? QStringLiteral("启用") : QStringLiteral("禁用"));
    row.crlf->setToolTip(text);
}

void ExtCommandPanel::syncGhostFont(RowWidgets &row)
{
    if (row.ghost == nullptr) {
        return;
    }
    row.ghost->setFont(row.input->font());
    row.ghost->setStyleSheet(
        QStringLiteral("QLabel { color: rgba(170, 170, 170, 0.70); %1}")
            .arg(fontCssFor(row.input->font())));
}

void ExtCommandPanel::updateRowCrlfGhost(RowWidgets &row)
{
    if (row.ghost == nullptr) {
        return;
    }
    if (!row.crlf->isChecked()) {
        row.ghost->hide();
        return;
    }
    const QByteArray ending = lineEnding().toLatin1();
    if (row.hex->isChecked()) {
        QStringList bytes;
        for (const char value : ending) {
            bytes.append(QStringLiteral("%1").arg(static_cast<unsigned char>(value), 2, 16,
                                                  QLatin1Char('0')).toUpper());
        }
        row.ghost->setText(QStringLiteral(" ") + bytes.join(QLatin1Char(' ')));
    } else {
        row.ghost->setText(lineEndingDisplay());
    }
    row.ghost->setFont(row.input->font());
    row.ghost->adjustSize();

    const QLineEdit *input = row.input;
    const QFontMetrics metrics(input->font());
    const int textWidth = metrics.horizontalAdvance(input->displayText());
    const int ghostWidth = row.ghost->sizeHint().width();
    const int ghostHeight = row.ghost->sizeHint().height();
    // 全局 QSS 给 QLineEdit 设了 padding: 4px 6px，但这个 padding 不写进 textMargins()，
    // 且 SE_LineEditContents 只返回边框内缩（实测 left=1）。取两者较大值可保证浮层永远
    // 落在正文右侧；最坏情况只是多出几像素空隙，不会压住文字。
    QStyleOptionFrame frameOption;
    frameOption.initFrom(input);
    frameOption.rect = input->rect();
    frameOption.lineWidth = input->style()->pixelMetric(QStyle::PM_DefaultFrameWidth, &frameOption, input);
    frameOption.midLineWidth = 0;
    frameOption.state |= QStyle::State_Sunken;
    const QRect styleContent = input->style()->subElementRect(QStyle::SE_LineEditContents,
                                                              &frameOption, input);
    const int leftInset = qMax(RowInputPaddingX,
                              styleContent.isValid() ? styleContent.left() : 0);
    // 判宽同样取保守值（再扣掉两侧边框），宁可提前隐藏也不让浮层压住正文
    const int availableWidth = input->width() - 2 * leftInset - 2;
    // 对齐 python HEAD _update_row_crlf_ghost：文本超出输入框可视宽度时 QLineEdit 会左右滚动,
    // 幽灵浮层会盖在正文上，此时直接隐藏
    if (textWidth + ghostWidth + 8 > availableWidth) {
        row.ghost->hide();
        return;
    }
    const int x = leftInset + textWidth + 5;
    // python 用 (h - lh) / 2 + 1，实测比正文低 1px；这里与正文垂直居中对齐
    const int y = qMax(0, (input->height() - ghostHeight) / 2);
    row.ghost->setGeometry(x, y, ghostWidth, ghostHeight);
    row.ghost->show();
    row.ghost->raise();
}

void ExtCommandPanel::updateAllRowGhosts()
{
    for (RowWidgets &row : m_rows) {
        updateRowCrlfGhost(row);
    }
}

void ExtCommandPanel::buildUi()
{
    // 结构与尺寸严格对齐 python 版 ExtCmdPanel._build_ui
    auto *outerLayout = new QVBoxLayout(this);
    outerLayout->setContentsMargins(0, 0, 0, 0);
    outerLayout->setSpacing(0);

    auto *frame = new QFrame(this);
    frame->setObjectName("extCmdFrame");
    auto *frameLayout = new QVBoxLayout(frame);
    frameLayout->setContentsMargins(0, 2, 8, 2);
    frameLayout->setSpacing(4);

    auto *headerLayout = new QHBoxLayout;
    headerLayout->setSpacing(4);
    m_configCombo = new QComboBox(frame);
    m_configCombo->setObjectName("configCombo");
    m_configCombo->setEditable(true);
    m_configCombo->setInsertPolicy(QComboBox::NoInsert);
    m_configCombo->setFixedHeight(RowHeight);
    headerLayout->addWidget(m_configCombo, 1);

    // 配置文件的 ✕/＋ 与行内同名按钮用同一尺寸和同一顺序（行内是 删除 ✖ 在前、插入 ➕ 在后），
    // 否则同一对图标在两处大小、左右位置都不同
    m_deleteConfigButton = new QPushButton(frame);
    m_deleteConfigButton->setObjectName("emojiButton");
    m_deleteConfigButton->setToolTip(QStringLiteral("删除当前配置文件"));
    m_deleteConfigButton->setFixedSize(RowHeight, RowHeight);
    m_deleteConfigButton->setIcon(QIcon(":/icons/row-delete.png"));
    m_deleteConfigButton->setIconSize(QSize(EmojiIconSide, EmojiIconSide));
    headerLayout->addWidget(m_deleteConfigButton);
    m_addConfigButton = new QPushButton(frame);
    m_addConfigButton->setObjectName("emojiButton");
    m_addConfigButton->setToolTip(QStringLiteral("新建配置文件"));
    m_addConfigButton->setFixedSize(RowHeight, RowHeight);
    // 与行内 ➕/❌ 使用同一套 PNG 图标，避免文本字形＋/✕ 与行内图标风格不一致
    // （python HEAD 里 cfg_add == row_add、cfg_del == row_delete，就是同一个字形）
    m_addConfigButton->setIcon(QIcon(":/icons/row-add.png"));
    m_addConfigButton->setIconSize(QSize(EmojiIconSide, EmojiIconSide));
    headerLayout->addWidget(m_addConfigButton);
    frameLayout->addLayout(headerLayout);

    auto *scrollArea = new QScrollArea(frame);
    m_scrollArea = scrollArea;
    scrollArea->setObjectName("commandScroll");
    scrollArea->setWidgetResizable(true);
    scrollArea->setFrameShape(QFrame::NoFrame);
    // 与原版一致：滚动条不显示
    scrollArea->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *container = new QWidget(scrollArea);
    m_rowsLayout = new QVBoxLayout(container);
    m_rowsLayout->setContentsMargins(0, 0, 0, 0);
    m_rowsLayout->setSpacing(2);
    // 行内 ➕ 已是唯一的添加入口，因此不再有底部 ➕；命令列表恒至少有 1 行（见 loadCommands），
    // 保证空配置下仍能通过行内 ➕ 新增指令
    m_rowsLayout->addStretch();
    scrollArea->setWidget(container);
    frameLayout->addWidget(scrollArea, 1);
    outerLayout->addWidget(frame);

    m_saveTimer = new QTimer(this);
    m_saveTimer->setSingleShot(true);
    m_saveTimer->setInterval(200);
    connect(m_saveTimer, &QTimer::timeout, this, &ExtCommandPanel::saveCommands);
    connect(m_addConfigButton, &QPushButton::clicked, this, &ExtCommandPanel::addConfig);
    connect(m_deleteConfigButton, &QPushButton::clicked, this, &ExtCommandPanel::deleteConfig);
    connect(m_configCombo, &QComboBox::currentIndexChanged, this, &ExtCommandPanel::switchConfig);
    connect(m_configCombo->lineEdit(), &QLineEdit::editingFinished, this, [this]() {
        if (m_currentIndex < 0 || m_currentIndex >= m_configs.size()) {
            return;
        }
        m_configs[m_currentIndex].note = m_configCombo->currentText().trimmed();
        saveIndex();
        refreshConfigCombo();
    });
}

void ExtCommandPanel::loadIndex()
{
    int currentId = 1;
    // 读完必须立刻关闭：下面 saveIndex() 用 QSaveFile 覆盖同一个文件，
    // Windows 上还持有读句柄会让 commit 失败（配置索引于是永远更新不了）
    {
        QFile file(QDir(m_commandDir).filePath("index.json"));
        if (file.open(QIODevice::ReadOnly)) {
            const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
            currentId = root.value("current").toInt(1);
            for (const QJsonValue value : root.value("files").toArray()) {
                const QJsonObject item = value.toObject();
                m_configs.append({item.value("id").toInt(1), item.value("note").toString()});
            }
        }
    }
    if (m_configs.isEmpty()) {
        m_configs.append({1, QString()});
    }
    // 采用「磁盘上有、索引里没有」的 cmd_N.json：用户把旧配置文件直接拷进来时，
    // 只认索引会让这些文件永远不显示（配置名在索引里，命令内容在文件里）。
    {
        QSet<int> knownIds;
        for (const ConfigEntry &entry : std::as_const(m_configs)) {
            knownIds.insert(entry.id);
        }
        QList<int> adopted;
        const QStringList candidates =
            QDir(m_commandDir).entryList({QStringLiteral("cmd_*.json")}, QDir::Files);
        for (const QString &name : candidates) {
            bool ok = false;
            const int id = name.mid(4, name.size() - 9).toInt(&ok);
            if (ok && id > 0 && !knownIds.contains(id)) {
                knownIds.insert(id);
                adopted.append(id);
            }
        }
        std::sort(adopted.begin(), adopted.end());
        for (const int id : std::as_const(adopted)) {
            if (m_configs.size() >= MaxConfigs) {
                break;
            }
            m_configs.append({id, QString()});
        }
    }
    for (int index = 0; index < m_configs.size(); ++index) {
        if (m_configs[index].id == currentId) {
            m_currentIndex = index;
            break;
        }
    }
    refreshConfigCombo();
    loadCommands();
    saveIndex();
}

void ExtCommandPanel::saveIndex() const
{
    if (m_configs.isEmpty()) {
        return;
    }
    QJsonArray files;
    for (const ConfigEntry &entry : m_configs) {
        files.append(QJsonObject{{"id", entry.id}, {"note", entry.note}});
    }
    const QJsonObject root{{"current", m_configs[m_currentIndex].id}, {"files", files}};
    QSaveFile file(QDir(m_commandDir).filePath("index.json"));
    if (file.open(QIODevice::WriteOnly)) {
        file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
        file.commit();
    }
}

void ExtCommandPanel::refreshConfigCombo()
{
    const QSignalBlocker blocker(m_configCombo);
    m_configCombo->clear();
    for (const ConfigEntry &entry : m_configs) {
        m_configCombo->addItem(entry.note.isEmpty()
            ? QStringLiteral("配置文件%1").arg(entry.id)
            : entry.note);
    }
    m_configCombo->setCurrentIndex(m_currentIndex);
    m_addConfigButton->setEnabled(m_configs.size() < MaxConfigs);
}

void ExtCommandPanel::switchConfig(int index)
{
    if (index < 0 || index >= m_configs.size() || index == m_currentIndex) {
        return;
    }
    saveCommands();
    m_currentIndex = index;
    loadCommands();
    saveIndex();
}

void ExtCommandPanel::addConfig()
{
    if (m_configs.size() >= MaxConfigs) {
        return;
    }
    int nextId = 1;
    for (const ConfigEntry &entry : m_configs) {
        nextId = qMax(nextId, entry.id + 1);
    }
    saveCommands();
    m_configs.append({nextId, QString()});
    m_currentIndex = m_configs.size() - 1;
    refreshConfigCombo();
    loadCommands();
    saveIndex();
}

void ExtCommandPanel::deleteConfig()
{
    if (m_configs.size() == 1) {
        QFile::remove(configFilePath(m_configs.first().id));
        m_configs[0] = {1, QString()};
        m_currentIndex = 0;
    } else {
        QFile::remove(configFilePath(m_configs[m_currentIndex].id));
        m_configs.removeAt(m_currentIndex);
        m_currentIndex = qMin(m_currentIndex, m_configs.size() - 1);
    }
    refreshConfigCombo();
    loadCommands();
    saveIndex();
}

void ExtCommandPanel::loadCommands()
{
    for (const RowWidgets &row : std::as_const(m_rows)) {
        row.container->hide();
        row.container->setParent(nullptr);
        row.container->deleteLater();
    }
    m_rows.clear();

    QFile file(configFilePath(m_configs[m_currentIndex].id));
    if (file.open(QIODevice::ReadOnly)) {
        const QJsonArray items = QJsonDocument::fromJson(file.readAll()).array();
        for (const QJsonValue value : items) {
            addRow(value.toObject());
        }
    }
    // 行内 ➕ 是唯一的添加入口，空列表必须保留一行，否则该配置再也无法新增命令
    if (m_rows.isEmpty()) {
        addRow({});
    }
    renumberRows();
    updateAddButtons();
    updateAllRowGhosts();
}

void ExtCommandPanel::saveCommands() const
{
    if (m_configs.isEmpty()) {
        return;
    }
    QJsonArray items;
    for (const RowWidgets &row : m_rows) {
        items.append(QJsonObject{
            {"text", row.input->text()},
            {"hex", row.hex->isChecked()},
            {"crlf", row.crlf->isChecked()},
        });
    }
    QSaveFile file(configFilePath(m_configs[m_currentIndex].id));
    if (file.open(QIODevice::WriteOnly)) {
        file.write(QJsonDocument(items).toJson(QJsonDocument::Indented));
        file.commit();
    }
}

void ExtCommandPanel::scheduleSave()
{
    m_saveTimer->start();
}

void ExtCommandPanel::addRow(const QJsonObject &item, int insertIndex)
{
    // 列顺序与尺寸对齐 python 版 _add_row_widget：
    // 输入框(弹性) | 行号 | HEX 📄 | CRLF 🔚 | 删除 ✖ | 行内插入 ➕
    auto *container = new QWidget(this);
    auto *layout = new QHBoxLayout(container);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(3);

    RowWidgets row;
    row.container = container;
    row.input = new QLineEdit(item.value("text").toString(), container);
    // 对齐 python HEAD：长指令从行首开始显示（否则光标在末尾，输入框会滚到尾部，看不到开头）
    row.input->setCursorPosition(0);
    if (m_displayFont.pointSize() > 0) {
        row.input->setFont(m_displayFont);
    }
    row.input->setClearButtonEnabled(true);
    row.input->setFixedHeight(RowHeight);
    // 输入框尺寸变化时重算行尾幽灵提示（见 eventFilter）
    row.input->installEventFilter(this);
    layout->addWidget(row.input, 1);
    row.send = new QPushButton(QStringLiteral("0"), container);
    row.send->setObjectName("rowSendButton");
    row.send->setFixedSize(RowNumberWidth, RowHeight);
    layout->addWidget(row.send);
    row.hex = new QPushButton(container);
    row.hex->setObjectName("emojiButton");
    row.hex->setCheckable(true);
    row.hex->setFixedSize(RowHeight, RowHeight);
    row.hex->setIcon(QIcon(":/icons/document.png"));
    row.hex->setIconSize(QSize(EmojiIconSide, EmojiIconSide));
    row.hex->setChecked(item.value("hex").toBool(false));
    layout->addWidget(row.hex);
    row.crlf = new QPushButton(container);
    row.crlf->setObjectName("emojiButton");
    row.crlf->setCheckable(true);
    row.crlf->setFixedSize(RowHeight, RowHeight);
    row.crlf->setIcon(QIcon(":/icons/crlf.png"));
    row.crlf->setIconSize(QSize(EmojiIconSide, EmojiIconSide));
    row.crlf->setChecked(item.value("crlf").toBool(true));
    layout->addWidget(row.crlf);
    row.remove = new QPushButton(container);
    row.remove->setObjectName("emojiButton");
    row.remove->setToolTip(QStringLiteral("删除命令行"));
    row.remove->setFixedSize(RowHeight, RowHeight);
    row.remove->setIcon(QIcon(":/icons/row-delete.png"));
    row.remove->setIconSize(QSize(EmojiIconSide, EmojiIconSide));
    layout->addWidget(row.remove);
    // 行内插入 ➕：在本行下方插入一条空命令行
    row.insert = new QPushButton(container);
    row.insert->setObjectName("emojiButton");
    row.insert->setToolTip(QStringLiteral("在下方插入命令行"));
    row.insert->setFixedSize(RowHeight, RowHeight);
    row.insert->setIcon(QIcon(":/icons/row-add.png"));
    row.insert->setIconSize(QSize(EmojiIconSide, EmojiIconSide));
    layout->addWidget(row.insert);

    // 行内幽灵文本：未输入内容时提示行尾会追加的换行符（对齐 python ghost_lbl）
    row.ghost = new QLabel(lineEndingDisplay(), row.input);
    row.ghost->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    syncGhostFont(row);
    row.ghost->hide();

    const int rowIndex = insertIndex < 0 ? m_rows.size() : qBound(0, insertIndex, m_rows.size());
    if (rowIndex < m_rows.size()) {
        m_rowsLayout->insertWidget(m_rowsLayout->indexOf(m_rows[rowIndex].container), container);
    } else {
        // 追加到命令列表末尾：layout 最后一项是 stretch，插在它前面
        m_rowsLayout->insertWidget(qMax(0, m_rowsLayout->count() - 1), container);
    }
    m_rows.insert(rowIndex, row);

    connect(row.input, &QLineEdit::textChanged, this, [this, container]() {
        RowWidgets *target = rowFor(container);
        if (target != nullptr) {
            onRowTextChanged(*target);
        }
    });
    connect(row.hex, &QPushButton::toggled, this, [this, container](bool checked) {
        RowWidgets *target = rowFor(container);
        if (target != nullptr) {
            onRowHexToggled(*target, checked);
        }
    });
    connect(row.crlf, &QPushButton::toggled, this, [this, container](bool) {
        RowWidgets *target = rowFor(container);
        if (target != nullptr) {
            updateRowCrlfTooltip(*target);
            updateRowCrlfGhost(*target);
            scheduleSave();
        }
    });
    connect(row.send, &QPushButton::clicked, this, [this, container]() { sendRow(container); });
    connect(row.insert, &QPushButton::clicked, this, [this, container]() { insertRowBelow(container); });
    connect(row.remove, &QPushButton::clicked, this, [this, container]() { removeRow(container); });

    updateRowHexTooltip(m_rows[rowIndex]);
    updateRowCrlfTooltip(m_rows[rowIndex]);
    QTimer::singleShot(0, this, [this, container]() {
        RowWidgets *target = rowFor(container);
        if (target != nullptr) {
            updateRowCrlfGhost(*target);
        }
    });
}

void ExtCommandPanel::insertRowBelow(QWidget *rowWidget)
{
    if (m_rows.size() >= MaxRows) {
        return;
    }
    int index = -1;
    for (int i = 0; i < m_rows.size(); ++i) {
        if (m_rows[i].container == rowWidget) {
            index = i;
            break;
        }
    }
    if (index < 0) {
        return;
    }
    addRow({}, index + 1);
    renumberRows();
    updateAddButtons();
    scheduleSave();
    if (index + 1 < m_rows.size()) {
        focusRowInput(m_rows[index + 1].container);
    }
}

void ExtCommandPanel::focusRowInput(QWidget *container)
{
    RowWidgets *row = rowFor(container);
    if (row == nullptr) {
        return;
    }
    QLineEdit *input = row->input;
    // 插入后布局尚未更新，延后一帧再聚焦并把新行滚动到可见位置
    QTimer::singleShot(0, this, [this, input]() {
        input->setFocus(Qt::OtherFocusReason);
        if (m_scrollArea != nullptr) {
            m_scrollArea->ensureWidgetVisible(input, 0, 6);
        }
    });
}

void ExtCommandPanel::removeRow(QWidget *rowWidget)
{
    for (int index = 0; index < m_rows.size(); ++index) {
        if (m_rows[index].container == rowWidget) {
            m_rows.removeAt(index);
            rowWidget->deleteLater();
            break;
        }
    }
    // 删掉最后一行时补回一条空行：行内 ➕ 是唯一的添加入口，全空状态无法再添加命令
    if (m_rows.isEmpty()) {
        addRow({});
    }
    renumberRows();
    updateAddButtons();
    updateAllRowGhosts();
    scheduleSave();
}

void ExtCommandPanel::renumberRows()
{
    for (int index = 0; index < m_rows.size(); ++index) {
        m_rows[index].send->setText(QString::number(index + 1));
    }
}

void ExtCommandPanel::updateAddButtons()
{
    const bool canAdd = m_rows.size() < MaxRows;
    for (const RowWidgets &row : std::as_const(m_rows)) {
        row.remove->setEnabled(!m_rows.isEmpty());
        if (row.insert != nullptr) {
            row.insert->setEnabled(canAdd);
        }
    }
}

void ExtCommandPanel::sendRow(QWidget *rowWidget)
{
    // 对齐 python ExtCmdPanel._on_send（含 HEX 归一化、空文本仅发换行符等分支）
    RowWidgets *target = rowFor(rowWidget);
    if (target == nullptr) {
        return;
    }
    RowWidgets &row = *target;
    QString text = row.input->text();
    const QByteArray lineEndingBytes = lineEnding().toLatin1();
    QByteArray data;
    if (row.hex->isChecked()) {
        if (text.trimmed().isEmpty()) {
            data = lineEndingBytes;
        } else {
            const QString cleaned = hexClean(text);
            QString normalized;
            if (!cleaned.isEmpty()) {
                QString padded = cleaned;
                if (padded.size() % 2 != 0) {
                    padded = padded.left(padded.size() - 1) + QLatin1Char('0') + padded.right(1);
                }
                normalized = hexFormatPairs(cleaned);
                data = QByteArray::fromHex(padded.toLatin1());
            }
            if (!normalized.isEmpty() && normalized != text) {
                setRowText(row, normalized);
                updateRowCrlfGhost(row);
                QTimer::singleShot(0, this, [this, rowWidget]() {
                    RowWidgets *refreshed = rowFor(rowWidget);
                    if (refreshed != nullptr) {
                        updateRowCrlfGhost(*refreshed);
                    }
                });
                scheduleSave();
            }
            if (row.crlf->isChecked()) {
                data.append(lineEndingBytes);
            }
        }
    } else if (text.isEmpty()) {
        if (!row.crlf->isChecked()) {
            return;
        }
        data = lineEndingBytes;
    } else {
        if (row.crlf->isChecked()) {
            text.append(lineEnding());
        }
        data = EncodingUtils::encode(text, txEncoding());
    }
    if (!data.isEmpty()) {
        emit sendRequested(data);
    }
}

QString ExtCommandPanel::configFilePath(int id) const
{
    return QDir(m_commandDir).filePath(QStringLiteral("cmd_%1.json").arg(id));
}

bool ExtCommandPanel::eventFilter(QObject *watched, QEvent *event)
{
    // 输入框宽度变化（首次布局、拖动分割条、窗口缩放）后必须重算幽灵提示,
    // 否则会沿用布局前的旧几何，出现提示压住正文、或该显示时不显示的问题.
    if (event->type() == QEvent::Resize) {
        if (auto *edit = qobject_cast<QLineEdit *>(watched)) {
            RowWidgets *row = rowFor(edit->parentWidget());
            if (row != nullptr) {
                updateRowCrlfGhost(*row);
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}