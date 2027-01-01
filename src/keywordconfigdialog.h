#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QVector>

#include <functional>

#include "themeddialog.h"
#include "keywordstore.h"

class QPlainTextEdit;
class QPushButton;
class QScrollArea;
class QTimer;
class QVBoxLayout;
class QWidget;

// 对齐 python config/defaults.py 的 RX_COLOR_DEFAULT_COLORS：默认色板按组序号循环
QString rxColorDefaultColor(int index);

// 对齐 python gui/keyword_config_dialog.py 的 KeywordEditorDialog：
// 固定 720×520 的独立多行工作窗（行号装订线 + 当前行高亮，每行一个关键词）。
// 「应用」只把完整文本回填到对应组；「取消」、关闭按钮和 Esc 均丢弃子窗口的修改。
class KeywordEditorDialog final : public ThemedDialog
{
    Q_OBJECT

public:
    explicit KeywordEditorDialog(QWidget *parent = nullptr, int groupNumber = 1,
                                 const QString &text = QString());

    QString text() const;

private:
    QPlainTextEdit *m_edit = nullptr;
};

// 对齐 python KeywordConfigDialog：默认 3 组、支持 1～10 组。
// 每组「颜色 + Aa + W + ✅ + ✖」、关键词框（行号装订线）+ 展开/清除；
// 末尾居中的 ➕ 新增组。新增、删除、选色和文本编辑都只是草稿，
// 只有底部「应用」才保存并刷新接收区高亮。保存函数由调用方注入：
// 锁内比较磁盘最新版本，冲突时询问是否覆盖，短暂占用时自动重试。
class KeywordConfigDialog final : public ThemedDialog
{
    Q_OBJECT

public:
    static constexpr int MaxGroups = 10;
    static constexpr int DefaultGroups = 3;

    using SaveFunction = std::function<KeywordSaveResult(const QJsonArray &draft,
                                                          const QJsonArray &expected)>;

    explicit KeywordConfigDialog(QWidget *parent = nullptr,
                                 const QJsonArray &groups = QJsonArray(),
                                 SaveFunction save = SaveFunction());

    // 按分组顺序返回草稿，字段与 color-text/color_text.json 一致
    QJsonArray groups() const;
    // 其他窗口已保存新配置时，用于刷新尚未改动的编辑窗；正在编辑的草稿保持不变。
    void refreshSavedGroups(const QJsonArray &groups);
    void accept() override;

private:
    class GroupBox;

    void loadGroups(const QJsonArray &groups);
    void appendGroup(const QJsonObject &group);
    void removeGroup(GroupBox *group);
    void updateButtons();
    void ensureAddVisible();
    void onApplyClicked();
    void trySave();
    void finishSave();

    QVector<GroupBox *> m_groups;
    QScrollArea *m_scroll = nullptr;
    QVBoxLayout *m_groupLayout = nullptr;
    QPushButton *m_addButton = nullptr;
    QPushButton *m_applyButton = nullptr;
    QTimer *m_saveRetry = nullptr;
    SaveFunction m_save;
    QJsonArray m_original;
    QJsonArray m_baselineDisplay;
    QJsonArray m_draft;
    QJsonArray m_expected;
    int m_saveRetriesLeft = 0;
    bool m_hasDraft = false;
};
