#include "keywordconfigdialog.h"
#include "sendinputedit.h"

#include <QApplication>
#include <QColorDialog>
#include <QDialog>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QIcon>
#include <QJsonValue>
#include <QLabel>
#include <QLayout>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSizePolicy>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <utility>

namespace {

// 对齐 python config/layout.py 的关键字配置相关常量
constexpr int DialogWidth = 640;
constexpr int DialogHeight = 560;
constexpr int EditorWidth = 720;
constexpr int EditorHeight = 520;
constexpr int SwatchSize = 28;
constexpr int ColorRowSpacing = 10;
constexpr int ClearButtonSize = 56;
constexpr int DeleteButtonSize = 32;
constexpr int SmallEmojiSize = 28;
constexpr int TextLines = 3;
constexpr int GroupMargin = 10;
constexpr int GroupSpacing = 4;
constexpr int TextEditMaxDigits = 3;

// 对齐 python EmojiButton：圆角透明底 + PNG 图标，勾选态绿色覆盖
void styleEmojiButton(QPushButton *button, const QString &iconPath, int side)
{
    button->setObjectName(QStringLiteral("emojiButton"));
    button->setFixedSize(side, side);
    button->setCursor(Qt::PointingHandCursor);
    button->setIcon(QIcon(iconPath));
    button->setIconSize(QSize(qMax(12, side - 8), qMax(12, side - 8)));
    button->setAutoDefault(false);
}

// 关键词输入区：圆角底 + 行号装订线，高度 = 行距 × 3
QWidget *createKeywordInput(QWidget *parent, QPlainTextEdit **edit, const QString &text)
{
    auto *wrap = new QWidget(parent);
    wrap->setObjectName(QStringLiteral("keywordInputWrap"));
    auto *row = new QHBoxLayout(wrap);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(0);
    auto *keywords = new SendInputEdit(wrap);
    keywords->setObjectName(QStringLiteral("keywordInput"));
    keywords->setFrameShape(QFrame::NoFrame);
    keywords->document()->setDocumentMargin(0);
    keywords->setPlaceholderText(QStringLiteral("每行一个关键词"));
    keywords->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    keywords->setPlainText(text);
    row->addWidget(new SendLineGutter(keywords, wrap, TextEditMaxDigits,
                                      QStringLiteral("keywordLineNumberGutter")));
    row->addWidget(keywords, 1);
    keywords->ensurePolished();
    wrap->setFixedHeight(keywords->fontMetrics().lineSpacing() * TextLines);
    *edit = keywords;
    return wrap;
}

} // namespace

namespace {
// 与 mainwindow.cpp 的 createDialogButtonRow 一致：底部统一为 取消 / 应用。
// 关键字配置是独立源文件，不能依赖 mainwindow 的匿名命名空间，故在此复制一份。
QHBoxLayout *dialogButtonRow(QDialog *dialog)
{
    auto *row = new QHBoxLayout;
    row->addStretch();
    auto *cancelButton = new QPushButton(QStringLiteral("取消"), dialog);
    QObject::connect(cancelButton, &QPushButton::clicked, dialog, &QDialog::reject);
    row->addWidget(cancelButton);
    auto *applyButton = new QPushButton(QStringLiteral("应用"), dialog);
    QObject::connect(applyButton, &QPushButton::clicked, dialog, &QDialog::accept);
    row->addWidget(applyButton);
    return row;
}
} // namespace

QString rxColorDefaultColor(int index)
{
    static const QStringList colors{
        QStringLiteral("#FF0000"), QStringLiteral("#00FF00"), QStringLiteral("#0000FF"),
        QStringLiteral("#FF9900"), QStringLiteral("#00CCCC"), QStringLiteral("#CC66FF"),
        QStringLiteral("#FF66AA"), QStringLiteral("#CCCC00"), QStringLiteral("#66AAFF"),
        QStringLiteral("#A07050"),
    };
    if (colors.isEmpty()) {
        return QStringLiteral("#FF0000");
    }
    return colors.at(((index % colors.size()) + colors.size()) % colors.size());
}

KeywordEditorDialog::KeywordEditorDialog(QWidget *parent, int groupNumber, const QString &text)
    : ThemedDialog(parent, QStringLiteral("关键词编辑 - 组 %1").arg(groupNumber))
{
    setFixedSize(EditorWidth, EditorHeight);
    QPlainTextEdit *edit = nullptr;
    contentLayout()->addWidget(createKeywordInput(this, &edit, text), 1);
    m_edit = edit;
    contentLayout()->addLayout(dialogButtonRow(this));
    if (m_edit != nullptr) {
        m_edit->setFocus();
    }
}

