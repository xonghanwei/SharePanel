#include "playbackcontrolbar.h"

#include <QCursor>
#include <QEvent>
#include <QGraphicsOpacityEffect>
#include <QGridLayout>
#include <QGuiApplication>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPropertyAnimation>
#include <QSignalBlocker>
#include <QSlider>
#include <QStyle>
#include <QTimer>
#include <QToolButton>
#include <QToolTip>
#include <QVariant>
#include <QWheelEvent>

namespace {
const QList<double>& speedOptions()
{
    static const QList<double> options{0.5, 0.75, 1.0, 1.25, 1.5, 2.0};
    return options;
}

QString speedText(double speed)
{
    return speed == 1.0 ? QStringLiteral("1x")
                        : QString::number(speed, 'g', 2) + QStringLiteral("x");
}

// 禁用控件也要说明“为什么点不了”：保留原有文案，追加当前原因。
QString tipWithReason(const QString& base, bool enabled, const QString& reason)
{
    if (enabled || reason.isEmpty())
        return base;
    return base + QStringLiteral("（%1）").arg(reason);
}
}  // namespace

// [LEGACY-S4] #include "mediaplayer.h"
#include "syncplayer/sdk/FeatureGates.h"
#include "overlaystyle.h"
#include "playerdatastore.h"

namespace {

const int kIdleTimeoutMs = 3000;

// 控件尺寸档位：优先使用与顶部工具条一致的大按钮，空间不足时逐级收缩
struct BarMetrics {
    int button;
    int icon;
    int labelWidth;
    int comboWidth;
    int volumeMin;
    int volumeMax;
    int progressMin;
};

// 控件尺寸：以 32px 按钮为基准，按播放器缩放比例等比换算各子控件尺寸
BarMetrics metricsForButton(int button)
{
    const double r = button / 32.0;
    return {
        qMax(12, button),
        qMax(8, qRound(18 * r)),    // icon
        qMax(22, qRound(40 * r)),   // labelWidth
        qMax(38, qRound(64 * r)),   // comboWidth
        qMax(20, qRound(40 * r)),   // volumeMin
        qMax(28, qRound(56 * r)),   // volumeMax
        qMax(28, qRound(56 * r))    // progressMin
    };
}

// 单行：上一条/播放/暂停/停止/下一条 + 两个时间 + 进度 + 倍速 + 静音 + 音量 + 循环 + 全屏
int singleRowNeed(const BarMetrics& m)
{
    return 5 * m.button + 2 * m.labelWidth + m.comboWidth + 5 * m.button + m.volumeMin
           + m.progressMin + 14 * sp::overlay::kSpacing + 2 * sp::overlay::kPadding;
}

// 双行：第一行时间/进度，第二行传输控制 + 倍速/音量/循环/全屏
int twoRowNeed(const BarMetrics& m)
{
    const int row0 = 2 * m.labelWidth + m.progressMin + 2 * sp::overlay::kSpacing
                     + 2 * sp::overlay::kPadding;
    const int row1 = 5 * m.button + m.comboWidth + 5 * m.button + m.volumeMin
                     + 11 * sp::overlay::kSpacing + 2 * sp::overlay::kPadding;
    return qMax(row0, row1);
}

// 三行（极窄播放器兜底）：进度行 / 传输行 / 倍速音量循环全屏行
int threeRowNeed(const BarMetrics& m)
{
    const int row0 = 2 * m.labelWidth + m.progressMin + 2 * sp::overlay::kSpacing
                     + 2 * sp::overlay::kPadding;
    const int row1 = 5 * m.button + 4 * sp::overlay::kSpacing + 2 * sp::overlay::kPadding;
    const int row2 = m.comboWidth + 5 * m.button + m.volumeMin + 6 * sp::overlay::kSpacing
                     + 2 * sp::overlay::kPadding;
    return qMax(row0, qMax(row1, row2));
}

struct BarLayout {
    BarMetrics metrics;
    int rows = 1;
};

// 依据播放器尺寸选择档位与行数：先按播放器缩放比例算出基准按钮尺寸，
// 再按可用宽度决定单行/双行/三行；若仍放不下则逐步缩小按钮（最低 12px）。
BarLayout resolveBarLayout(const QSize& host)
{
    const double scale = sp::overlay::scaleForTile(host);
    int button = qRound(sp::overlay::kButtonSize * scale);
    button = qBound(12, button, sp::overlay::kButtonSize);

    const int available = qMax(0, host.width() - 2 * sp::overlay::kEdgeMargin);

    for (int rows : {1, 2, 3}) {
        const BarMetrics m = metricsForButton(button);
        const int need = rows == 1 ? singleRowNeed(m)
                         : rows == 2 ? twoRowNeed(m)
                         : threeRowNeed(m);
        if (need <= available)
            return {m, rows};
    }
    // 极窄播放器兜底：逐档缩小按钮直到三行能放下
    int smallButton = button;
    while (smallButton > 12) {
        smallButton -= 2;
        const BarMetrics m = metricsForButton(smallButton);
        if (threeRowNeed(m) <= available)
            return {m, 3};
    }
    return {metricsForButton(12), 3};
}

int firstRowHeight(const BarMetrics& m, int rows)
{
    // 双行/三行时进度行压缩到 18px，其余行与按钮等高
    return rows == 1 ? m.button : qMin(m.button, 18);
}

int barHeightFor(const BarLayout& layout, double scale = 1.0)
{
    const int padding = qMax(1, qRound(sp::overlay::kPadding * scale));
    const int spacing = qMax(1, qRound(sp::overlay::kSpacing * scale));
    const int rowHeight = firstRowHeight(layout.metrics, layout.rows);
    return 2 * padding + rowHeight
           + (layout.rows - 1) * (layout.metrics.button + spacing);
}

QPixmap iconCanvas()
{
    QPixmap pixmap(36, 36);
    pixmap.setDevicePixelRatio(2.0);
    pixmap.fill(Qt::transparent);
    return pixmap;
}

QIcon volumeIcon(bool muted)
{
    QPixmap pixmap = iconCanvas();
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    const QColor color(240, 246, 255);
    QPen pen(color);
    pen.setWidthF(1.5);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);

    QPolygonF speaker;
    speaker << QPointF(3.5, 7.0) << QPointF(6.5, 7.0) << QPointF(10.0, 3.5)
            << QPointF(10.0, 14.5) << QPointF(6.5, 11.0) << QPointF(3.5, 11.0);
    painter.drawPolygon(speaker);

    if (muted) {
        painter.setPen(QPen(QColor(255, 120, 110), 1.8));
        painter.drawLine(QPointF(11.8, 6.5), QPointF(15.2, 10.5));
        painter.drawLine(QPointF(15.2, 6.5), QPointF(11.8, 10.5));
    } else {
        painter.drawArc(QRectF(9.5, 5.6, 6.0, 7.0), -55 * 16, 110 * 16);
        painter.drawArc(QRectF(8.8, 3.6, 9.0, 11.0), -55 * 16, 110 * 16);
    }
    painter.end();
    return QIcon(pixmap);
}

QIcon loopIcon(sp::LoopMode mode)
{
    QPixmap pixmap = iconCanvas();
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    const QColor color(240, 246, 255);
    QPen pen(color);
    pen.setWidthF(1.5);
    pen.setCapStyle(Qt::RoundCap);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);

    if (mode == sp::LoopMode::Sequential) {
        // 直线箭头 + 末端停止线：顺序播放到末尾即停
        painter.drawLine(QPointF(3.4, 9.0), QPointF(11.8, 9.0));
        painter.drawLine(QPointF(9.6, 6.6), QPointF(12.2, 9.0));
        painter.drawLine(QPointF(12.2, 9.0), QPointF(9.6, 11.4));
        painter.drawLine(QPointF(14.2, 6.0), QPointF(14.2, 12.0));
    } else {
        // 环形箭头：列表循环 / 单曲循环
        painter.drawArc(QRectF(3.4, 5.2, 11.2, 7.6), 25 * 16, 310 * 16);
        painter.drawLine(QPointF(11.8, 3.9), QPointF(14.3, 5.5));
        painter.drawLine(QPointF(14.3, 5.5), QPointF(11.8, 7.2));
        if (mode == sp::LoopMode::SingleLoop) {
            // 中心矢量 “1”：不依赖系统字体，避免无字体环境下丢失标识
            painter.drawLine(QPointF(9.4, 5.4), QPointF(9.4, 12.4));
            painter.drawLine(QPointF(9.4, 5.4), QPointF(7.8, 6.6));
        }
    }
    painter.end();
    return QIcon(pixmap);
}

