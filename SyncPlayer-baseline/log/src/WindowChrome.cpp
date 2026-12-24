#include "syncplayer/log/WindowChrome.h"

#include "syncplayer/log/ThemeManager.h"

#include <QApplication>
#include <QBoxLayout>
#include <QEvent>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QStyle>
#include <QToolButton>
#include <QWidget>

#include <algorithm>
#include <functional>

#if defined(Q_OS_WIN)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <dwmapi.h>
#endif

namespace syncplayer::log {
namespace {

constexpr int kBarHeight = 30;
constexpr int kCornerRadius = 8;
const char* kBarName = "spChromeBar";
const char* kFrameName = "spChromeFrame";
const char* kAppliedProperty = "spChromeApplied";

// 只负责画一圈圆角边框，不接收鼠标事件。
class ChromeFrame final : public QWidget {
public:
    explicit ChromeFrame(QWidget* parent)
        : QWidget(parent)
    {
        setObjectName(QString::fromLatin1(kFrameName));
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setAttribute(Qt::WA_NoSystemBackground, true);
        setAttribute(Qt::WA_TranslucentBackground, true);
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        QPen pen(palette().color(QPalette::Mid));
        pen.setWidth(1);
        painter.setPen(pen);
        painter.setBrush(Qt::NoBrush);
        painter.drawRoundedRect(rect().adjusted(0, 0, -1, -1),
                                kCornerRadius, kCornerRadius);
    }
};

// 自绘标题栏：标题 + 拖动 + 最小化/最大化/关闭。
class ChromeTitleBar final : public QWidget {
public:
    ChromeTitleBar(QWidget* target, bool canMinimize, bool canMaximize,
                   QWidget* parent)
        : QWidget(parent)
        , target_(target)
    {
        setObjectName(QString::fromLatin1(kBarName));
        setFixedHeight(kBarHeight);
        setAttribute(Qt::WA_StyledBackground, true);
        setCursor(Qt::ArrowCursor);

        auto* layout = new QHBoxLayout(this);
        layout->setContentsMargins(12, 0, 6, 0);
        layout->setSpacing(4);

        title_ = new QLabel(this);
        title_->setObjectName(QStringLiteral("spChromeTitle"));
        title_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        layout->addWidget(title_);

        if (canMinimize) {
            layout->addWidget(makeButton(QStringLiteral("\u2013"), QStringLiteral("最小化"),
                                         [target] { target->showMinimized(); }));
        }
        if (canMaximize) {
            layout->addWidget(makeButton(QStringLiteral("\u25A1"), QStringLiteral("最大化"),
                                         [this] { toggleMaximize(); }));
        }
        layout->addWidget(makeButton(QStringLiteral("\u00D7"), QStringLiteral("关闭"),
                                     [target] { target->close(); }));

        setTitleText(target->windowTitle());

        // 颜色全部走 palette()，切皮肤时随全局 QSS/调色板一起变。
        setStyleSheet(QStringLiteral(
            "QWidget#spChromeBar {"
            "  background: palette(window);"
            "  border-top-left-radius: %1px;"
            "  border-top-right-radius: %1px;"
            "}"
            "QLabel#spChromeTitle {"
            "  color: palette(window-text);"
            "  font-weight: 600;"
            "  background: transparent;"
            "}"
            "QToolButton {"
            "  border: none;"
            "  background: transparent;"
            "  color: palette(window-text);"
            "  font-size: 13px;"
            "  min-width: 30px;"
            "  min-height: 22px;"
            "}"
            "QToolButton:hover {"
            "  background: palette(highlight);"
            "  color: palette(highlighted-text);"
            "  border-radius: 4px;"
            "}"
            "QToolButton:pressed { background: palette(mid); }")
                        .arg(kCornerRadius));
    }

    void setTitleText(const QString& text)
    {
        if (title_ != nullptr) {
            title_->setText(text);
        }
    }

protected:
    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() != Qt::LeftButton || target_ == nullptr) {
            QWidget::mousePressEvent(event);
            return;
        }
        dragOffset_ = event->globalPos() - target_->frameGeometry().topLeft();
        dragging_ = true;
        event->accept();
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        if (!dragging_ || target_ == nullptr) {
            QWidget::mouseMoveEvent(event);
            return;
        }
        if (target_->isMaximized()) {
            // 先还原，再按鼠标比例落位，避免从最大化状态拖动时跳变。
            const qreal ratio = width() > 0
                ? static_cast<qreal>(event->pos().x()) / static_cast<qreal>(width())
                : 0.5;
            target_->showNormal();
            const QSize restored = target_->size();
            dragOffset_ = QPoint(static_cast<int>(restored.width() * ratio),
                                 event->pos().y() + kBarHeight / 2);
        }
        target_->move(event->globalPos() - dragOffset_);
        event->accept();
    }

    void mouseReleaseEvent(QMouseEvent* event) override
    {
        dragging_ = false;
        QWidget::mouseReleaseEvent(event);
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton) {
            toggleMaximize();
            event->accept();
            return;
        }
        QWidget::mouseDoubleClickEvent(event);
    }

private:
    QToolButton* makeButton(const QString& text, const QString& tip,
                            std::function<void()> action)
    {
        auto* button = new QToolButton(this);
        button->setText(text);
        button->setToolTip(tip);
        button->setCursor(Qt::ArrowCursor);
        button->setFocusPolicy(Qt::NoFocus);
        button->setAutoRaise(true);
        connect(button, &QToolButton::clicked, this, [action] { action(); });
        return button;
    }

    void toggleMaximize()
    {
        if (target_ == nullptr) {
            return;
        }
        if (target_->isMaximized()) {
            target_->showNormal();
        } else {
            target_->showMaximized();
        }
    }

    QWidget* target_ = nullptr;
    QLabel* title_ = nullptr;
    bool dragging_ = false;
    QPoint dragOffset_;
};