QString KeywordEditorDialog::text() const
{
    return m_edit != nullptr ? m_edit->toPlainText() : QString();
}

class KeywordConfigDialog::GroupBox final : public QGroupBox
{
public:
    GroupBox(const QJsonObject &group, KeywordConfigDialog *dialog)
        : QGroupBox(dialog), m_dialog(dialog)
    {
        m_color = group.value(QStringLiteral("color")).toString();
        if (!QColor(m_color).isValid()) {
            m_color = rxColorDefaultColor(int(dialog->m_groups.size()));
        }
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(GroupMargin, GroupMargin, GroupMargin, GroupMargin);
        root->setSpacing(GroupSpacing);

        auto *colorRow = new QHBoxLayout;
        m_swatch = new QPushButton(this);
        m_swatch->setFixedSize(SwatchSize, SwatchSize);
        m_swatch->setCursor(Qt::PointingHandCursor);
        m_swatch->setToolTip(QStringLiteral("点击选择颜色"));
        colorRow->addWidget(m_swatch);
        m_colorLabel = new QLabel(this);
        colorRow->addWidget(m_colorLabel);
        colorRow->addSpacing(ColorRowSpacing);
        refreshColor();

        m_caseButton = new QPushButton(this);
        styleEmojiButton(m_caseButton, QStringLiteral(":/icons/search-case.png"), SmallEmojiSize);
        m_caseButton->setCheckable(true);
        m_caseButton->setChecked(group.value(QStringLiteral("case_sensitive")).toBool(false));
        m_caseButton->setToolTip(QStringLiteral("区分大小写"));
        colorRow->addWidget(m_caseButton);

        m_wordButton = new QPushButton(this);
        styleEmojiButton(m_wordButton, QStringLiteral(":/icons/search-word.png"), SmallEmojiSize);
        m_wordButton->setCheckable(true);
        m_wordButton->setChecked(group.value(QStringLiteral("whole_word")).toBool(false));
        m_wordButton->setToolTip(QStringLiteral("全字匹配"));
        colorRow->addWidget(m_wordButton);

        m_enabledButton = new QPushButton(this);
        styleEmojiButton(m_enabledButton, QStringLiteral(":/icons/highlight-enabled.png"),
                         SmallEmojiSize);
        m_enabledButton->setCheckable(true);
        // 旧配置没有 enabled 字段时按「有关键词即启用」推断（对齐 python）
        const bool defaultEnabled = !group.value(QStringLiteral("texts")).toArray().isEmpty();
        m_enabledButton->setChecked(group.contains(QStringLiteral("enabled"))
                                        ? group.value(QStringLiteral("enabled")).toBool()
                                        : defaultEnabled);
        m_enabledButton->setToolTip(QStringLiteral("启用关键词变色"));
        colorRow->addWidget(m_enabledButton);

        m_deleteButton = new QPushButton(this);
        styleEmojiButton(m_deleteButton, QStringLiteral(":/icons/row-delete.png"),
                         DeleteButtonSize);
        m_deleteButton->setToolTip(QStringLiteral("删除关键词组"));
        colorRow->addWidget(m_deleteButton);
        colorRow->addStretch();
        root->addLayout(colorRow);

        auto *inputRow = new QHBoxLayout;
        QStringList texts;
        for (const QJsonValue &value : group.value(QStringLiteral("texts")).toArray()) {
            texts.append(value.toString());
        }
        QPlainTextEdit *edit = nullptr;
        inputRow->addWidget(createKeywordInput(this, &edit, texts.join(QLatin1Char('\n'))), 1);
        m_edit = edit;
        m_expandButton = new QPushButton(QStringLiteral("展开"), this);
        m_expandButton->setFixedSize(ClearButtonSize, ClearButtonSize);
        m_expandButton->setAutoDefault(false);
        inputRow->addWidget(m_expandButton, 0, Qt::AlignTop);
        m_clearButton = new QPushButton(QStringLiteral("清除"), this);
        m_clearButton->setFixedSize(ClearButtonSize, ClearButtonSize);
        m_clearButton->setAutoDefault(false);
        inputRow->addWidget(m_clearButton, 0, Qt::AlignTop);
        root->addLayout(inputRow);

        // Enter 在编辑区用于换行，其他操作必须显式点击按钮
        for (QPushButton *button : findChildren<QPushButton *>()) {
            button->setAutoDefault(false);
        }

        connect(m_swatch, &QPushButton::clicked, this, &GroupBox::pickColor);
        connect(m_deleteButton, &QPushButton::clicked, this,
                [this]() { m_dialog->removeGroup(this); });
        connect(m_expandButton, &QPushButton::clicked, this, &GroupBox::expand);
        connect(m_clearButton, &QPushButton::clicked, this, [this]() {
            if (m_edit != nullptr) {
                m_edit->clear();
            }
        });
    }