QIcon fullscreenIcon()
{
    QPixmap pixmap = iconCanvas();
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    const QColor color(240, 246, 255);
    QPen pen(color);
    pen.setWidthF(1.5);
    pen.setCapStyle(Qt::RoundCap);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);

    // 四角外扩：全屏标识
    painter.drawLine(QPointF(3.4, 7.2), QPointF(3.4, 3.4));
    painter.drawLine(QPointF(3.4, 3.4), QPointF(7.2, 3.4));
    painter.drawLine(QPointF(14.6, 7.2), QPointF(14.6, 3.4));
    painter.drawLine(QPointF(14.6, 3.4), QPointF(10.8, 3.4));
    painter.drawLine(QPointF(3.4, 10.8), QPointF(3.4, 14.6));
    painter.drawLine(QPointF(3.4, 14.6), QPointF(7.2, 14.6));
    painter.drawLine(QPointF(14.6, 10.8), QPointF(14.6, 14.6));
    painter.drawLine(QPointF(14.6, 14.6), QPointF(10.8, 14.6));
    painter.end();
    return QIcon(pixmap);
}

QIcon snapshotIcon()
{
    QPixmap pixmap = iconCanvas();
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    QPen pen(QColor(240, 246, 255));
    pen.setWidthF(1.6);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);
    painter.drawRoundedRect(QRectF(3.0, 6.0, 12.0, 8.5), 2.0, 2.0);
    painter.drawLine(QPointF(6.5, 6.0), QPointF(7.3, 4.2));
    painter.drawLine(QPointF(7.3, 4.2), QPointF(10.7, 4.2));
    painter.drawLine(QPointF(10.7, 4.2), QPointF(11.5, 6.0));
    painter.drawEllipse(QPointF(9.0, 10.2), 2.4, 2.4);
    painter.end();
    return QIcon(pixmap);
}

QIcon playlistIcon()
{
    QPixmap pixmap = iconCanvas();
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    QPen pen(QColor(219, 230, 245));
    pen.setWidthF(1.5);
    pen.setJoinStyle(Qt::RoundJoin);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);
    painter.drawRoundedRect(QRectF(3.5, 4.0, 13.0, 12.0), 1.5, 1.5);
    painter.drawLine(QPointF(6.5, 7.5), QPointF(13.5, 7.5));
    painter.drawLine(QPointF(6.5, 10.0), QPointF(13.5, 10.0));
    painter.drawLine(QPointF(6.5, 12.5), QPointF(11.5, 12.5));
    return QIcon(pixmap);
}

QIcon fileIcon()
{
    QPixmap pixmap = iconCanvas();
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    QPen pen(QColor(240, 246, 255));
    pen.setWidthF(1.6);
    pen.setJoinStyle(Qt::RoundJoin);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);

    QPainterPath folder;
    folder.moveTo(3.0, 6.2);
    folder.lineTo(6.6, 6.2);
    folder.lineTo(8.0, 8.0);
    folder.lineTo(15.0, 8.0);
    folder.lineTo(15.0, 13.4);
    folder.lineTo(3.0, 13.4);
    folder.closeSubpath();
    painter.drawPath(folder);
    painter.end();
    return QIcon(pixmap);
}

enum class TransportKind { Play, Pause, Stop, Previous, JumpBackward, JumpForward, Next,
                           StepBackward, StepForward };

QIcon transportIcon(TransportKind kind)
{
    QPixmap pixmap = iconCanvas();
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(240, 246, 255));

    switch (kind) {
    case TransportKind::Play: {
        // 实心三角形（指向右侧）
        QPolygonF triangle;
        triangle << QPointF(6.2, 4.0) << QPointF(6.2, 14.0) << QPointF(14.4, 9.0);
        painter.drawPolygon(triangle);
        break;
    }
    case TransportKind::Pause:
        // 双竖条
        painter.drawRect(QRectF(4.8, 4.0, 3.2, 10.0));
        painter.drawRect(QRectF(10.4, 4.0, 3.2, 10.0));
        break;
    case TransportKind::Stop:
        // 实心方块
        painter.drawRect(QRectF(4.6, 4.6, 8.8, 8.8));
        break;
    case TransportKind::Previous: {
        // 停止线 + 左向三角形：切换到上一条
        painter.drawRect(QRectF(3.2, 4.0, 1.8, 10.0));
        QPolygonF triangle;
        triangle << QPointF(13.6, 4.0) << QPointF(13.6, 14.0) << QPointF(5.6, 9.0);
        painter.drawPolygon(triangle);
        break;
    }
    case TransportKind::JumpBackward: {
        // 两个朝左的三角形：快退 N 秒（区别于上一条的停止线）
        QPolygonF t1, t2;
        t1 << QPointF(10.6, 4.0) << QPointF(10.6, 14.0) << QPointF(4.6, 9.0);
        t2 << QPointF(15.2, 4.0) << QPointF(15.2, 14.0) << QPointF(9.2, 9.0);
        painter.drawPolygon(t1);
        painter.drawPolygon(t2);
        break;
    }
    case TransportKind::JumpForward: {
        // 两个朝右的三角形：快进 N 秒（区别于下一条的停止线）
        QPolygonF t1, t2;
        t1 << QPointF(2.8, 4.0) << QPointF(2.8, 14.0) << QPointF(8.8, 9.0);
        t2 << QPointF(7.4, 4.0) << QPointF(7.4, 14.0) << QPointF(13.4, 9.0);
        painter.drawPolygon(t1);
        painter.drawPolygon(t2);
        break;
    }
    case TransportKind::Next: {
        // 右向三角形 + 停止线：切换到下一条
        QPolygonF triangle;
        triangle << QPointF(4.4, 4.0) << QPointF(4.4, 14.0) << QPointF(12.4, 9.0);
        painter.drawPolygon(triangle);
        painter.drawRect(QRectF(13.0, 4.0, 1.8, 10.0));
        break;
    }
    case TransportKind::StepBackward: {
        // 单三角 + 右侧帧线：逐帧后退（区别于快退的双三角）
        QPolygonF triangle;
        triangle << QPointF(11.6, 4.0) << QPointF(11.6, 14.0) << QPointF(5.0, 9.0);
        painter.drawPolygon(triangle);
        painter.drawRect(QRectF(12.8, 4.0, 1.4, 10.0));
        break;
    }
    case TransportKind::StepForward: {
        // 左侧帧线 + 单三角：逐帧前进（区别于快进的双三角）
        painter.drawRect(QRectF(3.8, 4.0, 1.4, 10.0));
        QPolygonF triangle;
        triangle << QPointF(6.6, 4.0) << QPointF(6.6, 14.0) << QPointF(13.2, 9.0);
        painter.drawPolygon(triangle);
        break;
    }
    }
    painter.end();
    return QIcon(pixmap);
}

} // namespace

PlaybackControlBar::PlaybackControlBar(QWidget* host, bool opaque)
    : QWidget(host)
    , m_host(host)
{
    setObjectName(QStringLiteral("PlaybackControlBar"));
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
        if (interactionActive()) {
            m_idleTimer->start(kIdleTimeoutMs);
            return;
        }
        hideBar();
    });

    // 无合成器平台不创建透明度效果：QGraphicsOpacityEffect 会引入 ARGB 窗口，
    // 而无合成器时深度 32 的窗口不会被显示（只映射不绘制）。
    if (!opaque) {
        m_opacity = new QGraphicsOpacityEffect(this);
        m_opacity->setOpacity(1.0);
        setGraphicsEffect(m_opacity);
        m_fade = new QPropertyAnimation(m_opacity, "opacity", this);
        m_fade->setDuration(160);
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
    setMouseTracking(true);   // 禁用按钮的悬停提示依赖父容器收到 MouseMove
    installEventFilter(this);
    m_watchedChildren = findChildren<QWidget*>();
    for (QWidget* child : m_watchedChildren)
        child->installEventFilter(this);

    reposition();
    show();
    raise();
    m_idleTimer->start(kIdleTimeoutMs);
}

