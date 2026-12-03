#pragma once

#include <QDialog>
#include <QPoint>

class QEvent;
class QLabel;
class QVBoxLayout;

// 对齐 python gui/themed_dialog.py：无边框 + 36px 自定义标题栏 + 红色圆形关闭按钮，
// 内容区边距 16、间距 8；标题栏可拖动窗口。所有设置类弹窗都基于它。
class ThemedDialog : public QDialog
{
    Q_OBJECT

public:
    explicit ThemedDialog(QWidget *parent = nullptr, const QString &title = QString());

    void setDialogTitle(const QString &title);
    QVBoxLayout *contentLayout() const { return m_contentLayout; }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    QWidget *m_titleBar = nullptr;
    QLabel *m_titleLabel = nullptr;
    QVBoxLayout *m_contentLayout = nullptr;
    QPoint m_dragOffset;
    bool m_dragging = false;
};
