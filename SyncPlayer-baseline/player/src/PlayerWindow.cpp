#include "syncplayer/player/PlayerWindow.h"

#include <QAbstractItemView>
#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QCoreApplication>
#include <QCursor>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHash>
#include <QHeaderView>
#include <QHelpEvent>
#include <QIcon>
#include <QCoreApplication>
#include <QInputDialog>
#include <QKeyEvent>
#include <QListWidget>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QPixmap>
#include <QPolygonF>
#include <QPushButton>
#include <QRegularExpression>
#include <QResizeEvent>
#include <QScreen>
#include <QSet>
#include <QSettings>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTabWidget>
#include <QTimer>
#include <QToolButton>
#include <QToolTip>
#include <QVBoxLayout>
#include <QWindow>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#include "configeditorwindow.h"
#include "floatingtoolbar.h"
#include "glvideosurface.h"
#include "loopmode.h"
#include "playbackcontrolbar.h"
#include "mediacontainer.h"
#include "mediasource.h"
// S3：视频呈现经渲染器（第57–59章）。
#include "IVideoRenderer.h"
#include "OffscreenRenderer.h"
#include "RendererFactory.h"
#include "VideoFrameBridge.h"
#include "syncplayer/log/Log.h"
#include "syncplayer/log/LogWindow.h"
#include "syncplayer/fileserver/UsbMaterialSource.h"
#include "syncplayer/log/ThemeManager.h"
#include "syncplayer/player/PlayerRuntime.h"
#include "syncplayer/player/RoomDiscoveryWatcher.h"
#include "syncplayer/player/RoomTabsBar.h"
#include "syncplayer/protocol/RoomSwitchFeature.h"
#include "syncplayer/sdk/FeatureGates.h"
#include "syncplayer/sdk/PlaylistOrder.h"

// 定义在 x11compositor.cpp，避免 Xlib 宏污染 Qt 头文件。
bool spX11CompositorRunning();

namespace syncplayer::player {
namespace {

constexpr int kFrameMargin = 6;   // 透明外沿：圆角与边缘缩放热区
constexpr int kTitleBarHeight = 44;
constexpr int kCornerRadius = 10;

// 视频区是不透明子控件（GPU 直绘时整块被纹理覆盖），会盖住窗口自己画的圆角描边。
// 因此视频区按圆角半径缩进，并用一层透明覆盖层把 1px 边框补画在最上面。
class FrameBorderOverlay final : public QWidget
{
public:
    explicit FrameBorderOverlay(QWidget* parent)
        : QWidget(parent)
    {
        // 只画边框，不参与交互，也不能影响下方视频/工具条的鼠标事件。
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_NoSystemBackground);
        setAttribute(Qt::WA_TranslucentBackground);
    }

protected:
    void resizeEvent(QResizeEvent* event) override
    {
        QWidget::resizeEvent(event);
        updateInputMask();
    }

    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setBrush(Qt::NoBrush);
        painter.setPen(QPen(QColor(255, 255, 255, 26), 1.0));
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5),
                                kCornerRadius, kCornerRadius);
    }

private:
    // 覆盖层会与原生视频/工具条一起被提升为原生子窗口，此时
    // WA_TransparentForMouseEvents 不再生效，整块区域会吞掉标题栏拖动等鼠标事件。
    // 用窗口遮罩把输入区裁成 2px 描边环，其余区域真正穿透。
    void updateInputMask()
    {
        if (width() < 8 || height() < 8) {
            clearMask();
            return;
        }
        QPainterPath outerPath;
        outerPath.addRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5),
                                 kCornerRadius, kCornerRadius);
        QPainterPath innerPath;
        innerPath.addRoundedRect(QRectF(rect()).adjusted(2.0, 2.0, -2.0, -2.0),
                                 kCornerRadius - 1.5, kCornerRadius - 1.5);
        const QRegion outer(outerPath.toFillPolygon().toPolygon());
        const QRegion inner(innerPath.toFillPolygon().toPolygon());
        setMask(outer - inner);
    }
};

// Qt 默认既不给禁用控件发 ToolTip 事件，也不显示 :hover。这里在应用级拦截
// ToolTip，用光标位置找回真正位于光标下的禁用控件，显示其原有提示文案；
// 禁用态仍不触发 hover 高亮。启用态不拦截，保持 Qt 原生行为。
class DisabledToolTipFilter final : public QObject
{
public:
    explicit DisabledToolTipFilter(QObject* parent)
        : QObject(parent)
    {
        // 禁用控件收不到 ToolTip/MouseMove，靠父容器鼠标移动 + 延时兜底。
        timer_ = new QTimer(this);
        timer_->setSingleShot(true);
        timer_->setInterval(700);
        QObject::connect(timer_, &QTimer::timeout, this, [this] {
            if (pending_ == nullptr)
                return;
            const QPoint pos = QCursor::pos();
            if (pending_->isEnabled() || QApplication::widgetAt(pos) != pending_) {
                reset();
                return;
            }
            QToolTip::showText(pos, pending_->toolTip(), pending_);
            shown_ = pending_;
        });
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        switch (event->type()) {
        case QEvent::ToolTip: {
            auto* help = static_cast<QHelpEvent*>(event);
            QWidget* target = help != nullptr ? resolveTarget(help->globalPos()) : nullptr;
            if (isDisabledWithTip(target)) {
                QToolTip::showText(help->globalPos(), target->toolTip(), target);
                shown_ = target;
                return true;
            }
            break;
        }
        case QEvent::MouseMove: {
            QWidget* target = resolveTarget(QCursor::pos());
            if (isDisabledWithTip(target)) {
                if (target != pending_) {
                    reset();
                    pending_ = target;
                    timer_->start();
                }
            } else {
                reset();
            }
            break;
        }
        case QEvent::Leave:
        case QEvent::MouseButtonPress:
        case QEvent::Wheel:
            reset();
            break;
        default:
            break;
        }
        return QObject::eventFilter(watched, event);
    }

private:
    // 光标下最深的可见控件；跳过不接收鼠标的覆盖层。
    static QWidget* deepestAt(QWidget* parent, const QPoint& pos)
    {
        const auto children =
            parent->findChildren<QWidget*>(QString(), Qt::FindDirectChildrenOnly);
        for (auto it = children.crbegin(); it != children.crend(); ++it) {
            QWidget* child = *it;
            if (!child->isVisible()
                || child->testAttribute(Qt::WA_TransparentForMouseEvents)
                || !child->geometry().contains(pos)) {
                continue;
            }
            return deepestAt(child, pos - child->pos());
        }
        return parent;
    }

    // 先用平台命中测试；若只命中启用的父容器，再按几何位置下钻到禁用子控件。
    static QWidget* resolveTarget(const QPoint& globalPos)
    {
        QWidget* direct = QApplication::widgetAt(globalPos);
        if (direct != nullptr && !direct->isEnabled())
            return direct;
        QWidget* top = QApplication::topLevelAt(globalPos);
        if (top == nullptr)
            return direct;
        return deepestAt(top, top->mapFromGlobal(globalPos));
    }

    static bool isDisabledWithTip(QWidget* widget)
    {
        return widget != nullptr && !widget->isEnabled()
            && !widget->toolTip().isEmpty();
    }

    void reset()
    {
        timer_->stop();
        pending_ = nullptr;
        if (shown_ != nullptr) {
            QToolTip::hideText();
            shown_ = nullptr;
        }
    }

    QTimer* timer_ = nullptr;
    QWidget* pending_ = nullptr;
    QWidget* shown_ = nullptr;
};

// 与 main.cpp 解析的配置文件保持一致（sp_host_ui.ini / sp_replica_ui.ini / player.ini）。
QString uiConfigPath()
{
    const QCoreApplication* app = QCoreApplication::instance();
    if (app == nullptr) {
        return {};
    }
    return app->property("syncplayer.configPath").toString();
}

bool readUiBool(const QString& key, bool fallback)
{
    const QString path = uiConfigPath();
    if (path.isEmpty()) {
        const QSettings settings;
        return settings.value(key, fallback).toBool();
    }
    QSettings settings(path, QSettings::IniFormat);
    return settings.value(key, fallback).toBool();
}

void writeUiBool(const QString& key, bool value)
{
    const QString path = uiConfigPath();
    if (path.isEmpty()) {
        QSettings settings;
        settings.setValue(key, value);
        return;
    }
    QSettings settings(path, QSettings::IniFormat);
    settings.setValue(key, value);
}

QString playbackStateName(int value)
{
    switch (static_cast<sdk::PlayerPortState>(value)) {
    case sdk::PlayerPortState::Idle:
        return QStringLiteral("空闲");
    case sdk::PlayerPortState::Preparing:
        return QStringLiteral("预热");
    case sdk::PlayerPortState::Ready:
        return QStringLiteral("就绪");
    case sdk::PlayerPortState::Playing:
        return QStringLiteral("播放");
    case sdk::PlayerPortState::Paused:
        return QStringLiteral("暂停");
    case sdk::PlayerPortState::Stopped:
        return QStringLiteral("停止");
    case sdk::PlayerPortState::Error:
        return QStringLiteral("错误");
    }
    return QStringLiteral("未知");
}

QString clientStateText(sdk::ClientState state)
{
    switch (state) {
    case sdk::ClientState::Idle:
        return QStringLiteral("空闲");
    case sdk::ClientState::Connecting:
        return QStringLiteral("连接中");
    case sdk::ClientState::Handshaking:
        return QStringLiteral("握手中");
    case sdk::ClientState::Connected:
        return QStringLiteral("已连接（未进房）");
    case sdk::ClientState::Ready:
        return QStringLiteral("已连接");
    case sdk::ClientState::Closing:
        return QStringLiteral("断开中");
    case sdk::ClientState::Closed:
        return QStringLiteral("已断开");
    }
    return QStringLiteral("未知");
}

QString utf8(const std::string& value)
{
    return QString::fromUtf8(value.data(), static_cast<int>(value.size()));
}

QString cacheStateText(const fileserver::MaterialView& view)
{
    switch (view.cacheState) {
    case fileserver::CacheState::Ready:
        return QStringLiteral("已缓存");
    case fileserver::CacheState::Downloading:
        return QStringLiteral("下载中 %1%").arg(view.downloadProgress);
    case fileserver::CacheState::Error:
        return QStringLiteral("下载失败");
    case fileserver::CacheState::Missing:
        return QStringLiteral("等待下载");
    }
    return QStringLiteral("未知状态");
}

QString roomText(const PlayerRuntime& runtime)
{
    const auto roomId = runtime.config().client.roomId;
    return roomId == protocol::kAutoRoomId ? QStringLiteral("自动")
                                           : QString::number(roomId);
}

// 菜单统一使用“固定宽度图标列”：勾选项画勾，其余项用等宽透明图标。
// 这样 Qt 会给所有菜单项保留同一列宽，文字左边界完全一致。
QIcon menuCheckIcon()
{
    QPixmap pixmap(36, 36);
    pixmap.setDevicePixelRatio(2.0);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    QPen pen(QColor(61, 139, 253));
    pen.setWidthF(2.0);
    pen.setCapStyle(Qt::RoundCap);
    pen.setJoinStyle(Qt::RoundJoin);
    painter.setPen(pen);
    painter.drawPolyline(QPolygonF() << QPointF(4.0, 9.5) << QPointF(7.5, 13.0)
                                     << QPointF(14.0, 5.5));
    return QIcon(pixmap);
}

QIcon menuEmptyIcon()
{
    QPixmap pixmap(36, 36);
    pixmap.setDevicePixelRatio(2.0);
    pixmap.fill(Qt::transparent);
    return QIcon(pixmap);
}

void setMenuCheckState(QAction* action, bool checked)
{
    if (action != nullptr) {
        action->setIcon(checked ? menuCheckIcon() : menuEmptyIcon());
    }
}

} // namespace

// ---------------------------------------------------------------------------
// 自绘标题栏
// ---------------------------------------------------------------------------

WindowTitleBar::WindowTitleBar(QWidget* parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("TitleBar"));
    // QWidget 子类默认不绘制 QSS 背景/边框，显式开启才能显示渐变与分隔线
    setAttribute(Qt::WA_StyledBackground, true);
    setFixedHeight(kTitleBarHeight);
    setMouseTracking(true);

    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(9, 6, 8, 6);
    layout->setSpacing(8);

    icon_ = new QLabel(QStringLiteral("SP"), this);
    icon_->setObjectName(QStringLiteral("TitleIcon"));
    icon_->setAlignment(Qt::AlignCenter);
    layout->addWidget(icon_);

    title_ = new QLabel(QStringLiteral("SyncPlayer"), this);
    title_->setObjectName(QStringLiteral("TitleText"));
    layout->addWidget(title_);

    meta_ = new QLabel(this);
    meta_->setObjectName(QStringLiteral("TitleMeta"));
    layout->addWidget(meta_);

    layout->addStretch(1);

    // 正中区域：房间标签等由外层通过 setCenterWidget() 注入，
    // 两侧各放一个 stretch 保证尽量居中且不挤压左侧标题。
    centerHost_ = new QWidget(this);
    centerHost_->setObjectName(QStringLiteral("TitleCenter"));
    centerLayout_ = new QHBoxLayout(centerHost_);
    centerLayout_->setContentsMargins(0, 0, 0, 0);
    centerLayout_->setSpacing(0);
    layout->addWidget(centerHost_);

    layout->addStretch(1);

    auto* menuButton = new QPushButton(QStringLiteral("系统菜单 ▾"), this);
    menuButton->setObjectName(QStringLiteral("SysMenuButton"));
    menuButton->setFocusPolicy(Qt::NoFocus);
    menuButton->setCursor(Qt::PointingHandCursor);
    layout->addWidget(menuButton);

    stayOnTopButton_ = new QPushButton(QStringLiteral("置顶"), this);
    stayOnTopButton_->setObjectName(QStringLiteral("WinButton"));
    stayOnTopButton_->setCheckable(true);
    stayOnTopButton_->setToolTip(QStringLiteral("窗口置顶"));
    stayOnTopButton_->setFocusPolicy(Qt::NoFocus);
    layout->addWidget(stayOnTopButton_);

    auto* minButton = new QPushButton(QStringLiteral("—"), this);
    minButton->setObjectName(QStringLiteral("WinButton"));
    minButton->setToolTip(QStringLiteral("最小化"));
    minButton->setFocusPolicy(Qt::NoFocus);
    layout->addWidget(minButton);

    maxButton_ = new QPushButton(QStringLiteral("□"), this);
    maxButton_->setObjectName(QStringLiteral("WinButton"));
    maxButton_->setToolTip(QStringLiteral("最大化 / 还原"));
    maxButton_->setFocusPolicy(Qt::NoFocus);
    layout->addWidget(maxButton_);

    auto* closeButton = new QPushButton(QStringLiteral("✕"), this);
    closeButton->setObjectName(QStringLiteral("WinCloseButton"));
    closeButton->setToolTip(QStringLiteral("关闭"));
    closeButton->setFocusPolicy(Qt::NoFocus);
    layout->addWidget(closeButton);

    QObject::connect(menuButton, &QPushButton::clicked, this, [this, menuButton] {
        emit menuRequested(menuButton->mapToGlobal(QPoint(0, menuButton->height() + 4)));
    });
    QObject::connect(minButton, &QPushButton::clicked, this,
                     &WindowTitleBar::minimizeRequested);
    QObject::connect(maxButton_, &QPushButton::clicked, this,
                     &WindowTitleBar::maximizeRequested);
    QObject::connect(closeButton, &QPushButton::clicked, this,
                     &WindowTitleBar::closeRequested);
    QObject::connect(stayOnTopButton_, &QPushButton::toggled, this,
                     &WindowTitleBar::stayOnTopToggled);
}

void WindowTitleBar::setTitle(const QString& title)
{
    title_->setText(title);
}

void WindowTitleBar::setIconText(const QString& text)
{
    icon_->setText(text);
}

void WindowTitleBar::setMetaText(const QString& text)
{
    meta_->setText(text);
}

void WindowTitleBar::setCenterWidget(QWidget* widget)
{
    if (centerLayout_ == nullptr) {
        return;
    }
    while (QLayoutItem* item = centerLayout_->takeAt(0)) {
        if (QWidget* old = item->widget()) {
            old->deleteLater();
        }
        delete item;
    }
    if (widget != nullptr) {
        widget->setParent(centerHost_);
        centerLayout_->addWidget(widget);
    }
}

void WindowTitleBar::setMaximized(bool maximized)
{
    maxButton_->setText(maximized ? QStringLiteral("❐") : QStringLiteral("□"));
}

void WindowTitleBar::setStayOnTopChecked(bool on)
{
    if (stayOnTopButton_->isChecked() == on) {
        return;
    }
    const QSignalBlocker blocker(stayOnTopButton_);
    stayOnTopButton_->setChecked(on);
}

void WindowTitleBar::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        // 只记录起点：立即 startSystemMove 会让系统接管鼠标，双击事件无法送达
        pressGlobalPos_ = event->globalPos();
        moveStarted_ = false;
        event->accept();
        return;
    }
    QWidget::mousePressEvent(event);
}

void WindowTitleBar::mouseMoveEvent(QMouseEvent* event)
{
    if (!moveStarted_ && (event->buttons() & Qt::LeftButton) &&
        (event->globalPos() - pressGlobalPos_).manhattanLength() >=
            QApplication::startDragDistance()) {
        moveStarted_ = true;
        if (QWindow* handle = window()->windowHandle()) {
            handle->startSystemMove();
        }
        event->accept();
        return;
    }
    QWidget::mouseMoveEvent(event);
}

void WindowTitleBar::mouseDoubleClickEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        emit maximizeRequested();
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

// ---------------------------------------------------------------------------
// 副屏输出窗口
// ---------------------------------------------------------------------------

class VideoOutputWindow final : public QWidget {
public:
    VideoOutputWindow()
    {
        setWindowFlags(Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::Tool);
        setAttribute(Qt::WA_ShowWithoutActivating);
        setAttribute(Qt::WA_OpaquePaintEvent);
        setFocusPolicy(Qt::NoFocus);
        resize(1280, 720);
    }