void PlaybackControlBar::buildUi()
{
    m_grid = new QGridLayout(this);
    m_grid->setContentsMargins(sp::overlay::kPadding, sp::overlay::kPadding,
                               sp::overlay::kPadding, sp::overlay::kPadding);
    m_grid->setHorizontalSpacing(sp::overlay::kSpacing);
    m_grid->setVerticalSpacing(sp::overlay::kSpacing);

    m_currentLabel = new QLabel(QStringLiteral("00:00"), this);
    m_currentLabel->setObjectName(QStringLiteral("BarTimeLabel"));
    m_currentLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_currentLabel->setFixedSize(40, sp::overlay::kButtonSize);

    m_progress = new QSlider(Qt::Horizontal, this);
    m_progress->setObjectName(QStringLiteral("BarProgress"));
    m_progress->setRange(0, 1);
    m_progress->setValue(0);
    m_progress->setEnabled(false);
    m_progress->setPageStep(1000);
    m_progress->setTracking(true);

    m_totalLabel = new QLabel(QStringLiteral("00:00"), this);
    m_totalLabel->setObjectName(QStringLiteral("BarTimeLabel"));
    m_totalLabel->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    m_totalLabel->setFixedSize(40, sp::overlay::kButtonSize);

    m_speedButton = new QToolButton(this);
    m_speedButton->setObjectName(QStringLiteral("BarSpeed"));
    m_speedButton->setFocusPolicy(Qt::NoFocus);
    m_speedButton->setCursor(Qt::PointingHandCursor);
    m_speedButton->setFixedSize(64, sp::overlay::kButtonSize);
    m_speedButton->setAutoRaise(true);
    m_speedButton->setToolTip(QStringLiteral("播放速度"));
    m_speedButton->setPopupMode(QToolButton::InstantPopup);
    m_speedButton->setText(QStringLiteral("1x"));

    m_speedMenu = new QMenu(m_speedButton);
    m_speedMenu->setObjectName(QStringLiteral("BarSpeedMenu"));
    for (double speed : speedOptions()) {
        QAction* action = m_speedMenu->addAction(speedText(speed));
        action->setCheckable(true);
        action->setChecked(speed == 1.0);
        action->setData(speed);
        connect(action, &QAction::triggered, this, [this, speed]() {
            updateSpeedButton(speed);
            if (!m_hasView)
                return;
            emit rateRequested(speed);  // 统一交给控制器链路
            emit stateDirty();
            notifyActivity();
        });
    }
    m_speedButton->setMenu(m_speedMenu);
    connect(m_speedMenu, &QMenu::aboutToShow, this, [this]() { notifyActivity(); });

    m_muteButton = new QToolButton(this);
    m_muteButton->setObjectName(QStringLiteral("BarMute"));
    m_muteButton->setFixedSize(sp::overlay::kButtonSize, sp::overlay::kButtonSize);
    m_muteButton->setIconSize(QSize(sp::overlay::kIconSize, sp::overlay::kIconSize));
    m_muteButton->setAutoRaise(true);
    m_muteButton->setFocusPolicy(Qt::NoFocus);
    m_muteButton->setCursor(Qt::PointingHandCursor);
    m_muteButton->setToolTip(QStringLiteral("静音/取消静音"));

    m_volumeSlider = new QSlider(Qt::Horizontal, this);
    m_volumeSlider->setObjectName(QStringLiteral("BarVolume"));
    m_volumeSlider->setRange(0, 100);
    m_volumeSlider->setValue(m_volume);
    m_volumeSlider->setMinimumWidth(40);
    m_volumeSlider->setMaximumWidth(56);
    m_volumeSlider->setToolTip(QStringLiteral("音量 100%"));

    m_loopButton = new QToolButton(this);
    m_loopButton->setObjectName(QStringLiteral("BarLoop"));
    m_loopButton->setFixedSize(sp::overlay::kButtonSize, sp::overlay::kButtonSize);
    m_loopButton->setIconSize(QSize(sp::overlay::kIconSize, sp::overlay::kIconSize));
    m_loopButton->setAutoRaise(true);
    m_loopButton->setFocusPolicy(Qt::NoFocus);
    m_loopButton->setCursor(Qt::PointingHandCursor);
    m_loopButton->setProperty("looping", false);

    // 全屏 / 退出全屏（与双击播放区等效）
    m_fullscreenButton = new QToolButton(this);
    m_fullscreenButton->setObjectName(QStringLiteral("BarFullscreen"));
    m_fullscreenButton->setFixedSize(sp::overlay::kButtonSize, sp::overlay::kButtonSize);
    m_fullscreenButton->setIconSize(QSize(sp::overlay::kIconSize, sp::overlay::kIconSize));
    m_fullscreenButton->setIcon(fullscreenIcon());
    m_fullscreenButton->setAutoRaise(true);
    m_fullscreenButton->setFocusPolicy(Qt::NoFocus);
    m_fullscreenButton->setCursor(Qt::PointingHandCursor);
    m_fullscreenButton->setToolTip(QStringLiteral("全屏 / 退出全屏（双击播放区同效）"));
    connect(m_fullscreenButton, &QToolButton::clicked, this,
            &PlaybackControlBar::fullscreenRequested);

    // 快照（迁移自播放器顶部工具栏，与底部控制条同一套外观）
    m_snapshotButton = new QToolButton(this);
    m_snapshotButton->setObjectName(QStringLiteral("BarSnapshot"));
    m_snapshotButton->setFixedSize(sp::overlay::kButtonSize, sp::overlay::kButtonSize);
    m_snapshotButton->setIconSize(QSize(sp::overlay::kIconSize, sp::overlay::kIconSize));
    m_snapshotButton->setIcon(snapshotIcon());
    m_snapshotButton->setAutoRaise(true);
    m_snapshotButton->setFocusPolicy(Qt::NoFocus);
    m_snapshotButton->setCursor(Qt::PointingHandCursor);
    m_snapshotButton->setToolTip(QStringLiteral("保存快照"));

    // 文件工具（迁移自播放器顶部工具栏，与底部控制条同一套外观）
    m_fileButton = new QToolButton(this);
    m_fileButton->setObjectName(QStringLiteral("BarFile"));
    m_fileButton->setFixedSize(sp::overlay::kButtonSize, sp::overlay::kButtonSize);
    m_fileButton->setIconSize(QSize(sp::overlay::kIconSize, sp::overlay::kIconSize));
    m_fileButton->setIcon(fileIcon());
    m_fileButton->setAutoRaise(true);
    m_fileButton->setFocusPolicy(Qt::NoFocus);
    m_fileButton->setCursor(Qt::PointingHandCursor);
    m_fileButton->setToolTip(QStringLiteral("打开本地文件…"));

    // 本地播放列表按钮：主播/分播均可用，用于选择本地文件并顺序播放
    m_playlistButton = new QToolButton(this);
    m_playlistButton->setObjectName(QStringLiteral("BarPlaylist"));
    m_playlistButton->setFixedSize(sp::overlay::kButtonSize, sp::overlay::kButtonSize);
    m_playlistButton->setIconSize(QSize(sp::overlay::kIconSize, sp::overlay::kIconSize));
    m_playlistButton->setIcon(playlistIcon());
    m_playlistButton->setAutoRaise(true);
    m_playlistButton->setFocusPolicy(Qt::NoFocus);
    m_playlistButton->setCursor(Qt::PointingHandCursor);
    m_playlistButton->setToolTip(QStringLiteral("播放列表"));

    // 传输控制：播放 / 暂停 / 停止（迁移自播放器顶部工具栏）
    auto makeTransport = [this](const QString& name, TransportKind kind, const QString& tip) {
        auto* button = new QToolButton(this);
        button->setObjectName(name);
        button->setFixedSize(sp::overlay::kButtonSize, sp::overlay::kButtonSize);
        button->setIconSize(QSize(sp::overlay::kIconSize, sp::overlay::kIconSize));
        button->setAutoRaise(true);
        button->setFocusPolicy(Qt::NoFocus);
        button->setCursor(Qt::PointingHandCursor);
        button->setIcon(transportIcon(kind));
        button->setToolTip(tip);
        button->setEnabled(false);
        return button;
    };
    m_playButton = makeTransport(QStringLiteral("BarPlay"), TransportKind::Play,
                                 QStringLiteral("播放"));
    m_pauseButton = makeTransport(QStringLiteral("BarPause"), TransportKind::Pause,
                                  QStringLiteral("暂停"));
    m_stopButton = makeTransport(QStringLiteral("BarStop"), TransportKind::Stop,
                                 QStringLiteral("停止"));
    m_prevButton = makeTransport(QStringLiteral("BarPrev"), TransportKind::Previous,
                                 QStringLiteral("上一个素材"));
    m_jumpBackwardButton = makeTransport(QStringLiteral("BarJumpBack"), TransportKind::JumpBackward,
                                         QStringLiteral("快退 5 秒（Shift 加大步长）"));
    m_jumpForwardButton = makeTransport(QStringLiteral("BarJumpFwd"), TransportKind::JumpForward,
                                        QStringLiteral("快进 5 秒（Shift 加大步长）"));
    m_stepBackwardButton = makeTransport(QStringLiteral("BarStepBack"), TransportKind::StepBackward,
                                         QStringLiteral("上一帧（暂停态，快捷键 A）"));
    m_stepForwardButton = makeTransport(QStringLiteral("BarStepFwd"), TransportKind::StepForward,
                                        QStringLiteral("下一帧（暂停态，快捷键 D）"));
    m_nextButton = makeTransport(QStringLiteral("BarNext"), TransportKind::Next,
                                 QStringLiteral("下一个素材"));
    // 播放列表导航需由播放器确认列表可用后才启用
    m_prevButton->setEnabled(false);
    m_nextButton->setEnabled(false);
    // 快进快退：有有效素材且允许 seek 时启用（暂停/停止态也可跳转）
    m_jumpBackwardButton->setEnabled(false);
    m_jumpForwardButton->setEnabled(false);
    // 逐帧：仅在暂停态且允许 seek 时启用，由 updateTransportButtons 统一刷新
    m_stepBackwardButton->setEnabled(false);
    m_stepForwardButton->setEnabled(false);

    placeControls(1);
    updateVolumeIcon();
    updateLoopButton();
    updateTransportButtons();

    setStyleSheet(QStringLiteral(
        "QLabel#BarTimeLabel { color: rgba(219, 230, 245, 235); }"
        "QSlider#BarProgress::groove:horizontal, QSlider#BarVolume::groove:horizontal {"
        "  height: 4px; background: #2a3648; border: 1px solid rgba(130, 165, 210, 0.18); border-radius: 2px;"
        "}"
        "QSlider#BarProgress::sub-page:horizontal, QSlider#BarVolume::sub-page:horizontal {"
        "  background: #3d8bfd; border-radius: 2px;"
        "}"
        "QSlider#BarProgress::handle:horizontal, QSlider#BarVolume::handle:horizontal {"
        "  width: 12px; height: 12px; margin: -4px 0; background: #9be0ff;"
        "  border: 1px solid #121824; border-radius: 6px;"
        "}"
        "QSlider#BarProgress:disabled::sub-page:horizontal {"
        "  background: #243044;"
        "}"
        "QToolButton#BarSpeed {"
        "  background: rgba(255, 255, 255, 0.10);"
        "  border: 1px solid rgba(255, 255, 255, 0.22);"
        "  border-radius: 6px; color: #f0f6ff; padding: 0 2px;"
        "}"
        "QToolButton#BarSpeed:hover { border-color: rgba(255, 255, 255, 0.40); }"
        "QToolButton#BarSpeed::menu-indicator { image: none; width: 0px; }"
        "QMenu#BarSpeedMenu {"
        "  background: #1b2432; color: #f0f6ff;"
        "  border: 1px solid rgba(255, 255, 255, 0.18);"
        "}"
        "QMenu#BarSpeedMenu::item:selected { background: #2f6fd0; }"
        // 与顶部 FloatingToolButton 保持同一套按钮外观：透明底 + 细描边 + 6px 圆角
        "QToolButton#BarMute, QToolButton#BarLoop, QToolButton#BarSnapshot, QToolButton#BarFile,"
        "QToolButton#BarPlaylist,"
        "QToolButton#BarPlay, QToolButton#BarPause, QToolButton#BarStop,"
        "QToolButton#BarPrev, QToolButton#BarNext, QToolButton#BarFullscreen,"
        "QToolButton#BarJumpBack, QToolButton#BarJumpFwd,"
        "QToolButton#BarStepBack, QToolButton#BarStepFwd {"
        "  background: transparent; border: 1px solid rgba(255, 255, 255, 0.16);"
        "  border-radius: 6px;"
        "}"
        "QToolButton#BarMute:hover, QToolButton#BarLoop:hover,"
        "QToolButton#BarSnapshot:hover, QToolButton#BarFile:hover, QToolButton#BarPlaylist:hover,"
        "QToolButton#BarPlay:hover, QToolButton#BarPause:hover, QToolButton#BarStop:hover,"
        "QToolButton#BarPrev:hover, QToolButton#BarNext:hover, QToolButton#BarFullscreen:hover,"
        "QToolButton#BarJumpBack:hover, QToolButton#BarJumpFwd:hover,"
        "QToolButton#BarStepBack:hover, QToolButton#BarStepFwd:hover {"
        "  background: rgba(255, 255, 255, 0.18);"
        "  border-color: rgba(255, 255, 255, 0.35);"
        "}"
        "QToolButton#BarMute:pressed, QToolButton#BarLoop:pressed,"
        "QToolButton#BarSnapshot:pressed, QToolButton#BarFile:pressed, QToolButton#BarPlaylist:pressed,"
        "QToolButton#BarPlay:pressed, QToolButton#BarPause:pressed, QToolButton#BarStop:pressed,"
        "QToolButton#BarPrev:pressed, QToolButton#BarNext:pressed,"
        "QToolButton#BarFullscreen:pressed, QToolButton#BarJumpBack:pressed, QToolButton#BarJumpFwd:pressed,"
        "QToolButton#BarStepBack:pressed, QToolButton#BarStepFwd:pressed {"
        "  background: rgba(255, 255, 255, 0.30);"
        "}"
        "QToolButton#BarPlay:disabled, QToolButton#BarPause:disabled,"
        "QToolButton#BarStop:disabled, QToolButton#BarPrev:disabled,"
        "QToolButton#BarNext:disabled, QToolButton#BarSnapshot:disabled,"
        "QToolButton#BarFile:disabled, QToolButton#BarPlaylist:disabled, QToolButton#BarJumpBack:disabled,"
        "QToolButton#BarJumpFwd:disabled, QToolButton#BarStepBack:disabled,"
        "QToolButton#BarStepFwd:disabled {"
        "  background: transparent; border-color: rgba(255, 255, 255, 0.08);"
        "}"
        "QToolButton#BarLoop[looping=\"true\"] {"
        "  background: rgba(56, 150, 255, 0.45);"
        "  border: 1px solid rgba(130, 200, 255, 0.90);"
        "}"
        "QToolButton#BarLoop[looping=\"true\"]:hover { background: rgba(61, 139, 253, 0.60); }"
        ));
    connect(m_progress, &QSlider::sliderPressed, this, [this]() {
        m_scrubbing = true;
        // [LEGACY-S4] m_seekWasPlaying = m_player->state() == MediaPlayer::Playing;
        // [LEGACY-S4] if (m_seekWasPlaying) m_player->pause();
        m_seekWasPlaying = m_hasView && m_view.state == 1;
        notifyActivity();
    });
    connect(m_progress, &QSlider::sliderMoved, this, [this](int value) {
        updateTimeLabels(value / 1000.0, m_duration);
    });
    connect(m_progress, &QSlider::sliderReleased, this, [this]() {
        m_scrubbing = false;
        // [LEGACY-S4] if (!m_player) return; m_player->seek(target); m_player->play();
        if (!m_hasView)
            return;
        const double target = m_progress->value() / 1000.0;
        emit seekRequested(target);  // 统一下发到控制器链路
        if (m_seekWasPlaying) {
            if (syncplayer::sdk::gates::allow(
                    syncplayer::sdk::gates::Gate::UiPlayCommand,
                                  "进度条释放恢复播放")) {
                emit playRequested();
            }
        }
        emit stateDirty();
        notifyActivity();
    });

    connect(m_muteButton, &QToolButton::clicked, this, [this]() {
        m_muted = !m_muted;
        // [LEGACY-S4] if (m_player) m_player->setMuted(m_muted);
        updateVolumeIcon();
        emit muteControlRequested(m_muted);  // 同步到远端
        emit mutedChanged(m_muted);
        emit stateDirty();
        notifyActivity();
    });

    connect(m_volumeSlider, &QSlider::valueChanged, this, [this](int value) {
        m_volume = value;
        // [LEGACY-S4] if (m_player) m_player->setVolume(value);
        m_volumeSlider->setToolTip(QStringLiteral("音量 %1%").arg(value));
        emit volumeChanged(value);
        emit volumeControlRequested(value);  // 同步到远端
        emit stateDirty();
        notifyActivity();
    });

    connect(m_loopButton, &QToolButton::clicked, this, [this]() {
        // 顺序播放 → 列表循环 → 单曲循环 → 顺序播放
        const sp::LoopMode mode = sp::nextLoopMode(m_loopMode);
        setLoopMode(mode);
        emit loopModeChanged(int(mode));
        flashLoopHint(QStringLiteral("已切换为 %1").arg(sp::loopModeName(mode)));
        notifyActivity();
    });

    // 传输控制点击只发请求：播放权威在主播控制链路（HostCommand → 服务端 → 分播），
    // 由接收方统一驱动本地播放器。若这里先直接操作本地播放器，宿主端会先变成
    // Stopped/Playing，导致随后按端口状态判断时把命令拦下（停止命令发不出去、
    // 停止后按播放会被服务端判为 InvalidPhase），分播与主播随之分叉。
    connect(m_playButton, &QToolButton::clicked, this, [this]() {
        emit playRequested();
        emit stateDirty();
        notifyActivity();
    });
    connect(m_pauseButton, &QToolButton::clicked, this, [this]() {
        emit pauseRequested();
        emit stateDirty();
        notifyActivity();
    });
    connect(m_stopButton, &QToolButton::clicked, this, [this]() {
        emit stopRequested();
        emit stateDirty();
        notifyActivity();
    });
    connect(m_prevButton, &QToolButton::clicked, this, [this]() {
        emit previousRequested();
        notifyActivity();
    });
    connect(m_nextButton, &QToolButton::clicked, this, [this]() {
        emit nextRequested();
        notifyActivity();
    });
    // 快退 / 快进：默认 ±5 s，按住 Shift 时 ±10 s
    connect(m_jumpBackwardButton, &QToolButton::clicked, this, [this]() {
        const double delta = QGuiApplication::keyboardModifiers() & Qt::ShiftModifier
                                 ? 10.0 : 5.0;
        emit jumpBackwardRequested(delta);
        emit stateDirty();
        notifyActivity();
    });
    connect(m_jumpForwardButton, &QToolButton::clicked, this, [this]() {
        const double delta = QGuiApplication::keyboardModifiers() & Qt::ShiftModifier
                                 ? 10.0 : 5.0;
        emit jumpForwardRequested(delta);
        emit stateDirty();
        notifyActivity();
    });
    // 逐帧：暂停态下前进/后退一帧（能力判定在播放器侧，按钮仅在可用时使能）
    connect(m_stepBackwardButton, &QToolButton::clicked, this, [this]() {
        emit stepBackwardRequested();
        emit stateDirty();
        notifyActivity();
    });
    connect(m_stepForwardButton, &QToolButton::clicked, this, [this]() {
        emit stepForwardRequested();
        emit stateDirty();
        notifyActivity();
    });
    connect(m_snapshotButton, &QToolButton::clicked, this, [this]() {
        emit snapshotRequested();
        notifyActivity();
    });
    connect(m_fileButton, &QToolButton::clicked, this, [this]() {
        emit fileRequested();
        notifyActivity();
    });
    connect(m_playlistButton, &QToolButton::clicked, this, [this]() {
        emit playlistRequested();
        notifyActivity();
    });
}

