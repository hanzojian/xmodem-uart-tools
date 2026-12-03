#include "themeddialog.h"

#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QVBoxLayout>

namespace {

// 对齐 python gui/themed_dialog.py 的 _CloseDot：红色圆形按钮，hover 时绘制 ✕
class DialogCloseDot final : public QPushButton
{
public:
    explicit DialogCloseDot(QWidget *parent = nullptr) : QPushButton(parent)
    {
        setFixedSize(20, 20);
        setCursor(Qt::ArrowCursor);
    }

protected:
    void enterEvent(QEnterEvent *event) override
    {
        m_hovered = true;
        update();
        QPushButton::enterEvent(event);
    }

    void leaveEvent(QEvent *event) override
    {
        m_hovered = false;
        update();
        QPushButton::leaveEvent(event);
    }

    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        const double radius = qMin(width(), height()) / 2.0;
        const double cx = width() / 2.0;
        const double cy = height() / 2.0;
        painter.setBrush(QColor("#E81123"));
        painter.setPen(Qt::NoPen);
        painter.drawEllipse(QRectF(cx - radius, cy - radius, radius * 2, radius * 2));
        if (!m_hovered) {
            return;
        }
        QPen pen(QColor(0, 0, 0, 160));
        pen.setCapStyle(Qt::RoundCap);
        pen.setWidthF(1.4);
        painter.setPen(pen);
        const double diff = radius * 0.4;
        painter.drawLine(QPointF(cx - diff, cy - diff), QPointF(cx + diff, cy + diff));
        painter.drawLine(QPointF(cx + diff, cy - diff), QPointF(cx - diff, cy + diff));
    }

private:
    bool m_hovered = false;
};

} // namespace

ThemedDialog::ThemedDialog(QWidget *parent, const QString &title)
    : QDialog(parent)
{
    setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint);
    setAttribute(Qt::WA_TranslucentBackground, false);
    // 无边框窗口仍写入窗口标题：任务栏/辅助功能可读，自检也以此判断弹窗已弹出
    setWindowTitle(title);

    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    auto *frame = new QFrame(this);
    frame->setObjectName("themedDialogFrame");
    auto *frameLayout = new QVBoxLayout(frame);
    frameLayout->setContentsMargins(0, 0, 0, 0);
    frameLayout->setSpacing(0);
    outer->addWidget(frame);

    m_titleBar = new QWidget(frame);
    m_titleBar->setFixedHeight(36);
    m_titleBar->setAutoFillBackground(true);
    m_titleBar->setObjectName("themedDialogTitleBar");
    auto *titleLayout = new QHBoxLayout(m_titleBar);
    titleLayout->setContentsMargins(12, 0, 8, 0);
    titleLayout->setSpacing(4);
    m_titleLabel = new QLabel(title, m_titleBar);
    m_titleLabel->setObjectName("themedDialogTitle");
    titleLayout->addWidget(m_titleLabel);
    titleLayout->addStretch();
    auto *closeButton = new DialogCloseDot(m_titleBar);
    closeButton->setObjectName("windowCloseButton");
    closeButton->setToolTip(QStringLiteral("关闭"));
    connect(closeButton, &QPushButton::clicked, this, &QDialog::reject);
    titleLayout->addWidget(closeButton);
    frameLayout->addWidget(m_titleBar);

    auto *content = new QWidget(frame);
    m_contentLayout = new QVBoxLayout(content);
    m_contentLayout->setContentsMargins(16, 16, 16, 16);
    m_contentLayout->setSpacing(8);
    frameLayout->addWidget(content);

    // 标题栏拖动（python 直接改写 mousePressEvent/MoveEvent/ReleaseEvent）
    m_titleBar->installEventFilter(this);

    setStyleSheet(QStringLiteral(R"(
        QFrame#themedDialogFrame { border: 1px solid #555555; }
        QWidget#themedDialogTitleBar { background: #2d2d2d; }
        QLabel#themedDialogTitle { color: #d0d0d0; font-weight: bold; }
        QPushButton#windowCloseButton {
            min-width: 20px; max-width: 20px; min-height: 20px; max-height: 20px;
            padding: 0; border: none; background: transparent;
        }
    )"));
}

void ThemedDialog::setDialogTitle(const QString &title)
{
    setWindowTitle(title);
    if (m_titleLabel != nullptr) {
        m_titleLabel->setText(title);
    }
}

bool ThemedDialog::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_titleBar) {
        switch (event->type()) {
        case QEvent::MouseButtonPress: {
            auto *mouseEvent = static_cast<QMouseEvent *>(event);
            if (mouseEvent->button() == Qt::LeftButton) {
                m_dragging = true;
                m_dragOffset = mouseEvent->globalPosition().toPoint() - frameGeometry().topLeft();
                return true;
            }
            break;
        }
        case QEvent::MouseMove: {
            if (m_dragging) {
                auto *mouseEvent = static_cast<QMouseEvent *>(event);
                move(mouseEvent->globalPosition().toPoint() - m_dragOffset);
                return true;
            }
            break;
        }
        case QEvent::MouseButtonRelease: {
            m_dragging = false;
            return true;
        }
        default:
            break;
        }
    }
    return QDialog::eventFilter(watched, event);
}
