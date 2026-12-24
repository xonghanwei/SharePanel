// [SYNCPLAYER v2-gpu] 新增文件：视频输出抽象层实现（GPU 直绘 / 抓帧诊断）。
// 原始工程 SyncPlayer-baseline 无此文件；相关逻辑原内联在 QtMultimediaPlayerPort.cpp。

#include "syncplayer/player/IVideoOutput.h"
#include "syncplayer/player/GlVideoWidget.h"
#include "syncplayer/player/GlWindowVideoOutput.h"

#include <QAbstractVideoSurface>
#include <QDebug>
#include <QImage>
#include <QMediaPlayer>
#include <QVideoFrame>
#include <QVideoSurfaceFormat>
#include <QVideoWidget>
#include <QWidget>

#include "syncplayer/protocol/WireTypes.h"

#include <chrono>
#include <cstdlib>
#include <utility>

namespace syncplayer::player {
namespace {

protocol::MonoUs steadyNowUs()
{
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

qint64 presentIntervalUs()
{
    constexpr qint64 kDefaultFps = 60;
    qint64 fps = kDefaultFps;
    if (const char* text = std::getenv("SYNC_ANDROID_MAX_FPS")) {
        const qint64 parsed = QString::fromLatin1(text).toLongLong();
        if (parsed > 0 && parsed <= 240) {
            fps = parsed;
        }
    }
    return 1000000 / fps;
}

int grabMaxWidth()
{
    constexpr int kDefault = 1280;
    if (const char* text = std::getenv("SYNC_ANDROID_GRAB_MAX_W")) {
        const int parsed = QString::fromLatin1(text).toInt();
        if (parsed >= 0 && parsed <= 4096) {
            return parsed;
        }
    }
    return kDefault;
}

// FBO 读回：扫描线自下而上、R/B 字节序相反。
// 一次遍历完成缩放（区域平均）+ 垂直镜像 + R/B 交换。
QImage convertFboFrame(const uchar* bits, int bytesPerLine,
                       const QSize& srcSize, int maxWidth)
{
    if (bits == nullptr || srcSize.isEmpty() || bytesPerLine < srcSize.width() * 4) {
        return {};
    }
    QSize dst = srcSize;
    if (maxWidth > 0 && dst.width() > maxWidth) {
        dst = QSize(maxWidth, qMax(1, srcSize.height() * maxWidth / srcSize.width()));
    }
    QImage out(dst, QImage::Format_ARGB32);
    if (out.isNull()) {
        return {};
    }
    const int sw = srcSize.width();
    const int sh = srcSize.height();
    const int dw = dst.width();
    const int dh = dst.height();

    if (dst == srcSize) {
        for (int y = 0; y < dh; ++y) {
            const uchar* srcLine = bits + (sh - 1 - y) * bytesPerLine;
            uchar* dstLine = out.scanLine(y);
            for (int x = 0; x < dw; ++x) {
                const uchar* p = srcLine + x * 4;
                uchar* d = dstLine + x * 4;
                d[0] = p[2];
                d[1] = p[1];
                d[2] = p[0];
                d[3] = p[3];
            }
        }
        return out;
    }

    for (int y = 0; y < dh; ++y) {
        const int sy0 = (y * sh) / dh;
        const int sy1 = qMax(sy0 + 1, ((y + 1) * sh) / dh);
        uchar* dstLine = out.scanLine(y);
        for (int x = 0; x < dw; ++x) {
            const int sx0 = (x * sw) / dw;
            const int sx1 = qMax(sx0 + 1, ((x + 1) * sw) / dw);
            quint64 sum0 = 0, sum1 = 0, sum2 = 0, sum3 = 0, count = 0;
            for (int sy = sy0; sy < sy1; ++sy) {
                const uchar* srcLine = bits + (sh - 1 - sy) * bytesPerLine;
                for (int sx = sx0; sx < sx1; ++sx) {
                    const uchar* p = srcLine + sx * 4;
                    sum0 += p[0];
                    sum1 += p[1];
                    sum2 += p[2];
                    sum3 += p[3];
                    ++count;
                }
            }
            uchar* d = dstLine + x * 4;
            d[0] = static_cast<uchar>(sum2 / count);
            d[1] = static_cast<uchar>(sum1 / count);
            d[2] = static_cast<uchar>(sum0 / count);
            d[3] = static_cast<uchar>(sum3 / count);
        }
    }
    return out;
}

// 抓帧后端使用的视频表面。
class FrameGrabSurface final : public QAbstractVideoSurface {
public:
    explicit FrameGrabSurface(IVideoOutput::FrameHandler handler,
                              QObject* parent = nullptr)
        : QAbstractVideoSurface(parent)
        , handler_(std::move(handler))
    {
    }