void PlaybackControlBar::attachPlayer(MediaContainer* player)
{
    // [LEGACY-S4] 直连 MediaPlayer 的旧实现整体保留在下方注释中；S4 起控制条只吃状态快照。
    // [LEGACY-S4] if (m_player == player) { syncFromPlayer(); return; }
    // [LEGACY-S4] if (m_player) disconnect(m_player, nullptr, this, nullptr);
    // [LEGACY-S4] m_player = player;
    // [LEGACY-S4] if (!m_player) { resetView(); return; }
    // [LEGACY-S4] connect(m_player, &MediaPlayer::positionChanged, ...);
    // [LEGACY-S4] connect(m_player, &MediaPlayer::rateChanged, ...);
    // [LEGACY-S4] connect(m_player, &MediaPlayer::volumeChanged, ...);
    // [LEGACY-S4] connect(m_player, &MediaPlayer::mutedChanged, ...);
    // [LEGACY-S4] connect(m_player, &MediaPlayer::stateChanged, ...);
    // [LEGACY-S4] syncFromPlayer();
    (void)player;
    if (player == nullptr)
        resetView();
}

void PlaybackControlBar::applyViewState(const ViewState& state)
{
    m_view = state;
    m_hasView = true;

    m_volume = state.volume;
    m_muted = state.muted;
    {
        const QSignalBlocker blocker(m_volumeSlider);
        m_volumeSlider->setValue(m_volume);
    }
    m_volumeSlider->setToolTip(QStringLiteral("音量 %1%").arg(m_volume));
    updateVolumeIcon();

    m_duration = state.duration;
    if (m_duration > 0.0) {
        const int range = int(qMax<qint64>(1, qint64(qMin(m_duration, 2000000.0) * 1000.0)));
        if (m_progress->maximum() != range)
            m_progress->setRange(0, range);
        m_progress->setEnabled(controlAllowed(QStringLiteral("seek")));
        if (!m_scrubbing)
            m_progress->setValue(int(qBound(0.0, state.position, m_duration) * 1000.0));
    } else {
        m_progress->setRange(0, 1);
        m_progress->setValue(0);
        m_progress->setEnabled(false);
    }

    updateTimeLabels(m_scrubbing ? m_progress->value() / 1000.0 : state.position,
                     m_duration);
    updateTransportButtons();
}

