#pragma once

#include "extpanelstore.h"

#include <QElapsedTimer>
#include <QFont>
#include <QPoint>
#include <QPushButton>
#include <QVector>
#include <QWidget>

class AppConfig;
class QComboBox;
class QFrame;
class QHideEvent;
class QLabel;
class QLineEdit;
class QMouseEvent;
class QResizeEvent;
class QScrollArea;
class QShowEvent;
class QTimer;
class QVBoxLayout;
class ExtCommandInput;
class ExtCommandNote;
class ExtCommandPreview;
class ExtHoverPopup;

// 发送/编号按钮：左键发送、右键编辑注释、按住拖动排序（对齐 python DraggableSendButton）。
class ExtSendButton final : public QPushButton
{
    Q_OBJECT

public:
    explicit ExtSendButton(const QString &text, QWidget *parent = nullptr);
    void closeHint();

signals:
    void dragStarted(const QPoint &globalPos);
    void dragMoved(const QPoint &globalPos);
    void dragFinished(const QPoint &globalPos);

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;

private:
    ExtHoverPopup *m_hint = nullptr;
    QPoint m_pressPos;
    bool m_hasPressPos = false;
    bool m_dragging = false;
};

// 使用系统双击判定的按钮：只发 doubleClicked，单击/空格不会触发危险操作
// （对齐 python DoubleClickEmojiButton）。
class ExtDoubleClickButton final : public QPushButton
{
    Q_OBJECT

public:
    explicit ExtDoubleClickButton(const QString &text, QWidget *parent = nullptr);

signals:
    void doubleClicked();

protected:
    void mousePressEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void changeEvent(QEvent *event) override;

private:
    QElapsedTimer m_clock;
    qint64 m_firstPressMs = -1;
};

class ExtCommandPanel final : public QWidget
{
    Q_OBJECT

public:
    explicit ExtCommandPanel(AppConfig *config, QWidget *parent = nullptr);
    ~ExtCommandPanel() override;

    void setDisplayFont(const QFont &font);
    // 换行符配置变化后刷新行内幽灵文本与提示（对齐 python refresh_line_ending_ui）
    void refreshLineEnding();

    // 在切换配置、隐藏面板或关闭窗口前立即提交防抖期间的编辑。
    bool flushPending();
    // 供后续多窗口同步接入：存在未保存的本地编辑时返回 false 且不覆盖。
    bool syncFromDisk();
    // 与上游一致：窗口移动/缩放等场景可暂停落盘，恢复后补写。
    void setPersistencePaused(bool paused);

signals:
    void sendRequested(const QByteArray &data);

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    struct RowWidgets {
        QWidget *container = nullptr;
        ExtCommandInput *input = nullptr;
        QLabel *ghost = nullptr;
        QPushButton *hex = nullptr;
        QPushButton *crlf = nullptr;
        ExtSendButton *send = nullptr;
        QPushButton *insert = nullptr;
        ExtDoubleClickButton *remove = nullptr;
        QLabel *noteNumber = nullptr;
        ExtCommandNote *note = nullptr;
        QFrame *dragOverlay = nullptr;
        QString id;
        bool syncing = false;
    };

    void buildUi();
    void applyPreviewFont();

    // 索引 / 配置切换
    void loadFromDisk();
    void applyIndexModel(const ExtPanel::Store::Index &index, int preferredId, bool keepDraft);
    void refreshConfigCombo(bool keepDraft = false);
    void updateConfigButtons();
    void setLoadingUi(bool loading);
    void enterLoadFailure(const QString &path, ExtPanel::Store::Status status, const QString &detail);
    void finishLoadSuccess();
    void switchConfig(int index);
    void addConfig();
    void deleteConfig();
    bool finishConfigNameEdit(bool interactive);
    void onConfigNameEditingFinished();
    void reloadForStoreChange(const ExtPanel::Store::Index &index, int preferredId);
    void reportStoreFailure(const QString &title, const QString &path, ExtPanel::Store::Status status,
                            const QString &detail, bool interactive);

    // 命令行加载 / 保存 / 合并
    void rebuildRows(const QVector<ExtPanel::RowData> &items);
    void applyRows(const QVector<ExtPanel::RowData> &items);
    bool saveNow(bool interactive);
    void saveCommands();
    void scheduleSave();
    bool flushPendingInternal(bool interactive);
    void syncFromDiskInternal(bool force);
    void relayoutRows();

    // 行控件
    void addRow(const ExtPanel::RowData &item = {}, int insertIndex = -1);
    void insertRowBelow(QWidget *rowWidget);
    void removeRow(QWidget *rowWidget);
    void renumberRows();
    void updateAddButtons();
    void sendRow(QWidget *rowWidget);
    void focusRowInput(QWidget *container);
    QString configFilePath(int id) const;
    static QString configLabel(const ExtPanel::ConfigEntry &entry);

    RowWidgets *rowFor(QWidget *container);
    void setRowText(RowWidgets &row, const QString &text, int cursorPos = 0);
    void setRowData(RowWidgets &row, const ExtPanel::RowData &item, bool reused = false);
    void onRowTextChanged(RowWidgets &row);
    void onRowHexToggled(RowWidgets &row, bool checked);
    void updateRowHexTooltip(RowWidgets &row);
    void updateRowCrlfTooltip(RowWidgets &row);
    void updateRowCrlfGhost(RowWidgets &row);
    void syncGhostFont(RowWidgets &row);
    void updateAllRowGhosts();

    // 行内注释
    void ensureNote(RowWidgets &row);
    void editNote(QWidget *rowWidget);
    void onNoteChanged(RowWidgets &row);
    void updateNoteIndicators(RowWidgets &row);
    void refreshNoteStyles(RowWidgets &row);
    QFont noteFont() const;
    QFont previewFont() const;

    // 拖动排序
    void startRowDrag(QWidget *rowWidget, const QPoint &globalPos);
    void moveRowDrag(const QPoint &globalPos);
    void finishRowDrag(const QPoint &globalPos);
    void clearRowDrag();
    int dragSlotAt(const QPoint &globalPos) const;

    void closeSendHints();
    void clearEditorFocus();
    void nudgeScroll();
    QString lineEnding() const;
    QString lineEndingDisplay() const;
    QString txEncoding() const;

    AppConfig *m_config;
    ExtPanel::Store m_store;
    QVector<ExtPanel::ConfigEntry> m_configs;
    QVector<RowWidgets> m_rows;
    QVector<ExtPanel::RowData> m_snapshot;
    QVector<ExtPanel::RowData> m_fullSnapshot;
    int m_currentIndex = 0;
    bool m_loaded = false;
    bool m_loading = false;
    bool m_loadWarned = false;
    bool m_fullConflict = false;
    bool m_persistencePaused = false;
    bool m_deferredSave = false;
    QWidget *m_dragSourceRow = nullptr;
    int m_dragTargetSlot = -1;

    QComboBox *m_configCombo = nullptr;
    QScrollArea *m_scrollArea = nullptr;
    QWidget *m_rowsContainer = nullptr;
    QVBoxLayout *m_rowsLayout = nullptr;
    QFrame *m_dragLine = nullptr;
    QPushButton *m_addConfigButton = nullptr;
    ExtDoubleClickButton *m_deleteConfigButton = nullptr;
    QTimer *m_saveTimer = nullptr;
    QTimer *m_loadRetryTimer = nullptr;
    QTimer *m_saveRetryTimer = nullptr;
    ExtCommandPreview *m_preview = nullptr;
    QFont m_displayFont;
};
