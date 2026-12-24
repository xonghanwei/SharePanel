#include "syncplayer/lighting_ui/MediaMonitorWidgets.h"

#include <QMouseEvent>
#include <QPainter>
#include <QPaintEvent>
#include <QPolygon>
#include <QStyle>
#include <QStyleOptionSlider>
#include <QStyleOption>

namespace syncplayer::lighting_ui {
namespace {

void drawStyledBackground(QWidget* widget, QPainter& painter)
{
    QStyleOption option;
    option.initFrom(widget);
    widget->style()->drawPrimitive(QStyle::PE_Widget, &option, &painter, widget);
}

QColor paletteColor(const QWidget* widget, QPalette::ColorRole role)
{
    return widget->palette().color(role);
}

} // namespace

VideoPreviewWidget::VideoPreviewWidget(QWidget* parent)
    : QWidget(parent)
    , placeholder_(QStringLiteral("无画面"))
{
    setObjectName(QStringLiteral("LightingVideoPreview"));
    setAttribute(Qt::WA_StyledBackground, true);
    setMinimumHeight(220);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
}

void VideoPreviewWidget::setFrame(const QImage& frame)
{
    if (frame.isNull()) {
        return;
    }
    frame_ = frame;
    // 标记缓存失效，下一帧绘制时按当前控件尺寸重新缩放。
    displayTarget_ = QSize();
    update();
}

void VideoPreviewWidget::clearFrame()
{
    frame_ = QImage();
    display_ = QPixmap();
    displayTarget_ = QSize();
    update();
}

void VideoPreviewWidget::setPlaceholderText(const QString& text)
{
    placeholder_ = text;
    update();
}

QSize VideoPreviewWidget::minimumSizeHint() const
{
    return QSize(320, 220);
}

void VideoPreviewWidget::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    displayTarget_ = QSize();
}

void VideoPreviewWidget::paintEvent(QPaintEvent* event)
{
    Q_UNUSED(event);
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    drawStyledBackground(this, painter);

    const QRect content = rect().adjusted(1, 1, -1, -1);
    if (frame_.isNull()) {
        painter.setPen(paletteColor(this, QPalette::WindowText));
        painter.drawText(content, Qt::AlignCenter, placeholder_);
        return;
    }

    const QSize target = frame_.size().scaled(content.size(), Qt::KeepAspectRatio);
    if (target.isEmpty()) {
        return;
    }
    // 只在尺寸变化或换帧时缩放一次；4K 源用于小窗预览时用快速缩放，避免每帧平滑重采样。
    if (displayTarget_ != target || display_.isNull()) {
        const bool hugeSource = frame_.width() > target.width() * 2 ||
            frame_.height() > target.height() * 2;
        display_ = QPixmap::fromImage(frame_.scaled(
            target, Qt::IgnoreAspectRatio,
            hugeSource ? Qt::FastTransformation : Qt::SmoothTransformation));
        displayTarget_ = target;
    }
    const QRect targetRect(QPoint(content.center().x() - target.width() / 2,
                                  content.center().y() - target.height() / 2),
                           target);
    painter.drawPixmap(targetRect, display_);
}

SegmentSlider::SegmentSlider(QWidget* parent)
    : QSlider(Qt::Horizontal, parent)
{
    setObjectName(QStringLiteral("RecordProgress"));
    setRange(0, 0);
    setMinimumHeight(28);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    startMarkerColor_ = palette().color(QPalette::Link);
    endMarkerColor_ = palette().color(QPalette::Highlight);
    bandColor_ = palette().color(QPalette::Highlight);
    progressColor_ = QColor(0x22, 0xd3, 0xee);
}

void SegmentSlider::setSegment(int startMs, int endMs)
{
    startMs_ = startMs;
    endMs_ = endMs;
    update();
}

void SegmentSlider::setStartMarkerColor(const QColor& color)
{
    startMarkerColor_ = color;
    update();
}