    void setHandler(IVideoOutput::FrameHandler handler)
    {
        handler_ = std::move(handler);
    }

    void setPresentHandler(IVideoOutput::FramePresentHandler handler)
    {
        presentHandler_ = std::move(handler);
    }

    ~FrameGrabSurface() override
    {
        if (droppedByThrottle_ > 0) {
            qInfo() << "FrameGrabSurface dropped presents:" << droppedByThrottle_;
        }
    }

    QList<QVideoFrame::PixelFormat> supportedPixelFormats(
        QAbstractVideoBuffer::HandleType handleType) const override
    {
        if (handleType == QAbstractVideoBuffer::GLTextureHandle ||
            handleType == QAbstractVideoBuffer::NoHandle) {
            return {QVideoFrame::Format_ARGB32,
                    QVideoFrame::Format_ARGB32_Premultiplied,
                    QVideoFrame::Format_RGB32,
                    QVideoFrame::Format_BGRA32,
                    QVideoFrame::Format_BGRA32_Premultiplied,
                    QVideoFrame::Format_ABGR32,
                    QVideoFrame::Format_BGR32};
        }
        return {};
    }

    bool start(const QVideoSurfaceFormat& format) override
    {
        if (format.frameSize().isEmpty()) {
            return false;
        }
        lastPresentUs_ = 0;
        return QAbstractVideoSurface::start(format);
    }

    bool present(const QVideoFrame& frame) override
    {
        if (!frame.isValid() || !handler_) {
            return true;
        }
        const qint64 now = steadyNowUs();
        if (lastPresentUs_ != 0 && now - lastPresentUs_ < presentIntervalUs()) {
            ++droppedByThrottle_;
            return true;
        }
        lastPresentUs_ = now;
        if (presentHandler_) {
            const std::int64_t ptsUs = static_cast<std::int64_t>(frame.startTime());
            if (ptsUs >= 0) {
                presentHandler_(ptsUs, static_cast<std::int64_t>(now));
            }
        }

        QImage image;
        bool fboReadback = false;
        if (frame.handleType() == QAbstractVideoBuffer::NoHandle) {
            image = frame.image();
        }
        qint64 mapUs = 0;
        qint64 convertUs = 0;
        if (image.isNull()) {
            fboReadback = true;
            QVideoFrame copy(frame);
            const qint64 mapStart = steadyNowUs();
            if (!copy.map(QAbstractVideoBuffer::ReadOnly)) {
                return true;
            }
            mapUs = steadyNowUs() - mapStart;
            const qint64 convertStart = steadyNowUs();
            image = convertFboFrame(copy.bits(), copy.bytesPerLine(),
                                    QSize(copy.width(), copy.height()),
                                    grabMaxWidth());
            convertUs = steadyNowUs() - convertStart;
            copy.unmap();
        }
        if (!image.isNull()) {
            if (!loggedFrame_) {
                loggedFrame_ = true;
                qInfo() << "FrameGrabSurface first frame"
                        << "handle" << int(frame.handleType())
                        << "fbo" << fboReadback
                        << "size" << image.width() << image.height()
                        << "src" << frame.width() << frame.height();
            }
            const qint64 handlerStart = steadyNowUs();
            handler_(image);
            accumulatedHandlerUs_ += steadyNowUs() - handlerStart;
            accumulatedMapUs_ += mapUs;
            accumulatedConvertUs_ += convertUs;
        }
        ++presentCount_;
        if (logWindowStartUs_ == 0) {
            logWindowStartUs_ = now;
        } else if (now - logWindowStartUs_ >= 1'000'000) {
            const int fps = static_cast<int>(presentCount_ * 1000000 /
                                             (now - logWindowStartUs_));
            qInfo() << "FrameGrabSurface stats fps" << fps
                    << "avgMapUs" << (presentCount_ > 0
                        ? accumulatedMapUs_ / presentCount_ : 0)
                    << "avgConvertUs" << (presentCount_ > 0
                        ? accumulatedConvertUs_ / presentCount_ : 0)
                    << "avgHandlerUs" << (presentCount_ > 0
                        ? accumulatedHandlerUs_ / presentCount_ : 0)
                    << "droppedThrottle" << droppedByThrottle_;
            presentCount_ = 0;
            accumulatedMapUs_ = 0;
            accumulatedConvertUs_ = 0;
            accumulatedHandlerUs_ = 0;
            droppedByThrottle_ = 0;
            logWindowStartUs_ = now;
        }
        return true;
    }

private:
    IVideoOutput::FrameHandler handler_;
    IVideoOutput::FramePresentHandler presentHandler_;
    qint64 lastPresentUs_ = 0;
    qint64 droppedByThrottle_ = 0;
    qint64 logWindowStartUs_ = 0;
    qint64 accumulatedMapUs_ = 0;
    qint64 accumulatedConvertUs_ = 0;
    qint64 accumulatedHandlerUs_ = 0;
    int presentCount_ = 0;
    bool loggedFrame_ = false;
};

// ---------------- GPU 直绘后端 ----------------

// 从解码器帧提取 GL 纹理句柄，交给 GlVideoWidget 用 shader 绘制。
// 不做 QVideoFrame::map()，因此无逐帧 FBO 读回开销。
class GlTextureSurface final : public QAbstractVideoSurface {
public:
    explicit GlTextureSurface(GlVideoWidget* target, QObject* parent = nullptr)
        : QAbstractVideoSurface(parent)
        , target_(target)
    {
    }