    void setFrame(const QImage& frame)
    {
        frame_ = frame;
        if (isVisible()) {
            update();
        }
    }

    void showOnScreen(QScreen* screen)
    {
        if (screen == nullptr) {
            return;
        }
        setGeometry(screen->geometry());
        show();
        raise();
    }

protected:
    void paintEvent(QPaintEvent* event) override
    {
        (void)event;
        QPainter painter(this);
        painter.fillRect(rect(), Qt::black);
        if (frame_.isNull()) {
            return;
        }
        const QSize target = frame_.size().scaled(size(), Qt::KeepAspectRatio);
        const QRect destination(QPoint((width() - target.width()) / 2,
                                       (height() - target.height()) / 2),
                                target);
        painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
        painter.drawImage(destination, frame_);
    }

private:
    QImage frame_;
};

// ---------------------------------------------------------------------------
// 播放器主窗口
// ---------------------------------------------------------------------------

PlayerWindow::PlayerWindow(PlayerRuntime& runtime, QWidget* parent)
    : QWidget(parent)
    , runtime_(runtime)
    , uiCore_(runtime)
{
    setObjectName(QStringLiteral("PlayerWindow"));
    setWindowTitle(QStringLiteral("SyncPlayer"));
    // 无标题窗口：透明外沿既是圆角留白，也是边缘缩放热区。
    // eglfs/linuxfb 等无合成器平台不支持半透明窗口，改为不透明方角绘制。
    const QString platformName = QGuiApplication::platformName();
    bool composited = platformName != QLatin1String("eglfs")
        && platformName != QLatin1String("linuxfb")
        && platformName != QLatin1String("minimal");
    if (platformName == QLatin1String("xcb")) {
        composited = spX11CompositorRunning();
    }
    composited_ = composited;
    opaqueWindow_ = readUiBool(QStringLiteral("ui/opaqueWindow"), !composited);
    // 没有合成器时强制不透明：否则启动阶段底部控制条/窗口背景会直接透出桌面。
    if (!composited) {
        opaqueWindow_ = true;
    }
    topMost_ = readUiBool(QStringLiteral("ui/topmost"), false);
    toolbarAutoHide_ = readUiBool(QStringLiteral("ui/toolbarAutoHide"), true);
    startupFullscreen_ = readUiBool(QStringLiteral("ui/startFullscreen"), false);
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
    if (!opaqueWindow_) {
        setAttribute(Qt::WA_TranslucentBackground);
    }
    setMinimumSize(900, 500);
    resize(1180, 640);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);

    // 禁用控件悬停提示：Qt 原生不弹 tooltip，这里用应用级事件过滤补齐；
    // 只显示原有文案，不改变禁用态的 hover 高亮语义。
    auto* disabledToolTips = new DisabledToolTipFilter(qApp);
    qApp->installEventFilter(disabledToolTips);

    if (topMost_) {
        setWindowFlag(Qt::WindowStaysOnTopHint, true);
    }

    QObject::connect(&runtime_, &PlayerRuntime::videoFrameReady,
                     this, &PlayerWindow::onVideoFrame);
    QObject::connect(&runtime_, &PlayerRuntime::holdLastFrameChanged, this,
                     &PlayerWindow::onHoldLastFrame);
    QObject::connect(&runtime_, &PlayerRuntime::snapshotSaved, this,
                     [this](bool ok, const QString& path, const QSize& size) {
                         if (ok) {
                             showToast(QStringLiteral("快照已保存：%1（%2x%3）")
                                           .arg(QDir::toNativeSeparators(path))
                                           .arg(size.width())
                                           .arg(size.height()));
                         } else {
                             showToast(QStringLiteral("快照保存失败"));
                         }
                     });
    QObject::connect(&runtime_, &PlayerRuntime::clientStateChanged,
                     this, &PlayerWindow::onClientStateChanged);
    QObject::connect(&runtime_, &PlayerRuntime::roomSwitchStateChanged, this, [this] {
        updateRoomTabs();
        updateTitleMeta();
        updateNetworkIndicator();
    });
    QObject::connect(&runtime_, &PlayerRuntime::playbackStateChanged,
                     this, &PlayerWindow::onPlaybackStateChanged);
    QObject::connect(&runtime_, &PlayerRuntime::runtimeError,
                     this, &PlayerWindow::onRuntimeError);
    QObject::connect(&runtime_, &PlayerRuntime::clockSynced,
                     this, &PlayerWindow::onClockSynced);
    QObject::connect(&runtime_, &PlayerRuntime::materialUploadState,
                     this, &PlayerWindow::onMaterialUploadState);
    QObject::connect(&runtime_, &PlayerRuntime::materialImportFinished, this,
                     [this](bool ok, const QString& message) {
                         showToast(message);
                         if (!ok) {
                             SP_LOG_WARN(QStringLiteral("Material"), message);
                         }
                     });
    QObject::connect(&runtime_, &PlayerRuntime::materialDownloadState,
                     this, &PlayerWindow::onMaterialDownloadState);
    QObject::connect(&runtime_, &PlayerRuntime::materialLibraryChanged,
                     this, &PlayerWindow::onMaterialLibraryChanged);
    QObject::connect(&runtime_, &PlayerRuntime::materialLibraryStatus,
                     this, &PlayerWindow::onMaterialLibraryStatus);
    QObject::connect(&runtime_, &PlayerRuntime::autoPlayChanged, this, [this](bool on) {
        showToast(on ? QStringLiteral("自动播放已开启") : QStringLiteral("自动播放已关闭"));
        refreshMaterialList();
    });
    QObject::connect(&runtime_, &PlayerRuntime::playbackTargetChanged, this,
                     [this] {
                         refreshMaterialList();
                         updateControlButtons();
                         applySeekRateControls();
                     });
    QObject::connect(&runtime_, &PlayerRuntime::lightingStateChanged, this, [this] {
        updateTitleMeta();
        refreshLightingList();
        showToast(runtime_.lightingStatusText());
    });

    // 房间标签：服务端定期广播房间占用/分播数量，这里只收不发。
    roomWatcher_ = new RoomDiscoveryWatcher(this);
    QObject::connect(roomWatcher_, &RoomDiscoveryWatcher::roomsUpdated, this,
                     [this](const QVector<RoomStatus>& rooms, int maxRooms) {
                         if (roomTabs_ == nullptr) {
                             return;
                         }
                         // v5.6/E2E：房间标签数跟随配置的 maxRooms，不再保底 4 个。
                         roomTabs_->setRoomCount(qMax(1, maxRooms));
                         roomTabs_->setRooms(rooms);
                         updateRoomTabs();
                     });
    if (!roomWatcher_->start()) {
        SP_LOG_WARN(QStringLiteral("Room"),
                    QStringLiteral("房间状态广播监听失败（状态端口被占用）"));
    }

    // 启动耗时定位（临时）：记录构造各阶段耗时。
    const auto ctorStart = std::chrono::steady_clock::now();
    const auto traceCtor = [&](const char* phase) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - ctorStart).count();
        const char* temp = std::getenv("TEMP");
        const std::string path = std::string(temp != nullptr ? temp : ".") +
            "/syncplayer-startup-" +
            std::to_string(QCoreApplication::applicationPid()) + ".log";
        std::ofstream out(path, std::ios::app);
        out << ms << "ms\twindow-ctor:" << phase << "\n";
    };
    traceCtor("begin");
    buildUi();
    traceCtor("buildUi-done");
    refreshMaterialList();
    traceCtor("refresh-list-done");

    toastTimer_ = new QTimer(this);
    toastTimer_->setSingleShot(true);
    toastTimer_->setInterval(4000);
    QObject::connect(toastTimer_, &QTimer::timeout, this, [this] {
        if (toastLabel_ != nullptr) {
            toastLabel_->hide();
        }
    });

    // 轮播切换保留末帧：定期把渲染器的末帧快照重新上屏，
    // 防止窗口重绘/交换链回收后画面变黑（RK dmabuf 与 Windows 直绘同样适用）。
    holdFrameTimer_ = new QTimer(this);
    holdFrameTimer_->setInterval(200);
    QObject::connect(holdFrameTimer_, &QTimer::timeout, this, [this] {
        if (holdingLastFrame_ && renderer_ != nullptr) {
            renderer_->repaintHeldFrame();
            ++holdRepaintCount_;
        }
    });

    transferTimer_ = new QTimer(this);
    transferTimer_->setSingleShot(true);
    transferTimer_->setInterval(3500);
    QObject::connect(transferTimer_, &QTimer::timeout, this, [this] {
        if (transferLabel_ != nullptr) {
            transferLabel_->hide();
        }
    });

    titleBar_->setStayOnTopChecked(topMost_);
    updateNetworkIndicator();
    updateTitleMeta();
    updateControlButtons();
    layoutChildren();
    revealToolbars();
}

PlayerWindow::~PlayerWindow()
{
    // 渲染器必须在窗口/子控件销毁前停掉在途帧。
    if (renderer_) {
        renderer_->flush();
        renderer_.reset();
    }
}

QSize PlayerWindow::sizeHint() const
{
    return QSize(1180, 640);
}

void PlayerWindow::setAutoPlay(bool on)
{
    runtime_.setAutoPlay(on);
}

void PlayerWindow::setAutoSelectPlaylist(bool on)
{
    runtime_.setAutoSelectPlaylist(on);
}

void PlayerWindow::applyStartupWindowMode()
{
    // 启动全屏目前仅用于分播端（展厅/投影场景），主播端保持窗口化便于操作。
    if (!uiCore_.capabilities().canSetStartupFullscreen || !startupFullscreen_) {
        return;
    }
    showFullScreen();
}

void PlayerWindow::buildUi()
{
    buildTitleBar();
    buildMaterialPanel();

    // 视频区域宿主：工具条以它为坐标系，避免压到标题栏或素材面板。
    // 宿主本身不绘制任何内容，窗口 paintEvent 画出的视频会透出。
    videoHost_ = new QWidget(this);
    videoHost_->setObjectName(QStringLiteral("VideoHost"));
    videoHost_->setAttribute(Qt::WA_NoSystemBackground);
    videoHost_->setMouseTracking(true);
    videoHost_->installEventFilter(this);

    // EGL/damabuf 直绘面：先于工具条创建，天然位于其下层；离屏渲染时保持隐藏，
    // 让 videoHost_ 透出窗口 paintEvent 绘制的视频。
    eglSurface_ = new QWidget(videoHost_);
    eglSurface_->setObjectName(QStringLiteral("EglSurface"));
    eglSurface_->setAttribute(Qt::WA_TransparentForMouseEvents);
    eglSurface_->hide();

    // 视频控件会盖住窗口 paintEvent 画的圆角描边，用透明覆盖层在最上面补画 1px 边框。
    frameOverlay_ = new FrameBorderOverlay(this);

    // [LEGACY-S3] 旧 GPU 直绘面（GLVideoSurface 直连）路径，按原样保留但不执行。
    // 现由 player/render/ 下的 IVideoRenderer 统一呈现（第57章）。
    /*
    // GPU 直绘面：先于工具条创建，天然位于其下层；着色器就绪后通知解码端跳过 CPU 转换。
    glSurface_ = new GLVideoSurface(videoHost_);
    // 视频面不处理鼠标：让 videoHost_ 统一接收 Enter/Leave/MouseMove（悬停提示、工具条）。
    glSurface_->setAttribute(Qt::WA_TransparentForMouseEvents);
    glSurface_->hide();
    */
    const char* disableGpu = std::getenv("SYNC_DISABLE_GPU_RENDER");
    gpuDisabledByEnv_ = disableGpu != nullptr && std::string(disableGpu) == "1";
    /*
    if (!gpuDisabledByEnv_) {
        QObject::connect(glSurface_, &GLVideoSurface::ready, this, [this] {
            if (secondaryEnabled_) {
                return;
            }
            gpuRenderEnabled_ = true;
            runtime_.setGpuRendering(true);
            SP_LOG_INFO(QStringLiteral("Ui"), QStringLiteral("GPU 直绘已启用"));
            // GPU 可用会放宽出画分辨率上限（4K 显示时恢复 4K），重新下发一次尺寸。
            QMetaObject::invokeMethod(this, [this] { layoutChildren(); }, Qt::QueuedConnection);
        });
        // 着色器初始化失败：隐藏 GL 面并保持 CPU 绘制，避免黑色遮挡。
        QObject::connect(glSurface_, &GLVideoSurface::failed, this, [this] {
            QMetaObject::invokeMethod(this, [this] {
                if (glSurface_ != nullptr) {
                    glSurface_->hide();
                }
            }, Qt::QueuedConnection);
        });
        glSurface_->show();
    }
    */

    // S3：渲染器在窗口构建期创建，尺寸与后端在首次布局/首帧前配置。
    ensureRenderer();

    const PlayerUiCapabilities caps = uiCore_.capabilities();

    // 视频直接呈现到原生子窗口时，工具条必须同为原生子窗口才能盖在视频之上；
    // 而原生子窗口在 X11/Wayland 上无法合成 alpha（深度 32 只映射不绘制），
    // Windows 下 ARGB 子窗口同样不可用，故统一退化为不透明模式（不做淡入淡出）。
    const QString platform = QGuiApplication::platformName();
    const bool directVideoSurface =
        platform == QLatin1String("xcb")
        || platform == QLatin1String("wayland")
        || platform == QLatin1String("eglfs")
        || platform == QLatin1String("linuxfb")
        || platform == QLatin1String("minimal")
        || (platform == QLatin1String("windows")
            && qgetenv("SYNC_RENDER_BACKEND") == QByteArrayLiteral("d3d11"));
    const bool opaqueBars = !composited_ || directVideoSurface;

    // 右上角浮动工具条：直接复用 SuperPlayer FloatingToolbar（网络/副屏/设置/MIDI/播放列表）
    floatingToolbar_ = new FloatingToolbar(videoHost_, opaqueBars);
    floatingToolbar_->setToolEnabled(FloatingToolbar::Tool::Settings, true);
    floatingToolbar_->setToolEnabled(FloatingToolbar::Tool::Midi, false);
    floatingToolbar_->setAutoHideEnabled(toolbarAutoHide_);
    floatingToolbar_->setNetworkOnline(false);
    QObject::connect(floatingToolbar_, &FloatingToolbar::secondaryToggled,
                     this, &PlayerWindow::toggleSecondaryOutput);
    QObject::connect(floatingToolbar_, &FloatingToolbar::playlistToolRequested, this,
                     [this] { setMaterialPanelVisible(!materialPanelVisible_); });
    QObject::connect(floatingToolbar_, &FloatingToolbar::settingsToolRequested, this,
                     &PlayerWindow::openConfigEditor);

    // 底部播放控制条：直接复用 SuperPlayer PlaybackControlBar
    controlBar_ = new PlaybackControlBar(videoHost_, opaqueBars);
    // 无合成器平台（RK X11/eglfs）不支持原生子窗口的透明度淡入淡出：
    // 叠加 QGraphicsOpacityEffect 后窗口只映射不绘制，表现为工具栏“消失”。
    if (opaqueBars) {
        controlBar_->setFadeEnabled(false);
        if (floatingToolbar_ != nullptr) {
            floatingToolbar_->setFadeEnabled(false);
        }
    }
    // [LEGACY-S4] 控制条不再直连 MediaPlayer：
    // [LEGACY-S4] controlBar_->attachPlayer(runtime_.mediaPlayer());
    // [LEGACY-S4] connect(&runtime_, &PlayerRuntime::mediaPlayerChanged, ... attachPlayer ...);
    // 状态与进度统一由运行时快照驱动，控制条只读快照。
    QObject::connect(&runtime_, &PlayerRuntime::playbackStateChanged, this,
                     [this](int state, qint64 positionUs, bool, bool, bool) {
                         if (controlBar_ == nullptr)
                             return;
                         PlaybackControlBar::ViewState view;
                         switch (static_cast<sdk::PlayerPortState>(state)) {
                         case sdk::PlayerPortState::Playing:
                             view.state = 1;
                             break;
                         case sdk::PlayerPortState::Paused:
                             view.state = 2;
                             break;
                         case sdk::PlayerPortState::Error:
                             view.state = 3;
                             break;
                         default:
                             view.state = 0;
                             break;
                         }
                         view.position = double(positionUs) / 1000000.0;
                         view.duration = double(runtime_.durationUs()) / 1000000.0;
                         view.volume = runtime_.volume();
                         view.muted = runtime_.muted();
                         controlBar_->applyViewState(view);
                     });
    controlBar_->setLoopMode(sp::LoopMode::ListLoop);
    controlBar_->setAutoHideEnabled(toolbarAutoHide_);
    controlBar_->setFileEnabled(true);
    controlBar_->setSnapshotEnabled(false);
    // 播放列表循环模式由主播端决定，所有端按同一列表顺序同步跟随。
    QObject::connect(controlBar_, &PlaybackControlBar::loopModeChanged, this,
                     [this](int mode) { runtime_.setLoopMode(mode); });
    // 分播跟随主播循环模式：房间镜像变化时刷新下拉显示（阻断回环，不触发再次下发）。
    QObject::connect(&runtime_, &PlayerRuntime::loopModeChanged, this,
                     [this](int mode) {
                         const QSignalBlocker blocker(controlBar_);
                         controlBar_->setLoopMode(static_cast<sp::LoopMode>(mode));
                     });
    // 同步播放统一由主播控制：定位与跳转默认禁用；
    // 仅 Sync-Lock 主播端在打开对应开关后由 applySeekRateControls() 放开。
    if (!caps.canControlPlayback) {
        controlBar_->setControlEnabled(QStringLiteral("play"), false);
        controlBar_->setControlEnabled(QStringLiteral("pause"), false);
        controlBar_->setControlEnabled(QStringLiteral("stop"), false);
        controlBar_->setControlEnabled(QStringLiteral("prev"), false);
        controlBar_->setControlEnabled(QStringLiteral("next"), false);
        // 循环模式由主播端决定并随房间下发，分播本地切换不会同步，禁用避免状态误导。
        controlBar_->setControlEnabled(QStringLiteral("loop"), false);
    }

    QObject::connect(controlBar_, &PlaybackControlBar::playRequested, this,
                     [this] { sendHostCommand(3); });
    QObject::connect(controlBar_, &PlaybackControlBar::pauseRequested, this,
                     [this] { sendHostCommand(4); });
    QObject::connect(controlBar_, &PlaybackControlBar::stopRequested, this,
                     [this] { sendHostCommand(5); });
    QObject::connect(controlBar_, &PlaybackControlBar::previousRequested, this,
                     [this] { playAdjacentMaterial(-1); });
    QObject::connect(controlBar_, &PlaybackControlBar::nextRequested, this,
                     [this] { playAdjacentMaterial(1); });
    QObject::connect(controlBar_, &PlaybackControlBar::snapshotRequested, this,
                     &PlayerWindow::saveSnapshot);
    QObject::connect(controlBar_, &PlaybackControlBar::fileRequested, this,
                     &PlayerWindow::chooseLocalFiles);
    QObject::connect(controlBar_, &PlaybackControlBar::playlistRequested, this,
                     &PlayerWindow::toggleLocalPlaylist);
    QObject::connect(controlBar_, &PlaybackControlBar::fullscreenRequested, this,
                     &PlayerWindow::toggleFullScreen);
    QObject::connect(controlBar_, &PlaybackControlBar::volumeChanged, this,
                     [this](int volume) { runtime_.setVolume(volume, true); });
    QObject::connect(controlBar_, &PlaybackControlBar::mutedChanged, this,
                     [this](bool muted) { runtime_.setMuted(muted, true); });
    // 定位与倍速经运行时转给控制器，再由控制器转发播放端口；控制条不再直调播放器。
    QObject::connect(controlBar_, &PlaybackControlBar::seekRequested, this,
                     [this](double seconds) {
                         runtime_.seekTo(protocol::PositionUs(seconds * 1000000.0));
                     });

    // Sync-Lock 主播端 ±5s/±10s 跳转（是否可用由 applySeekRateControls 控制）。
    QObject::connect(controlBar_, &PlaybackControlBar::jumpBackwardRequested, this,
                     [this](double delta) {
                         const qint64 cur = static_cast<qint64>(runtime_.positionUs());
                         const qint64 target = cur - static_cast<qint64>(delta * 1e6);
                         runtime_.seekTo(protocol::PositionUs(target > 0 ? target : 0));
                     });
    QObject::connect(controlBar_, &PlaybackControlBar::jumpForwardRequested, this,
                     [this](double delta) {
                         const qint64 cur = static_cast<qint64>(runtime_.positionUs());
                         const qint64 dur = static_cast<qint64>(runtime_.durationUs());
                         qint64 target = cur + static_cast<qint64>(delta * 1e6);
                         if (dur > 0 && target > dur - 50000) { target = dur - 50000; }
                         runtime_.seekTo(protocol::PositionUs(target > 0 ? target : 0));
                     });
    QObject::connect(controlBar_, &PlaybackControlBar::rateRequested, this,
                     [this](double rate) { runtime_.setPlaybackRate(rate); });
    // 逐帧步进：仅暂停态 + 主播 + Sync-Lock + seek 开关；按钮已先行禁用，这里再兜一层。
    QObject::connect(controlBar_, &PlaybackControlBar::stepBackwardRequested, this, [this] {
        if (!uiCore_.capabilities().canSeek)
            return;
        if (runtime_.playerPortState() != sdk::PlayerPortState::Paused)
            return;
        runtime_.stepFrameBackward();
    });
    QObject::connect(controlBar_, &PlaybackControlBar::stepForwardRequested, this, [this] {
        if (!uiCore_.capabilities().canSeek)
            return;
        if (runtime_.playerPortState() != sdk::PlayerPortState::Paused)
            return;
        runtime_.stepFrameForward();
    });

    // 开关或会话模式变化后，重新计算控制条可用性。
    QObject::connect(&runtime_, &PlayerRuntime::seekRateCapabilityChanged, this,
                     [this] { applySeekRateControls(); });
    applySeekRateControls();

    toastLabel_ = new QLabel(this);
    toastLabel_->setObjectName(QStringLiteral("ToastLabel"));
    toastLabel_->setAlignment(Qt::AlignCenter);
    toastLabel_->setWordWrap(true);
    toastLabel_->setMaximumWidth(560);
    toastLabel_->hide();

    // 画面左上角素材名提示：挂到视频宿主下，确保始终在画面/GL 面之上；
    // 素材加载完成或切换素材时显示，5 秒后自动隐藏。
    materialNameLabel_ = new QLabel(videoHost_);
    materialNameLabel_->setObjectName(QStringLiteral("MaterialNameLabel"));
    materialNameLabel_->setAttribute(Qt::WA_TransparentForMouseEvents);
    materialNameLabel_->hide();
    materialHintTimer_ = new QTimer(this);
    materialHintTimer_->setSingleShot(true);
    materialHintTimer_->setInterval(5000);
    QObject::connect(materialHintTimer_, &QTimer::timeout, this, [this] {
        // 下载进度占用该提示位时不要自动隐藏。
        if (downloadHintActive_) {
            return;
        }
        if (materialNameLabel_ != nullptr) {
            materialNameLabel_->hide();
        }
    });

    transferLabel_ = new QLabel(this);
    transferLabel_->setObjectName(QStringLiteral("TransferLabel"));
    transferLabel_->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    transferLabel_->setAttribute(Qt::WA_TransparentForMouseEvents);
    transferLabel_->hide();

    syncLabel_ = new QLabel(this);
    syncLabel_->setObjectName(QStringLiteral("SyncLabel"));
    syncLabel_->setAttribute(Qt::WA_TransparentForMouseEvents);
    syncLabel_->setStyleSheet(QStringLiteral(
        "background: rgba(0, 0, 0, 180); color: #e8e8e8; border-radius: 6px;"
        "padding: 8px 10px; font-family: Consolas, 'Courier New', 'DejaVu Sans Mono', monospace;"
        "font-size: 12px;"));
    syncLabel_->hide();

    syncTimer_ = new QTimer(this);
    syncTimer_->setInterval(100);
    QObject::connect(syncTimer_, &QTimer::timeout, this, [this] {
        if (syncLabel_ == nullptr || !syncLabel_->isVisible()) {
            return;
        }
        syncLabel_->setText(runtime_.debugSyncText());
        syncLabel_->adjustSize();
        const QRect video = videoRect();
        // 素材名提示在左上角，调试面板下移避免遮挡。
        syncLabel_->move(video.x() + 12, video.y() + 44);
        syncLabel_->raise();
    });
}