    void setNumber(int number)
    {
        m_number = number;
        setTitle(QStringLiteral("组 %1").arg(number));
        if (m_edit != nullptr) {
            m_edit->setAccessibleName(QStringLiteral("组 %1 关键词").arg(number));
        }
        m_deleteButton->setAccessibleName(QStringLiteral("删除组 %1").arg(number));
    }

    void setDeleteEnabled(bool enabled)
    {
        m_deleteButton->setEnabled(enabled);
        m_deleteButton->setToolTip(enabled ? QStringLiteral("删除关键词组")
                                           : QStringLiteral("至少保留 1 组"));
    }

    QJsonObject group() const
    {
        QJsonArray texts;
        if (m_edit != nullptr) {
            for (const QString &line : m_edit->toPlainText().split(QLatin1Char('\n'))) {
                const QString trimmed = line.trimmed();
                if (!trimmed.isEmpty()) {
                    texts.append(trimmed);
                }
            }
        }
        QJsonObject result;
        result.insert(QStringLiteral("color"), m_color);
        result.insert(QStringLiteral("texts"), texts);
        result.insert(QStringLiteral("case_sensitive"), m_caseButton->isChecked());
        result.insert(QStringLiteral("whole_word"), m_wordButton->isChecked());
        result.insert(QStringLiteral("enabled"), m_enabledButton->isChecked());
        return result;
    }

    void focusEdit()
    {
        if (m_edit != nullptr) {
            m_edit->setFocus();
        }
    }

private:
    void refreshColor()
    {
        const QString color = m_color.isEmpty() ? QStringLiteral("transparent") : m_color;
        m_swatch->setStyleSheet(
            QStringLiteral("QPushButton { background-color:%1; border:1px solid #888;"
                           " border-radius:4px; }"
                           "QPushButton:hover { border:2px solid #c8c8c8; }")
                .arg(color));
        m_colorLabel->setText(m_color.isEmpty() ? QStringLiteral("未选择") : m_color);
    }

    void pickColor()
    {
        const QColor picked = QColorDialog::getColor(QColor(m_color), m_dialog,
                                                     QStringLiteral("选择颜色"));
        if (!picked.isValid()) {
            return;
        }
        m_color = picked.name().toUpper();
        refreshColor();
    }

    void expand()
    {
        KeywordEditorDialog dialog(m_dialog, m_number,
                                   m_edit != nullptr ? m_edit->toPlainText() : QString());
        if (dialog.exec() == QDialog::Accepted && m_edit != nullptr) {
            m_edit->setPlainText(dialog.text());
        }
    }

    KeywordConfigDialog *m_dialog = nullptr;
    QString m_color;
    int m_number = 1;
    QPushButton *m_swatch = nullptr;
    QLabel *m_colorLabel = nullptr;
    QPushButton *m_caseButton = nullptr;
    QPushButton *m_wordButton = nullptr;
    QPushButton *m_enabledButton = nullptr;
    QPushButton *m_deleteButton = nullptr;
    QPushButton *m_expandButton = nullptr;
    QPushButton *m_clearButton = nullptr;
    QPlainTextEdit *m_edit = nullptr;
};