void PlaybackControlBar::syncFromPlayer()
{
    // [LEGACY-S4] 旧实现直接读 MediaPlayer：
    // [LEGACY-S4] if (!m_player) { resetView(); return; }
    // [LEGACY-S4] const double rate = m_player->rate(); ...
    // [LEGACY-S4] m_volume = m_player->volume(); m_muted = m_player->isMuted(); ...
    // [LEGACY-S4] m_duration = m_player->duration(); ...
    // [LEGACY-S4] updateTimeLabels(m_player->position(), m_duration);
    if (!m_hasView) {
        resetView();
        return;
    }
    applyViewState(m_view);
}

void PlaybackControlBar::resetView()
{
    m_hasView = false;
    m_view = ViewState();
    m_duration = 0.0;
    m_progress->setRange(0, 1);
    m_progress->setValue(0);
    m_progress->setEnabled(false);
    updateTimeLabels(0.0, 0.0);
    updateTransportButtons();
}

void PlaybackControlBar::updateTransportButtons()
{
    if (!m_playButton)
        return;

    // 状态联动：无快照全部禁用；播放中禁用播放；非播放中禁用暂停；已停止禁用停止
    const bool hasPlayer = m_hasView;
    const int state = m_hasView ? m_view.state : 0;  // 0=Stopped
    m_playButton->setEnabled(hasPlayer && state != 1
                             && controlAllowed(QStringLiteral("play")));
    m_pauseButton->setEnabled(hasPlayer && state == 1
                              && controlAllowed(QStringLiteral("pause")));
    m_stopButton->setEnabled(hasPlayer && state != 0
                             && controlAllowed(QStringLiteral("stop")));
    m_prevButton->setEnabled(hasPlayer && m_navPrevious
                             && controlAllowed(QStringLiteral("prev")));
    m_nextButton->setEnabled(hasPlayer && m_navNext
                             && controlAllowed(QStringLiteral("next")));
    // 快进快退：有有效素材（允许 seek）即可，暂停/停止态也可跳转
    const bool canJump = hasPlayer && m_view.duration > 0.0;
    m_jumpBackwardButton->setEnabled(canJump && controlAllowed(QStringLiteral("jumpBackward")));
    m_jumpForwardButton->setEnabled(canJump && controlAllowed(QStringLiteral("jumpForward")));
    // 逐帧：只有暂停态可单步；播放中/停止/无素材一律禁用
    const bool canStep = hasPlayer && state == 2 && m_view.duration > 0.0;
    m_stepBackwardButton->setEnabled(canStep && controlAllowed(QStringLiteral("stepBackward")));
    m_stepForwardButton->setEnabled(canStep && controlAllowed(QStringLiteral("stepForward")));

    // 禁用态仍可悬停看到提示：在原有文案后追加“为什么点不了”。
    const QString noMedia = QStringLiteral("暂无可用素材");
    m_playButton->setToolTip(tipWithReason(
        QStringLiteral("播放"), m_playButton->isEnabled(),
        !hasPlayer ? noMedia
                   : (state == 1 ? QStringLiteral("正在播放")
                                 : QStringLiteral("当前模式禁止播放"))));
    m_pauseButton->setToolTip(tipWithReason(
        QStringLiteral("暂停"), m_pauseButton->isEnabled(),
        !hasPlayer ? noMedia
                   : (state != 1 ? QStringLiteral("未在播放")
                                 : QStringLiteral("当前模式禁止暂停"))));
    m_stopButton->setToolTip(tipWithReason(
        QStringLiteral("停止"), m_stopButton->isEnabled(),
        !hasPlayer ? noMedia
                   : (state == 0 ? QStringLiteral("当前没有正在播放的素材")
                                 : QStringLiteral("当前模式禁止停止"))));
    m_prevButton->setToolTip(tipWithReason(
        QStringLiteral("上一个素材"), m_prevButton->isEnabled(),
        !hasPlayer ? noMedia
                   : (!m_navPrevious ? QStringLiteral("播放列表没有上一条")
                                     : QStringLiteral("当前模式禁止切换素材"))));
    m_nextButton->setToolTip(tipWithReason(
        QStringLiteral("下一个素材"), m_nextButton->isEnabled(),
        !hasPlayer ? noMedia
                   : (!m_navNext ? QStringLiteral("播放列表没有下一条")
                                 : QStringLiteral("当前模式禁止切换素材"))));
    m_jumpBackwardButton->setToolTip(tipWithReason(
        QStringLiteral("快退 5 秒（Shift 加大步长）"), m_jumpBackwardButton->isEnabled(),
        !canJump ? noMedia : QStringLiteral("当前模式禁止定位")));
    m_jumpForwardButton->setToolTip(tipWithReason(
        QStringLiteral("快进 5 秒（Shift 加大步长）"), m_jumpForwardButton->isEnabled(),
        !canJump ? noMedia : QStringLiteral("当前模式禁止定位")));
    m_stepBackwardButton->setToolTip(tipWithReason(
        QStringLiteral("上一帧（暂停态，快捷键 A）"), m_stepBackwardButton->isEnabled(),
        !hasPlayer || m_view.duration <= 0.0
            ? noMedia
            : (state != 2 ? QStringLiteral("仅暂停状态可用")
                          : QStringLiteral("当前模式禁止逐帧"))));
    m_stepForwardButton->setToolTip(tipWithReason(
        QStringLiteral("下一帧（暂停态，快捷键 D）"), m_stepForwardButton->isEnabled(),
        !hasPlayer || m_view.duration <= 0.0
            ? noMedia
            : (state != 2 ? QStringLiteral("仅暂停状态可用")
                          : QStringLiteral("当前模式禁止逐帧"))));
}

