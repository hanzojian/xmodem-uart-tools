#include "windowtitlebar.h"

#include <QCursor>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPolygonF>
#include <QPushButton>
#include <QToolButton>
#include <QWindow>

namespace {

class DotButton final : public QPushButton
{
public:
    enum Symbol { Close, Minimize, Maximize };

    DotButton(const QString &color, Symbol symbol, QWidget *parent)
        : QPushButton(parent), m_color(color), m_symbol(symbol)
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
        painter.setBrush(QColor(m_color));
        painter.setPen(Qt::NoPen);
        painter.drawEllipse(QRectF(cx - radius, cy - radius, radius * 2, radius * 2));
        if (!m_hovered) {
            return;
        }
        QPen pen(QColor(0, 0, 0, 160));
        pen.setCapStyle(Qt::RoundCap);
        pen.setWidthF(1.4);
        painter.setPen(pen);
        const double r = radius * 0.4;
        if (m_symbol == Close) {
            painter.drawLine(QPointF(cx - r, cy - r), QPointF(cx + r, cy + r));
            painter.drawLine(QPointF(cx + r, cy - r), QPointF(cx - r, cy + r));
        } else if (m_symbol == Minimize) {
            painter.drawLine(QPointF(cx - r * 1.2, cy), QPointF(cx + r * 1.2, cy));
        } else {
            painter.setBrush(QColor(0, 0, 0, 160));
            painter.setPen(Qt::NoPen);
            const double spread = radius * 0.5;
            const double heightStep = radius * 0.35;
            painter.drawPolygon(QPolygonF({QPointF(cx - spread, cy), QPointF(cx + spread, cy),
                                           QPointF(cx, cy - heightStep)}));
            painter.drawPolygon(QPolygonF({QPointF(cx - spread, cy), QPointF(cx + spread, cy),
                                           QPointF(cx, cy + heightStep)}));
        }
    }

private:
    QString m_color;
    Symbol m_symbol;
    bool m_hovered = false;
};

} // namespace

WindowTitleBar::WindowTitleBar(QWidget *window, const QString &title, bool compactDialog)
    : QWidget(window), m_window(window), m_compactDialog(compactDialog)
{
    setObjectName("windowTitleBar");
    // 对齐 Easycom config/layout.py：TITLE_BAR_HEIGHT=36，左右边距 6/14，间距 4。
    setFixedHeight(36);

    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(6, 0, 14, 0);
    layout->setSpacing(4);

    auto *iconLabel = new QLabel(this);
    iconLabel->setObjectName("windowTitleIcon");
    iconLabel->setPixmap(QIcon(":/icon/app-easycom.ico").pixmap(QSize(18, 18), devicePixelRatioF()));
    iconLabel->setFixedSize(18, 18);
    iconLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    layout->addWidget(iconLabel);

    auto *titleLabel = new QLabel(title, this);
    titleLabel->setObjectName("windowTitleText");
    titleLabel->setAttribute(Qt::WA_TransparentForMouseEvents);
    layout->addWidget(titleLabel);
    layout->addStretch();

    QToolButton *settingsButton = nullptr;
    if (!m_compactDialog) {
        // 对齐 Easycom title_bar.py：菜单按钮放在一个间距 2 的容器里（menuBtnRow），
        // 标题栏本身仍是间距 4，容器之后再留 6px 到置顶按钮。
        auto *menuHolder = new QWidget(this);
        menuHolder->setObjectName("menuButtonRow");
        auto *menuLayout = new QHBoxLayout(menuHolder);
        menuLayout->setContentsMargins(0, 0, 0, 0);
        menuLayout->setSpacing(2);
        // 设置、关于由 MainWindow 挂菜单；脚本按钮直接打开压测窗口。
        for (const QString &name : {QStringLiteral("设置"), QStringLiteral("关于"),
                                    QStringLiteral("脚本")}) {
            auto *button = new QToolButton(menuHolder);
            button->setObjectName("menuBarButton");
            // 对齐 Easycom title_bar.py：下拉菜单按钮文案带 ▾（Qt 原生箭头由 QSS 隐藏）。
            // 「脚本」直接打开窗口、没有菜单，按界面习惯保持纯文字，避免出现点不开的假箭头。
            const bool opensMenu = name != QStringLiteral("脚本");
            button->setText(opensMenu ? name + QStringLiteral(" ▾") : name);
            button->setFixedHeight(26);
            button->setToolTip(name);
            menuLayout->addWidget(button);
            if (name == QStringLiteral("设置")) {
                button->setObjectName("windowSettingsButton");
                settingsButton = button;
            }
            if (name == QStringLiteral("脚本")) {
                connect(button, &QToolButton::clicked, this, &WindowTitleBar::scriptRequested);
                continue;
            }
            connect(button, &QToolButton::clicked, this, [this, button, name]() {
                const QPoint position = button->mapToGlobal(button->rect().bottomLeft());
                emit menuRequested(name, position);
                if (name == QStringLiteral("设置")) {
                    emit settingsRequested(position);
                }
            });
            m_menuButtons.insert(name, button);
        }
        layout->addWidget(menuHolder);
        layout->addSpacing(6);

        // 置顶用 📌 图标按钮，并且放在最小化按钮左侧（原为菜单左侧的「置顶」文字按钮）
        m_pinButton = new QPushButton(this);
        m_pinButton->setObjectName("windowPinButton");
        m_pinButton->setCheckable(true);
        m_pinButton->setIcon(QIcon(QStringLiteral(":/icons/pin.png")));
        m_pinButton->setIconSize(QSize(16, 16));
        m_pinButton->setToolTip(QStringLiteral("窗口置顶：禁用"));
        // Easycom PIN_BUTTON_SIZE = 24
        m_pinButton->setFixedSize(24, 24);
        layout->addWidget(m_pinButton);
        layout->addSpacing(2);
    }

    auto createWindowButton = [this, layout](const QString &text, const QString &name,
                                              const QString &toolTip) {
        auto *button = new QPushButton(text, this);
        button->setObjectName(name);
        button->setToolTip(toolTip);
        button->setFixedSize(46, 34);
        layout->addWidget(button);
        return button;
    };

    DotButton *minimizeButton = nullptr;
    DotButton *maximizeButton = nullptr;
    DotButton *closeButton = nullptr;
    if (!m_compactDialog) {
        minimizeButton = new DotButton("#F5A623", DotButton::Minimize, this);
        minimizeButton->setObjectName("windowMinButton");
        minimizeButton->setToolTip(QStringLiteral("最小化"));
        layout->addWidget(minimizeButton);
        maximizeButton = new DotButton("#34C759", DotButton::Maximize, this);
        maximizeButton->setObjectName("windowMaxButton");
        maximizeButton->setToolTip(QStringLiteral("最大化"));
        layout->addWidget(maximizeButton);
        m_maximizeButton = maximizeButton;
    }
    closeButton = new DotButton("#E81123", DotButton::Close, this);
    closeButton->setObjectName("windowCloseButton");
    closeButton->setToolTip(QStringLiteral("关闭"));
    layout->addWidget(closeButton);

    if (!m_compactDialog) {
        connect(minimizeButton, &QPushButton::clicked, m_window, &QWidget::showMinimized);
        connect(maximizeButton, &QPushButton::clicked, this, &WindowTitleBar::toggleMaximized);
    }
    connect(closeButton, &QPushButton::clicked, m_window, &QWidget::close);
    if (!m_compactDialog) {
        connect(m_pinButton, &QPushButton::toggled, this, [this](bool pinned) {
            m_pinButton->setToolTip(pinned ? QStringLiteral("窗口置顶：启用") : QStringLiteral("窗口置顶：禁用"));
            emit pinTopChanged(pinned);
        });
    }
}