    void setPresentHandler(IVideoOutput::FramePresentHandler handler)
    {
        presentHandler_ = std::move(handler);
    }

    QList<QVideoFrame::PixelFormat> supportedPixelFormats(
        QAbstractVideoBuffer::HandleType handleType) const override
    {
        if (handleType == QAbstractVideoBuffer::GLTextureHandle) {
            return {QVideoFrame::Format_ARGB32,
                    QVideoFrame::Format_RGB32,
                    QVideoFrame::Format_BGRA32};
        }
        return {};
    }

    bool start(const QVideoSurfaceFormat& format) override
    {
        if (format.frameSize().isEmpty()) {
            return false;
        }
        qInfo() << "GlTextureSurface start" << format.frameSize();
        lastSize_ = QSize();
        logWindowStartUs_ = 0;
        presentCount_ = 0;
        return QAbstractVideoSurface::start(format);
    }

    bool present(const QVideoFrame& frame) override
    {
        if (!frame.isValid() || target_ == nullptr) {
            return true;
        }
        ++presentCount_;
        if (presentHandler_) {
            const std::int64_t ptsUs = static_cast<std::int64_t>(frame.startTime());
            if (ptsUs >= 0) {
                presentHandler_(ptsUs, static_cast<std::int64_t>(steadyNowUs()));
            }
        }
        if (frame.handleType() == QAbstractVideoBuffer::GLTextureHandle) {
            const QVariant handle = frame.handle();
            const std::uint32_t texture = static_cast<std::uint32_t>(handle.toULongLong());
            if (texture != 0) {
                target_->setTexture(texture, frame.width(), frame.height(), false);
                if (frame.size() != lastSize_) {
                    lastSize_ = frame.size();
                    qInfo() << "GlTextureSurface frame size"
                            << frame.width() << frame.height()
                            << "texture" << texture;
                }
            }
        }
        const qint64 now = static_cast<qint64>(steadyNowUs());
        if (logWindowStartUs_ == 0) {
            logWindowStartUs_ = now;
        } else if (now - logWindowStartUs_ >= 1'000'000) {
            qInfo() << "GlTextureSurface fps" << presentCount_
                    << "size" << lastSize_.width() << lastSize_.height();
            presentCount_ = 0;
            logWindowStartUs_ = now;
        }
        return true;
    }

private:
    GlVideoWidget* target_ = nullptr;
    IVideoOutput::FramePresentHandler presentHandler_;
    QSize lastSize_;
    qint64 logWindowStartUs_ = 0;
    int presentCount_ = 0;
};

class GpuVideoOutput final : public IVideoOutput {
public:
    QString name() const override { return QStringLiteral("gpu"); }
    bool isGpu() const override { return true; }

    void attach(QMediaPlayer* player, QObject* context) override
    {
        if (widget_ == nullptr) {
            widget_ = new GlVideoWidget;
        }
        if (surface_ == nullptr) {
            surface_.reset(new GlTextureSurface(widget_, context));
        }
        player->setVideoOutput(surface_.get());
    }