void PlaybackControlBar::setNavigationEnabled(bool previous, bool next)
{
    m_navPrevious = previous;
    m_navNext = next;
    updateTransportButtons();
}

void PlaybackControlBar::setSnapshotEnabled(bool on)
{
    if (m_snapshotButton)
        m_snapshotButton->setEnabled(on);
}

void PlaybackControlBar::setFileEnabled(bool on)
{
    if (m_fileButton)
        m_fileButton->setEnabled(on);
}

void PlaybackControlBar::setFullscreenActive(bool on)
{
    if (!m_fullscreenButton)
        return;
    if (m_fullscreenButton->property("fullscreen").toBool() == on)
        return;
    m_fullscreenButton->setProperty("fullscreen", on);
    m_fullscreenButton->setToolTip(on ? QStringLiteral("还原播放器（Esc）")
                                      : QStringLiteral("放大播放器（Esc 还原）"));
    m_fullscreenButton->style()->unpolish(m_fullscreenButton);
    m_fullscreenButton->style()->polish(m_fullscreenButton);
}

void PlaybackControlBar::setControlPermissions(const sp::playerdb::ToolPermissions& tools)
{
    // 服务端不再控制工具栏使能：统一按全开处理，保留接口供宿主调用
    Q_UNUSED(tools);
    setControlEnabled(QStringLiteral("play"), true);
    setControlEnabled(QStringLiteral("pause"), true);
    setControlEnabled(QStringLiteral("stop"), true);
    setControlEnabled(QStringLiteral("prev"), true);
    setControlEnabled(QStringLiteral("next"), true);
    setControlEnabled(QStringLiteral("jumpBackward"), true);
    setControlEnabled(QStringLiteral("jumpForward"), true);
    setControlEnabled(QStringLiteral("stepBackward"), true);
    setControlEnabled(QStringLiteral("stepForward"), true);
    setControlEnabled(QStringLiteral("seek"), true);
    setControlEnabled(QStringLiteral("loop"), true);
    setControlEnabled(QStringLiteral("shuffle"), true);
    setControlEnabled(QStringLiteral("snapshot"), true);
    setControlEnabled(QStringLiteral("file"), true);
    setControlEnabled(QStringLiteral("volume"), true);
    setControlEnabled(QStringLiteral("mute"), true);
    setControlEnabled(QStringLiteral("speed"), true);
    setControlEnabled(QStringLiteral("fullscreen"), true);
}

void PlaybackControlBar::setControlEnabled(const QString& key, bool enabled)
{
    m_controlEnabled.insert(key, enabled);
    if (key == QLatin1String("seek")) {
        if (m_progress) {
            // [LEGACY-S4] const bool hasMedia = m_player && m_player->duration() > 0.0;
            const bool hasMedia = m_hasView && m_view.duration > 0.0;
            m_progress->setEnabled(hasMedia && enabled);
        }
    } else if (key == QLatin1String("loop")) {
        if (m_loopButton)
            m_loopButton->setEnabled(enabled);
    } else if (key == QLatin1String("snapshot")) {
        // 与 setSnapshotEnabled 同源，模型值覆盖本地工具权限
        if (m_snapshotButton)
            m_snapshotButton->setEnabled(enabled);
    } else if (key == QLatin1String("file")) {
        if (m_fileButton)
            m_fileButton->setEnabled(enabled);
    } else if (key == QLatin1String("volume")) {
        if (m_volumeSlider)
            m_volumeSlider->setEnabled(enabled);
        if (m_muteButton)
            m_muteButton->setEnabled(enabled && controlAllowed(QStringLiteral("mute")));
    } else if (key == QLatin1String("mute")) {
        if (m_muteButton)
            m_muteButton->setEnabled(enabled && controlAllowed(QStringLiteral("volume")));
    } else if (key == QLatin1String("speed")) {
        if (m_speedButton) {
            m_speedButton->setEnabled(enabled);
            m_speedButton->setToolTip(enabled
                ? QStringLiteral("播放速度")
                : QStringLiteral("播放速度（仅 Sync-Lock 主播端可调）"));
        }
    } else if (key == QLatin1String("fullscreen")) {
        if (m_fullscreenButton)
            m_fullscreenButton->setEnabled(enabled);
    } else if (key == QLatin1String("play") || key == QLatin1String("pause")
               || key == QLatin1String("stop") || key == QLatin1String("prev")
               || key == QLatin1String("next") || key == QLatin1String("jumpBackward")
               || key == QLatin1String("jumpForward") || key == QLatin1String("stepBackward")
               || key == QLatin1String("stepForward")) {
        updateTransportButtons();
    }
}

bool PlaybackControlBar::controlAllowed(const QString& key) const
{
    return m_controlEnabled.value(key, true);
}

void PlaybackControlBar::setAutoHideEnabled(bool on)
{
    if (m_autoHide == on)
        return;
    m_autoHide = on;
    if (on) {
        m_idleTimer->start(kIdleTimeoutMs);
    } else {
        m_idleTimer->stop();
        showBar();
    }
}

