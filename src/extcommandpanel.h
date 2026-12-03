#pragma once

#include <QFont>
#include <QJsonObject>
#include <QVector>
#include <QWidget>

class AppConfig;
class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QScrollArea;
class QTimer;
class QVBoxLayout;

class ExtCommandPanel final : public QWidget
{
    Q_OBJECT

public:
    explicit ExtCommandPanel(AppConfig *config, QWidget *parent = nullptr);
    void setDisplayFont(const QFont &font);
    // 换行符配置变化后刷新行内幽灵文本与提示（对齐 python refresh_line_ending_ui）
    void refreshLineEnding();

signals:
    void sendRequested(const QByteArray &data);

protected:
    void showEvent(QShowEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    struct ConfigEntry {
        int id = 1;
        QString note;
    };

    struct RowWidgets {
        QWidget *container = nullptr;
        QLineEdit *input = nullptr;
        QLabel *ghost = nullptr;
        QPushButton *hex = nullptr;
        QPushButton *crlf = nullptr;
        QPushButton *send = nullptr;
        QPushButton *insert = nullptr;
        QPushButton *remove = nullptr;
        bool syncing = false;
    };

    void buildUi();
    void loadIndex();
    void saveIndex() const;
    void refreshConfigCombo();
    void switchConfig(int index);
    void addConfig();
    void deleteConfig();
    void loadCommands();
    void saveCommands() const;
    void scheduleSave();
    void addRow(const QJsonObject &item = {}, int insertIndex = -1);
    void insertRowBelow(QWidget *rowWidget);
    void removeRow(QWidget *rowWidget);
    void renumberRows();
    void updateAddButtons();
    void sendRow(QWidget *rowWidget);
    void focusRowInput(QWidget *container);
    QString configFilePath(int id) const;

    RowWidgets *rowFor(QWidget *container);
    void setRowText(RowWidgets &row, const QString &text, int cursorPos = -1);
    void onRowTextChanged(RowWidgets &row);
    void onRowHexToggled(RowWidgets &row, bool checked);
    void updateRowHexTooltip(RowWidgets &row);
    void updateRowCrlfTooltip(RowWidgets &row);
    void updateRowCrlfGhost(RowWidgets &row);
    void syncGhostFont(RowWidgets &row);
    void updateAllRowGhosts();
    QString lineEnding() const;
    QString lineEndingDisplay() const;
    QString txEncoding() const;

    AppConfig *m_config;
    QString m_commandDir;
    QVector<ConfigEntry> m_configs;
    QVector<RowWidgets> m_rows;
    int m_currentIndex = 0;
    QComboBox *m_configCombo = nullptr;
    QScrollArea *m_scrollArea = nullptr;
    QVBoxLayout *m_rowsLayout = nullptr;
    QPushButton *m_addConfigButton = nullptr;
    QPushButton *m_deleteConfigButton = nullptr;
    QTimer *m_saveTimer = nullptr;
    QFont m_displayFont;
};