// 提示气泡、菜单、启动画面属于瞬态窗口：不能套用主窗口的自绘标题栏，
// 否则会把内容挤出可视区（表现为“提示透明、读不到字”）。
bool isTransientWindow(const QWidget* window)
{
    switch (window->windowType()) {
    case Qt::ToolTip:
    case Qt::Popup:
    case Qt::SplashScreen:
        return true;
    default:
        return false;
    }
}

} // namespace

WindowChrome::WindowChrome(QObject* parent)
    : QObject(parent)
{
}

WindowChrome::~WindowChrome() = default;

void WindowChrome::install(QApplication& app)
{
    static WindowChrome* chrome = nullptr;
    if (chrome != nullptr) {
        return;
    }
    chrome = new WindowChrome(&app);
    app.installEventFilter(chrome);
}

void WindowChrome::refresh()
{
    QApplication* app = qobject_cast<QApplication*>(QApplication::instance());
    if (app == nullptr) {
        return;
    }
    for (QWidget* window : app->topLevelWidgets()) {
        if (window == nullptr) {
            continue;
        }
        if (isTransientWindow(window)) {
            continue;
        }
        for (QWidget* frame : window->findChildren<QWidget*>(
                 QString::fromLatin1(kFrameName), Qt::FindDirectChildrenOnly)) {
            frame->setGeometry(window->rect());
            frame->update();
        }
        for (QWidget* bar : window->findChildren<QWidget*>(
                 QString::fromLatin1(kBarName), Qt::FindDirectChildrenOnly)) {
            bar->style()->unpolish(bar);
            bar->style()->polish(bar);
            bar->update();
        }
        applyNativeDarkTitle(window);
    }
}

bool WindowChrome::isMessageLikeWindow(const QWidget* window)
{
    return qobject_cast<const QMessageBox*>(window) != nullptr
        || qobject_cast<const QFileDialog*>(window) != nullptr;
}

void WindowChrome::applyNativeDarkTitle(QWidget* window)
{
#if defined(Q_OS_WIN)
    if (window == nullptr) {
        return;
    }
    const HMODULE dwm = ::LoadLibraryW(L"dwmapi.dll");
    if (dwm == nullptr) {
        return;
    }
    using SetAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    const auto setAttribute = reinterpret_cast<SetAttributeFn>(
        ::GetProcAddress(dwm, "DwmSetWindowAttribute"));
    if (setAttribute == nullptr) {
        ::FreeLibrary(dwm);
        return;
    }
    const HWND hwnd = reinterpret_cast<HWND>(window->winId());
    BOOL dark = ThemeManager::currentThemeId() != QStringLiteral("light") ? TRUE : FALSE;
    // 20 = DWMWA_USE_IMMERSIVE_DARK_MODE（Win10 1809+），19 = 旧版本。
    if (FAILED(setAttribute(hwnd, 20, &dark, sizeof(dark)))) {
        setAttribute(hwnd, 19, &dark, sizeof(dark));
    }
    ::SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    ::FreeLibrary(dwm);
#else
    (void)window;
#endif
}

bool WindowChrome::eventFilter(QObject* watched, QEvent* event)
{
    auto* window = qobject_cast<QWidget*>(watched);
    if (window == nullptr) {
        return QObject::eventFilter(watched, event);
    }

    if (event->type() == QEvent::Show && window->isWindow()) {
        if (isTransientWindow(window)) {
            return QObject::eventFilter(watched, event);
        }
        if (!window->property(kAppliedProperty).toBool()) {
            if (isMessageLikeWindow(window)) {
                // 系统提示框保持原生布局，只把标题栏刷成深色，避免自绘顶栏挤压内容。
                window->setProperty(kAppliedProperty, true);
                applyNativeDarkTitle(window);
            } else if (!(window->windowFlags() & Qt::FramelessWindowHint)) {
                decorate(window);
            }
        }
    } else if (window->isWindow()
               && window->property(kAppliedProperty).toBool()) {
        if (event->type() == QEvent::WindowTitleChange) {
            for (QWidget* bar : window->findChildren<QWidget*>(
                     QString::fromLatin1(kBarName), Qt::FindDirectChildrenOnly)) {
                if (auto* label = bar->findChild<QLabel*>(QStringLiteral("spChromeTitle"))) {
                    label->setText(window->windowTitle());
                }
            }
        } else if (event->type() == QEvent::Resize) {
            for (QWidget* frame : window->findChildren<QWidget*>(
                     QString::fromLatin1(kFrameName), Qt::FindDirectChildrenOnly)) {
                frame->setGeometry(window->rect());
            }
        }
    }
    return QObject::eventFilter(watched, event);
}

void WindowChrome::decorate(QWidget* window)
{
    if (window == nullptr) {
        return;
    }
    window->setProperty(kAppliedProperty, true);

    Qt::WindowFlags flags = window->windowFlags() | Qt::FramelessWindowHint;
    window->setWindowFlags(flags);
    window->installEventFilter(this);

    const bool resizable = window->minimumSize() != window->maximumSize();
    auto* bar = new ChromeTitleBar(window, true, resizable, window);

    if (auto* box = qobject_cast<QBoxLayout*>(window->layout())) {
        box->insertWidget(0, bar);
    } else {
        window->setContentsMargins(0, kBarHeight, 0, 0);
        bar->setGeometry(0, 0, window->width(), kBarHeight);
        bar->raise();
    }

    auto* frame = new ChromeFrame(window);
    frame->setGeometry(window->rect());
    frame->show();
    frame->raise();
}

} // namespace syncplayer::log
