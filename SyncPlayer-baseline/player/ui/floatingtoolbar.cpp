#include "floatingtoolbar.h"

#include <QCursor>
#include <QEvent>
#include <QGraphicsOpacityEffect>
#include <QGridLayout>
#include <QIcon>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPolygonF>
#include <QPropertyAnimation>
#include <QStyle>
#include <QTimer>
#include <QToolButton>
#include <QtMath>

#include "overlaystyle.h"

namespace {

// 与底部控制条共用同一套浮层度量，避免两处间距/圆角各自硬编码后产生偏差
using sp::overlay::kButtonSize;
using sp::overlay::kSpacing;
using sp::overlay::kEdgeMargin;
using sp::overlay::kPadding;
using sp::overlay::kRadius;
using sp::overlay::kIconSize;
using sp::overlay::scaleForTile;

const int kIdleTimeoutMs = 3000;
const int kPulseIntervalMs = 500;

QColor iconColor()
{
    return QColor(240, 246, 255);
}

QPixmap iconCanvas()
{
    QPixmap pixmap(36, 36);
    pixmap.setDevicePixelRatio(2.0);
    pixmap.fill(Qt::transparent);
    return pixmap;
}

QIcon networkIcon(bool online)
{
    QPixmap pixmap = iconCanvas();
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    QPen pen(online ? QColor(80, 170, 255) : QColor(140, 140, 150));
    pen.setWidthF(1.8);
    pen.setCapStyle(Qt::RoundCap);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);
    // 三层圆弧表示信号强度
    painter.drawArc(QRectF(3.0, 3.0, 12.0, 12.0), 30 * 16, 120 * 16);
    painter.drawArc(QRectF(5.5, 5.5, 7.0, 7.0), 30 * 16, 120 * 16);
    painter.setPen(Qt::NoPen);
    painter.setBrush(pen.color());
    painter.drawEllipse(QPointF(9.0, 14.5), 1.6, 1.6);
    return QIcon(pixmap);
}

QIcon secondaryIcon()
{
    QPixmap pixmap = iconCanvas();
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    QPen pen(iconColor());
    pen.setWidthF(1.6);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);
    painter.drawRoundedRect(QRectF(2.5, 4.0, 13.0, 8.5), 1.5, 1.5);
    painter.drawLine(QPointF(9.0, 12.5), QPointF(9.0, 14.5));
    painter.drawLine(QPointF(6.0, 15.0), QPointF(12.0, 15.0));
    return QIcon(pixmap);
}

QIcon midiIcon()
{
    QPixmap pixmap = iconCanvas();
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    QPen pen(iconColor());
    pen.setWidthF(1.5);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);
    // 五针 DIN MIDI 接口示意：外圈 + 5 个针脚
    painter.drawEllipse(QPointF(9.0, 9.0), 6.0, 6.0);
    painter.setPen(Qt::NoPen);
    painter.setBrush(iconColor());
    static const double kPinAngles[] = {0.0, 45.0, 90.0, 135.0, 180.0};
    for (double degrees : kPinAngles) {
        const double angle = qDegreesToRadians(degrees);
        painter.drawEllipse(QPointF(9.0 + std::cos(angle) * 3.2,
                                    9.0 + std::sin(angle) * 3.2),
                            0.95, 0.95);
    }
    return QIcon(pixmap);
}

QIcon settingsIcon()
{
    QPixmap pixmap = iconCanvas();
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    QPen pen(iconColor());
    pen.setWidthF(1.5);
    pen.setCapStyle(Qt::RoundCap);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);

    const QPointF center(9.0, 9.0);
    painter.drawEllipse(center, 4.3, 4.3);
    painter.drawEllipse(center, 1.9, 1.9);
    for (int i = 0; i < 8; ++i) {
        const double angle = qDegreesToRadians(45.0 * i);
        const QPointF inner(center.x() + std::cos(angle) * 4.5,
                            center.y() + std::sin(angle) * 4.5);
        const QPointF outer(center.x() + std::cos(angle) * 6.3,
                            center.y() + std::sin(angle) * 6.3);
        painter.drawLine(inner, outer);
    }
    return QIcon(pixmap);
}