void PlayerWindow::buildTitleBar()
{
    titleBar_ = new WindowTitleBar(this);
    titleBar_->setTitle(windowTitle());

    // 标题栏正中：8 个房间标签（空闲可切换、有人高亮、显示分播数量）。
    roomTabs_ = new RoomTabsBar(titleBar_);
    titleBar_->setCenterWidget(roomTabs_);
    QObject::connect(roomTabs_, &RoomTabsBar::roomActivated, this,
                     [this](quint32 roomId) {
                         // 角色权限与切房门禁统一由播放者核心判定，界面只展示提示。
                         const auto result = uiCore_.requestRoomSwitch(roomId);
                         if (result.notice == PlayerUiNotice::Toast) {
                             showToast(result.text);
                         }
                     });
    updateRoomTabs();

    QObject::connect(titleBar_, &WindowTitleBar::menuRequested,
                     this, &PlayerWindow::showSystemMenu);
    QObject::connect(titleBar_, &WindowTitleBar::minimizeRequested,
                     this, &QWidget::showMinimized);
    QObject::connect(titleBar_, &WindowTitleBar::maximizeRequested,
                     this, &PlayerWindow::toggleMaximized);
    QObject::connect(titleBar_, &WindowTitleBar::stayOnTopToggled,
                     this, &PlayerWindow::setStayOnTop);
    QObject::connect(titleBar_, &WindowTitleBar::closeRequested,
                     this, &QWidget::close);
}

void PlayerWindow::buildMaterialPanel()
{
    const bool host = uiCore_.capabilities().canSelectMaterial;

    // 素材库改为独立子窗口（与服务器端素材库一致）：无边框工具窗 + 自绘标题栏，
    // 内容是“素材 / 灯光文件”两个只读明细表，关闭不影响主窗口。
    materialPanel_ = new QWidget(this, Qt::Tool | Qt::FramelessWindowHint);
    materialPanel_->setObjectName(QStringLiteral("MaterialPanel"));
    materialPanel_->setAttribute(Qt::WA_StyledBackground, true);
    materialPanel_->setWindowTitle(QStringLiteral("素材库（只读）"));
    materialPanel_->installEventFilter(this);
    materialPanel_->resize(980, 600);

    auto* rootLayout = new QVBoxLayout(materialPanel_);
    rootLayout->setContentsMargins(0, 0, 0, 0);
    rootLayout->setSpacing(0);

    // 自绘标题栏：与服务器素材库子窗口同款（按住拖动移动窗口 + 右上角关闭）。
    materialHeader_ = new QWidget(materialPanel_);
    materialHeader_->setObjectName(QStringLiteral("MaterialHeader"));
    materialHeader_->setFixedHeight(36);
    materialHeader_->installEventFilter(this);
    auto* headerLayout = new QHBoxLayout(materialHeader_);
    headerLayout->setContentsMargins(12, 0, 6, 0);
    headerLayout->setSpacing(8);
    auto* title = new QLabel(QStringLiteral("素材库（只读）"), materialHeader_);
    title->setObjectName(QStringLiteral("PanelTitle"));
    title->installEventFilter(this);
    headerLayout->addWidget(title);
    headerLayout->addStretch();
    auto* closeButton = new QPushButton(QStringLiteral("×"), materialHeader_);
    closeButton->setObjectName(QStringLiteral("ToolButton"));
    closeButton->setToolTip(QStringLiteral("关闭"));
    closeButton->setFocusPolicy(Qt::NoFocus);
    QObject::connect(closeButton, &QPushButton::clicked, this,
                     [this] { setMaterialPanelVisible(false); });
    headerLayout->addWidget(closeButton);
    rootLayout->addWidget(materialHeader_);

    auto* body = new QWidget(materialPanel_);
    auto* layout = new QVBoxLayout(body);
    layout->setContentsMargins(12, 10, 12, 12);
    layout->setSpacing(8);

    currentMaterialLabel_ = new QLabel(QStringLiteral("当前素材：无"), body);
    currentMaterialLabel_->setObjectName(QStringLiteral("HintLabel"));
    currentMaterialLabel_->setWordWrap(true);
    layout->addWidget(currentMaterialLabel_);

    materialStatusLabel_ = new QLabel(QStringLiteral("等待同步素材列表"), body);
    materialStatusLabel_->setObjectName(QStringLiteral("HintLabel"));
    materialStatusLabel_->setWordWrap(true);
    materialStatusLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(materialStatusLabel_);

    auto* tabs = new QTabWidget(body);

    // 素材明细表：名称 / 大小 / 状态，只读。
    materialList_ = new QTableWidget(tabs);
    materialList_->setObjectName(QStringLiteral("MaterialList"));
    materialList_->setColumnCount(3);
    materialList_->setHorizontalHeaderLabels(
        {QStringLiteral("素材名称"), QStringLiteral("大小（字节）"), QStringLiteral("状态")});
    materialList_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    materialList_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    materialList_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    materialList_->verticalHeader()->setVisible(false);
    materialList_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    materialList_->setSelectionMode(QAbstractItemView::SingleSelection);
    materialList_->setSelectionBehavior(QAbstractItemView::SelectRows);
    materialList_->setAlternatingRowColors(true);
    // 用户手动点选才更新“选中素材”；程序性 setCurrentCell（跟随当前播放项）在重建期间
    // 已 blockSignals，不会污染这个值。
    QObject::connect(materialList_, &QTableWidget::itemSelectionChanged, this, [this] {
        if (materialList_ != nullptr && materialList_->signalsBlocked()) {
            return;
        }
        userPickedMaterialHash_ = selectedMaterialHash();
        updateMaterialButtons();
    });
    tabs->addTab(materialList_, QStringLiteral("素材"));

    // 灯光文件明细表：文件名 / 关联素材 / 帧率 / 域 / 时间长度 / 起播点 / 停止点 / 大小 / 状态。
    lightingList_ = new QTableWidget(tabs);
    lightingList_->setObjectName(QStringLiteral("LightingList"));
    lightingList_->setColumnCount(9);
    lightingList_->setHorizontalHeaderLabels(
        {QStringLiteral("文件名称"), QStringLiteral("关联素材"), QStringLiteral("帧率"),
         QStringLiteral("域"), QStringLiteral("时间长度"), QStringLiteral("起播点"),
         QStringLiteral("停止点"), QStringLiteral("大小（字节）"), QStringLiteral("状态")});
    lightingList_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    for (int column = 1; column < 9; ++column) {
        lightingList_->horizontalHeader()->setSectionResizeMode(column,
                                                               QHeaderView::ResizeToContents);
    }
    lightingList_->verticalHeader()->setVisible(false);
    lightingList_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    lightingList_->setSelectionMode(QAbstractItemView::SingleSelection);
    lightingList_->setSelectionBehavior(QAbstractItemView::SelectRows);
    lightingList_->setAlternatingRowColors(true);
    lightingList_->setToolTip(QStringLiteral("由服务器同步的灯光文件，只读"));
    tabs->addTab(lightingList_, QStringLiteral("灯光文件"));
    layout->addWidget(tabs, 1);

    // 素材库只读：不再提供任何写入口（添加/删除/取消上传/重试同步），
    // 素材由服务器统一管理；这里只保留主播端“选择播放”用于切换本机播放内容。
    if (host) {
        auto* operationLayout = new QHBoxLayout();
        selectMaterialButton_ = new QPushButton(QStringLiteral("选择播放"), body);
        selectMaterialButton_->setFocusPolicy(Qt::NoFocus);
        QObject::connect(selectMaterialButton_, &QPushButton::clicked,
                         this, &PlayerWindow::selectListedMaterial);
        operationLayout->addWidget(selectMaterialButton_);
        operationLayout->addStretch();
        layout->addLayout(operationLayout);

        QObject::connect(materialList_, &QTableWidget::cellDoubleClicked,
                         this, [this](int, int) { selectListedMaterial(); });
        updateMaterialButtons();
    }

    rootLayout->addWidget(body, 1);
    materialPanel_->hide();
    refreshLightingList();
}

void PlayerWindow::layoutChildren()
{
    const QRect content = contentRect();
    const int titleHeight = titleBarHeight();

    if (titleBar_ != nullptr) {
        titleBar_->setVisible(titleHeight > 0);
        if (titleHeight > 0) {
            titleBar_->setGeometry(content.x(), content.y(), content.width(), titleHeight);
            titleBar_->raise();
        }
    }

    // 素材库已改为独立子窗口（顶层窗口），主窗口内不再为它预留占位。
    if (materialPanel_ != nullptr && materialPanelVisible_ && !materialPanel_->isWindow()) {
        const int panelWidth = qBound(300, width() / 3, 380);
        const int top = content.y() + titleHeight;
        materialPanel_->setGeometry(content.x() + content.width() - panelWidth, top,
                                    panelWidth, content.height() - titleHeight);
        materialPanel_->raise();
    }

    if (videoHost_ != nullptr) {
        videoHost_->setGeometry(videoRect());
        videoHost_->raise();
    }
    // EGL 直绘面铺满视频区；工具条晚于它创建，天然位于其上层。
    // 必须等首帧真正呈现后再显示该原生子窗口：无合成器的 X11 下，
    // 未绘制的原生子窗口会直接透出桌面（启动瞬间表现为窗口透明）。
    if (eglSurface_ != nullptr && videoHost_ != nullptr) {
        eglSurface_->setGeometry(videoHost_->rect());
#if defined(Q_OS_LINUX)
        if (rendererPresentsToWindow_ && rendererHasFrame_) {
            eglSurface_->show();
            // 直绘面是原生子窗口，映射后会被抬到最上层，必须压回工具条下方。
            eglSurface_->lower();
        } else {
            eglSurface_->hide();
        }
#endif
    }
    if (controlBar_ != nullptr) {
        controlBar_->raise();
    }
    if (floatingToolbar_ != nullptr) {
        floatingToolbar_->raise();
    }
    // [LEGACY-S3] 旧 GL 呈现面的几何同步，按原样保留但不执行。
    /*
    if (glSurface_ != nullptr && videoHost_ != nullptr) {
        glSurface_->setGeometry(videoHost_->rect());
        glSurface_->lower();
    }
    */
    // S3：窗口尺寸变化时重配渲染目标（离屏按期望尺寸、D3D11 调整交换链）。
    configureRenderer();

    layoutTransferLabel();

    if (toastLabel_ != nullptr && toastLabel_->isVisible()) {
        const QRect video = videoRect();
        toastLabel_->adjustSize();
        toastLabel_->move(video.x() + qMax(8, (video.width() - toastLabel_->width()) / 2),
                          video.y() + 16);
        toastLabel_->raise();
    }

    if (materialNameLabel_ != nullptr && materialNameLabel_->isVisible()) {
        // 标签父控件是 videoHost_，坐标相对视频区，固定左上角。
        materialNameLabel_->adjustSize();
        materialNameLabel_->move(12, 12);
        materialNameLabel_->raise();
    }

    if (syncLabel_ != nullptr && syncLabel_->isVisible()) {
        const QRect video = videoRect();
        syncLabel_->adjustSize();
        // 素材名提示在左上角，调试面板下移避免遮挡。
        syncLabel_->move(video.x() + 12, video.y() + 44);
        syncLabel_->raise();
    }

    // 把视频区尺寸（设备像素）下发给解码端：解码线程按这个框一次缩放到位，
    // UI 线程不再对 4K 原图做双线性缩放。尺寸不变时下层直接忽略。
    const QSize target = playbackTargetBox();
    if (!target.isEmpty()) {
        if (target != lastVideoTargetBox_) {
            lastVideoTargetBox_ = target;
            const QSize screenPixels = currentScreenPixels();
            const qreal dpr = devicePixelRatioF() > 0.0 ? devicePixelRatioF() : 1.0;
            const QSize screenLogical(qRound(screenPixels.width() / dpr),
                                      qRound(screenPixels.height() / dpr));
            // [LEGACY-S3] 旧判断：glSurface_ 就绪即视为 GPU 直绘可用。
            /*
            const bool gpuReady = glSurface_ != nullptr && glSurface_->isReady();
            */
            // S3：渲染器直接呈现在窗口上（D3D11）时，出画上限才放宽到 4K。
            const bool gpuReady = rendererPresentsToWindow_ && !gpuDisabledByEnv_;
            // GPU 模式下纹理仍是源分辨率，只是着色器缩放到显示区，这里分开写清楚，
            // 避免把“显示区尺寸”误读成解码分辨率。
            SP_LOG_INFO(
                QStringLiteral("Ui"),
                (gpuReady
                     ? QStringLiteral("出画：GPU 直绘，纹理按源分辨率，显示 %1x%2"
                                      "（屏幕 %3x%4 @%5%，4K=%6）")
                     : QStringLiteral("出画：CPU 转换缩放到 %1x%2"
                                      "（屏幕 %3x%4 @%5%，4K=%6）"))
                    .arg(target.width())
                    .arg(target.height())
                    .arg(screenLogical.width())
                    .arg(screenLogical.height())
                    .arg(qRound(dpr * 100.0))
                    .arg(screenPixels.height() >= 2160 ? QStringLiteral("是")
                                                       : QStringLiteral("否")));
        }
        runtime_.setVideoOutputSize(target);
    }

    // 边框覆盖层放在最上层，保证视频/素材面板都盖不住窗口描边。
    if (frameOverlay_ != nullptr) {
        frameOverlay_->setGeometry(content);
        const bool showBorder = !isFullScreen() && !opaqueWindow_;
        frameOverlay_->setVisible(showBorder);
        if (showBorder) {
            frameOverlay_->raise();
        }
    }
}