void PlaybackControlBar::setPermissionVisible(bool visible)
{
    m_permissionVisible = visible;
    if (!visible) {
        // 权限关闭：停止自动隐藏计时并彻底隐藏，之后鼠标活动不得再把它弹出来
        m_idleTimer->stop();
        if (m_fade != nullptr && m_opacity != nullptr) {
            m_fade->stop();
            m_opacity->setOpacity(0.0);
        }
        m_fadeVisible = false;
        hide();
        return;
    }

    // 权限开启：恢复不透明度（登录前自动隐藏会把 opacity 淡到 0）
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
    update();
    if (m_autoHide)
        m_idleTimer->start(kIdleTimeoutMs);
}

void PlaybackControlBar::setFadeEnabled(bool enabled)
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

void PlaybackControlBar::notifyActivity()
{
    if (!m_permissionVisible)
        return;
    showBar();
    if (m_autoHide)
        m_idleTimer->start(kIdleTimeoutMs);
}

void PlaybackControlBar::showBar()
{
    if (!m_permissionVisible)
        return;
    m_fadeVisible = true;
    if (isHidden()) {
        setVisible(true);
        reposition();
    }
    raise();
    if (m_fade) {
        m_fade->stop();
        m_fade->setStartValue(m_opacity->opacity());
        m_fade->setEndValue(1.0);
        m_fade->start();
    }
    update();
}

void PlaybackControlBar::hideBar()
{
    if (!m_fade) {
        hide();
        return;
    }
    m_fadeVisible = false;
    m_fade->stop();
    m_fade->setStartValue(m_opacity->opacity());
    m_fade->setEndValue(0.0);
    m_fade->start();
    setHovered(false);
}

bool PlaybackControlBar::interactionActive() const
{
    if (m_scrubbing)
        return true;
    if (m_speedMenu && m_speedMenu->isVisible())
        return true;
    if (!isVisible())
        return false;
    return rect().contains(mapFromGlobal(QCursor::pos()));
}

void PlaybackControlBar::reposition()
{
    if (!m_host)
        return;

    // 四边统一使用与顶部工具条相同的边缘间距：底部同样上移，
    // 不压住 QFrame#PlayerTile 的蓝色选中边框（尤其底边高亮）。
    const double scale = sp::overlay::scaleForTile(m_host->size());
    const int edge = qRound(sp::overlay::kEdgeMargin * scale);
    const BarLayout layout = resolveBarLayout(m_host->size());
    const int barWidth = qMax(0, m_host->width() - 2 * edge);
    const int barHeight = barHeightFor(layout, scale);
    setGeometry(edge, qMax(0, m_host->height() - barHeight - edge), barWidth, barHeight);
    raise();
}

void PlaybackControlBar::applyAdaptiveLayout()
{
    // 与 reposition 共用同一套解析规则，保证尺寸与档位始终一致
    const QSize hostSize = m_host ? m_host->size() : size();
    const double scale = sp::overlay::scaleForTile(hostSize);
    const BarLayout layout = resolveBarLayout(hostSize);
    const BarMetrics& m = layout.metrics;

    const int padding = qMax(1, qRound(sp::overlay::kPadding * scale));
    const int spacing = qMax(1, qRound(sp::overlay::kSpacing * scale));
    m_grid->setContentsMargins(padding, padding, padding, padding);
    m_grid->setHorizontalSpacing(spacing);
    m_grid->setVerticalSpacing(spacing);

    // 字号随播放器缩放，避免窄播放器下时间/倍速文字被裁切
    const int fontSize = qMax(8, qRound(11 * scale));
    QFont scaledFont = font();
    scaledFont.setPixelSize(fontSize);
    m_currentLabel->setFont(scaledFont);
    m_totalLabel->setFont(scaledFont);
    m_speedButton->setFont(scaledFont);

    const int row0Height = firstRowHeight(m, layout.rows);
    m_currentLabel->setFixedSize(m.labelWidth, row0Height);
    m_totalLabel->setFixedSize(m.labelWidth, row0Height);
    m_progress->setFixedHeight(row0Height);
    m_progress->setMinimumWidth(m.progressMin);
    m_progress->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

    m_speedButton->setFixedSize(m.comboWidth, m.button);
    m_volumeSlider->setFixedHeight(m.button);
    m_volumeSlider->setMinimumWidth(m.volumeMin);
    m_volumeSlider->setMaximumWidth(m.volumeMax);
    m_volumeSlider->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);

    const QList<QToolButton*> buttons{m_jumpBackwardButton, m_stepBackwardButton, m_prevButton,
                                      m_playButton, m_pauseButton, m_stopButton, m_nextButton,
                                      m_stepForwardButton, m_jumpForwardButton, m_muteButton,
                                      m_loopButton, m_fullscreenButton,
                                      m_snapshotButton, m_fileButton};
    for (QToolButton* button : buttons) {
        button->setFixedSize(m.button, m.button);
        button->setIconSize(QSize(m.icon, m.icon));
    }

    placeControls(layout.rows);
}

void PlaybackControlBar::placeControls(int rows)
{
    const QList<QWidget*> widgets{m_jumpBackwardButton, m_stepBackwardButton, m_prevButton,
                                  m_playButton,         m_pauseButton,        m_stopButton,
                                  m_nextButton,         m_stepForwardButton,  m_jumpForwardButton,
                                  m_currentLabel,
                                  m_progress,           m_totalLabel,   m_speedButton,
                                  m_muteButton,         m_volumeSlider, m_loopButton,
                                  m_fullscreenButton,   m_snapshotButton,
                                  m_fileButton,         m_playlistButton};
    for (QWidget* widget : widgets)
        m_grid->removeWidget(widget);
    for (int column = 0; column <= 20; ++column)
        m_grid->setColumnStretch(column, 0);

    if (rows >= 3) {
        // 极窄播放器：进度行 / 传输行 / 倍速·音量·循环行，所有控件仍留在容器内
        m_grid->addWidget(m_currentLabel, 0, 0);
        m_grid->addWidget(m_progress, 0, 1, 1, 6);
        m_grid->addWidget(m_totalLabel, 0, 7);
        m_grid->addWidget(m_jumpBackwardButton, 1, 0);
        m_grid->addWidget(m_prevButton, 1, 1);
        m_grid->addWidget(m_playButton, 1, 2);
        m_grid->addWidget(m_pauseButton, 1, 3);
        m_grid->addWidget(m_stopButton, 1, 4);
        m_grid->addWidget(m_nextButton, 1, 5);
        m_grid->addWidget(m_jumpForwardButton, 1, 6);
        m_grid->addWidget(m_stepBackwardButton, 1, 7);
        m_grid->addWidget(m_stepForwardButton, 1, 8);
        m_grid->addWidget(m_speedButton, 2, 0);
        m_grid->addWidget(m_muteButton, 2, 1);
        m_grid->addWidget(m_volumeSlider, 2, 2, 1, 2);
        m_grid->addWidget(m_loopButton, 2, 4);
        m_grid->addWidget(m_fullscreenButton, 2, 5);
        m_grid->addWidget(m_snapshotButton, 2, 6);
        m_grid->addWidget(m_fileButton, 2, 7);
        m_grid->addWidget(m_playlistButton, 2, 8);
        m_grid->setColumnStretch(2, 1);
    } else if (rows == 2) {
        // 双行：第一行时间/进度，第二行传输控制 + 倍速/音量/循环
        m_grid->addWidget(m_currentLabel, 0, 0);
        m_grid->addWidget(m_progress, 0, 1, 1, 7);
        m_grid->addWidget(m_totalLabel, 0, 8);
        m_grid->addWidget(m_jumpBackwardButton, 1, 0);
        m_grid->addWidget(m_prevButton, 1, 1);
        m_grid->addWidget(m_playButton, 1, 2);
        m_grid->addWidget(m_pauseButton, 1, 3);
        m_grid->addWidget(m_stopButton, 1, 4);
        m_grid->addWidget(m_nextButton, 1, 5);
        m_grid->addWidget(m_jumpForwardButton, 1, 6);
        m_grid->addWidget(m_speedButton, 1, 7);
        m_grid->addWidget(m_muteButton, 1, 8);
        m_grid->addWidget(m_volumeSlider, 1, 9, 1, 2);
        m_grid->addWidget(m_loopButton, 1, 11);
        m_grid->addWidget(m_fullscreenButton, 1, 12);
        m_grid->addWidget(m_snapshotButton, 1, 13);
        m_grid->addWidget(m_fileButton, 1, 14);
        m_grid->addWidget(m_stepBackwardButton, 1, 15);
        m_grid->addWidget(m_stepForwardButton, 1, 16);
        m_grid->addWidget(m_playlistButton, 1, 17);
        m_grid->setColumnStretch(1, 1);
        m_grid->setColumnStretch(9, 1);
    } else {
        // 单行：快退/上一条/播放/暂停/停止/下一条/快进 → 时间 → 进度 → 时长 → 倍速 → 静音 → 音量 → 循环 → 全屏 → 快照
        m_grid->addWidget(m_jumpBackwardButton, 0, 0);
        m_grid->addWidget(m_prevButton, 0, 1);
        m_grid->addWidget(m_playButton, 0, 2);
        m_grid->addWidget(m_pauseButton, 0, 3);
        m_grid->addWidget(m_stopButton, 0, 4);
        m_grid->addWidget(m_nextButton, 0, 5);
        m_grid->addWidget(m_jumpForwardButton, 0, 6);
        m_grid->addWidget(m_currentLabel, 0, 7);
        m_grid->addWidget(m_progress, 0, 8);
        m_grid->addWidget(m_totalLabel, 0, 9);
        m_grid->addWidget(m_speedButton, 0, 10);
        m_grid->addWidget(m_muteButton, 0, 11);
        m_grid->addWidget(m_volumeSlider, 0, 12);
        m_grid->addWidget(m_loopButton, 0, 13);
        m_grid->addWidget(m_fullscreenButton, 0, 14);
        m_grid->addWidget(m_snapshotButton, 0, 15);
        m_grid->addWidget(m_fileButton, 0, 16);
        m_grid->addWidget(m_stepBackwardButton, 0, 17);
        m_grid->addWidget(m_stepForwardButton, 0, 18);
        m_grid->addWidget(m_playlistButton, 0, 19);
        m_grid->setColumnStretch(8, 1);
    }
}