QIcon playlistIcon()
{
    QPixmap pixmap = iconCanvas();
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    QPen pen(iconColor());
    pen.setWidthF(1.5);
    pen.setCapStyle(Qt::RoundCap);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);

    // 播放列表图标：三条条目 + 序号圆点
    const double rows[] = {4.5, 9.0, 13.5};
    for (double y : rows) {
        painter.setBrush(iconColor());
        painter.setPen(Qt::NoPen);
        painter.drawEllipse(QPointF(3.4, y), 1.1, 1.1);
        painter.setPen(pen);
        painter.setBrush(Qt::NoBrush);
        painter.drawLine(QPointF(6.2, y), QPointF(15.2, y));
    }
    return QIcon(pixmap);
}

} // namespace

FloatingToolbar::FloatingToolbar(QWidget* host, bool opaque)
    : QWidget(host)
    , m_host(host)
{
    setObjectName(QStringLiteral("FloatingToolbar"));
    m_opaque = opaque;
    if (opaque) {
        // 无合成器平台：ARGB（深度 32）窗口不会被合成显示，表现为只映射不绘制；
        // 改为不透明原生子窗口，确保内容可见且位于视频直绘面之上。
        setAttribute(Qt::WA_NativeWindow, true);
    } else {
        setAttribute(Qt::WA_NoSystemBackground, true);
        setAttribute(Qt::WA_TranslucentBackground, true);
    }
    setCursor(Qt::ArrowCursor);

    buildUi();

    m_idleTimer = new QTimer(this);
    m_idleTimer->setSingleShot(true);
    connect(m_idleTimer, &QTimer::timeout, this, [this]() {
        if (!m_permissionVisible)
            return;
        if (rect().contains(mapFromGlobal(QCursor::pos()))) {
            m_idleTimer->start(kIdleTimeoutMs);
            return;
        }
        fadeTo(false);
    });

    m_pulseTimer = new QTimer(this);
    m_pulseTimer->setInterval(kPulseIntervalMs);
    connect(m_pulseTimer, &QTimer::timeout, this, [this]() {
        m_pulseOn = !m_pulseOn;
        update();
    });

    // 无合成器平台不创建透明度效果：QGraphicsOpacityEffect 会引入 ARGB 窗口，
    // 而无合成器时深度 32 的窗口不会被显示（只映射不绘制）。
    if (!opaque) {
        m_opacity = new QGraphicsOpacityEffect(this);
        m_opacity->setOpacity(1.0);
        setGraphicsEffect(m_opacity);

        m_fade = new QPropertyAnimation(m_opacity, "opacity", this);
        m_fade->setDuration(220);
        m_fade->setEasingCurve(QEasingCurve::InOutQuad);
        connect(m_fade, &QPropertyAnimation::finished, this, [this]() {
            if (!m_fadeVisible)
                hide();
        });
    }

    if (m_host) {
        m_host->installEventFilter(this);
        m_host->setMouseTracking(true);
    }
    installEventFilter(this);

    reposition();
    show();
    raise();
    m_idleTimer->start(kIdleTimeoutMs);
}

