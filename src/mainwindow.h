#pragma once

#include "appconfig.h"
#include "serialcontroller.h"
#include "sendinputedit.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QMainWindow>
#include <QPair>
#include <QRegularExpression>
#include <QTextEdit>
#include <QTextDocument>
#include <QSize>
#include <QVector>

class ExtCommandPanel;
class AsyncLogWriter;
class DocumentSearch;
class QAction;
class QComboBox;
class QMenu;
class QFile;
class QFrame;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class SendInputEdit;
class QPushButton;
class QScrollBar;
class QSplitter;
class QSpinBox;
class QThreadPool;
class QTimer;
class QVBoxLayout;
class KeywordConfigDialog;
class PythonScriptDialog;
class TerminalView;
class WindowTitleBar;
class XmodemDialog;
class XmodemSession;
class ReceiveTextExporter;
namespace SharedData { class SharedDataWatcher; }

class MainWindow final : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

protected:
    void closeEvent(QCloseEvent *event) override;
    void changeEvent(QEvent *event) override;
    void showEvent(QShowEvent *event) override;
    bool nativeEvent(const QByteArray &eventType, void *message, qintptr *result) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

    void resizeEvent(QResizeEvent *event) override;

private:
    // 对齐 python _is_interactive_widget：命中点在可交互控件上时不走窗口缩放命中
    bool isInteractiveWidget(QWidget *widget) const;
    // 无边框窗口补上 WS_THICKFRAME，让 Windows 提供原生缩放/贴靠
    void enableNativeResizeFrame();
    // 最大化时去掉 1px 外边距（对齐 python _update_main_window_surface）
    void updateMainWindowSurface();
    struct DisplayEntry {
        QString body;
        QByteArray rawData;
        QColor color;
        bool timestamped = true;
        quint64 byteSize = 0;
        // 该行到达时刻（epoch 毫秒）。0 表示没有到达时间信息，渲染时回落到当前时间。
        // 存下来是为了重新解码/切换 HEX/改字号时时间戳不发生漂移。
        qint64 timestampMs = 0;
    };

    // 重建接收视图期间积压的批次，重建完成后按到达顺序补放
    struct PendingReceive {
        QByteArray data;
        QVector<SerialReceiveStamp> stamps;
    };

    void buildUi();
    void setAlwaysOnTop(bool on);
    void applyTheme();
    void applyDisplayFont(int pointSize);

    void updateToggleWidths();
    void restoreSettings();
    // 对齐 python _resolve_startup_normal_size：window_width/height 为 0 时按屏幕比例自适应
    QSize resolveStartupNormalSize() const;
    // 对齐 python _save_window_state：最大化时保存还原态尺寸，避免下次以接近全屏打开
    void saveWindowState();
    void refreshPorts();
    void applyPortScan(const QVector<QPair<QString, QString>> &ports);
    bool portAvailableInCache(const QString &port) const;
    void onSerialOpenFinished(quint64 requestId, bool ok, const QString &message);
    void togglePort();
    void openCurrentPort();
    bool openPort(const QString &portName);
    int currentBaudRate() const;
    bool baudRateValid() const;
    void flashBaudInvalid();
    QString uartHistoryFilePath() const;
    void applyPortHistory(const QString &port);
    void persistPortConfig();
    bool flushPendingPortNote();
    bool refreshUartHistoryFromDisk();
    void onConfigChanged();
    void doReconfigure();
    void flashPortButton();
    void setReconnecting(bool active);
    void refreshPortStatus();
    void updatePortStatusStyle(const QString &currentPort, const QStringList &available);
    void startAutoReconnect(const QString &portName);
    void stopAutoReconnect();
    void onReconnectTick();
    void appendSystemMessage(const QString &text);
    void sendCurrent();
    bool sendBytes(const QByteArray &data);
    // 自动发送间隔（对齐 python SendPanel：解析失败/超范围时闪红并拒绝启动定时器）
    int intervalMs() const;
    void flashIntervalInput();
    QByteArray currentSendBytes(bool *ok) const;
    void consumeReceived(const QByteArray &data, const QVector<SerialReceiveStamp> &stamps);
    void processReceivedBatch(const QByteArray &data, const QVector<SerialReceiveStamp> &stamps);
    void flushPartialReceive();
    void flushTerminalBuffer();
    void appendReceivedLine(const QByteArray &line);
    void appendReceivedLines(const QVector<QByteArray> &lines,
                             const QVector<qint64> &timestamps = {});
    void appendDisplayLine(const QString &body, const QColor &color = {}, bool timestamped = true,
                           const QByteArray &rawData = {}, bool remember = true,
                           qint64 timestampMs = 0);
    void appendDisplayEntries(const QVector<DisplayEntry> &entries, bool remember);
    // 按「行尾到段尾的字节数 × 每字节线路时间」回推该行到达时刻；无时间信息时返回 0。
    // 非 const：同时推进「上一行时间戳」以保证显示时间不回退。
    // cursor 是分段扫描起点，同一批里行尾递增时可以复用，避免逐行从 0 重扫。
    qint64 estimateLineTimestampMs(qsizetype lineEnd, int &cursor);
    // 从行缓冲移除已处理字节，并同步裁剪到达时刻分段
    void removeConsumedReceiveBytes(qsizetype consumed);
    void rebuildReceiveView();
    // 重建分片：每片约 12ms，避免切 HEX/编码时整表重建把界面卡住十几秒
    void processRebuildSlice();
    // 重建完成后分片补放积压数据，避免一次性补几万行造成卡顿
    void processPendingReplay();
    void saveReceiveText();
    void clearSendHistory();
    void resetSendHistoryNavigation();
    bool cycleSendHistory(bool up);
    QJsonObject currentSendHistoryEntry() const;
    void applySendHistoryEntry(const QJsonObject &entry);
    void clearEditorFocus(const QPoint *globalClickPos);
    void toggleAutoSave(bool enabled);
    void startAutoSave();
    void stopAutoSave();
    void writeAutoSaveLine(const QString &line);
    void writeAutoSavePayload(const QByteArray &payload);
    void updateSearch();
    // 新数据到达后的检索刷新：100ms 防抖，先把上一轮匹配清掉避免残留高亮
    void scheduleSearchRefresh();
    // 检索分片步进：由 searchScanTimer（1ms 单次）驱动
    void advanceSearch();
    // 检索与光标行叠加显示；关键字前景色由文档增量高亮器维护
    void applyAllReceiveHighlights();

    void resetSearchNavState();

    void updateSearchCountLabel();

    void jumpSearchMatch(int direction);

    void loadSearchHistory();

    void refreshSearchComboItems();

    bool upsertSearchHistory(const QString &text);

    void scheduleSearchHistorySave();

    bool flushSearchHistorySave();

    bool saveSearchHistory() const;

    void commitSearchHistory();

    void clearSearchHistory();

    void navigateSearchHistory(int direction);

    void onFindShortcut();
    void recordSendHistory();
    void showSendHistory();
    // 删除一条发送历史（按内容匹配），成功则落盘；供历史菜单的逐条删除按钮使用
    bool removeSendHistoryEntry(const QJsonObject &entry);
    void saveSendHistory() const;
    bool confirmCloseEdits();
    bool reloadSearchHistoryFromDisk();
    bool reloadSendHistoryFromDisk();
    void setupSharedDataSync();
    QString currentLineEnding() const;
    void showXmodemDialog();
    void startXmodemBurn(const QString &filePath, quint32 startAddress, quint32 eraseLength,
                         bool useAicFastBaud, qint32 aicFastBaudRate);
    void startXmodemTransfer(const QString &filePath, quint32 startAddress);
    void startFlashRead(const QString &filePath, quint32 startAddress, quint64 byteLength,
                        bool useAicFastBaud, qint32 aicFastBaudRate);
    void startXmodemBoot();
    void stopXmodem();
    void finishXmodem(bool ok, const QString &message);
    void finishFlashRead(bool ok, const QString &message, const QString &filePath);
    void finishBoot(bool ok, const QString &message);
    void appendXmodemLog(const QString &message);
    // 脚本压测：首次打开时惰性创建引擎与对话框（对齐 python _show_script_dialog）
    void openPythonScriptDialog();
    void buildMenus();
    void syncThemeMenuMarker(const QString &mode);
    void syncEncodingMenuMarker(const QString &encoding);
    void syncTxEncodingMenuMarker(const QString &encoding);
    void syncLineEndingMenuMarker(const QString &lineEnding);
    void syncScrollModeMenuMarker(const QString &mode);
    void syncKeepAwakeMenuMarker(bool enabled);
    void onExtCmdToggled(bool visible);

    QPair<int, int> extCmdWidthBounds() const;

    int restoreExtCmdWidth(int minWidth, int maxWidth) const;

    void applySplitterSizes(int panelWidth);

    void saveSplitterRatio();
    void syncExtCmdRangeRatio();

    void onSplitterMoved(int position, int index);

    void clampExtCmdWidth();
    // 对齐 python eventFilter(splitter, Resize)：右侧面板宽度按保存的区间位置重算，
    // 只在目标宽度变化时重新分配，避免每像素重复布局
    void resizeExtCmdToRatio();

    void onFontSize();
    void onBufferSizeSettings();
    void onTsColorSettings();
    void onAutoSaveSettings();
    void onKeywordSettings();
    void onResetDefaults();
    // 串口关闭/恢复默认失败时等待线程结束后继续（对齐 python _finish_lifecycle_transition）
    void finishLifecycleTransition();
    void onAbout();
    void showFirstUseNoticeIfNeeded();
    void setKeepAwake(bool enabled);
    void onScrollModeChanged(const QString &mode);
    void onLineEndingChanged(const QString &lineEnding);
    void applyTimestampStyle();
    void applyKeywordHighlight();
    QString keywordGroupsFilePath() const;
    QJsonArray loadKeywordGroups() const;
    void trimReceiveBuffer();
    QString timestampColor() const;

    QString resolveAutoSaveDir(const QString &pathText) const;
    void updateCounterLabel();
    void scheduleCounterLabelUpdate();
    void updateSendByteCount();
    // 对齐 python receive_panel._on_selection_changed：接收区选中字节数浮层
    void updateReceiveSelectionByteCount();
    void positionReceiveSelectionLabel();
    // 自动发送间隔输入框右侧的「ms」单位（由 IntervalEdit 自绘，见 mainwindow.cpp）
    void updateIntervalUnitLabel();
    void setSendInputText(const QString &text, int cursorPos = -1);
    void onSendHexToggled(bool enabled);
    void onSendTextChanged();
    void syncSendCrlfGhostFont();
    void updateSendCrlfGhost();
    QString formatEchoBody(const QByteArray &data, bool forceHex) const;
    void updateSearchColorButton();
    void pickSearchColor();
    QColor searchHighlightColor() const;
    void updateSearchHighlights();
    void updateCursorLineHighlight();

    AppConfig m_config;
    SerialController m_serial;
    QByteArray m_receiveBuffer;
    // 与 m_receiveBuffer 对应的到达时刻分段，用于把时间戳细化到每一行
    QVector<SerialReceiveStamp> m_receiveBufferStamps;
    // 上一行的时间戳（epoch 毫秒）：保证显示时间不回退（对齐 python _last_rx_ts_ms）
    qint64 m_lastRxTimestampMs = 0;
    // 终端模式按字节缓存 + 30ms 刷新区，避免多字节编码/转义序列被分包切断
    QByteArray m_terminalByteBuf;
    QVector<DisplayEntry> m_displayEntries;
    bool m_rebuildingDisplay = false;
    QVector<DisplayEntry> m_rebuildEntries;
    int m_rebuildIndex = 0;
    int m_rebuildSavedScroll = 0;
    bool m_rebuildPendingRestart = false;
    // 高亮刷新抑制/重入保护：setTextCursor 期间禁止同步重算整篇高亮
    bool m_suppressHighlightRefresh = false;
    bool m_refreshingHighlights = false;
    bool m_highlightRefreshPending = false;
    // 显示层时间戳单调钳制：重建+补放时不允许出现回退
    qint64 m_lastDisplayTimestampMs = 0;
    QVector<PendingReceive> m_pendingReceiveBatches;
    quint64 m_pendingReceiveBytes = 0;
    // 启动时待恢复的上次端口（下拉框刷新出来之后再选中）
    QString m_pendingLastPort;
    bool m_restoredLastPort = false;
    QElapsedTimer m_rebuildClock;
    qint64 m_rebuildMaxSliceMs = 0;
    quint64 m_rxBytes = 0;
    quint64 m_pendingRxDroppedBytes = 0;
    quint64 m_txBytes = 0;
    bool m_rxDropReportScheduled = false;
    bool m_counterUpdateScheduled = false;
    bool m_autoScroll = true;
    bool m_terminalMode = false;
    bool m_lastConnected = false;
    bool m_reconfigInProgress = false;
    bool m_syncingSendText = false;
    bool m_hasPendingConfig = false;
    bool m_reconnectScanning = true;
    int m_reconnectAttempts = 0;
    int m_reconnectScanTicks = 0;
    QString m_reconnectPort;
    bool m_portScanInFlight = false;
    bool m_portScanQueued = false;
    QThreadPool *m_portScanPool = nullptr;
    QVector<QPair<QString, QString>> m_cachedPorts;
    bool m_asyncOpenPending = false;
    quint64 m_asyncOpenRequestId = 0;
    int m_searchIndex = -1;
    DocumentSearch *m_search = nullptr;
    QVector<QPair<int, int>> m_searchMatches;
    QJsonArray m_sendHistory;
    SharedData::SharedDataWatcher *m_sharedWatcher = nullptr;
    SendHistoryNavigator m_sendHistoryNavigator;
    bool m_applyingSendHistory = false;
    ReceiveTextExporter *m_receiveTextExporter = nullptr;
    bool m_saveDialogOpen = false;
    AsyncLogWriter *m_autoLogWriter = nullptr;
    QString m_autoLogPath;
    QString m_lastAutoLogPath;
    XmodemSession *m_xmodemSession = nullptr;
    XmodemDialog *m_xmodemDialog = nullptr;
    KeywordConfigDialog *m_keywordDialog = nullptr;
    PythonScriptDialog *m_pythonScriptDialog = nullptr;
    QString m_pendingPortName;
    QString m_pendingPortNote;
    bool m_hasPendingPortNote = false;
    bool m_confirmingClose = false;

    QComboBox *m_portCombo = nullptr;
    QComboBox *m_baudCombo = nullptr;
    QLineEdit *m_noteEdit = nullptr;
    QComboBox *m_dataBitsCombo = nullptr;
    QComboBox *m_parityCombo = nullptr;
    QComboBox *m_stopBitsCombo = nullptr;
    QLabel *m_portLabel = nullptr;
    QLabel *m_baudLabel = nullptr;
    QLabel *m_noteLabel = nullptr;
    QLabel *m_dataBitsLabel = nullptr;
    QLabel *m_stopBitsLabel = nullptr;
    QLabel *m_parityLabel = nullptr;
    QPushButton *m_openButton = nullptr;
    QPushButton *m_dtrButton = nullptr;
    QPushButton *m_rtsButton = nullptr;
    TerminalView *m_receiveView = nullptr;
    SendInputEdit *m_sendInput = nullptr;
    QLabel *m_sendCrlfGhost = nullptr;
    QComboBox *m_encodingCombo = nullptr;
    QPushButton *m_timestampCheck = nullptr;
    QPushButton *m_receiveHexCheck = nullptr;
    QPushButton *m_sendHexCheck = nullptr;
    QPushButton *m_crlfCheck = nullptr;
    QPushButton *m_echoCheck = nullptr;
    QPushButton *m_reconnectCheck = nullptr;
    QPushButton *m_commandCheck = nullptr;
    QPushButton *m_autoSendCheck = nullptr;
    QPushButton *m_autoSaveButton = nullptr;
    QPushButton *m_saveButton = nullptr;
    QPushButton *m_autoScrollButton = nullptr;
    QPushButton *m_searchButton = nullptr;
    QPushButton *m_terminalButton = nullptr;
    QPushButton *m_xmodemButton = nullptr;
    QPushButton *m_historyButton = nullptr;

    QPushButton *m_clearHistoryButton = nullptr;
    QPushButton *m_searchColorButton = nullptr;
    QPushButton *m_searchCaseButton = nullptr;
    QPushButton *m_searchWordButton = nullptr;
    QPushButton *m_searchRegexButton = nullptr;
    QFrame *m_searchBar = nullptr;
    QLineEdit *m_searchInput = nullptr;

    QComboBox *m_searchCombo = nullptr;

    QStringList m_searchHistory;

    int m_searchHistoryIndex = -1;

    QTimer *m_searchHistorySaveTimer = nullptr;
    QTimer *m_searchRefreshTimer = nullptr;
    QTimer *m_searchScanTimer = nullptr;

    bool m_searchHistoryDirty = false;

    QString m_searchHistoryDraft;
    QString m_searchHistoryNavDraft;
    bool m_searchHistoryNavigating = false;

    bool m_searchNavActivated = false;
    QLabel *m_searchCountLabel = nullptr;
    QSpinBox *m_fontSizeSpin = nullptr;
    QLineEdit *m_intervalEdit = nullptr;
    QPushButton *m_sendButton = nullptr;
    ExtCommandPanel *m_commandPanel = nullptr;
    QSplitter *m_splitter = nullptr;
    // 主窗口外壳：外层 1px 边距 + mainWindowSurface（1px 边框），最大化时边距收成 0
    QVBoxLayout *m_mainRootLayout = nullptr;
    QFrame *m_mainSurface = nullptr;
    // 扩展面板宽度在动态最小/最大宽度区间中的位置（0..1，对齐 python ext_cmd_splitter_range_ratio）
    double m_extCmdRangeRatio = 1.0;
    QLabel *m_connectionLabel = nullptr;
    QLabel *m_logStatusLabel = nullptr;
    QLabel *m_counterLabel = nullptr;
    QLabel *m_txBytesLabel = nullptr;

    QLabel *m_selBytesLabel = nullptr;
    // 接收区右下角的「选中: N Byte」浮层（对齐 python receive_panel._sel_label）
    QLabel *m_receiveSelLabel = nullptr;
    WindowTitleBar *m_titleBar = nullptr;
    QTimer *m_portRefreshTimer = nullptr;
    QTimer *m_partialReceiveTimer = nullptr;
    QTimer *m_terminalFlushTimer = nullptr;
    QTimer *m_autoSendTimer = nullptr;
    QTimer *m_reconnectTimer = nullptr;
    QMenu *m_themeMenu = nullptr;
    QAction *m_darkAction = nullptr;
    QAction *m_lightAction = nullptr;
    QAction *m_utf8Action = nullptr;
    QAction *m_gbkAction = nullptr;
    QAction *m_txUtf8Action = nullptr;
    QAction *m_txGbkAction = nullptr;
    QAction *m_leCrlfAction = nullptr;
    QAction *m_leCrAction = nullptr;
    QAction *m_leLfAction = nullptr;
    QAction *m_scrollManualAction = nullptr;
    QAction *m_scrollSemiAction = nullptr;
    QAction *m_keepAwakeOffAction = nullptr;
    QAction *m_keepAwakeOnAction = nullptr;
    quint64 m_receiveTotalBytes = 0;
    bool m_keepAwake = false;
    QSize m_sizeBeforeMove;
    bool m_inMoveLoop = false;

    bool m_skipSaveOnClose = false;
    // 析构期间停止检索调度，避免在控件销毁过程中重入检索刷新
    bool m_shuttingDown = false;
    // 恢复默认设置：先停串口/日志再删目录并重启（对齐 python _restart_after_reset）
    bool m_closing = false;
    bool m_restartAfterReset = false;
    bool m_pendingClose = false;
    QTimer *m_lifecycleTimer = nullptr;

    QTimer *m_reconfigTimer = nullptr;
    QTimer *m_noteSaveTimer = nullptr;

    QTimer *m_splitterSaveTimer = nullptr;
};