void WindowTitleBar::setMenuForButton(const QString &name, QMenu *menu)
{
    const auto iterator = m_menuButtons.constFind(name);
    if (iterator == m_menuButtons.constEnd() || menu == nullptr) {
        return;
    }
    QToolButton *button = iterator.value();
    button->setMenu(menu);
    button->setPopupMode(QToolButton::InstantPopup);
    // 绝不能调用 button->disconnect()：Qt 的 QToolButtonPrivate::init() 把
    // QAbstractButton::pressed/released 连到内部槽来弹出菜单
    // （onButtonPressed() -> showMenu()），整体 disconnect 会把这条连接一起断开，
    // 结果按钮按下后毫无反应、菜单永远弹不出来。
}

void WindowTitleBar::setPinned(bool pinned)
{
    if (m_pinButton == nullptr) {
        return;
    }
    if (m_pinButton->isChecked() == pinned) {
        return;
    }
    m_pinButton->setChecked(pinned);
}

void WindowTitleBar::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        if (m_compactDialog) {
            return;
        }
        toggleMaximized();
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

void WindowTitleBar::mousePressEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && m_window->windowHandle()) {
        if (!m_compactDialog && m_window->isMaximized()) {
            // 最大化时既可能是单击（保持最大化）也可能是拖出还原，先记下锚点等移动阈值判定
            m_dragPending = true;
            m_pressPos = event->position().toPoint();
            m_pressRatioX = m_window->width() > 0
                ? qBound(0.0, event->position().x() / double(m_window->width()), 1.0)
                : 0.5;
            m_pressOffsetY = qMax(0, int(event->position().y()));
            event->accept();
            return;
        }
        m_window->windowHandle()->startSystemMove();
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void WindowTitleBar::mouseMoveEvent(QMouseEvent *event)
{
    if (m_dragPending && (event->buttons() & Qt::LeftButton) != 0) {
        if ((event->position().toPoint() - m_pressPos).manhattanLength() < 4) {
            event->accept();
            return;
        }
        m_dragPending = false;
        QWindow *handle = m_window->windowHandle();
        if (handle != nullptr) {
            // 对齐 Windows「从最大化标题栏拖出」：还原后让标题栏原位置仍落在光标下
            const QPoint cursor = QCursor::pos();
            m_window->showNormal();
            const int anchorX = qBound(0, int(m_window->width() * m_pressRatioX),
                                       qMax(0, m_window->width() - 1));
            m_window->move(cursor - QPoint(anchorX, m_pressOffsetY));
            syncMaximizeState();
            handle->startSystemMove();
        }
        event->accept();
        return;
    }
    QWidget::mouseMoveEvent(event);
}

void WindowTitleBar::mouseReleaseEvent(QMouseEvent *event)
{
    m_dragPending = false;
    QWidget::mouseReleaseEvent(event);
}

void WindowTitleBar::toggleMaximized()
{
    if (m_maximizeButton == nullptr) {
        return;
    }
    if (m_window->isMaximized()) {
        m_window->showNormal();
    } else {
        m_window->showMaximized();
    }
    syncMaximizeState();
}

void WindowTitleBar::syncMaximizeState()
{
    if (m_maximizeButton == nullptr) {
        return;
    }
    const bool maximized = m_window->isMaximized();
    m_maximizeButton->setText(maximized ? QString::fromUtf8("❐") : QString::fromUtf8("□"));
    m_maximizeButton->setToolTip(maximized ? QStringLiteral("还原") : QStringLiteral("最大化"));
}