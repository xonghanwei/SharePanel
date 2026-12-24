#include "OffscreenRenderer.h"

#include <algorithm>
#include <cstdint>

#include "syncplayer/log/Log.h"

namespace syncplayer::player::render {
namespace {

// YUV→RGB 定点系数（8 位精度，结果右移 8 位）。
// 依据第58章 §6.3：按 ColorMatrix 选 BT.601/709/2020，并区分 limited/full range。
struct YuvCoefficients {
    int y = 298;
    int rv = 0;
    int gu = 0;
    int gv = 0;
    int bu = 0;
    int biasY = 16;
};

YuvCoefficients coefficientsFor(ColorMatrix matrix, bool fullRange)
{
    double kr = 0.2126; // BT.709
    double kb = 0.0722;
    switch (matrix) {
    case ColorMatrix::BT601:
        kr = 0.299;
        kb = 0.114;
        break;
    case ColorMatrix::BT2020:
        kr = 0.2627;
        kb = 0.0593;
        break;
    case ColorMatrix::BT709:
    default:
        break;
    }
    const double kg = 1.0 - kr - kb;

    YuvCoefficients coefficients;
    coefficients.y = fullRange ? 256 : 298;
    coefficients.biasY = fullRange ? 0 : 16;
    coefficients.rv = static_cast<int>(2.0 * (1.0 - kr) * 256.0 + 0.5);
    coefficients.bu = static_cast<int>(2.0 * (1.0 - kb) * 256.0 + 0.5);
    coefficients.gu = static_cast<int>(2.0 * kb * (1.0 - kb) / kg * 256.0 + 0.5);
    coefficients.gv = static_cast<int>(2.0 * kr * (1.0 - kr) / kg * 256.0 + 0.5);
    return coefficients;
}

inline std::uint8_t clamp8(int value)
{
    return value < 0 ? 0 : (value > 255 ? 255 : static_cast<std::uint8_t>(value));
}

inline void writeRgb(std::uint8_t* destination, int r, int g, int b)
{
    destination[0] = clamp8(r);
    destination[1] = clamp8(g);
    destination[2] = clamp8(b);
    destination[3] = 255;
}

} // namespace

bool OffscreenRenderer::configure(const PresenterConfig& config)
{
    if (config.width <= 0 || config.height <= 0) {
        configured_ = false;
        return false;
    }
    // 轮播切换保留期：不重建目标图（重建会填黑），只更新期望尺寸并按需缩放定格缓存。
    if (holdFrame_ && !holdImage_.isNull()) {
        expectedWidth_ = config.width;
        expectedHeight_ = config.height;
        if (holdImage_.width() > expectedWidth_ || holdImage_.height() > expectedHeight_) {
            holdImage_ = holdImage_.scaled(expectedWidth_, expectedHeight_, Qt::KeepAspectRatio,
                                           Qt::SmoothTransformation);
        }
        configured_ = true;
        return true;
    }
    if (configured_ && expectedWidth_ == config.width && expectedHeight_ == config.height &&
        !targetImage_.isNull()) {
        return true;
    }
    expectedWidth_ = config.width;
    expectedHeight_ = config.height;

    QImage image(expectedWidth_, expectedHeight_, QImage::Format_RGBX8888);
    if (image.isNull()) {
        configured_ = false;
        return false;
    }
    image.fill(0);
    targetImage_ = image;
    configured_ = true;
    return true;
}

void OffscreenRenderer::flush()
{
    if (holdFrame_) {
        // 轮播切换保留末帧：不清空呈现图与定格缓存，等新素材首帧覆盖。
        return;
    }
    targetImage_ = QImage();
    holdImage_ = QImage();
    configured_ = false;
}

void OffscreenRenderer::setHoldFrame(bool hold)
{
    if (hold == holdFrame_) {
        return;
    }
    holdFrame_ = hold;
    if (hold) {
        // 只共享已渲染图像的句柄（QImage 隐式共享，常数级），不在 UI 线程深拷贝像素：
        // present/configure 只会整体替换 targetImage_，旧缓冲由 holdImage_ 持有，安全。
        if (!targetImage_.isNull() && targetImage_.width() > 0 && targetImage_.height() > 0) {
            holdImage_ = targetImage_;
            SP_LOG_INFO(QStringLiteral("Render"),
                        QStringLiteral("hold 快照 捕获（offscreen %1x%2）")
                            .arg(holdImage_.width())
                            .arg(holdImage_.height()));
        }
        return;
    }
    if (!holdImage_.isNull()) {
        holdImage_ = QImage();
        SP_LOG_INFO(QStringLiteral("Render"), QStringLiteral("hold 快照 释放（offscreen）"));
    }
}

PresenterCaps OffscreenRenderer::caps() const
{
    PresenterCaps caps;
    // 空 surfaces = 只支持 CPU 帧（第58章 §7.4）。
    caps.formats = {PixelFormat::I420, PixelFormat::NV12, PixelFormat::RGBA8,
                    PixelFormat::BGRA8};
    return caps;
}

PresentResult OffscreenRenderer::present(const FrameDescriptor& frame)
{
    if (!configured_) {
        return PresentResult::Failed;
    }
    if (frame.surfaceType != SurfaceType::None) {
        // CPU 落点不接受无拷贝表面（第58章 §7.3）。
        if (frame.releaseSurface) {
            frame.releaseSurface(frame.nativeSurface);
        }
        return PresentResult::Unsupported;
    }
    if (frame.width <= 0 || frame.height <= 0 || frame.data[0] == nullptr) {
        return PresentResult::Failed;
    }

    QImage image;
    switch (frame.format) {
    case PixelFormat::RGBA8: {
        const QImage wrapped(frame.data[0], frame.width, frame.height, frame.stride[0],
                             QImage::Format_RGBA8888);
        if (wrapped.isNull()) {
            return PresentResult::Failed;
        }
        image = wrapped.copy();
        break;
    }
    case PixelFormat::BGRA8: {
        // 小端平台下 ARGB32 的字节序即 B,G,R,A。
        const QImage wrapped(frame.data[0], frame.width, frame.height, frame.stride[0],
                             QImage::Format_ARGB32);
        if (wrapped.isNull()) {
            return PresentResult::Failed;
        }
        image = wrapped.copy();
        break;
    }
    case PixelFormat::I420:
        if (!convertI420(frame, image)) {
            return PresentResult::Failed;
        }
        break;
    case PixelFormat::NV12:
        if (!convertNv12(frame, image)) {
            return PresentResult::Failed;
        }
        break;
    case PixelFormat::P010:
    case PixelFormat::Unknown:
    default:
        // P010 首期不支持（第58章 §7.3）。
        return PresentResult::Unsupported;
    }

    if (image.isNull()) {
        return PresentResult::Failed;
    }
    fitToTarget(image);
    targetImage_ = image;
    // 注意：保留期不在这里解除（present 可能只是新素材的预备帧）；
    // 由 UI/会话显式 setHoldFrame(false) 释放定格缓存。
    return PresentResult::Presented;
}

void OffscreenRenderer::fitToTarget(QImage& image) const
{
    if (expectedWidth_ <= 0 || expectedHeight_ <= 0) {
        return;
    }
    if (image.width() <= expectedWidth_ && image.height() <= expectedHeight_) {
        return;
    }
    image = image.scaled(expectedWidth_, expectedHeight_, Qt::KeepAspectRatio,
                         Qt::SmoothTransformation);
}

bool OffscreenRenderer::convertI420(const FrameDescriptor& frame, QImage& image)
{
    if (frame.data[1] == nullptr || frame.data[2] == nullptr) {
        return false;
    }
    QImage output(frame.width, frame.height, QImage::Format_RGBX8888);
    if (output.isNull()) {
        return false;
    }
    const YuvCoefficients coefficients = coefficientsFor(frame.colorMatrix, frame.fullRange);

    for (int row = 0; row < frame.height; ++row) {
        const std::uint8_t* yLine = frame.data[0] + qint64(row) * frame.stride[0];
        const std::uint8_t* uLine = frame.data[1] + qint64(row / 2) * frame.stride[1];
        const std::uint8_t* vLine = frame.data[2] + qint64(row / 2) * frame.stride[2];
        std::uint8_t* destination = output.scanLine(row);
        for (int column = 0; column < frame.width; ++column) {
            const int y = (int(yLine[column]) - coefficients.biasY) * coefficients.y;
            const int u = int(uLine[column / 2]) - 128;
            const int v = int(vLine[column / 2]) - 128;
            writeRgb(destination + column * 4,
                     (y + coefficients.rv * v + 128) >> 8,
                     (y - coefficients.gu * u - coefficients.gv * v + 128) >> 8,
                     (y + coefficients.bu * u + 128) >> 8);
        }
    }
    image = output;
    return true;
}

bool OffscreenRenderer::convertNv12(const FrameDescriptor& frame, QImage& image)
{
    if (frame.data[1] == nullptr) {
        return false;
    }
    QImage output(frame.width, frame.height, QImage::Format_RGBX8888);
    if (output.isNull()) {
        return false;
    }
    const YuvCoefficients coefficients = coefficientsFor(frame.colorMatrix, frame.fullRange);

    for (int row = 0; row < frame.height; ++row) {
        const std::uint8_t* yLine = frame.data[0] + qint64(row) * frame.stride[0];
        const std::uint8_t* uvLine = frame.data[1] + qint64(row / 2) * frame.stride[1];
        std::uint8_t* destination = output.scanLine(row);
        for (int column = 0; column < frame.width; ++column) {
            const int y = (int(yLine[column]) - coefficients.biasY) * coefficients.y;
            const int u = int(uvLine[(column / 2) * 2]) - 128;
            const int v = int(uvLine[(column / 2) * 2 + 1]) - 128;
            writeRgb(destination + column * 4,
                     (y + coefficients.rv * v + 128) >> 8,
                     (y - coefficients.gu * u - coefficients.gv * v + 128) >> 8,
                     (y + coefficients.bu * u + 128) >> 8);
        }
    }
    image = output;
    return true;
}

} // namespace syncplayer::player::render
