#pragma once

#include <QHash>
#include <QPoint>
#include <QWidget>

class QLabel;
class QMenu;
class QToolButton;
class QPushButton;

class WindowTitleBar final : public QWidget
{
    Q_OBJECT

public:
    explicit WindowTitleBar(QWidget *window, const QString &title, bool compactDialog = false);
    void setPinned(bool pinned);
    // 与原版 TitleBar.add_menu_button 等价：菜单常驻挂在按钮上，由 Qt 负责弹出定位
    void setMenuForButton(const QString &name, QMenu *menu);
    // 窗口状态被外部改变（拖到屏幕顶端自动最大化）后同步最大化按钮外观
    void syncMaximizeState();

signals:
    void pinTopChanged(bool pinned);
    void settingsRequested(const QPoint &globalPosition);
    void scriptRequested();
    void menuRequested(const QString &name, const QPoint &globalPosition);

protected:
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;

private:
    void toggleMaximized();

    QWidget *m_window;
    bool m_compactDialog = false;
    // 最大化时按住标题栏：等移动超过阈值才判定为「拖出还原」，单击仍保持最大化
    bool m_dragPending = false;
    QPoint m_pressPos;
    double m_pressRatioX = 0.5;
    int m_pressOffsetY = 0;
    QPushButton *m_pinButton = nullptr;
    QPushButton *m_maximizeButton = nullptr;
    QHash<QString, QToolButton *> m_menuButtons;
};