KeywordConfigDialog::KeywordConfigDialog(QWidget *parent, const QJsonArray &groups,
                                         SaveFunction save)
    : ThemedDialog(parent, QStringLiteral("关键字配置"))
    , m_save(std::move(save))
{
    setFixedSize(DialogWidth, DialogHeight);
    m_scroll = new QScrollArea(this);
    m_scroll->setWidgetResizable(true);
    m_scroll->setFrameShape(QFrame::NoFrame);
    m_scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_scroll->setStyleSheet(QStringLiteral(
        "QScrollArea { border: none; background: transparent; }"));
    auto *container = new QWidget;
    m_groupLayout = new QVBoxLayout(container);
    m_groupLayout->setSizeConstraint(QLayout::SetMinimumSize);
    m_groupLayout->setContentsMargins(0, 0, 0, 0);
    m_addButton = new QPushButton(container);
    styleEmojiButton(m_addButton, QStringLiteral(":/icons/row-add.png"), 38);
    m_addButton->setAccessibleName(QStringLiteral("新增关键词组"));
    m_groupLayout->addWidget(m_addButton, 0, Qt::AlignHCenter);
    m_groupLayout->addStretch();
    m_scroll->setWidget(container);
    contentLayout()->addWidget(m_scroll, 1);

    auto *row = new QHBoxLayout;
    row->addStretch();
    auto *cancelButton = new QPushButton(QStringLiteral("取消"), this);
    cancelButton->setAutoDefault(false);
    connect(cancelButton, &QPushButton::clicked, this, &QDialog::reject);
    row->addWidget(cancelButton);
    m_applyButton = new QPushButton(QStringLiteral("应用"), this);
    m_applyButton->setAutoDefault(false);
    connect(m_applyButton, &QPushButton::clicked, this, &KeywordConfigDialog::accept);
    row->addWidget(m_applyButton);
    contentLayout()->addLayout(row);

    m_saveRetry = new QTimer(this);
    m_saveRetry->setSingleShot(true);
    m_saveRetry->setInterval(50);
    connect(m_saveRetry, &QTimer::timeout, this, &KeywordConfigDialog::trySave);

    loadGroups(groups);
    // m_original 保留磁盘上的原始基线用于冲突判断；m_baselineDisplay 记录界面规范化后的
    // 显示内容用于判断用户是否改动。旧配置可能缺少某些字段，或文件尚不存在时显示默认 3 组。
    m_original = groups;
    m_baselineDisplay = this->groups();
    connect(m_addButton, &QPushButton::clicked, this, [this]() {
        if (m_groups.size() >= MaxGroups) {
            return;
        }
        QJsonObject group;
        group.insert(QStringLiteral("color"), rxColorDefaultColor(int(m_groups.size())));
        group.insert(QStringLiteral("texts"), QJsonArray());
        group.insert(QStringLiteral("case_sensitive"), false);
        group.insert(QStringLiteral("whole_word"), false);
        // 新增组默认禁用（对齐 python：默认不启用，需用户显式勾选 ✅）
        group.insert(QStringLiteral("enabled"), false);
        appendGroup(group);
        updateButtons();
        m_groups.last()->focusEdit();
        QTimer::singleShot(0, this, &KeywordConfigDialog::ensureAddVisible);
    });
    updateButtons();
}

void KeywordConfigDialog::loadGroups(const QJsonArray &groups)
{
    for (GroupBox *group : m_groups) {
        if (group == nullptr) {
            continue;
        }
        m_groupLayout->removeWidget(group);
        group->hide();
        group->deleteLater();
    }
    m_groups.clear();
    for (const QJsonValue &value : groups) {
        if (value.isObject()) {
            appendGroup(value.toObject());
        }
    }
    if (m_groups.isEmpty()) {
        for (int index = 0; index < DefaultGroups; ++index) {
            QJsonObject group;
            group.insert(QStringLiteral("color"), rxColorDefaultColor(index));
            group.insert(QStringLiteral("texts"), QJsonArray());
            group.insert(QStringLiteral("case_sensitive"), false);
            group.insert(QStringLiteral("whole_word"), false);
            group.insert(QStringLiteral("enabled"), false);
            appendGroup(group);
        }
    }
    updateButtons();
}

void KeywordConfigDialog::accept()
{
    if (m_hasDraft) {
        return;
    }
    const QJsonArray next = groups();
    if (!m_save || next == m_baselineDisplay) {
        m_original = next;
        m_baselineDisplay = next;
        QDialog::accept();
        return;
    }
    m_draft = next;
    m_expected = m_original;
    m_saveRetriesLeft = 5;
    m_hasDraft = true;
    if (m_scroll != nullptr) {
        m_scroll->setEnabled(false);
    }
    if (m_applyButton != nullptr) {
        m_applyButton->setEnabled(false);
    }
    trySave();
}