    void detach(QMediaPlayer* player) override
    {
        if (player != nullptr) {
            player->setVideoOutput(static_cast<QAbstractVideoSurface*>(nullptr));
        }
        surface_.reset();
        delete widget_;
        widget_ = nullptr;
    }

    QWidget* widget() const override { return widget_; }
    void setFrameHandler(FrameHandler) override {}

    void setFramePresentHandler(FramePresentHandler handler) override
    {
        framePresentHandler_ = std::move(handler);
        if (surface_) {
            surface_->setPresentHandler(framePresentHandler_);
        }
    }

private:
    GlVideoWidget* widget_ = nullptr;
    std::unique_ptr<GlTextureSurface> surface_;
    FramePresentHandler framePresentHandler_;
};

// ---------------- 抓帧诊断后端 ----------------

class GrabVideoOutput final : public IVideoOutput {
public:
    QString name() const override { return QStringLiteral("grab"); }
    bool isGpu() const override { return false; }

    void attach(QMediaPlayer* player, QObject* context) override
    {
        if (!surface_) {
            surface_.reset(new FrameGrabSurface(handler_, context));
        }
        player->setVideoOutput(surface_.get());
    }

    void detach(QMediaPlayer* player) override
    {
        if (player != nullptr) {
            player->setVideoOutput(static_cast<QAbstractVideoSurface*>(nullptr));
        }
        surface_.reset();
    }

    QWidget* widget() const override { return nullptr; }

    void setFrameHandler(FrameHandler handler) override
    {
        handler_ = std::move(handler);
        if (surface_) {
            surface_->setHandler(handler_);
        }
    }

    void setFramePresentHandler(FramePresentHandler handler) override
    {
        presentHandler_ = std::move(handler);
        if (surface_) {
            surface_->setPresentHandler(presentHandler_);
        }
    }

private:
    FrameHandler handler_;
    FramePresentHandler presentHandler_;
    std::unique_ptr<FrameGrabSurface> surface_;
};

// A1（原生 MediaCodec -> Surface）不使用 Qt 视频输出；提供一个空实现，
// 避免 QtMultimediaPlayerPort 构造时创建 GL/FBO 或抓帧后端。
class NullVideoOutput final : public IVideoOutput {
public:
    QString name() const override { return QStringLiteral("native-surface"); }
    bool isGpu() const override { return true; }
    void attach(QMediaPlayer*, QObject*) override {}
    void detach(QMediaPlayer*) override {}
    QWidget* widget() const override { return nullptr; }
    void setFrameHandler(FrameHandler) override {}
    void setFramePresentHandler(FramePresentHandler) override {}
};

} // namespace

const char* videoOutputStrategyName(VideoOutputStrategy strategy) noexcept
{
    switch (strategy) {
    case VideoOutputStrategy::Auto: return "auto";
    case VideoOutputStrategy::GlWidget: return "glwidget";
    case VideoOutputStrategy::GlWindow: return "glwindow";
    case VideoOutputStrategy::NativeSurface: return "native-surface";
    case VideoOutputStrategy::Grab: return "grab";
    }
    return "unknown";
}

std::unique_ptr<IVideoOutput> createVideoOutput(const VideoOutputConfig& config,
                                                QObject* context)
{
    VideoOutputStrategy strategy = config.strategy;
    if (strategy == VideoOutputStrategy::Auto) {
        // 当前平台默认：GPU 直绘用 glwidget；抓帧用 grab。
        strategy = config.preferGpu ? VideoOutputStrategy::GlWindow
                                    : VideoOutputStrategy::Grab;
    }
    qInfo() << "VideoOutput strategy" << videoOutputStrategyName(strategy);
    switch (strategy) {
    case VideoOutputStrategy::GlWidget:
        return std::make_unique<GpuVideoOutput>();
    case VideoOutputStrategy::Grab:
        return std::make_unique<GrabVideoOutput>();
    case VideoOutputStrategy::GlWindow:
        return createGlWindowVideoOutput(context);
    case VideoOutputStrategy::NativeSurface:
        // A1：真正的解码/送显由 NativeSurfacePlayerPort 完成，这里只提供空输出。
        return std::make_unique<NullVideoOutput>();
    case VideoOutputStrategy::Auto:
        break;
    }
    return std::make_unique<GpuVideoOutput>();
}

} // namespace syncplayer::player