void FloatingToolbar::buildUi()
{
    m_grid = new QGridLayout(this);
    m_grid->setContentsMargins(kPadding, kPadding, kPadding, kPadding);
    m_grid->setSpacing(kSpacing);

    // 播放 / 暂停 / 停止 / 快照已迁移至底部控制条（PlaybackControlBar），此处仅保留工具类按钮
    // 网络连接状态图标（只读指示，不响应点击）
    auto* networkButton = new QToolButton(this);
    networkButton->setObjectName(QStringLiteral("FloatingToolButton"));
    networkButton->setFixedSize(kButtonSize, kButtonSize);
    networkButton->setIcon(networkIcon(false));
    networkButton->setIconSize(QSize(18, 18));
    networkButton->setToolTip(QStringLiteral("网络状态：未连接"));
    networkButton->setAutoRaise(false);
    networkButton->setFocusPolicy(Qt::NoFocus);
    networkButton->setCursor(Qt::ArrowCursor);    // 禁止点击反馈
    networkButton->setAttribute(Qt::WA_TransparentForMouseEvents, false);
    m_networkButton = networkButton;
    m_buttons.append(networkButton);

    auto* secondaryButton = new QToolButton(this);
    secondaryButton->setObjectName(QStringLiteral("FloatingToolButton"));
    secondaryButton->setFixedSize(kButtonSize, kButtonSize);
    secondaryButton->setIcon(secondaryIcon());
    secondaryButton->setIconSize(QSize(18, 18));
    secondaryButton->setToolTip(QStringLiteral("副屏关"));
    secondaryButton->setAutoRaise(true);
    secondaryButton->setFocusPolicy(Qt::NoFocus);
    secondaryButton->setCursor(Qt::PointingHandCursor);
    m_secondaryButton = secondaryButton;
    m_buttons.append(secondaryButton);
    secondaryButton->installEventFilter(this);
    connect(secondaryButton, &QToolButton::clicked, this, [this]() {
        setSecondaryActive(!m_secondaryActive);
        emit secondaryToggled(m_secondaryActive);
    });

    // MIDI 时间码：只负责打开独立信息窗口，开关由 ServerUI 在 player_midiport.state 中设置
    auto* midiButton = new QToolButton(this);
    midiButton->setObjectName(QStringLiteral("FloatingToolButton"));
    midiButton->setFixedSize(kButtonSize, kButtonSize);
    midiButton->setIcon(midiIcon());
    midiButton->setIconSize(QSize(18, 18));
    midiButton->setToolTip(QStringLiteral("MIDI 时间码：关（点击查看详情）"));
    midiButton->setAutoRaise(true);
    midiButton->setFocusPolicy(Qt::NoFocus);
    midiButton->setCursor(Qt::PointingHandCursor);
    m_midiButton = midiButton;
    m_buttons.append(midiButton);
    midiButton->installEventFilter(this);
    connect(midiButton, &QToolButton::clicked, this, &FloatingToolbar::midiToolRequested);

    // 文件工具已迁移至底部控制条（PlaybackControlBar）
    auto* settingsButton = new QToolButton(this);
    settingsButton->setObjectName(QStringLiteral("FloatingToolButton"));
    settingsButton->setFixedSize(kButtonSize, kButtonSize);
    settingsButton->setIcon(settingsIcon());
    settingsButton->setIconSize(QSize(18, 18));
    settingsButton->setToolTip(QStringLiteral("设置工具"));
    settingsButton->setAutoRaise(true);
    settingsButton->setFocusPolicy(Qt::NoFocus);
    settingsButton->setCursor(Qt::PointingHandCursor);
    m_settingsButton = settingsButton;
    m_buttons.append(settingsButton);
    settingsButton->installEventFilter(this);
    connect(settingsButton, &QToolButton::clicked, this, &FloatingToolbar::settingsToolRequested);

    auto* playlistButton = new QToolButton(this);
    playlistButton->setObjectName(QStringLiteral("FloatingToolButton"));
    playlistButton->setFixedSize(kButtonSize, kButtonSize);
    playlistButton->setIcon(playlistIcon());
    playlistButton->setIconSize(QSize(18, 18));
    playlistButton->setToolTip(QStringLiteral("播放列表"));
    playlistButton->setAutoRaise(true);
    playlistButton->setFocusPolicy(Qt::NoFocus);
    playlistButton->setCursor(Qt::PointingHandCursor);
    m_playlistButton = playlistButton;
    m_buttons.append(playlistButton);
    playlistButton->installEventFilter(this);
    connect(playlistButton, &QToolButton::clicked, this,
            &FloatingToolbar::playlistToolRequested);

    setStyleSheet(QStringLiteral(
        "QToolButton#FloatingToolButton {"
        "  background: transparent;"
        "  border: 1px solid rgba(255, 255, 255, 0.16);"
        "  border-radius: 6px;"
        "}"
        "QToolButton#FloatingToolButton:hover {"
        "  background: rgba(255, 255, 255, 0.18);"
        "  border-color: rgba(255, 255, 255, 0.35);"
        "}"
        "QToolButton#FloatingToolButton:pressed {"
        "  background: rgba(255, 255, 255, 0.30);"
        "}"
        "QToolButton#FloatingToolButton[active=\"true\"] {"
        "  background: rgba(56, 150, 255, 0.45);"
        "  border: 1px solid rgba(130, 200, 255, 0.90);"
        "}"
        // 放在 active 之后：权限关闭时（如 tools.midi=false）即使 state=true 也不显示高亮
        "QToolButton#FloatingToolButton:disabled {"
        "  background: transparent;"
        "  border-color: rgba(255, 255, 255, 0.08);"
        "}"));

    relayoutButtons(m_buttons.size() * (kButtonSize + kSpacing)
                    + 2 * (kEdgeMargin + kPadding));
}

