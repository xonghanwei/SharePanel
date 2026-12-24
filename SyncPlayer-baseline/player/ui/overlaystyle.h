#pragma once

#include <QColor>
#include <QSize>
#include <QtGlobal>

// 播放器内浮层组件（顶部工具条 / 底部控制条）共用的度量与配色：
// 统一边缘间距、内边距、控件间距与圆角，保证两种浮层在各尺寸下视觉一致。
namespace sp {
namespace overlay {

constexpr int kEdgeMargin = 8;   // 浮层距播放器边框的安全间距
constexpr int kPadding = 4;      // 浮层内部的四边留白
constexpr int kSpacing = 6;      // 浮层内控件之间的间距
constexpr int kRadius = 8;       // 浮层圆角
constexpr int kButtonSize = 32;  // 标准按钮边长
constexpr int kIconSize = 18;    // 标准图标边长

// 播放器浮层缩放参考：以 480×270（16:9）的播放器为 100% 基准，
// 小播放器（3×3 / 4×4）按比例缩小工具栏，最小缩到 40%，大播放器不放大超过 100%。
constexpr int kReferenceTileWidth = 480;
constexpr int kReferenceTileHeight = 270;
constexpr double kMinOverlayScale = 0.40;
constexpr double kMaxOverlayScale = 1.0;

inline double scaleForTile(const QSize& tile)
{
    if (tile.width() <= 0 || tile.height() <= 0)
        return kMinOverlayScale;
    const double sx = double(tile.width()) / kReferenceTileWidth;
    const double sy = double(tile.height()) / kReferenceTileHeight;
    return qBound(kMinOverlayScale, qMin(sx, sy), kMaxOverlayScale);
}

inline QColor fillColor(bool hovered)
{
    return QColor(18, 24, 36, hovered ? 230 : 178);
}

inline QColor borderColor(bool hovered)
{
    return QColor(255, 255, 255, hovered ? 90 : 45);
}

} // namespace overlay
} // namespace sp