void PlaybackControlBar::setLoopMode(sp::LoopMode mode)
{
    m_loopMode = mode;
    updateLoopButton();
}

void PlaybackControlBar::flashLoopHint(const QString& text)
{
    // 仅在实际可见时浮层提示，避免离屏/自动隐藏状态下产生无意义窗口
    if (!m_loopButton || !isVisible())
        return;
    QToolTip::showText(m_loopButton->mapToGlobal(QPoint(m_loopButton->width() / 2, -6)), text,
                       m_loopButton, QRect(), 1800);
}

void PlaybackControlBar::updateLoopButton()
{
    if (!m_loopButton)
        return;

    m_loopButton->setIcon(loopIcon(m_loopMode));
    m_loopButton->setToolTip(
        QStringLiteral("循环模式：%1\n左键切换模式").arg(sp::loopModeName(m_loopMode)));

    const bool looping = m_loopMode != sp::LoopMode::Sequential;
    if (m_loopButton->property("looping").toBool() != looping) {
        m_loopButton->setProperty("looping", looping);
        m_loopButton->style()->unpolish(m_loopButton);
        m_loopButton->style()->polish(m_loopButton);
        m_loopButton->update();
    }
}

void PlaybackControlBar::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    applyAdaptiveLayout();
}

void PlaybackControlBar::enterEvent(QEvent* event)
{
    QWidget::enterEvent(event);
    setHovered(true);
    notifyActivity();
}

void PlaybackControlBar::paintEvent(QPaintEvent*)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    if (m_opaque) {
        // 不透明原生窗口无法透出视频：先铺黑底，圆角外区域与视频黑底保持一致。
        painter.fillRect(rect(), Qt::black);
    }
    // 内缩后的悬浮圆角条：与顶部工具条共用同一套填充色/边框色/圆角
    painter.setPen(QPen(sp::overlay::borderColor(m_hovered), 1.0));
    painter.setBrush(sp::overlay::fillColor(m_hovered));
    painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5),
                            sp::overlay::kRadius, sp::overlay::kRadius);
}

void PlaybackControlBar::setHovered(bool hovered)
{
    if (m_hovered == hovered)
        return;
    m_hovered = hovered;
    update();
}

void PlaybackControlBar::updateSpeedButton(double rate)
{
    if (!m_speedButton || !m_speedMenu)
        return;

    // 取最接近的合法档位，避免外部传入非档位值时按钮显示与菜单勾选不一致。
    double best = speedOptions().first();
    double bestDelta = qAbs(rate - best);
    for (double option : speedOptions()) {
        const double delta = qAbs(rate - option);
        if (delta < bestDelta) {
            best = option;
            bestDelta = delta;
        }
    }

    m_speedButton->setText(speedText(best));
    for (QAction* action : m_speedMenu->actions()) {
        if (action)
            action->setChecked(action->data().toDouble() == best);
    }
}

void PlaybackControlBar::updateVolumeIcon()
{
    if (!m_muteButton)
        return;
    m_muteButton->setIcon(volumeIcon(m_muted));
    m_muteButton->setToolTip(m_muted ? QStringLiteral("取消静音") : QStringLiteral("静音"));
    // 静音状态同时写入样式属性：QSS 依赖 [muted="true"] 切换高亮
    if (m_muteButton->property("muted").toBool() != m_muted) {
        m_muteButton->setProperty("muted", m_muted);
        m_muteButton->style()->unpolish(m_muteButton);
        m_muteButton->style()->polish(m_muteButton);
    }
}

void PlaybackControlBar::updateTimeLabels(double position, double duration)
{
    m_currentLabel->setText(formatTime(position));
    m_totalLabel->setText(duration > 0.0 ? formatTime(duration) : QStringLiteral("00:00"));
}

QString PlaybackControlBar::formatTime(double seconds) const
{
    if (seconds <= 0.0)
        return QStringLiteral("00:00");
    const int total = int(seconds);
    const int hours = total / 3600;
    const int minutes = (total % 3600) / 60;
    const int secs = total % 60;
    if (hours > 0) {
        return QStringLiteral("%1:%2:%3")
            .arg(hours, 2, 10, QLatin1Char('0'))
            .arg(minutes, 2, 10, QLatin1Char('0'))
            .arg(secs, 2, 10, QLatin1Char('0'));
    }
    return QStringLiteral("%1:%2")
        .arg(minutes, 2, 10, QLatin1Char('0'))
        .arg(secs, 2, 10, QLatin1Char('0'));
}

void PlaybackControlBar::updateHoverSoon()
{
    QTimer::singleShot(0, this, [this]() {
        if (!m_host)
            return;
        const QPoint hostPos = m_host->mapFromGlobal(QCursor::pos());
        const bool insideHost = m_host->rect().contains(hostPos);
        setHovered(insideHost || rect().contains(mapFromGlobal(QCursor::pos())));
        if (insideHost)
            notifyActivity();
        else if (m_autoHide)
            m_idleTimer->start(kIdleTimeoutMs);
    });
}

bool PlaybackControlBar::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_host) {
        switch (event->type()) {
        case QEvent::Resize:
            reposition();
            break;
        case QEvent::Enter:
            setHovered(true);
            notifyActivity();
            break;
        case QEvent::MouseMove:
        case QEvent::MouseButtonPress:
        case QEvent::Wheel:
            notifyActivity();
            break;
        case QEvent::Leave:
            updateHoverSoon();
            break;
        default:
            break;
        }
        return QWidget::eventFilter(watched, event);
    }

    if (watched == this) {
        switch (event->type()) {
        case QEvent::Enter:
            setHovered(true);
            notifyActivity();
            break;
        case QEvent::Leave:
            updateHoverSoon();
            break;
        case QEvent::MouseMove:
        case QEvent::MouseButtonPress:
            notifyActivity();
            break;
        default:
            break;
        }
        return QWidget::eventFilter(watched, event);
    }

    // 子控件（滑条 / 下拉 / 按钮）上的操作同样视为活动，避免操作中被自动隐藏
    if (m_watchedChildren.contains(static_cast<QWidget*>(watched))) {
        switch (event->type()) {
        case QEvent::Enter:
        case QEvent::MouseMove:
        case QEvent::MouseButtonPress:
        case QEvent::Wheel:
        case QEvent::FocusIn:
            setHovered(true);
            notifyActivity();
            break;
        default:
            break;
        }
    }
    return QWidget::eventFilter(watched, event);
}