void FloatingToolbar::setNetworkOnline(bool online, const QString& detail)
{
    m_networkOnline = online;
    if (m_networkButton) {
        m_networkButton->setIcon(networkIcon(online));
        // 悬停提示即当前运行态（接入地址 / 断线重连中…），无详情时回退到默认文案
        m_networkButton->setToolTip(detail.isEmpty()
                                        ? (online ? QStringLiteral("网络状态：已连接")
                                                  : QStringLiteral("网络状态：未连接"))
                                        : detail);
        // 已连接时按钮高亮（复用 FloatingToolButton[active="true"] 样式）
        setActive(m_networkButton, online);
    }
    update();
}

void FloatingToolbar::setSecondaryActive(bool on)
{
    m_secondaryActive = on;
    setActive(m_secondaryButton, on);
    // 提示标签直接反映副屏当前状态：副屏开 / 副屏关
    if (m_secondaryButton)
        m_secondaryButton->setToolTip(on ? QStringLiteral("副屏开") : QStringLiteral("副屏关"));
}

void FloatingToolbar::setMidiState(bool enabled, const QString& detail)
{
    setActive(m_midiButton, enabled);
    if (!m_midiButton)
        return;
    QString text = enabled ? QStringLiteral("MIDI 时间码：开") : QStringLiteral("MIDI 时间码：关");
    if (!detail.isEmpty())
        text += QStringLiteral(" · %1").arg(detail);
    m_midiButton->setToolTip(text + QStringLiteral("（点击查看详情）"));
}

void FloatingToolbar::setToolEnabled(Tool tool, bool enabled)
{
    QToolButton* button = nullptr;
    switch (tool) {
    case Tool::Network:
        button = m_networkButton;
        break;
    case Tool::Secondary:
        button = m_secondaryButton;
        break;
    case Tool::Settings:
        button = m_settingsButton;
        break;
    case Tool::Midi:
        button = m_midiButton;
        break;
    case Tool::Playlist:
        button = m_playlistButton;
        break;
    }
    if (button)
        button->setEnabled(enabled);
}

void FloatingToolbar::setControlEnabled(const QString& key, bool enabled)
{
    // 工具栏只承载工具类按键；快照 / 文件 / 传输键由 PlaybackControlBar 负责置灰
    QToolButton* button = nullptr;
    if (key == QLatin1String("network"))
        button = m_networkButton;
    else if (key == QLatin1String("secondary"))
        button = m_secondaryButton;
    else if (key == QLatin1String("midi"))
        button = m_midiButton;
    else if (key == QLatin1String("settings"))
        button = m_settingsButton;
    else if (key == QLatin1String("playlist"))
        button = m_playlistButton;
    if (button)
        button->setEnabled(enabled);
}

void FloatingToolbar::setAutoHideEnabled(bool on)
{
    if (m_autoHide == on)
        return;
    m_autoHide = on;
    if (on) {
        m_idleTimer->start(kIdleTimeoutMs);
    } else {
        m_idleTimer->stop();
        // 关闭自动隐藏后常显（权限关闭时才隐藏）
        if (m_permissionVisible)
            fadeTo(true);
        else
            fadeTo(false);
    }
}

void FloatingToolbar::watchWidget(QWidget* widget)
{
    if (!widget)
        return;
    widget->setMouseTracking(true);
    widget->installEventFilter(this);
}

