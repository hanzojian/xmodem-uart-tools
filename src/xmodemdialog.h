#pragma once

#include <QDialog>

class AppConfig;
class QCheckBox;
class QComboBox;
class QLineEdit;
class QProgressBar;
class QPushButton;

class XmodemDialog final : public QDialog
{
    Q_OBJECT

public:
    explicit XmodemDialog(AppConfig *config, QWidget *parent = nullptr);

    QString filePath() const;
    bool parseValues(quint32 *startAddress, quint32 *eraseLength, QString *error) const;
    void setBusy(bool busy);
    void setProgress(int percent, qint64 sent, qint64 total);
    void resetProgress();

protected:
    void closeEvent(QCloseEvent *event) override;

signals:
    void bootRequested();
    void burnRequested(QString filePath, quint32 startAddress, quint32 eraseLength,
                       bool useAicFastBaud, qint32 aicFastBaudRate);
    // 设备已自行进入 XMODEM 接收态时使用：只传文件，不触发 BOOT
    // 设备已自行进入 XMODEM 接收态时使用：只传文件，并按地址发送运行命令
    void transferRequested(QString filePath, quint32 startAddress);
    void flashExportRequested(QString filePath, quint32 startAddress, quint64 byteLength,
                              bool useAicFastBaud, qint32 aicFastBaudRate);
    void stopRequested();

private:
    void browseFirmware();
    void applySuggestedEraseLength(const QString &path);
    void removeSelectedHistory();
    void loadHistory();
    void saveHistory() const;
    void refreshHistory(const QString &selected = {});
    void rememberFirmware(const QString &path);

    AppConfig *m_config;
    QStringList m_recentFiles;
    QLineEdit *m_fileEdit = nullptr;
    QLineEdit *m_addressEdit = nullptr;
    QLineEdit *m_eraseLengthEdit = nullptr;
    QCheckBox *m_aicFastBaudCheck = nullptr;
    QComboBox *m_aicFastBaudCombo = nullptr;
    QComboBox *m_historyCombo = nullptr;
    QProgressBar *m_progress = nullptr;
    QPushButton *m_bootButton = nullptr;
    QPushButton *m_startButton = nullptr;
    QPushButton *m_transferButton = nullptr;
    QPushButton *m_flashButton = nullptr;
    QPushButton *m_stopButton = nullptr;
};