void SegmentSlider::setEndMarkerColor(const QColor& color)
{
    endMarkerColor_ = color;
    update();
}

void SegmentSlider::setBandColor(const QColor& color)
{
    bandColor_ = color;
    update();
}

void SegmentSlider::setProgressColor(const QColor& color)
{
    progressColor_ = color;
    update();
}

void SegmentSlider::setForbiddenZoneGray(bool enabled)
{
    forbiddenZoneGray_ = enabled;
    update();
}

QSize SegmentSlider::sizeHint() const
{
    return QSize(400, 28);
}

void SegmentSlider::paintEvent(QPaintEvent* event)
{
    QSlider::paintEvent(event);

    if (maximum() <= minimum()) {
        return;
    }
    QStyleOptionSlider option;
    initStyleOption(&option);
    const QRect groove = style()->subControlRect(
        QStyle::CC_Slider, &option, QStyle::SC_SliderGroove, this);
    if (groove.width() <= 0) {
        return;
    }

    const int span = maximum() - minimum();
    const auto xFor = [&](int ms) {
        const int value = qBound(minimum(), ms, maximum());
        return groove.left()
               + qRound(static_cast<double>(value - minimum()) / span
                        * groove.width());
    };
    const int startX = xFor(startMs_);
    const int endX = xFor(endMs_);
    if (endX <= startX) {
        return;
    }

    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);

    // 轨道本身由样式表统一画成灰色；这里再叠加两层互不干扰的颜色：
    // 选区（起播点→结束点）与播放进度（起播点→手柄）。
    // 手柄位置单独跳过，避免颜色盖住拖动柄。
    const QRect handle = style()->subControlRect(
        QStyle::CC_Slider, &option, QStyle::SC_SliderHandle, this);
    // 手柄落在禁止区（起播点之前 / 结束点之后）时，按开关把拖动柄覆成灰色，
    // 避免看起来像“可播放进度”；选区颜色不受影响。
    const bool inForbiddenZone = value() < startMs_ || value() > endMs_;
    const bool grayInForbidden = forbiddenZoneGray_ && inForbiddenZone;
    const auto fillBand = [&](int left, int right, const QColor& color) {
        if (right <= left) {
            return;
        }
        painter.fillRect(QRect(left, groove.top(), right - left, groove.height()),
                         color);
    };
    // ① 选区底色（起播点→结束点）：始终绘制，与手柄当前位置无关，
    //    只表示“会录制/播放的范围”；手柄离开区间不会让选区变灰。
    QColor band = bandColor_;
    band.setAlpha(90);
    fillBand(startX, qMin(endX, handle.left()), band);
    fillBand(qMax(startX, handle.right() + 1), endX, band);

    // ② 播放进度（起播点→手柄）：独立颜色，避免和选区高亮混成一体。
    //    只在手柄位于区间内时绘制；手柄在禁止区时不显示进度。
    if (!inForbiddenZone) {
        QColor progress = progressColor_;
        progress.setAlpha(210);
        fillBand(startX, qMin(endX, handle.left()), progress);
    }

    // 起播点 / 结束点各一根竖线，不再叠加三角标记。
    painter.setPen(QPen(startMarkerColor_, 2));
    painter.drawLine(startX, groove.top() - 3, startX, groove.bottom() + 3);
    painter.setPen(QPen(endMarkerColor_, 2));
    painter.drawLine(endX, groove.top() - 3, endX, groove.bottom() + 3);

    if (grayInForbidden && handle.isValid()) {
        // 覆画灰色手柄（样式表里手柄是浅色，禁止区里应显示为灰色）。
        const QRectF rect = QRectF(handle).adjusted(0.5, 0.5, -0.5, -0.5);
        painter.setPen(QPen(QColor(0x5b, 0x6b, 0x84), 1));
        painter.setBrush(QColor(0x2a, 0x34, 0x44));
        painter.drawRoundedRect(rect, rect.width() / 2.0, rect.width() / 2.0);
    }
}

} // namespace syncplayer::lighting_ui