void FloatingToolbar::setPermissionVisible(bool visible)
{
    m_permissionVisible = visible;
    if (!visible) {
        // 权限关闭：立即停掉自动隐藏计时并彻底隐藏，后续鼠标活动也不再自动弹出
        m_idleTimer->stop();
        if (m_fade != nullptr && m_opacity != nullptr) {
            m_fade->stop();
            m_opacity->setOpacity(0.0);
        }
        m_fadeVisible = false;
        hide();
        return;
    }

    // 权限开启：恢复不透明度。不能只 setVisible(true)，
    // 因为登录前自动隐藏已把 opacity 淡到 0，直接显示会得到“看得见但全透明”的假隐藏
    if (m_fade != nullptr && m_opacity != nullptr && m_opacity->opacity() < 1.0) {
        m_fade->stop();
        m_opacity->setOpacity(1.0);
    }
    m_fadeVisible = true;
    if (isHidden()) {
        setVisible(true);
        reposition();
    }
    raise();
    emit fadeVisibilityChanged(true);
    if (m_autoHide)
        m_idleTimer->start(kIdleTimeoutMs);
}

void FloatingToolbar::setFadeEnabled(bool enabled)
{
    if (enabled || m_fade == nullptr) {
        return;
    }
    // 无合成器平台：原生子窗口叠加 QGraphicsOpacityEffect 时只映射不绘制，
    // 表现为“工具栏存在但屏幕上没有”。改为直接显示/隐藏。
    const bool wasVisible = isVisible();
    setAttribute(Qt::WA_NativeWindow, true);
    m_fade->stop();
    delete m_fade;
    m_fade = nullptr;
    if (m_opacity != nullptr) {
        m_opacity->setOpacity(1.0);
        setGraphicsEffect(nullptr);
        m_opacity = nullptr;
    }
    if (wasVisible) {
        setVisible(true);
        reposition();
        raise();
    }
    update();
}

void FloatingToolbar::notifyActivity()
{
    if (!m_permissionVisible)
        return;
    // 用 fade 目标值判断，而非 isVisible()：权限恢复后控件可能已可见但 opacity 仍为 0
    if (!m_fadeVisible)
        fadeTo(true);
    if (m_autoHide)
        m_idleTimer->start(kIdleTimeoutMs);
}

void FloatingToolbar::setActive(QToolButton* button, bool active)
{
    if (!button || button->property("active").toBool() == active)
        return;
    button->setProperty("active", active);
    button->style()->unpolish(button);
    button->style()->polish(button);
}

void FloatingToolbar::setHovered(bool hovered)
{
    if (m_hovered == hovered)
        return;
    m_hovered = hovered;
    update();
}

void FloatingToolbar::relayoutButtons(int hostWidth)
{
    if (!m_grid || m_buttons.isEmpty())
        return;

    const int buttonSize = m_scaledButtonSize > 0 ? m_scaledButtonSize : kButtonSize;
    const int spacing = qMax(1, qRound(kSpacing * scaleForTile(m_host ? m_host->size() : QSize())));

    // 按宿主宽度的可用空间决定每行按钮数量：宽播放器单行，窄播放器自动换行，保证按钮不被裁切
    const int count = m_buttons.size();
    const int padding = m_grid->contentsMargins().left();
    const int edgeMargin = qRound(kEdgeMargin * scaleForTile(m_host ? m_host->size() : QSize()));
    const int available = qMax(0, hostWidth - 2 * edgeMargin - 2 * padding);
    int columns = (available + spacing) / (buttonSize + spacing);
    columns = qBound(1, columns, count);
    if (columns == m_columns)
        return;

    m_columns = columns;
    for (int i = 0; i < count; ++i)
        m_grid->addWidget(m_buttons.at(i), i / columns, i % columns);

    adjustSize();
    setFixedSize(sizeHint());
}