void KeywordConfigDialog::trySave()
{
    if (!m_hasDraft || !m_save) {
        return;
    }
    const KeywordSaveResult result = m_save(m_draft, m_expected);
    if (result.status == KeywordSaveResult::Status::Saved) {
        m_original = m_draft;
        m_baselineDisplay = m_draft;
        finishSave();
        QDialog::accept();
        return;
    }
    if (result.status == KeywordSaveResult::Status::Conflict) {
        // 只授权覆盖提问时看到的最新版本；确认期间若再次更新会重新触发冲突提示。
        m_expected = result.latest;
        QMessageBox box(this);
        box.setIcon(QMessageBox::Question);
        box.setWindowTitle(QStringLiteral("关键字配置已更新"));
        box.setText(QStringLiteral("其他窗口已修改关键字配置。要用当前草稿覆盖最新的全部分组吗？"));
        QPushButton *overwrite = box.addButton(QStringLiteral("覆盖"), QMessageBox::AcceptRole);
        QPushButton *cancel = box.addButton(QStringLiteral("取消"), QMessageBox::RejectRole);
        box.setDefaultButton(cancel);
        box.setEscapeButton(cancel);
        box.exec();
        if (box.clickedButton() != overwrite || !m_hasDraft) {
            finishSave();
            return;
        }
        trySave();
        return;
    }
    if (result.status == KeywordSaveResult::Status::Busy && m_saveRetriesLeft > 0) {
        --m_saveRetriesLeft;
        m_saveRetry->start();
        return;
    }
    finishSave();
    QMessageBox::warning(this, QStringLiteral("关键字配置保存失败"),
                         result.error.isEmpty()
                             ? QStringLiteral("无法保存关键字配置，请检查目录权限或文件占用")
                             : result.error);
}

void KeywordConfigDialog::finishSave()
{
    if (m_saveRetry != nullptr) {
        m_saveRetry->stop();
    }
    m_hasDraft = false;
    m_draft = QJsonArray();
    if (m_scroll != nullptr) {
        m_scroll->setEnabled(true);
    }
    if (m_applyButton != nullptr) {
        m_applyButton->setEnabled(true);
    }
    updateButtons();
}

void KeywordConfigDialog::refreshSavedGroups(const QJsonArray &groups)
{
    // 只刷新没有本地修改的编辑窗；子编辑器或选色器打开时不重建控件。
    if (m_hasDraft || !isVisible() || QApplication::activeModalWidget() != this) {
        return;
    }
    if (this->groups() != m_baselineDisplay) {
        return;
    }
    loadGroups(groups);
    m_original = groups;
    m_baselineDisplay = this->groups();
}

void KeywordConfigDialog::appendGroup(const QJsonObject &group)
{
    // GroupBox 依赖 m_groups.size() 决定默认颜色，先占位再构造
    m_groups.append(nullptr);
    auto *box = new GroupBox(group, this);
    m_groups.last() = box;
    m_groupLayout->insertWidget(m_groupLayout->indexOf(m_addButton), box);
}

void KeywordConfigDialog::removeGroup(GroupBox *group)
{
    if (m_groups.size() <= 1 || !m_groups.contains(group)) {
        return;
    }
    m_groups.removeAll(group);
    m_groupLayout->removeWidget(group);
    group->hide();
    group->deleteLater();
    updateButtons();
}

void KeywordConfigDialog::updateButtons()
{
    const int count = int(m_groups.size());
    m_addButton->setEnabled(count < MaxGroups);
    m_addButton->setToolTip(count < MaxGroups
                                ? QStringLiteral("新增关键词组（%1/%2）").arg(count).arg(MaxGroups)
                                : QStringLiteral("最多 %1 组").arg(MaxGroups));
    m_applyButton->setEnabled(count <= MaxGroups);
    m_applyButton->setToolTip(count <= MaxGroups
                                  ? QString()
                                  : QStringLiteral("请先删除至 %1 组以内").arg(MaxGroups));
    for (int index = 0; index < count; ++index) {
        GroupBox *box = m_groups.at(index);
        if (box == nullptr) {
            continue;
        }
        // 删除后其余组按原顺序重新编号
        box->setNumber(index + 1);
        box->setDeleteEnabled(count > 1);
    }
}

void KeywordConfigDialog::ensureAddVisible()
{
    if (m_scroll != nullptr && m_addButton != nullptr) {
        m_scroll->ensureWidgetVisible(m_addButton, 0, 6);
    }
}

QJsonArray KeywordConfigDialog::groups() const
{
    QJsonArray result;
    for (GroupBox *box : m_groups) {
        if (box != nullptr) {
            result.append(box->group());
        }
    }
    return result;
}