QSize PlayerWindow::currentScreenPixels() const
{
    const QScreen* screen = windowHandle() != nullptr
        ? windowHandle()->screen()
        : QGuiApplication::primaryScreen();
    if (screen == nullptr) {
        return QSize();
    }
    const qreal screenDpr = screen->devicePixelRatio() > 0.0 ? screen->devicePixelRatio() : 1.0;
    return QSize(qRound(screen->size().width() * screenDpr),
                 qRound(screen->size().height() * screenDpr));
}

QSize PlayerWindow::playbackTargetBox() const
{
    if (videoHost_ == nullptr) {
        return QSize();
    }
    const qreal dpr = devicePixelRatioF() > 0.0 ? devicePixelRatioF() : 1.0;
    const QSize area(qRound(videoHost_->width() * dpr), qRound(videoHost_->height() * dpr));
    if (area.isEmpty()) {
        return area;
    }

    // 出画上限统一按 4K 配置，再按当前窗口所在显示屏（含副屏）的原生分辨率降级；
    // GPU 直绘不可用时继续限在 1080P，避免软件缩放把界面线程拖死。
    // [LEGACY-S3] 旧判断：glSurface_ 就绪即视为 GPU 直绘可用。
    /*
    const bool gpuReady = glSurface_ != nullptr && glSurface_->isReady() && !gpuDisabledByEnv_;
    */
    const bool gpuReady = rendererPresentsToWindow_ && !gpuDisabledByEnv_;
    const QSize screenPixels = currentScreenPixels();
    int capWidth = 3840;
    int capHeight = 2160;
    if (!screenPixels.isEmpty()) {
        // 屏幕比 4K 更大也只按 4K 出画；比 4K 小则按屏幕原生分辨率降级。
        capWidth = qMin(capWidth, screenPixels.width());
        capHeight = qMin(capHeight, screenPixels.height());
    }
    if (!gpuReady) {
        capWidth = qMin(capWidth, 1920);
        capHeight = qMin(capHeight, 1080);
    }
    return QSize(qMin(area.width(), capWidth), qMin(area.height(), capHeight));
}

QRect PlayerWindow::contentRect() const
{
    const int margin = (isMaximized() || isFullScreen()) ? 0 : kFrameMargin;
    return rect().adjusted(margin, margin, -margin, -margin);
}

int PlayerWindow::titleBarHeight() const
{
    return isFullScreen() ? 0 : kTitleBarHeight;
}

QRect PlayerWindow::videoRect() const
{
    const QRect content = contentRect();
    const int titleHeight = titleBarHeight();
    const int panelWidth = (materialPanelVisible_ && materialPanel_ != nullptr &&
                            !materialPanel_->isWindow())
        ? materialPanel_->width()
        : 0;
    // 视频区是不透明子控件（GPU 直绘时整块纹理，且会盖住窗口描边），
    // 非最大化/全屏且窗口有圆角时按半径缩进，让窗口自己画的边框与圆角始终露在外面。
    const int inset =
        (isMaximized() || isFullScreen() || opaqueWindow_) ? 0 : kCornerRadius;
    return QRect(content.x() + inset, content.y() + titleHeight,
                 qMax(0, content.width() - panelWidth - 2 * inset),
                 qMax(0, content.height() - titleHeight - inset));
}

void PlayerWindow::paintEvent(QPaintEvent* event)
{
    (void)event;
    QElapsedTimer paintTimer;
    paintTimer.start();
    QSize targetSize;
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

        const QRect content = contentRect();
        if (content.isEmpty()) {
            return;
        }

        // 不透明窗口没有圆角外沿，先把整个窗口涂黑，避免缩放时露出后景。
        if (opaqueWindow_) {
            painter.fillRect(rect(), Qt::black);
        }

        QPainterPath clip;
        if (isFullScreen() || opaqueWindow_) {
            clip.addRect(QRectF(content));
        } else {
            clip.addRoundedRect(QRectF(content).adjusted(0.5, 0.5, -0.5, -0.5),
                                kCornerRadius, kCornerRadius);
        }
        painter.setClipPath(clip);
        painter.fillRect(content, Qt::black);

        const QRect area = videoRect();
        // S3：画面来源改为渲染器的离屏结果；D3D11 直绘时返回空，由渲染器自己上屏。
        const QImage* image = renderedImage();
        if (image != nullptr && !image->isNull() && !area.isEmpty()) {
            const QSize target = image->size().scaled(area.size(), Qt::KeepAspectRatio);
            const QRect destination(QPoint(area.x() + (area.width() - target.width()) / 2,
                                           area.y() + (area.height() - target.height()) / 2),
                                    target);
            painter.drawImage(destination, *image);
            targetSize = target;
        }
        // [LEGACY-S3] 旧路径：直接用 frame_ 绘制（原样保留，不执行）。
        /*
        const QRect area = videoRect();
        if (!frame_.isNull() && !area.isEmpty()) {
            const QSize target = frame_.size().scaled(area.size(), Qt::KeepAspectRatio);
            const QRect destination(QPoint(area.x() + (area.width() - target.width()) / 2,
                                           area.y() + (area.height() - target.height()) / 2),
                                    target);
            painter.drawImage(destination, frame_);
            targetSize = target;
        }
        */

        painter.setClipping(false);
        if (!isFullScreen() && !opaqueWindow_) {
            painter.setBrush(Qt::NoBrush);
            painter.setPen(QPen(QColor(255, 255, 255, 26), 1.0));
            painter.drawRoundedRect(QRectF(content).adjusted(0.5, 0.5, -0.5, -0.5),
                                    kCornerRadius, kCornerRadius);
        }
    }

    // 诊断：绘制耗时。解码端已把画面缩放到显示尺寸，正常情况下这里应接近 1:1 拷贝；
    // 若仍偏大，说明 UI 线程仍在做缩放/合成（可能是窗口 DPR 或副屏）。
    const qint64 paintUs = paintTimer.nsecsElapsed() / 1000;
    const QImage* paintedImage = renderedImage();
    if (paintedImage != nullptr && !paintedImage->isNull()) {
        ++paintFrames_;
        paintTotalUs_ += paintUs;
        paintMaxUs_ = qMax(paintMaxUs_, paintUs);
    }
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (paintFrames_ > 0 && nowMs - paintDiagLastMs_ >= 2000) {
        paintDiagLastMs_ = nowMs;
        SP_LOG_DEBUG(QStringLiteral("Ui"),
                     QStringLiteral("绘制耗时：平均 %1 ms，最大 %2 ms（%3 帧，图像 %4x%5 → 窗口内 %6x%7）")
                         .arg(double(paintTotalUs_) / 1000.0 / double(paintFrames_), 0, 'f', 2)
                         .arg(double(paintMaxUs_) / 1000.0, 0, 'f', 2)
                         .arg(paintFrames_)
                         .arg(paintedImage->width())
                         .arg(paintedImage->height())
                         .arg(targetSize.width())
                         .arg(targetSize.height()));
        paintFrames_ = 0;
        paintTotalUs_ = 0;
        paintMaxUs_ = 0;
    }

    // 诊断：画面帧已到但迟迟没绘制出来，说明窗口绘制跟不上呈现（会表现为画面落后）。
    // 保留期/停止后 frameArrivedMs_ 已清零，不再用旧时间戳误报“落后几十秒”。
    if (frameArrivedMs_ > 0 && !holdingLastFrame_) {
        const qint64 lagMs = nowMs - frameArrivedMs_;
        if (lagMs >= 200 && nowMs - paintLagLoggedMs_ >= 2000) {
            paintLagLoggedMs_ = nowMs;
            SP_LOG_DEBUG(QStringLiteral("Ui"),
                         QStringLiteral("窗口绘制落后：最近一帧已到达 %1 ms 才绘制").arg(lagMs));
        }
    }
}

Qt::Edges PlayerWindow::edgesAt(const QPoint& pos) const
{
    Qt::Edges edges;
    if (isMaximized() || isFullScreen()) {
        return edges;
    }
    if (pos.x() <= kFrameMargin) {
        edges |= Qt::LeftEdge;
    }
    if (pos.x() >= width() - kFrameMargin - 1) {
        edges |= Qt::RightEdge;
    }
    if (pos.y() <= kFrameMargin) {
        edges |= Qt::TopEdge;
    }
    if (pos.y() >= height() - kFrameMargin - 1) {
        edges |= Qt::BottomEdge;
    }
    return edges;
}

void PlayerWindow::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_F12) {
        toggleSyncOverlay();
        return;
    }
    // 逐帧步进：A 后退一帧、D 前进一帧；仅暂停态 + 主播 + Sync-Lock + seek 开关。
    // 未满足条件时按键不生效（不触发其他动作）。
    if (event->key() == Qt::Key_A || event->key() == Qt::Key_D) {
        const bool allowed = uiCore_.capabilities().canSeek
            && runtime_.playerPortState() == sdk::PlayerPortState::Paused;
        if (allowed) {
            if (event->key() == Qt::Key_D) {
                runtime_.stepFrameForward();
            } else {
                runtime_.stepFrameBackward();
            }
        }
        return;
    }
    // F / F11 均为全屏切换（F 不再用于逐帧后退）。
    if (event->key() == Qt::Key_F11 || event->key() == Qt::Key_F) {
        toggleFullScreen();
        return;
    }
    if (event->key() == Qt::Key_Escape) {
        if (materialPanelVisible_) {
            setMaterialPanelVisible(false);
        } else if (isFullScreen()) {
            showNormal();
            revealToolbars();
            layoutChildren();
            update();
        }
        return;
    }
    QWidget::keyPressEvent(event);
}

void PlayerWindow::mouseDoubleClickEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        toggleFullScreen();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

void PlayerWindow::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        const Qt::Edges edges = edgesAt(event->pos());
        if (edges != Qt::Edges()) {
            if (QWindow* handle = windowHandle()) {
                handle->startSystemResize(edges);
            }
            event->accept();
            return;
        }
    }
    QWidget::mousePressEvent(event);
}

void PlayerWindow::mouseMoveEvent(QMouseEvent* event)
{
    const Qt::Edges edges = edgesAt(event->pos());
    if (edges == (Qt::LeftEdge | Qt::TopEdge) ||
        edges == (Qt::RightEdge | Qt::BottomEdge)) {
        setCursor(Qt::SizeFDiagCursor);
    } else if (edges == (Qt::RightEdge | Qt::TopEdge) ||
               edges == (Qt::LeftEdge | Qt::BottomEdge)) {
        setCursor(Qt::SizeBDiagCursor);
    } else if (edges & (Qt::LeftEdge | Qt::RightEdge)) {
        setCursor(Qt::SizeHorCursor);
    } else if (edges & (Qt::TopEdge | Qt::BottomEdge)) {
        setCursor(Qt::SizeVerCursor);
    } else {
        unsetCursor();
    }
    revealToolbars();
    QWidget::mouseMoveEvent(event);
}

void PlayerWindow::leaveEvent(QEvent* event)
{
    unsetCursor();
    QWidget::leaveEvent(event);
}

void PlayerWindow::enterEvent(QEvent* event)
{
    revealToolbars();
    QWidget::enterEvent(event);
}

void PlayerWindow::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    layoutChildren();
}

void PlayerWindow::changeEvent(QEvent* event)
{
    if (event->type() == QEvent::WindowTitleChange) {
        if (titleBar_ != nullptr) {
            titleBar_->setTitle(windowTitle());
        }
    } else if (event->type() == QEvent::WindowStateChange) {
        if (titleBar_ != nullptr) {
            titleBar_->setMaximized(isMaximized());
        }
        layoutChildren();
        update();
    }
    QWidget::changeEvent(event);
}