void FloatingToolbar::reposition()
{
    if (!m_host)
        return;

    // 依据播放器尺寸计算浮层缩放比例：播放器越小，按钮/图标/间距等比缩小
    const double scale = sp::overlay::scaleForTile(m_host->size());
    const int buttonSize = qMax(12, qRound(kButtonSize * scale));
    const int iconSize = qMax(8, qRound(kIconSize * scale));
    const int spacing = qMax(1, qRound(kSpacing * scale));
    const int padding = qMax(1, qRound(kPadding * scale));

    if (buttonSize != m_scaledButtonSize) {
        m_scaledButtonSize = buttonSize;
        for (QToolButton* button : m_buttons) {
            button->setFixedSize(buttonSize, buttonSize);
            button->setIconSize(QSize(iconSize, iconSize));
        }
        m_columns = 0; // 强制重新排列
    }
    m_grid->setContentsMargins(padding, padding, padding, padding);
    m_grid->setSpacing(spacing);

    relayoutButtons(m_host->width());
    // 以播放器右边界为参照贴靠右上角：x = 播放器宽度 - 自身宽度 - 边距
    const int edgeMargin = qRound(kEdgeMargin * scale);
    const int x = m_host->width() - width() - edgeMargin;
    move(qMax(edgeMargin, x), edgeMargin);
    raise();
}

void FloatingToolbar::fadeTo(bool visible)
{
    if (m_fade == nullptr) {
        // 已关闭淡入淡出：直接显示/隐藏。
        m_fadeVisible = visible;
        emit fadeVisibilityChanged(visible);
        if (visible) {
            if (isHidden()) {
                setVisible(true);
                reposition();
            }
            raise();
        } else {
            hide();
        }
        return;
    }

    m_fadeVisible = visible;
    emit fadeVisibilityChanged(visible);
    m_fade->stop();

    if (visible) {
        if (isHidden()) {
            setVisible(true);
            reposition();
        }
        m_fade->setStartValue(m_opacity->opacity());
        m_fade->setEndValue(1.0);
        m_fade->start();
    } else {
        m_fade->setStartValue(m_opacity->opacity());
        m_fade->setEndValue(0.0);
        m_fade->start();
    }
}

void FloatingToolbar::checkHoverSoon()
{
    QTimer::singleShot(0, this, [this]() {
        const bool inside = rect().contains(mapFromGlobal(QCursor::pos()));
        setHovered(inside);
        if (!m_permissionVisible)
            return;
        if (inside)
            notifyActivity();
        else
            m_idleTimer->start(kIdleTimeoutMs);
    });
}

void FloatingToolbar::paintEvent(QPaintEvent*)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    if (m_opaque) {
        // 不透明原生窗口无法透出视频：先铺黑底，圆角外区域与视频黑底保持一致。
        painter.fillRect(rect(), Qt::black);
    }

    painter.setPen(QPen(sp::overlay::borderColor(m_hovered), 1.0));
    painter.setBrush(sp::overlay::fillColor(m_hovered));
    painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), kRadius, kRadius);
}

bool FloatingToolbar::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_host) {
        if (event->type() == QEvent::Resize) {
            // 播放器尺寸变化时只重新贴靠右上角，不改变显隐状态
            reposition();
        } else if (event->type() == QEvent::Enter
                   || event->type() == QEvent::MouseMove
                   || event->type() == QEvent::MouseButtonPress
                   || event->type() == QEvent::Show) {
            notifyActivity();
        }
        return QWidget::eventFilter(watched, event);
    }

    if (watched == this || (watched && watched->isWidgetType()
                            && static_cast<QWidget*>(watched)->parentWidget() == this)) {
        switch (event->type()) {
        case QEvent::Enter:
        case QEvent::MouseMove:
            setHovered(true);
            notifyActivity();
            break;
        case QEvent::Leave:
            checkHoverSoon();
            break;
        default:
            break;
        }
        return QWidget::eventFilter(watched, event);
    }

    // 被监视的画面控件：移入/移动即视为一次操作
    switch (event->type()) {
    case QEvent::Enter:
    case QEvent::MouseMove:
    case QEvent::MouseButtonPress:
        notifyActivity();
        break;
    default:
        break;
    }
    return QWidget::eventFilter(watched, event);
}