bool PlayerWindow::eventFilter(QObject* watched, QEvent* event)
{
    // 素材库子窗口自绘标题栏：按住拖动窗口（与服务器端素材库一致）。
    if (watched == materialHeader_) {
        switch (event->type()) {
        case QEvent::MouseButtonPress: {
            auto* mouse = static_cast<QMouseEvent*>(event);
            if (mouse->button() == Qt::LeftButton && materialPanel_ != nullptr) {
                materialDragging_ = true;
                materialDragOffset_ =
                    mouse->globalPos() - materialPanel_->frameGeometry().topLeft();
                return true;
            }
            break;
        }
        case QEvent::MouseMove: {
            auto* mouse = static_cast<QMouseEvent*>(event);
            if (materialDragging_ && (mouse->buttons() & Qt::LeftButton) != 0 &&
                materialPanel_ != nullptr) {
                materialPanel_->move(mouse->globalPos() - materialDragOffset_);
                return true;
            }
            break;
        }
        case QEvent::MouseButtonRelease:
            materialDragging_ = false;
            break;
        default:
            break;
        }
    }

    // 素材库子窗口：Esc 关闭（窗口独立后主窗口的 keyPressEvent 收不到）。
    if (watched == materialPanel_ && event->type() == QEvent::KeyPress &&
        static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        setMaterialPanelVisible(false);
        return true;
    }

    if (watched == videoHost_) {
        switch (event->type()) {
        case QEvent::Enter:
            // 悬停式显示：鼠标进入画面即显示当前素材名。
            videoHovered_ = true;
            showMaterialNameHint();
            revealToolbars();
            break;
        case QEvent::MouseMove:
            if (!videoHovered_) {
                videoHovered_ = true;
                showMaterialNameHint();
            }
            revealToolbars();
            break;
        case QEvent::Leave:
            // 移开画面后延时自动隐藏。
            videoHovered_ = false;
            if (materialHintTimer_ != nullptr && !downloadHintActive_) {
                materialHintTimer_->start(3000);
            }
            break;
        case QEvent::MouseButtonDblClick:
            if (static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
                toggleFullScreen();
                return true;
            }
            break;
        default:
            break;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void PlayerWindow::revealToolbars()
{
    if (floatingToolbar_ != nullptr) {
        floatingToolbar_->notifyActivity();
    }
    if (controlBar_ != nullptr) {
        controlBar_->notifyActivity();
    }
}

void PlayerWindow::setMaterialPanelVisible(bool visible)
{
    if (materialPanel_ == nullptr) {
        return;
    }
    materialPanelVisible_ = visible;
    if (visible) {
        // 每次打开都刷新，保证同步状态与素材/灯光明细是最新的。
        refreshMaterialList();
        refreshLightingList();
        if (!materialPanel_->isVisible()) {
            // 首次打开贴到主窗口右侧；之后由用户通过标题栏拖动，不再强制回位。
            const QScreen* screen = windowHandle() != nullptr
                ? windowHandle()->screen()
                : QGuiApplication::primaryScreen();
            const QRect available = screen != nullptr ? screen->availableGeometry() : QRect();
            const QSize panelSize = materialPanel_->size();
            int x = geometry().right() - panelSize.width() - 12;
            int y = geometry().top() + 48;
            if (!available.isEmpty()) {
                x = qBound(available.left(), x,
                           qMax(available.left(), available.right() - panelSize.width()));
                y = qBound(available.top(), y,
                           qMax(available.top(), available.bottom() - panelSize.height()));
            }
            materialPanel_->move(x, y);
        }
    }
    materialPanel_->setVisible(visible);
    if (visible) {
        materialPanel_->raise();
        materialPanel_->activateWindow();
    }
    layoutChildren();
    update();
    revealToolbars();
    SP_LOG_DEBUG(QStringLiteral("Ui"), visible ? QStringLiteral("展开素材库子窗口")
                                               : QStringLiteral("收起素材库子窗口"));
}

void PlayerWindow::openConfigEditor()
{
    if (configEditor_ == nullptr) {
        configEditor_ = new ConfigEditorWindow(this);
    }
    const QString path = QCoreApplication::instance() == nullptr
        ? QString()
        : QCoreApplication::instance()->property("syncplayer.configPath").toString();
    configEditor_->openFor(path);
}

void PlayerWindow::toggleFullScreen()
{
    if (isFullScreen()) {
        showNormal();
    } else {
        showFullScreen();
    }
    if (controlBar_ != nullptr) {
        controlBar_->setFullscreenActive(isFullScreen());
    }
    revealToolbars();
    layoutChildren();
    update();
}

void PlayerWindow::toggleMaximized()
{
    if (isMaximized()) {
        showNormal();
    } else {
        showMaximized();
    }
    if (titleBar_ != nullptr) {
        titleBar_->setMaximized(isMaximized());
    }
    layoutChildren();
}

void PlayerWindow::setStayOnTop(bool on)
{
    if (titleBar_ != nullptr) {
        titleBar_->setStayOnTopChecked(on);
    }
    if (topMost_ == on) {
        return;
    }

    topMost_ = on;
    const bool wasMaximized = isMaximized();
    const QRect restoreRect = wasMaximized ? QWidget::normalGeometry() : geometry();
    // 切换窗口标志会重建原生窗口，需要重新 show 并恢复几何/最大化状态
    setWindowFlag(Qt::WindowStaysOnTopHint, on);
    show();
    if (wasMaximized) {
        showMaximized();
    } else {
        setGeometry(restoreRect);
    }

    writeUiBool(QStringLiteral("ui/topmost"), on);
    SP_LOG_INFO(QStringLiteral("Ui"), on ? QStringLiteral("窗口置顶已开启")
                                         : QStringLiteral("窗口置顶已关闭"));
    revealToolbars();
}

QScreen* PlayerWindow::targetScreen() const
{
    const QList<QScreen*> screens = QGuiApplication::screens();
    if (secondaryScreenIndex_ >= 0 && secondaryScreenIndex_ < screens.size()) {
        return screens.at(secondaryScreenIndex_);
    }
    QScreen* primary = QGuiApplication::primaryScreen();
    for (QScreen* screen : screens) {
        if (screen != primary) {
            return screen;
        }
    }
    return nullptr;
}

void PlayerWindow::toggleSecondaryOutput(bool on)
{
    QScreen* screen = targetScreen();
    if (on && screen == nullptr) {
        secondaryEnabled_ = false;
        if (floatingToolbar_ != nullptr) {
            floatingToolbar_->setSecondaryActive(false);
        }
        showToast(QStringLiteral("未检测到副屏，无法开启副屏输出"));
        return;
    }

    secondaryEnabled_ = on;
    if (secondaryOutput_ == nullptr) {
        secondaryOutput_ = new VideoOutputWindow();
    }
    if (on) {
        // 副屏需要 CPU RGB 图：关闭 GPU 直绘，并重建为离屏渲染器。
        runtime_.setGpuRendering(false);
        gpuRenderEnabled_ = false;
        // [LEGACY-S3] 旧路径：隐藏 GL 呈现面（原样保留，不执行）。
        /*
        if (glSurface_ != nullptr) {
            glSurface_->hide();
        }
        */
        // [LEGACY-S3] 旧路径：直接把 frame_ 推给副屏（原样保留，不执行）。
        /*
        secondaryOutput_->setFrame(frame_);
        */
        if (renderer_) {
            renderer_->flush();
        }
        renderer_.reset();
        rendererPresentsToWindow_ = false;
        rendererConfigured_ = false;
        ensureRenderer();
        configureRenderer();
        const QImage* image = renderedImage();
        secondaryOutput_->setFrame(image != nullptr ? *image : QImage());
        secondaryOutput_->showOnScreen(screen);
        update();
    } else {
        secondaryOutput_->hide();
        // [LEGACY-S3] 旧路径：恢复 GL 直绘（原样保留，不执行）。
        /*
        if (glSurface_ != nullptr && glSurface_->isReady() && !gpuDisabledByEnv_) {
            gpuRenderEnabled_ = true;
            runtime_.setGpuRendering(true);
        }
        */
        if (renderer_) {
            renderer_->flush();
        }
        renderer_.reset();
        rendererConfigured_ = false;
        ensureRenderer();
        configureRenderer();
    }

    if (floatingToolbar_ != nullptr) {
        floatingToolbar_->setSecondaryActive(on);
    }
    SP_LOG_INFO(QStringLiteral("Output"), on ? QStringLiteral("副屏输出已开启")
                                             : QStringLiteral("副屏输出已关闭"));
    revealToolbars();
}

void PlayerWindow::showSystemMenu(const QPoint& globalPos)
{
    // 菜单可见性由播放者核心的能力表决定，界面只负责按能力渲染。
    const PlayerUiCapabilities caps = uiCore_.capabilities();

    QMenu menu(this);
    menu.setObjectName(QStringLiteral("SystemMenu"));

    QAction* openAction = nullptr;
    QAction* usbMaterialAction = nullptr;
    if (caps.canUseFileTool) {
        openAction = menu.addAction(QStringLiteral("打开素材…"));
        setMenuCheckState(openAction, false);
        usbMaterialAction = menu.addAction(QStringLiteral("添加U盘素材"));
        setMenuCheckState(usbMaterialAction, false);
    }

    QAction* materialAction = menu.addAction(QStringLiteral("素材列表"));
    setMenuCheckState(materialAction, materialPanelVisible_);

    // 房间号配置：主播和分播都可指定，0 表示由服务端自动分配。
    QAction* roomAction = menu.addAction(QStringLiteral("设置房间号…"));
    setMenuCheckState(roomAction, false);
    QObject::connect(roomAction, &QAction::triggered, this, [this] {
        bool ok = false;
        const int current = static_cast<int>(runtime_.roomId());
        const int room = QInputDialog::getInt(
            this, QStringLiteral("设置房间号"),
            QStringLiteral("房间号（0=自动分配空闲房间）："), current, 0, 9999, 1, &ok);
        if (!ok) {
            return;
        }
        const auto result = uiCore_.requestSetRoomId(static_cast<std::uint32_t>(room));
        if (result.notice == PlayerUiNotice::Toast) {
            showToast(result.text);
        }
    });

    // 被服务端踢出后停在“已连接、未进房”，用该入口手动重新进入当前房间。
    QAction* rejoinAction = menu.addAction(QStringLiteral("重新进入房间"));
    setMenuCheckState(rejoinAction, false);
    QObject::connect(rejoinAction, &QAction::triggered, this, [this] {
        const auto result = uiCore_.requestRejoinRoom();
        if (result.notice == PlayerUiNotice::Toast) {
            showToast(result.text);
        }
    });

    QAction* playAction = nullptr;
    QAction* pauseAction = nullptr;
    QAction* stopAction = nullptr;
    QAction* autoPlayAction = nullptr;
    if (!caps.isHost) {
        // 分播控制开关预留：开启代表该节点取得主播身份（接管），本版本仅留位不生效。
        QAction* takeoverAction = menu.addAction(QStringLiteral("接管控制（主播身份）"));
        takeoverAction->setEnabled(caps.canTakeOver);
        takeoverAction->setToolTip(
            caps.takeOverConfigured
                ? QStringLiteral("预留能力：配置已开启，接管协议尚未实现")
                : QStringLiteral(
                      "预留能力：需配置开启；开启后本端取得主播身份，须在轮次结束后切换"));
        setMenuCheckState(takeoverAction, caps.takeOverConfigured);
    }
    if (caps.canControlPlayback) {
        // 分播端不能发起播放控制，整组菜单直接省略
        QMenu* playbackMenu = menu.addMenu(QStringLiteral("播放"));
        setMenuCheckState(playbackMenu->menuAction(), false);
        playAction = playbackMenu->addAction(QStringLiteral("播放"));
        pauseAction = playbackMenu->addAction(QStringLiteral("暂停"));
        stopAction = playbackMenu->addAction(QStringLiteral("停止"));
        setMenuCheckState(playAction, false);
        setMenuCheckState(pauseAction, false);
        setMenuCheckState(stopAction, false);
    }
    if (caps.canUseAutoPlay) {
        // 自动播放：勾选后按播放列表顺序自动起播，取消即停止后续自动调度。
        autoPlayAction = menu.addAction(QStringLiteral("自动播放"));
        setMenuCheckState(autoPlayAction, runtime_.autoPlay());
    }

    if (caps.isHost) {
        // Sync-Lock 主播端独立开关：定位（进度条/±5s）与变速，默认关闭。
        const bool syncLock = runtime_.controller().syncStrictness() != 0;
        QAction* seekAction = menu.addAction(QStringLiteral("允许本端定位（Sync-Lock）"));
        seekAction->setCheckable(true);
        seekAction->setChecked(runtime_.seekEnabled());
        seekAction->setEnabled(syncLock);
        seekAction->setToolTip(syncLock
            ? QStringLiteral("开启后可拖动进度条与 ±5s 跳转")
            : QStringLiteral("仅 Sync-Lock 模式可用"));
        QObject::connect(seekAction, &QAction::triggered, this, [this](bool on) {
            runtime_.setSeekEnabled(on);
            writeUiBool(QStringLiteral("player/seekEnabled"), on);
            showToast(on ? QStringLiteral("本端定位已开启")
                         : QStringLiteral("本端定位已关闭"));
        });
        QAction* rateAction = menu.addAction(QStringLiteral("允许本端变速（Sync-Lock）"));
        rateAction->setCheckable(true);
        rateAction->setChecked(runtime_.rateEnabled());
        rateAction->setEnabled(syncLock);
        rateAction->setToolTip(syncLock
            ? QStringLiteral("开启后可调整播放倍速")
            : QStringLiteral("仅 Sync-Lock 模式可用"));
        QObject::connect(rateAction, &QAction::triggered, this, [this](bool on) {
            runtime_.setRateEnabled(on);
            writeUiBool(QStringLiteral("player/rateEnabled"), on);
            showToast(on ? QStringLiteral("本端变速已开启")
                         : QStringLiteral("本端变速已关闭"));
        });
    }

    // 同步起播：按"服务端裁决时刻 + 提前量"统一到点起播，主/分播同时出画。
    // 效果不佳可随时关闭，关闭后回到收到 Play 即起播。
    auto* syncStartAction = menu.addAction(QStringLiteral("同步起播"));
    syncStartAction->setCheckable(true);
    syncStartAction->setChecked(uiCore_.scheduledStartEnabled());
    QObject::connect(syncStartAction, &QAction::triggered, this, [this](bool on) {
        uiCore_.setScheduledStartEnabled(on);
        showToast(on ? QStringLiteral("同步起播已开启")
                     : QStringLiteral("同步起播已关闭（收到即起播）"));
    });

    menu.addSeparator();

    QMenu* outputMenu = menu.addMenu(QStringLiteral("副屏"));
    setMenuCheckState(outputMenu->menuAction(), false);
    auto* secondaryAction = outputMenu->addAction(QStringLiteral("开启副屏"));
    setMenuCheckState(secondaryAction, secondaryEnabled_);
    QObject::connect(secondaryAction, &QAction::triggered, this,
                     [this] { toggleSecondaryOutput(!secondaryEnabled_); });

    outputMenu->addSeparator();
    QMenu* screenMenu = outputMenu->addMenu(QStringLiteral("显示器"));
    setMenuCheckState(screenMenu->menuAction(), false);
    QAction* autoScreenAction = screenMenu->addAction(QStringLiteral("自动"));
    setMenuCheckState(autoScreenAction, secondaryScreenIndex_ < 0);
    QObject::connect(autoScreenAction, &QAction::triggered, this, [this] {
        secondaryScreenIndex_ = -1;
        if (secondaryEnabled_) {
            toggleSecondaryOutput(true);
        }
    });
    const QList<QScreen*> screens = QGuiApplication::screens();
    for (int i = 0; i < screens.size(); ++i) {
        QScreen* screen = screens.at(i);
        const QString name = screen == QGuiApplication::primaryScreen()
            ? QStringLiteral("主屏")
            : QStringLiteral("显示器 %1").arg(i + 1);
        QAction* action = screenMenu->addAction(name);
        setMenuCheckState(action, secondaryScreenIndex_ == i);
        QObject::connect(action, &QAction::triggered, this, [this, i] {
            secondaryScreenIndex_ = i;
            if (secondaryEnabled_) {
                toggleSecondaryOutput(true);
            }
        });
    }

    menu.addSeparator();

    QAction* autoHideAction = menu.addAction(QStringLiteral("自动隐藏工具条"));
    setMenuCheckState(autoHideAction, toolbarAutoHide_);

    QMenu* themeMenu = menu.addMenu(QStringLiteral("皮肤"));
    setMenuCheckState(themeMenu->menuAction(), false);
    const QString currentTheme = log::ThemeManager::currentThemeId();
    for (const log::ThemeInfo& theme : log::ThemeManager::themes()) {
        QAction* action = themeMenu->addAction(theme.name);
        action->setToolTip(theme.description);
        setMenuCheckState(action, theme.id == currentTheme);
        const QString id = theme.id;
        QObject::connect(action, &QAction::triggered, this,
                         [this, id] { applyTheme(id); });
    }

    QAction* logAction = menu.addAction(QStringLiteral("运行日志"));
    setMenuCheckState(logAction, false);
    QAction* fullScreenAction = menu.addAction(QStringLiteral("全屏"));
    setMenuCheckState(fullScreenAction, isFullScreen());
    QAction* startupFullscreenAction = nullptr;
    if (caps.canSetStartupFullscreen) {
        startupFullscreenAction = menu.addAction(QStringLiteral("启动时全屏"));
        setMenuCheckState(startupFullscreenAction, startupFullscreen_);
    }
    QAction* topMostAction = menu.addAction(QStringLiteral("置顶"));
    setMenuCheckState(topMostAction, topMost_);

    menu.addSeparator();
    QAction* aboutAction = menu.addAction(QStringLiteral("关于"));
    setMenuCheckState(aboutAction, false);

    QAction* chosen = menu.exec(globalPos);
    if (chosen == nullptr) {
        return;
    }

    if (chosen == openAction) {
        chooseMaterial();
    } else if (chosen == usbMaterialAction) {
        chooseUsbMaterials();
    } else if (chosen == materialAction) {
        setMaterialPanelVisible(!materialPanelVisible_);
    } else if (chosen == playAction) {
        sendHostCommand(static_cast<int>(protocol::CommandType::Play));
    } else if (chosen == pauseAction) {
        sendHostCommand(static_cast<int>(protocol::CommandType::Pause));
    } else if (chosen == stopAction) {
        sendHostCommand(static_cast<int>(protocol::CommandType::Stop));
    } else if (chosen == autoPlayAction) {
        uiCore_.toggleAutoPlay();
    } else if (chosen == autoHideAction) {
        toolbarAutoHide_ = !toolbarAutoHide_;
        if (floatingToolbar_ != nullptr) {
            floatingToolbar_->setAutoHideEnabled(toolbarAutoHide_);
        }
        if (controlBar_ != nullptr) {
            controlBar_->setAutoHideEnabled(toolbarAutoHide_);
        }
        writeUiBool(QStringLiteral("ui/toolbarAutoHide"), toolbarAutoHide_);
        revealToolbars();
    } else if (chosen == logAction) {
        toggleLogWindow();
    } else if (chosen == fullScreenAction) {
        toggleFullScreen();
    } else if (chosen == startupFullscreenAction) {
        startupFullscreen_ = !startupFullscreen_;
        writeUiBool(QStringLiteral("ui/startFullscreen"), startupFullscreen_);
        showToast(startupFullscreen_ ? QStringLiteral("已开启启动全屏（下次启动生效）")
                                     : QStringLiteral("已关闭启动全屏（下次启动生效）"));
    } else if (chosen == topMostAction) {
        setStayOnTop(!topMost_);
    } else if (chosen == aboutAction) {
        const QString role = caps.isHost ? QStringLiteral("主播")
                                         : QStringLiteral("分播");
        QMessageBox::about(
            this, QStringLiteral("关于 SyncPlayer"),
            QStringLiteral("SyncPlayer 同步播放器\n\n角色：%1\n服务器：%2:%3\n房间：%4\n连接：%5")
                .arg(role,
                     QString::fromStdString(runtime_.config().serverHost),
                     QString::number(runtime_.config().serverPort),
                     roomText(runtime_),
                     clientStateText(static_cast<sdk::ClientState>(clientState_))));
    }

    revealToolbars();
}

void PlayerWindow::updateNetworkIndicator()
{
    if (floatingToolbar_ == nullptr) {
        return;
    }
    // 指示灯只表示连接；房内/房外等待等文案来自播放者核心的只读视图。
    const PlayerUiNetworkView view = uiCore_.networkView(clientState_);
    floatingToolbar_->setNetworkOnline(view.online, view.tooltip);
}

void PlayerWindow::updateRoomTabs()
{
    if (roomTabs_ == nullptr) {
        return;
    }
    const PlayerUiRoomTabsView view = uiCore_.roomTabsView();
    roomTabs_->setCurrentRoom(static_cast<quint32>(view.currentRoom));
    roomTabs_->setSwitchEnabled(view.canSwitch, view.reason);
}

void PlayerWindow::setExternalTitleMeta(const QString& text)
{
    externalTitleMeta_ = text;
    updateTitleMeta();
}

void PlayerWindow::updateTitleMeta()
{
    if (titleBar_ == nullptr) {
        return;
    }
    if (!externalTitleMeta_.isEmpty()) {
        titleBar_->setMetaText(externalTitleMeta_);
        return;
    }
    const PlayerUiTitleView view = uiCore_.titleView(clientState_);
    if (!view.windowTitle.isEmpty()) {
        setWindowTitle(view.windowTitle);
    }
    titleBar_->setMetaText(view.metaText);
}

void PlayerWindow::applyTheme(const QString& themeId)
{
    log::ThemeManager::apply(*qApp, themeId);
    for (const log::ThemeInfo& theme : log::ThemeManager::themes()) {
        if (theme.id == themeId) {
            showToast(QStringLiteral("已切换皮肤：%1").arg(theme.name));
            break;
        }
    }
    SP_LOG_INFO(QStringLiteral("Ui"), QStringLiteral("切换皮肤：%1").arg(themeId));
    update();
}

void PlayerWindow::toggleLogWindow()
{
    if (logWindow_ == nullptr) {
        logWindow_ = log::LogWindow::open(this);
    } else if (logWindow_->isVisible()) {
        logWindow_->hide();
    } else {
        logWindow_->show();
        logWindow_->raise();
    }
    revealToolbars();
}

void PlayerWindow::toggleSyncOverlay()
{
    if (syncLabel_ == nullptr) {
        return;
    }
    if (syncLabel_->isVisible()) {
        if (syncTimer_ != nullptr) {
            syncTimer_->stop();
        }
        syncLabel_->hide();
        revealToolbars();
        return;
    }
    syncLabel_->setText(runtime_.debugSyncText());
    syncLabel_->adjustSize();
    const QRect video = videoRect();
    syncLabel_->move(video.x() + 12, video.y() + 12);
    syncLabel_->show();
    syncLabel_->raise();
    if (syncTimer_ != nullptr) {
        syncTimer_->start();
    }
    revealToolbars();
}

void PlayerWindow::showToast(const QString& text)
{
    if (toastLabel_ == nullptr) {
        return;
    }
    toastLabel_->setText(text);
    toastLabel_->adjustSize();
    const QRect area = videoRect();
    toastLabel_->move(area.x() + qMax(8, (area.width() - toastLabel_->width()) / 2),
                      area.y() + 16);
    toastLabel_->show();
    toastLabel_->raise();
    if (toastTimer_ != nullptr) {
        toastTimer_->start();
    }
}

void PlayerWindow::showTransfer(const QString& text)
{
    if (transferLabel_ == nullptr || text.isEmpty()) {
        return;
    }
    if (transferLabel_->text() == text && transferLabel_->isVisible()) {
        return;
    }
    transferLabel_->setText(text);
    transferLabel_->adjustSize();
    layoutTransferLabel();
    transferLabel_->show();
    transferLabel_->raise();

    const bool finished = text.contains(QStringLiteral("完成")) ||
        text.contains(QStringLiteral("失败")) ||
        text.contains(QStringLiteral("已存在")) ||
        text.contains(QStringLiteral("已取消"));
    if (transferTimer_ != nullptr) {
        if (finished) {
            transferTimer_->start();
        } else {
            transferTimer_->stop();
        }
    }
}

void PlayerWindow::layoutTransferLabel()
{
    if (transferLabel_ == nullptr) {
        return;
    }
    // 注意：show() 之前也要摆位，否则首次显示会停在 (0,0) 压住标题栏。
    const QRect area = videoRect();
    transferLabel_->adjustSize();
    transferLabel_->move(area.x() + 12, area.y() + 12);
    transferLabel_->raise();
}

void PlayerWindow::updateControlButtons()
{
    if (controlBar_ == nullptr) {
        return;
    }
    const PlayerUiCapabilities caps = uiCore_.capabilities();
    const bool hasMaterials = !runtime_.materials().materials().empty();
    controlBar_->setNavigationEnabled(caps.canControlPlayback && hasMaterials,
                                      caps.canControlPlayback && hasMaterials);
    controlBar_->setSnapshotEnabled(hasVideoFrame_);
    controlBar_->setFileEnabled(true);
    applySeekRateControls();
    controlBar_->syncFromPlayer();
}

void PlayerWindow::applySeekRateControls()
{
    if (controlBar_ == nullptr) {
        return;
    }
    const PlayerUiCapabilities caps = uiCore_.capabilities();
    controlBar_->setControlEnabled(QStringLiteral("seek"), caps.canSeek);
    controlBar_->setControlEnabled(QStringLiteral("jumpBackward"), caps.canSeek);
    controlBar_->setControlEnabled(QStringLiteral("jumpForward"), caps.canSeek);
    controlBar_->setControlEnabled(QStringLiteral("stepBackward"), caps.canSeek);
    controlBar_->setControlEnabled(QStringLiteral("stepForward"), caps.canSeek);
    controlBar_->setControlEnabled(QStringLiteral("speed"), caps.canSetRate);
}

void PlayerWindow::sendHostCommand(int command)
{
    SP_LOG_INFO(QStringLiteral("Ui"), QStringLiteral("sendHostCommand cmd=%1").arg(command));
    if (playerUiSplitEnabled()) {
        // 拆分路径：播放/停止/预热重建轮次等决策在播放者核心内完成，界面只展示结果。
        const auto result =
            uiCore_.requestPlaybackCommand(static_cast<protocol::CommandType>(command));
        if (result.notice == PlayerUiNotice::MaterialStatus) {
            onMaterialLibraryStatus(result.text);
        } else if (result.notice == PlayerUiNotice::Toast) {
            showToast(result.text);
        }
        revealToolbars();
        return;
    }

    // ---- 旧路径（保留）：SP_PLAYER_UI_SPLIT=0 时回退到窗口内原实现 ----
    bool ok = false;
    switch (static_cast<protocol::CommandType>(command)) {
    case protocol::CommandType::Play: {
        if (!sdk::gates::allow(sdk::gates::Gate::UiPlayCommand,
                               "界面播放命令（控制条/菜单）",
                               "playbackId=" + std::to_string(runtime_.controller().playbackId()))) {
            revealToolbars();
            return;
        }
        // 播放列表驱动：房间还没有轮次时自动选中首项并预热，一次点击即可开播。
        if (runtime_.controller().playbackId() == 0) {
            if (!runtime_.selectFirstPlaylistItem()) {
                showToast(QStringLiteral("素材列表为空，请先添加素材"));
                revealToolbars();
                return;
            }
            showToast(QStringLiteral("正在准备播放列表首项，就绪后请再点一次播放"));
            revealToolbars();
            return;
        }
        // 停止后本地播放器回到空闲，服务端也没有可用轮次：重新点选当前素材，
        // 由 Prepare→就绪自动起播重建轮次，避免直接发 Play 被服务端 InvalidPhase 拒绝。
        const sdk::PlayerPortState portState = runtime_.playerPortState();
        if (portState == sdk::PlayerPortState::Idle ||
            portState == sdk::PlayerPortState::Stopped) {
            const std::string current = runtime_.controller().preparedMaterialHash();
            bool requested = false;
            if (!current.empty()) {
                runtime_.controller().setAutoPlayAfterPrepare(true);
                requested = runtime_.selectMaterial(current);
                if (!requested) {
                    runtime_.controller().setAutoPlayAfterPrepare(false);
                }
            }
            if (!requested) {
                requested = runtime_.selectFirstPlaylistItem();
                if (requested) {
                    runtime_.controller().setAutoPlayAfterPrepare(true);
                }
            }
            showToast(requested ? QStringLiteral("正在准备当前素材，就绪后自动播放")
                                : QStringLiteral("素材列表为空，请先添加素材"));
            revealToolbars();
            return;
        }
        ok = runtime_.controller().play();
        break;
    }
    case protocol::CommandType::Pause: {
        // 空闲/仅加载时暂停没有意义：不下发，避免服务端 InvalidPhase 的误报。
        const sdk::PlayerPortState state = runtime_.playerPortState();
        if (state != sdk::PlayerPortState::Playing && state != sdk::PlayerPortState::Paused) {
            revealToolbars();
            return;
        }
        ok = runtime_.controller().pause();
        break;
    }
    case protocol::CommandType::Stop: {
        const sdk::PlayerPortState state = runtime_.playerPortState();
        if (state != sdk::PlayerPortState::Playing && state != sdk::PlayerPortState::Paused) {
            revealToolbars();
            return;
        }
        ok = runtime_.stopPlayback();
        break;
    }
    default:
        break;
    }
    if (!ok) {
        showToast(QStringLiteral("播放控制发送失败：素材尚未就绪"));
        SP_LOG_WARN(QStringLiteral("Player"), QStringLiteral("播放控制发送失败，命令 %1").arg(command));
    }
    revealToolbars();
}

void PlayerWindow::chooseLocalFiles()
{
    const QStringList paths = QFileDialog::getOpenFileNames(
        this, QStringLiteral("打开本地播放文件"), QDir::homePath(),
        QStringLiteral("媒体文件 (*.mp4 *.mkv *.mov *.avi *.mp3 *.wav *.jpg *.jpeg *.png);;"
                       "所有文件 (*)"));
    if (paths.isEmpty()) {
        return;
    }
    const int firstNew = localPlaylist_.size();
    localPlaylist_.append(paths);
    refreshLocalPlaylist();
    setLocalPlaylistVisible(true);
    if (!localMode_) {
        playLocalIndex(firstNew);
    } else {
        showToast(QStringLiteral("已添加 %1 个文件到播放列表").arg(paths.size()));
    }
}

void PlayerWindow::setLocalPlaylistVisible(bool visible)
{
    if (visible && localPlaylistPanel_ == nullptr) {
        localPlaylistPanel_ = new QWidget(this, Qt::Tool | Qt::FramelessWindowHint);
        localPlaylistPanel_->setObjectName(QStringLiteral("LocalPlaylistPanel"));
        localPlaylistPanel_->setAttribute(Qt::WA_StyledBackground, true);
        localPlaylistPanel_->setWindowTitle(QStringLiteral("本地播放列表"));
        localPlaylistPanel_->setStyleSheet(QStringLiteral(
            "QWidget#LocalPlaylistPanel { background: #121824; border: 1px solid #3a4658; }"
            "QLabel { color: #dbe6f5; }"
            "QListWidget { background: #0d131e; color: #dbe6f5; border: 1px solid #2a3648;"
            "  border-radius: 4px; font: 12px; outline: 0; }"
            "QListWidget::item { padding: 6px 8px; border-bottom: 1px solid #1c2636; }"
            "QListWidget::item:selected { background: #3d8bfd; color: #ffffff; }"
            "QPushButton { background: #1b2738; color: #dbe6f5; border: 1px solid #3a4658;"
            "  border-radius: 5px; padding: 5px 10px; }"
            "QPushButton:hover { background: #26364c; border-color: #5b7aa8; }"));
        localPlaylistPanel_->resize(460, 360);
        auto* root = new QVBoxLayout(localPlaylistPanel_);
        root->setContentsMargins(10, 10, 10, 10);
        root->setSpacing(8);
        auto* header = new QHBoxLayout();
        header->setSpacing(6);
        auto* title = new QLabel(QStringLiteral("本地播放列表"), localPlaylistPanel_);
        title->setStyleSheet(QStringLiteral("font: bold 13px; color: #dbe6f5;"));
        header->addWidget(title);
        header->addStretch();
        auto* closeButton = new QPushButton(QStringLiteral("×"), localPlaylistPanel_);
        closeButton->setFixedSize(24, 24);
        closeButton->setToolTip(QStringLiteral("关闭"));
        QObject::connect(closeButton, &QPushButton::clicked, this,
                         [this] { setLocalPlaylistVisible(false); });
        header->addWidget(closeButton);
        root->addLayout(header);

        localPlaylistList_ = new QListWidget(localPlaylistPanel_);
        QObject::connect(localPlaylistList_, &QListWidget::itemClicked, this,
                         [this](QListWidgetItem*) {
                             playLocalIndex(localPlaylistList_->currentRow());
                         });
        root->addWidget(localPlaylistList_, 1);

        auto* actions = new QHBoxLayout();
        actions->setSpacing(6);
        auto* addButton = new QPushButton(QStringLiteral("添加文件…"), localPlaylistPanel_);
        auto* removeButton = new QPushButton(QStringLiteral("移除选中"), localPlaylistPanel_);
        auto* clearButton = new QPushButton(QStringLiteral("清空"), localPlaylistPanel_);
        actions->addWidget(addButton);
        actions->addWidget(removeButton);
        actions->addWidget(clearButton);
        actions->addStretch();
        root->addLayout(actions);
        QObject::connect(addButton, &QPushButton::clicked, this, &PlayerWindow::chooseLocalFiles);
        QObject::connect(removeButton, &QPushButton::clicked, this, [this]() {
            const int row = localPlaylistList_ != nullptr ? localPlaylistList_->currentRow() : -1;
            if (row < 0 || row >= localPlaylist_.size()) return;
            const bool wasCurrent = row == localPlaylistIndex_;
            localPlaylist_.removeAt(row);
            if (row < localPlaylistIndex_) --localPlaylistIndex_;
            else if (wasCurrent) localPlaylistIndex_ = -1;
            refreshLocalPlaylist();
        });
        QObject::connect(clearButton, &QPushButton::clicked, this, [this]() {
            localPlaylist_.clear();
            localPlaylistIndex_ = -1;
            localMode_ = false;
            if (auto* player = runtime_.mediaPlayer()) player->stop();
            refreshLocalPlaylist();
        });

        const QScreen* screen = windowHandle() != nullptr
            ? windowHandle()->screen() : QGuiApplication::primaryScreen();
        const QRect available = screen != nullptr ? screen->availableGeometry() : QRect();
        int x = geometry().right() - localPlaylistPanel_->width() - 12;
        int y = geometry().top() + 48;
        if (!available.isEmpty()) {
            x = qBound(available.left(), x,
                       qMax(available.left(), available.right() - localPlaylistPanel_->width()));
            y = qBound(available.top(), y,
                       qMax(available.top(), available.bottom() - localPlaylistPanel_->height()));
        }
        localPlaylistPanel_->move(x, y);
        if (auto* player = runtime_.mediaPlayer()) {
            QObject::connect(player, &MediaContainer::finished, this, [this]() {
                if (!localMode_ || localPlaylist_.isEmpty()) return;
                const int next = localPlaylistIndex_ + 1;
                playLocalIndex(next < localPlaylist_.size() ? next : 0);
            });
        }
    }
    if (localPlaylistPanel_ != nullptr) {
        localPlaylistPanel_->setVisible(visible);
        if (visible) refreshLocalPlaylist();
    }
}

void PlayerWindow::toggleLocalPlaylist()
{
    setLocalPlaylistVisible(localPlaylistPanel_ == nullptr || !localPlaylistPanel_->isVisible());
}

void PlayerWindow::refreshLocalPlaylist()
{
    if (localPlaylistList_ == nullptr) return;
    localPlaylistList_->clear();
    for (const QString& path : localPlaylist_) {
        localPlaylistList_->addItem(QFileInfo(path).fileName());
    }
    if (localPlaylistIndex_ >= 0 && localPlaylistIndex_ < localPlaylistList_->count()) {
        localPlaylistList_->setCurrentRow(localPlaylistIndex_);
    }
    if (localPlaylistPanel_ != nullptr) {
        localPlaylistPanel_->setWindowTitle(
            QStringLiteral("本地播放列表 (%1)").arg(localPlaylist_.size()));
    }
}

void PlayerWindow::playLocalIndex(int index)
{
    if (index < 0 || index >= localPlaylist_.size()) return;
    localMode_ = true;
    localPlaylistIndex_ = index;
    const MediaSource source = MediaSource::fromFile(localPlaylist_.at(index));
    QString error;
    if (!runtime_.playLocalFile(localPlaylist_.at(index), error)) {
        showToast(QStringLiteral("无法打开本地文件：%1 %2")
                      .arg(source.displayName, error));
        return;
    }
    refreshLocalPlaylist();
    showToast(QStringLiteral("本地播放：%1").arg(source.displayName));
}

void PlayerWindow::chooseMaterial()
{
    const QStringList paths = QFileDialog::getOpenFileNames(
        this, QStringLiteral("添加素材到素材库"), QDir::currentPath(),
        QStringLiteral("媒体文件 (*.mp4 *.mkv *.mov *.avi *.mp3 *.wav *.jpg *.jpeg *.png);;"
                       "所有文件 (*)"));
    if (paths.isEmpty()) {
        return;
    }
    QString error;
    if (!runtime_.copyMaterialsToLocalFolder(paths, error)) {
        showToast(error);
        SP_LOG_ERROR(QStringLiteral("Material"), error);
        return;
    }
    revealToolbars();
}

void PlayerWindow::chooseMaterialFolder()
{
    const QString directory = QFileDialog::getExistingDirectory(
        this, QStringLiteral("添加素材文件夹到素材库"), QDir::currentPath());
    if (directory.isEmpty()) {
        return;
    }
    QString error;
    if (!runtime_.copyMaterialsToLocalFolder(QStringList{directory}, error)) {
        showToast(error);
        SP_LOG_ERROR(QStringLiteral("Material"), error);
        return;
    }
    revealToolbars();
}

void PlayerWindow::chooseUsbMaterials()
{
    // 素材上传已取消：统一在管理端或设备 Web 上传，由独立 fileserver 同步。
    showToast(QStringLiteral("素材上传已取消，请通过管理端或设备 Web 上传"));
}

QString PlayerWindow::selectedMaterialHash() const
{
    if (materialList_ == nullptr) {
        return {};
    }
    const int row = materialList_->currentRow();
    const QTableWidgetItem* item = row < 0 ? nullptr : materialList_->item(row, 0);
    return item == nullptr ? QString() : item->data(Qt::UserRole).toString();
}

void PlayerWindow::selectListedMaterial()
{
    const QString hash = selectedMaterialHash();
    if (hash.isEmpty()) {
        return;
    }
    if (playerUiSplitEnabled()) {
        // 拆分路径：角色权限、三层管控与手动切换流程由播放者核心判定并执行。
        const auto result = uiCore_.requestSelectMaterial(hash);
        if (result.notice == PlayerUiNotice::MaterialStatus) {
            onMaterialLibraryStatus(result.text);
        } else if (result.notice == PlayerUiNotice::Toast) {
            showToast(result.text);
        }
        return;
    }

    // ---- 旧路径（保留）：SP_PLAYER_UI_SPLIT=0 时回退到窗口内原实现 ----
    if (runtime_.config().client.role != protocol::Role::Host) {
        return;
    }
    // 三层管控：自动播放恒禁止；配置可禁；允许时走手动停止流程。
    const auto decision = runtime_.manualSwitchDecision();
    if (decision == PlayerRuntime::ManualSwitchDecision::DeniedAutoPlay) {
        showToast(QStringLiteral("自动播放模式下禁止手动切换素材"));
        return;
    }
    if (decision == PlayerRuntime::ManualSwitchDecision::DeniedByConfig) {
        showToast(QStringLiteral("配置已禁止播放中手动切换素材"));
        return;
    }
    // 点选素材：Prepare 完成后由主播端自动发 Play 起播。
    SP_LOG_INFO(QStringLiteral("Gate"),
                QStringLiteral("[Gate] autoPlayAfterPrepare 置位：素材点选 %1").arg(hash));
    runtime_.controller().setAutoPlayAfterPrepare(true);
    QString reason;
    if (!runtime_.requestManualSwitch(hash.toStdString(), reason)) {
        runtime_.controller().setAutoPlayAfterPrepare(false);
        onMaterialLibraryStatus(reason.isEmpty()
            ? QStringLiteral("选择播放请求发送失败，请检查连接")
            : reason);
        return;
    }
    if (runtime_.controller().phase() != protocol::Phase::Idle) {
        showToast(QStringLiteral("已结束当前素材，等各端回执后切换"));
    }
}

void PlayerWindow::refreshMaterialList()
{
    if (materialList_ == nullptr) {
        return;
    }
    const PlayerUiCapabilities caps = uiCore_.capabilities();
    const bool host = caps.isHost;
    // 只用“用户手动点选”的素材恢复选中行；选中行本身由程序跟随当前素材时会变化，
    // 直接读 currentRow 会导致选中行永远停在第一次自动选中的那一项。
    const QString selectedHash = userPickedMaterialHash_;
    bool pickedFound = false;
    const bool signalsBlocked = materialList_->blockSignals(true);
    const auto views = runtime_.materials().materials();
    const QString currentHash = utf8(runtime_.currentMaterialHash());
    const int count = static_cast<int>(views.size());
    QString currentName;
    int currentIndex = -1;
    int currentRow = -1;
    // 播放器已预热的素材是唯一权威：view.current 只在 MaterialSelect 时更新，
    // 切歌走服务端 Prepare 不会刷新它，继续沿用会把旧素材一直标成当前。
    const bool hasCurrentHash = !currentHash.isEmpty();
    materialList_->setRowCount(count);
    for (int index = 0; index < count; ++index) {
        const fileserver::MaterialView& view = views[static_cast<std::size_t>(index)];
        const QString name = utf8(view.entry.materialId);
        const QString hash = utf8(view.entry.sha256);
        const bool current = hasCurrentHash
            ? currentHash.compare(hash, Qt::CaseInsensitive) == 0
            : view.current;
        QString status;
        if (current) {
            if (playbackState_ == static_cast<int>(sdk::PlayerPortState::Playing)) {
                status = QStringLiteral("播放中");
            } else if (playbackState_ == static_cast<int>(sdk::PlayerPortState::Paused)) {
                status = QStringLiteral("已暂停");
            } else {
                status = QStringLiteral("当前素材");
            }
        } else {
            status = cacheStateText(view);
        }
        // 明细表：名称 / 大小（字节）/ 状态（hash 只存在名称列的 UserRole 里，不展示）。
        auto addCell = [&](int column, const QString& text) -> QTableWidgetItem* {
            auto* cell = new QTableWidgetItem(text);
            cell->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
            if (current) {
                QFont font = cell->font();
                font.setBold(true);
                cell->setFont(font);
            }
            materialList_->setItem(index, column, cell);
            return cell;
        };
        QTableWidgetItem* nameItem = addCell(0, name);
        nameItem->setData(Qt::UserRole, hash);
        nameItem->setData(Qt::UserRole + 1, name);
        nameItem->setToolTip(QStringLiteral("%1\n播放列表第 %2 项\nSHA-256: %3")
                                 .arg(name, QString::number(index + 1), hash));
        addCell(1, QString::number(view.entry.sizeBytes));
        addCell(2, status);
        if (current) {
            currentName = name;
            currentIndex = index;
            currentRow = index;
        }
        if (!selectedHash.isEmpty() && selectedHash.compare(hash, Qt::CaseInsensitive) == 0) {
            pickedFound = true;
            materialList_->setCurrentCell(index, 0);
            materialList_->selectRow(index);
        }
    }
    if (count > 0 && !pickedFound) {
        // 用户选中的素材已不在列表中（被删除/被服务端移除），恢复跟随当前素材。
        userPickedMaterialHash_.clear();
    }
    if (currentRow >= 0) {
        // 选中行跟随播放器：用户没有手动选中其它项时，选中行也移到当前素材。
        if (selectedHash.isEmpty()) {
            materialList_->setCurrentCell(currentRow, 0);
            materialList_->selectRow(currentRow);
        }
        materialList_->scrollToItem(materialList_->item(currentRow, 0),
                                    QAbstractItemView::EnsureVisible);
    }
    materialList_->blockSignals(signalsBlocked);
    if (currentMaterialLabel_ != nullptr) {
        if (currentName.isEmpty()) {
            currentMaterialLabel_->setText(QStringLiteral("当前素材：无"));
        } else {
            QString phase;
            if (playbackState_ == static_cast<int>(sdk::PlayerPortState::Playing)) {
                phase = QStringLiteral("播放中");
            } else if (playbackState_ == static_cast<int>(sdk::PlayerPortState::Paused)) {
                phase = QStringLiteral("已暂停");
            } else if (runtime_.playlistPrepared()) {
                if (!runtime_.playlistAllReady()) {
                    phase = QStringLiteral("等待分播同步");
                } else {
                    phase = host ? QStringLiteral("已同步就绪，点击播放")
                                 : QStringLiteral("已同步就绪，等待主播起播");
                }
            } else {
                phase = QStringLiteral("准备中");
            }
            if (host && runtime_.autoPlay()) {
                phase += QStringLiteral(" · 自动播放");
            }
            currentMaterialLabel_->setText(
                QStringLiteral("当前素材：%1（%2/%3）· %4")
                    .arg(currentName, QString::number(currentIndex + 1),
                         QString::number(count), phase));
        }
    }
    const QString status = utf8(runtime_.materials().syncStatus());
    if (!status.isEmpty()) {
        materialSyncText_ = status;
    }
    if (materialStatusLabel_ != nullptr) {
        materialStatusLabel_->setText(materialSyncText_.isEmpty()
                                          ? QStringLiteral("等待同步素材列表")
                                          : materialSyncText_);
    }
    updateMaterialButtons();
    updateMaterialNameLabel();
}

QString PlayerWindow::currentMaterialDisplayName() const
{
    // 当前素材显示名属于只读视图数据，统一由播放者核心按素材库快照给出。
    return uiCore_.currentMaterialDisplayName();
}

void PlayerWindow::updateMaterialNameLabel()
{
    if (materialNameLabel_ == nullptr) {
        return;
    }
    const QString hash = utf8(runtime_.currentMaterialHash());
    if (hash.isEmpty()) {
        materialNameLabel_->hide();
        lastNotifiedMaterialHash_.clear();
        return;
    }
    // 只有素材真正发生变化时才重新显示，避免列表刷新把提示又弹出来。
    if (hash.compare(lastNotifiedMaterialHash_, Qt::CaseInsensitive) == 0) {
        return;
    }
    lastNotifiedMaterialHash_ = hash;
    showMaterialNameHint();
}

void PlayerWindow::showMaterialNameHint()
{
    if (materialNameLabel_ == nullptr) {
        return;
    }
    // 下载进度占用同一提示位时，不要被素材名/悬停刷新覆盖。
    if (downloadHintActive_) {
        return;
    }
    QString name = currentMaterialDisplayName();
    if (name.isEmpty()) {
        // 素材列表还没到时回退：优先用 materialId，其次用哈希前 8 位，避免静默不显示。
        const QString hash = utf8(runtime_.currentMaterialHash());
        if (hash.isEmpty()) {
            return;
        }
        name = hash.left(8);
    }
    materialNameLabel_->setText(name);
    materialNameLabel_->adjustSize();
    // 标签父控件是 videoHost_，坐标相对视频区；raise 保证压在 GL 面之上。
    materialNameLabel_->move(12, 12);
    materialNameLabel_->show();
    materialNameLabel_->raise();
    if (materialHintTimer_ != nullptr) {
        // 悬停期间保持显示；非悬停（加载完成/切换素材）时 5 秒后自动隐藏。
        if (videoHovered_) {
            materialHintTimer_->stop();
        } else {
            materialHintTimer_->start();
        }
    }
    SP_LOG_INFO(QStringLiteral("Ui"),
                QStringLiteral("素材名提示：name=%1 visible=%2 geometry=%3,%4 %5x%6")
                    .arg(name)
                    .arg(materialNameLabel_->isVisible() ? QStringLiteral("true")
                                                         : QStringLiteral("false"))
                    .arg(materialNameLabel_->x())
                    .arg(materialNameLabel_->y())
                    .arg(materialNameLabel_->width())
                    .arg(materialNameLabel_->height()));
}

void PlayerWindow::showMaterialDownloadState(const QString& name, int percent)
{
    if (materialNameLabel_ == nullptr) {
        return;
    }
    QString display = name.trimmed();
    if (display.isEmpty()) {
        display = currentMaterialDisplayName();
    }
    if (display.isEmpty()) {
        display = QStringLiteral("素材");
    }
    materialNameLabel_->setText(
        QStringLiteral("%1 素材正在下载（%2%）").arg(display).arg(qBound(0, percent, 100)));
    materialNameLabel_->adjustSize();
    // 与素材名提示同位置：画面左上角（父控件为视频宿主）。
    materialNameLabel_->move(12, 12);
    materialNameLabel_->show();
    materialNameLabel_->raise();
    // 下载期间保持显示，不用 5 秒自动隐藏。
    if (materialHintTimer_ != nullptr) {
        materialHintTimer_->stop();
    }
    // 下载结束后强制重新提示当前素材名。
    lastNotifiedMaterialHash_.clear();
    downloadHintActive_ = true;
}

void PlayerWindow::refreshLightingList()
{
    if (lightingList_ == nullptr) {
        return;
    }
    const auto views = runtime_.lightingMaterials().materials();
    // 合并键统一为“去扩展名的 stem”：灯光库明细用 *.artrec，文件通道 materialId 用 stem，
    // 不归一化会把同一条文件当成两行。
    const auto stemOf = [](const QString& name) {
        const int dot = name.lastIndexOf(QLatin1Char('.'));
        return dot > 0 ? name.left(dot) : name;
    };
    QHash<QString, const fileserver::MaterialView*> viewByName;
    for (const fileserver::MaterialView& view : views) {
        viewByName.insert(stemOf(utf8(view.entry.materialId)), &view);
    }
    const auto formatSeconds = [](qint64 us) {
        return QStringLiteral("%1 s").arg(us / 1e6, 0, 'f', 3);
    };
    const auto addRow = [this](const QString& name, const QString& material,
                               const QString& frameRate, const QString& universes,
                               const QString& duration, const QString& start,
                               const QString& stop, const QString& size,
                               const QString& status) {
        const int row = lightingList_->rowCount();
        lightingList_->insertRow(row);
        auto* nameItem = new QTableWidgetItem(name);
        nameItem->setToolTip(name);
        lightingList_->setItem(row, 0, nameItem);
        lightingList_->setItem(row, 1, new QTableWidgetItem(material));
        lightingList_->setItem(row, 2, new QTableWidgetItem(frameRate));
        lightingList_->setItem(row, 3, new QTableWidgetItem(universes));
        lightingList_->setItem(row, 4, new QTableWidgetItem(duration));
        lightingList_->setItem(row, 5, new QTableWidgetItem(start));
        lightingList_->setItem(row, 6, new QTableWidgetItem(stop));
        lightingList_->setItem(row, 7, new QTableWidgetItem(size));
        lightingList_->setItem(row, 8, new QTableWidgetItem(status));
    };

    lightingList_->setRowCount(0);
    QSet<QString> listed;
    // v5.2 服务端会下发灯光库明细；旧服务端没有该消息，此时退化为文件名+大小+状态。
    for (const protocol::LightingLibraryEntry& entry : runtime_.lightingLibraryEntries()) {
        const QString name = stemOf(QString::fromStdString(entry.fileName));
        listed.insert(name);
        const fileserver::MaterialView* view = viewByName.value(name, nullptr);
        const QString material = entry.materialId.empty()
            ? QStringLiteral("未关联")
            : QString::fromStdString(entry.materialId);
        QStringList universes;
        for (const std::uint16_t universe : entry.universes) {
            universes.append(QString::number(universe));
        }
        addRow(name,
               material,
               entry.frameRateX100 > 0
                   ? QString::number(entry.frameRateX100 / 100.0, 'f', 2)
                   : QStringLiteral("-"),
               universes.isEmpty() ? QStringLiteral("-") : universes.join(QStringLiteral(",")),
               formatSeconds(static_cast<qint64>(entry.durationUs)),
               formatSeconds(entry.startPointUs),
               entry.stopPointUs > 0 ? formatSeconds(entry.stopPointUs) : QStringLiteral("-"),
               view != nullptr ? QString::number(view->entry.sizeBytes) : QStringLiteral("-"),
               view != nullptr ? cacheStateText(*view) : QStringLiteral("等待下载"));
    }
    // 服务端明细里没有、但文件通道已通告的文件也列出来，避免列表“少文件”。
    for (const fileserver::MaterialView& view : views) {
        const QString name = stemOf(utf8(view.entry.materialId));
        if (listed.contains(name)) {
            continue;
        }
        addRow(name, QStringLiteral("未关联"), QStringLiteral("-"), QStringLiteral("-"),
               QStringLiteral("-"), QStringLiteral("-"), QStringLiteral("-"),
               QString::number(view.entry.sizeBytes), cacheStateText(view));
    }
}

void PlayerWindow::updateMaterialButtons()
{
    const bool hasSelection = !selectedMaterialHash().isEmpty();
    if (selectMaterialButton_ != nullptr) {
        selectMaterialButton_->setEnabled(hasSelection);
    }
}

void PlayerWindow::playAdjacentMaterial(int direction)
{
    if (playerUiSplitEnabled()) {
        // 拆分路径：角色权限、三层管控与服务端游标推进由播放者核心执行。
        const auto result = uiCore_.requestAdjacentMaterial(direction);
        if (result.notice == PlayerUiNotice::MaterialStatus) {
            onMaterialLibraryStatus(result.text);
        } else if (result.notice == PlayerUiNotice::Toast) {
            showToast(result.text);
        }
        revealToolbars();
        return;
    }

    // ---- 旧路径（保留）：SP_PLAYER_UI_SPLIT=0 时回退到窗口内原实现 ----
    if (runtime_.config().client.role != protocol::Role::Host) {
        return;
    }
    if (runtime_.materials().materials().empty()) {
        showToast(QStringLiteral("播放列表为空"));
        return;
    }
    // 上一个/下一个同样是播放中的手动切换，受同一套三层管控约束。
    const auto decision = runtime_.manualSwitchDecision();
    if (decision != PlayerRuntime::ManualSwitchDecision::Allowed) {
        showToast(decision == PlayerRuntime::ManualSwitchDecision::DeniedAutoPlay
            ? QStringLiteral("自动播放模式下禁止手动切换素材")
            : QStringLiteral("配置已禁止播放中手动切换素材"));
        return;
    }
    if (!sdk::gates::allow(sdk::gates::Gate::UiPlayCommand,
                           direction < 0 ? "界面上一个命令" : "界面下一个命令",
                           "playbackId=" + std::to_string(runtime_.controller().playbackId()))) {
        revealToolbars();
        return;
    }
    // 上一个/下一个由服务端推进 playlistIndex 并下发 Prepare，三端游标一致。
    const bool ok = direction < 0 ? runtime_.controller().previous()
                                  : runtime_.controller().next();
    if (!ok) {
        // 区分真正的原因：没有播放轮次（还没加载素材）与连接未就绪（重连/加入中）。
        if (runtime_.controller().playbackId() == 0) {
            showToast(QStringLiteral("还没有加载素材，请先选择素材"));
        } else {
            showToast(QStringLiteral("连接尚未就绪，请稍后重试"));
        }
    }
    revealToolbars();
}

void PlayerWindow::saveSnapshot()
{
    if (!hasVideoFrame_) {
        showToast(QStringLiteral("当前没有可保存的画面"));
        return;
    }
    QString directory = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    // 无桌面环境的终端上 PicturesLocation 可能为空或不存在，回退到 HOME/临时目录。
    if (directory.isEmpty() || !QDir(directory).exists()) {
        directory = QStandardPaths::writableLocation(QStandardPaths::HomeLocation);
    }
    if (directory.isEmpty()) {
        directory = QDir::tempPath();
    }
    directory += QStringLiteral("/SyncPlayer");
    if (!QDir().mkpath(directory)) {
        showToast(QStringLiteral("创建快照目录失败"));
        return;
    }
    const QString path = directory + QStringLiteral("/snapshot-") +
        QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss-zzz")) +
        QStringLiteral(".png");
    // 优先保存源分辨率（解码端保留的最近一帧），4K 素材不会因显示缩放而降采样；
    // 转换与 PNG 编码都在工作线程完成：4K 一次可达数百毫秒，放在界面线程会直接卡住播放。
    runtime_.saveSnapshotAsync(path);
    showToast(QStringLiteral("正在保存快照…"));
    revealToolbars();
}

void PlayerWindow::ensureRenderer()
{
    if (renderer_ != nullptr) {
        return;
    }
    // 副屏开启、显式禁用 GPU 或已发生回退时只允许离屏实现；D3D11 需显式启用（第59章 §15.2）。
    const bool allowGpu = !gpuDisabledByEnv_ && !secondaryEnabled_ && !rendererForceOffscreen_;
    renderer_ = render::createRenderer(allowGpu);
    rendererPresentsToWindow_ =
        dynamic_cast<render::OffscreenRenderer*>(renderer_.get()) == nullptr;
    rendererConfigured_ = false;
    rendererHasFrame_ = false;
#if defined(Q_OS_LINUX)
    // 无合成器下 ARGB 半透明顶层窗口会让子窗口 EGL 内容不可见，这里退化为不透明窗口。
    if (rendererPresentsToWindow_ && eglSurface_ != nullptr) {
        if (!testAttribute(Qt::WA_WState_Created) && !opaqueWindow_) {
            opaqueWindow_ = true;
            setAttribute(Qt::WA_TranslucentBackground, false);
        }
        eglSurface_->setAttribute(Qt::WA_NativeWindow, true);
        eglSurface_->setAttribute(Qt::WA_PaintOnScreen, true);
    } else if (eglSurface_ != nullptr) {
        // 离屏/回退模式：隐藏原生面，露出窗口 paintEvent 绘制的视频。
        eglSurface_->hide();
    }
#endif
    if (renderer_) {
        SP_LOG_INFO(QStringLiteral("Ui"),
                    QStringLiteral("渲染后端：%1")
                        .arg(QString::fromLatin1(render::backendName(*renderer_))));
    }
    // 渲染器支持无拷贝表面时才让解码端输出 NV12；否则回 CPU 路径。
    runtime_.setGpuRendering(rendererPresentsToWindow_);
}

void PlayerWindow::configureRenderer()
{
    if (renderer_ == nullptr) {
        return;
    }
    const QSize target = playbackTargetBox();
    if (target.isEmpty()) {
        return;
    }

    render::PresenterConfig config;
    config.width = target.width();
    config.height = target.height();
    config.enableGpu = rendererPresentsToWindow_;
    if (rendererPresentsToWindow_ && videoHost_ != nullptr) {
#if defined(Q_OS_LINUX)
        config.targetHandle = reinterpret_cast<void*>(eglSurface_->winId());
#else
        config.targetHandle = reinterpret_cast<void*>(videoHost_->winId());
#endif
    }

    if (renderer_->configure(config)) {
        rendererConfigured_ = true;
        return;
    }

    // 配置失败：按第57章 §5 单向回退到离屏实现，不在此处反复重试。
    if (!rendererPresentsToWindow_) {
        rendererConfigured_ = false;
        return;
    }
    const QString failedBackend = QString::fromLatin1(render::backendName(*renderer_));
    if (failedBackend == QStringLiteral("dmabuf-gl")) {
        SP_LOG_WARN(QStringLiteral("Ui"),
                    QStringLiteral("dmabuf-gl fallback：EGL 表面/着色器初始化失败，回退离屏+RGA"));
    } else {
        SP_LOG_WARN(QStringLiteral("Ui"),
                    QStringLiteral("%1 呈现配置失败，回退离屏渲染").arg(failedBackend));
    }
    rendererForceOffscreen_ = true;
    renderer_->flush();
    renderer_.reset();
    rendererPresentsToWindow_ = false;
    rendererConfigured_ = false;
    ensureRenderer();
    runtime_.setGpuRendering(false);
    config.targetHandle = nullptr;
    config.enableGpu = false;
    rendererConfigured_ = renderer_ != nullptr && renderer_->configure(config);
}

void PlayerWindow::presentVideoFrame(const VideoFrame& frame)
{
    if (renderer_ == nullptr) {
        ensureRenderer();
    }
    if (renderer_ == nullptr) {
        return;
    }
    if (!rendererConfigured_) {
        configureRenderer();
    }
    if (!rendererConfigured_) {
        return;
    }

#if defined(Q_OS_LINUX)
    // 表面初始化时已清成不透明黑，可以提前让原生子窗口上屏，首帧不会丢。
    // show() 不改变层叠顺序，仍位于工具条/提示层之下。
    if (rendererPresentsToWindow_ && eglSurface_ != nullptr && !rendererHasFrame_) {
        rendererHasFrame_ = true;
        eglSurface_->show();
    }
#endif

    const render::PresentResult result =
        renderer_->present(render::describeVideoFrame(frame, ++renderFrameId_));
    if (result != render::PresentResult::Failed) {
        // GPU 直绘：把实际呈现面的 8x8 灰度签名回传给解码侧诊断，用于同帧比对。
        double signaturePts = -1.0;
        const std::string signature = renderer_->presentedSignature(&signaturePts);
        if (!signature.empty()) {
            runtime_.setPresentedSignature(QString::fromStdString(signature), signaturePts);
        }
        return;
    }

    const QString failedBackend = QString::fromLatin1(render::backendName(*renderer_));
    if (failedBackend == QStringLiteral("dmabuf-gl")) {
        SP_LOG_WARN(QStringLiteral("Ui"),
                    QStringLiteral("dmabuf-gl fallback：EGLImage 导入/呈现失败，回退离屏+RGA"));
    } else {
        SP_LOG_WARN(QStringLiteral("Ui"),
                    QStringLiteral("%1 渲染器呈现失败，回退离屏渲染").arg(failedBackend));
    }
    rendererForceOffscreen_ = true;
    renderer_->flush();
    renderer_.reset();
    rendererPresentsToWindow_ = false;
    rendererConfigured_ = false;
    ensureRenderer();
    runtime_.setGpuRendering(false);
    configureRenderer();
    if (renderer_ != nullptr && rendererConfigured_) {
        renderer_->present(render::describeVideoFrame(frame, ++renderFrameId_));
    }
}

const QImage* PlayerWindow::renderedImage() const
{
    const auto* offscreen = dynamic_cast<const render::OffscreenRenderer*>(renderer_.get());
    return offscreen != nullptr ? &offscreen->image() : nullptr;
}

void PlayerWindow::onHoldLastFrame(bool hold)
{
    holdingLastFrame_ = hold;
    SP_LOG_INFO(QStringLiteral("Ui"),
                QStringLiteral("切换保留末帧 UI hold=%1").arg(hold ? 1 : 0));
    // 捕获/释放必须远小于一帧：先量整段耗时（离屏后端共享图像句柄，不做像素深拷贝）。
    QElapsedTimer holdTimer;
    holdTimer.start();
    if (renderer_ != nullptr) {
        renderer_->setHoldFrame(hold);
    }
    // 停止/保留期没有新帧到达，清零旧时间戳，避免后续绘制误报“落后几十秒”。
    frameArrivedMs_ = 0;
    if (hold) {
        // 诊断：离屏后端定格缓存是否就绪（paintEvent 将直接绘制这份图像）。
        const QImage* held = renderedImage();
        if (held != nullptr && !held->isNull()) {
            SP_LOG_INFO(QStringLiteral("Ui"),
                        QStringLiteral("切换保留末帧 定格画面 %1x%2")
                            .arg(held->width())
                            .arg(held->height()));
        }
        const qint64 elapsedMs = holdTimer.elapsed();
        if (elapsedMs >= 1) {
            SP_LOG_INFO(QStringLiteral("Ui"),
                        QStringLiteral("hold 捕获耗时 %1ms").arg(elapsedMs));
        }
        holdRepaintCount_ = 0;
        holdRepaintStartMs_ = QDateTime::currentMSecsSinceEpoch();
        // 立即重绘一次快照，随后由定时器兜底，确保窗口重绘时仍是定格画面。
        if (renderer_ != nullptr) {
            renderer_->repaintHeldFrame();
        }
        if (holdFrameTimer_ != nullptr) {
            holdFrameTimer_->start();
        }
    } else {
        if (holdFrameTimer_ != nullptr) {
            holdFrameTimer_->stop();
        }
        if (holdRepaintCount_ > 0 && holdRepaintStartMs_ > 0) {
            const qint64 span = QDateTime::currentMSecsSinceEpoch() - holdRepaintStartMs_;
            const qint64 intervalMs = span / holdRepaintCount_;
            SP_LOG_INFO(QStringLiteral("Ui"),
                        QStringLiteral("hold 兜底重绘 %1 次，平均间隔 %2ms")
                            .arg(holdRepaintCount_)
                            .arg(intervalMs));
        }
        holdRepaintCount_ = 0;
        holdRepaintStartMs_ = 0;
    }
}

void PlayerWindow::onVideoFrame(const VideoFrame& frame)
{
    // 空帧 = 停止/播放结束清屏：丢弃当前画面，回到黑色待机。
    if (!frame.valid()) {
        if (holdingLastFrame_) {
            // 轮播切换保留期：忽略任何遗漏的清屏空帧，画面保持定格。
            SP_LOG_INFO(QStringLiteral("Ui"),
                        QStringLiteral("收到空帧，hold=1 忽略（UI）"));
            return;
        }
        if (!hasVideoFrame_) {
            return;
        }
        hasVideoFrame_ = false;
        frameArrivedMs_ = 0;
        // S3：清空经渲染器完成；flush 后按契约需重新 configure 才能继续 present。
        if (renderer_ != nullptr) {
            renderer_->flush();
            rendererConfigured_ = false;
            configureRenderer();
        }
        if (secondaryOutput_ != nullptr && secondaryOutput_->isVisible()) {
            secondaryOutput_->setFrame(QImage());
        }
        if (controlBar_ != nullptr) {
            controlBar_->setSnapshotEnabled(false);
        }
        update();
        return;
    }

    // 新素材首帧已到达：结束保留期，渲染器切回实时纹理。
    if (holdingLastFrame_) {
        // 复用同一释放路径：停兜底定时器、释放定格缓存并打印重绘统计。
        onHoldLastFrame(false);
        SP_LOG_INFO(QStringLiteral("Ui"), QStringLiteral("切换保留末帧结束（新首帧已到）"));
    }

    const bool hadFrame = hasVideoFrame_;
    hasVideoFrame_ = true;
    frameArrivedMs_ = QDateTime::currentMSecsSinceEpoch();

    // S3：取帧统一交给渲染器；窗口只绘制离屏结果，D3D11 由渲染器直接上屏。
    presentVideoFrame(frame);

    if (secondaryOutput_ != nullptr && secondaryOutput_->isVisible()) {
        const QImage* image = renderedImage();
        if (image != nullptr && !image->isNull()) {
            secondaryOutput_->setFrame(*image);
        }
    }
    if (!hadFrame && controlBar_ != nullptr) {
        controlBar_->setSnapshotEnabled(true);
    }
    if (renderedImage() != nullptr) {
        update();
    }

    // [LEGACY-S3] 旧路径：GLVideoSurface 直连与 frame_ 直接上屏，原样保留但不执行。
    /*
    if (!frame.valid()) {
        if (!hasVideoFrame_) {
            return;
        }
        hasVideoFrame_ = false;
        frame_ = QImage();
        if (glSurface_ != nullptr) {
            glSurface_->clearFrame();
        }
        if (secondaryOutput_ != nullptr && secondaryOutput_->isVisible()) {
            secondaryOutput_->setFrame(QImage());
        }
        if (controlBar_ != nullptr) {
            controlBar_->setSnapshotEnabled(false);
        }
        update();
        return;
    }

    const bool hadFrame = hasVideoFrame_;
    hasVideoFrame_ = true;
    frameArrivedMs_ = QDateTime::currentMSecsSinceEpoch();

    if (frame.yuvFrame != nullptr) {
        // GPU 直绘：图像留给 GL 纹理，窗口自身不再绘制视频。副屏开启时保持 CPU 路径。
        if (glSurface_ != nullptr && !secondaryEnabled_) {
            if (!gpuRenderEnabled_) {
                gpuRenderEnabled_ = true;
                runtime_.setGpuRendering(true);
            }
            if (!glSurface_->isVisible()) {
                glSurface_->show();
            }
            glSurface_->setFrame(frame);
        }
        if (!frame_.isNull()) {
            frame_ = QImage();
            update();
        }
    } else {
        if (glSurface_ != nullptr && glSurface_->isVisible()) {
            glSurface_->hide();
        }
        frame_ = frame.image;
        update();
    }

    if (secondaryOutput_ != nullptr && secondaryOutput_->isVisible() && !frame.image.isNull()) {
        secondaryOutput_->setFrame(frame.image);
    }
    if (!hadFrame && controlBar_ != nullptr) {
        controlBar_->setSnapshotEnabled(true);
    }
    */
}

void PlayerWindow::onClientStateChanged(int state)
{
    clientState_ = state;
    // 加入/断开后刷新房间标签的当前房间标记（自动入房以服务端回执为准）。
    updateRoomTabs();
    if (state == static_cast<int>(sdk::ClientState::Closed)) {
        // 与服务端断开后清空最后一帧，避免画面停在断线瞬间造成“仍在播放”的误解。
        hasVideoFrame_ = false;
        // 断线属于真正停止：结束末帧保留并恢复清黑待机。
        holdingLastFrame_ = false;
        if (holdFrameTimer_ != nullptr) {
            holdFrameTimer_->stop();
        }
        if (renderer_ != nullptr) {
            renderer_->setHoldFrame(false);
        }
        // S3：断线清屏同样经渲染器，清空后重配以便恢复后立即出画。
        if (renderer_ != nullptr) {
            renderer_->flush();
            rendererConfigured_ = false;
            configureRenderer();
        }
        // [LEGACY-S3] 旧路径：清空 frame_ 与 GL 呈现面，原样保留但不执行。
        /*
        frame_ = QImage();
        if (glSurface_ != nullptr) {
            glSurface_->clearFrame();
        }
        */
        if (controlBar_ != nullptr) {
            controlBar_->setSnapshotEnabled(false);
        }
        update();
    }
    updateNetworkIndicator();
    updateTitleMeta();
    applySeekRateControls();
    SP_LOG_DEBUG(QStringLiteral("Ui"), QStringLiteral("连接状态：%1").arg(state));
}

void PlayerWindow::onPlaybackStateChanged(int state, qint64 positionUs,
                                          bool firstFrameReady, bool audioAvailable,
                                          bool clockQualityOk)
{
    const bool stateChanged = state != playbackState_;
    playbackState_ = state;
    Q_UNUSED(positionUs)
    Q_UNUSED(firstFrameReady)
    Q_UNUSED(audioAvailable)
    Q_UNUSED(clockQualityOk)
    updateControlButtons();
    // 播放开始/结束会改变“是否允许切换房间”的门禁，同步刷新标签可用性。
    updateRoomTabs();
    // 兜底：素材已就绪/开始播放时，结束下载提示，恢复素材名显示。
    if (downloadHintActive_ &&
        (state == static_cast<int>(sdk::PlayerPortState::Ready) ||
         state == static_cast<int>(sdk::PlayerPortState::Playing))) {
        downloadHintActive_ = false;
        if (materialNameLabel_ != nullptr) {
            materialNameLabel_->hide();
        }
    }
    // 切换素材时在画面左上角更新并显示素材名。
    updateMaterialNameLabel();
    // 素材加载完成（Ready）或起播（Playing）谁先到都显示一次，5 秒后自动隐藏。
    if (stateChanged &&
        (state == static_cast<int>(sdk::PlayerPortState::Ready) ||
         state == static_cast<int>(sdk::PlayerPortState::Playing))) {
        showMaterialNameHint();
    }
    if (stateChanged && materialPanelVisible_) {
        // 播放列表高亮只在状态切换时刷新，位置推进不触发重排。
        refreshMaterialList();
    }
    SP_LOG_DEBUG(QStringLiteral("Ui"),
                 QStringLiteral("播放界面状态：%1").arg(playbackStateName(state)));
}

void PlayerWindow::onRuntimeError(const QString& message)
{
    showToast(message);
}

void PlayerWindow::onClockSynced(qint64 offsetUs, quint64 rttUs)
{
    Q_UNUSED(offsetUs)
    Q_UNUSED(rttUs)
}

void PlayerWindow::onMaterialUploadState(const QString& text)
{
    materialText_ = text;
    if (uploadStatusLabel_ != nullptr) {
        uploadStatusLabel_->setText(text);
    }
    if (cancelUploadButton_ != nullptr) {
        cancelUploadButton_->setVisible(runtime_.materialUploading());
    }
    if (materialButton_ != nullptr) {
        materialButton_->setEnabled(!runtime_.materialUploading());
    }
    showTransfer(text);
}

void PlayerWindow::onMaterialDownloadState(const QString& text)
{
    // 下载提示改到画面左上角的素材名位置，避免浮动横幅遮挡标题栏。
    // 运行时格式：“下载中 45%  c1.mp4”。
    static const QRegularExpression re(QStringLiteral("^下载中\\s+(\\d+)%\\s+(.+)$"));
    const QRegularExpressionMatch match = re.match(text);
    if (match.hasMatch()) {
        showMaterialDownloadState(match.captured(2), match.captured(1).toInt());
    } else {
        showTransfer(text);
    }
}

void PlayerWindow::onMaterialLibraryChanged()
{
    refreshMaterialList();
    updateControlButtons();
    if (cancelUploadButton_ != nullptr) {
        cancelUploadButton_->setVisible(runtime_.materialUploading());
    }
    if (materialButton_ != nullptr) {
        materialButton_->setEnabled(!runtime_.materialUploading());
    }
}

void PlayerWindow::onMaterialLibraryStatus(const QString& text)
{
    const bool changed = text != materialSyncText_;
    materialSyncText_ = text;
    if (materialStatusLabel_ != nullptr) {
        materialStatusLabel_->setText(text);
    }
    // 下载信息与空素材提示要在主界面可见（不依赖素材库子窗口是否打开）。
    if (changed) {
        if (text.contains(QStringLiteral("本地没有素材"))) {
            showToast(text);
        }
        if (text.contains(QStringLiteral("素材同步中"))) {
            // 进度显示在画面左上角的素材名位置：“素材名 素材正在下载（xx%）”。
            static const QRegularExpression current(
                QStringLiteral("当前\\s+(.+?)\\s+(\\d+)%"));
            static const QRegularExpression anyPercent(QStringLiteral("(\\d+)%"));
            int percent = 0;
            QString name;
            const QRegularExpressionMatch match = current.match(text);
            if (match.hasMatch()) {
                name = match.captured(1);
                percent = match.captured(2).toInt();
            } else {
                const QRegularExpressionMatch percentMatch = anyPercent.match(text);
                if (percentMatch.hasMatch()) {
                    percent = percentMatch.captured(1).toInt();
                }
            }
            showMaterialDownloadState(name, percent);
        } else if (downloadHintActive_) {
            // 同步结束：恢复当前素材名提示（没有可播放素材时保持隐藏）。
            downloadHintActive_ = false;
            if (materialNameLabel_ != nullptr) {
                materialNameLabel_->hide();
            }
            updateMaterialNameLabel();
        }
    }
    if (cancelUploadButton_ != nullptr) {
        cancelUploadButton_->setVisible(runtime_.materialUploading());
    }
    if (materialButton_ != nullptr) {
        materialButton_->setEnabled(!runtime_.materialUploading());
    }
}

} // namespace syncplayer::player
