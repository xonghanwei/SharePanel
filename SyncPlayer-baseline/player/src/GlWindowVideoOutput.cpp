// [SYNCPLAYER v2-gpu] 新增文件：QOpenGLWindow 直绘视频输出实现。
// 原始工程 SyncPlayer-baseline 无此文件。

#include "syncplayer/player/GlWindowVideoOutput.h"

#include <QAbstractVideoSurface>
#include <QDebug>
#include <QMediaPlayer>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLWindow>
#include <QVariant>
#include <QVideoFrame>
#include <QVideoSurfaceFormat>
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

constexpr const char* kVertexShader =
    "attribute vec2 aPosition;\n"
    "attribute vec2 aTexCoord;\n"
    "varying vec2 vTexCoord;\n"
    "void main() { vTexCoord = aTexCoord; gl_Position = vec4(aPosition, 0.0, 1.0); }\n";

constexpr const char* kFragmentShader =
    "precision mediump float;\n"
    "varying vec2 vTexCoord;\n"
    "uniform sampler2D uTexture;\n"
    "void main() { gl_FragColor = texture2D(uTexture, vec2(vTexCoord.x, 1.0 - vTexCoord.y)); }\n";

// 直接绘制到窗口 surface 的 OpenGL 窗口。
class VideoWindow : public QOpenGLWindow {
public:
    VideoWindow()
        : QOpenGLWindow(NoPartialUpdate, nullptr)
    {
        QSurfaceFormat fmt = format();
        fmt.setDepthBufferSize(0);
        fmt.setStencilBufferSize(0);
        fmt.setSamples(0);
        setFormat(fmt);
    }

    void setFrame(std::uint32_t texture, int width, int height)
    {
        // 不在 present() 线程 makeCurrent()（实测会阻塞/黑屏）。
        // 只记录句柄并请求重绘，paintGL() 在窗口自己的 context 执行。
        implTexture_ = texture;
        implWidth_ = width;
        implHeight_ = height;
        update();
    }

protected:
    void initializeGL() override
    {
        gl_ = context()->functions();
        gl_->initializeOpenGLFunctions();
        program_.addShaderFromSourceCode(QOpenGLShader::Vertex, kVertexShader);
        program_.addShaderFromSourceCode(QOpenGLShader::Fragment, kFragmentShader);
        program_.link();
        uTexture_ = program_.uniformLocation("uTexture");
        gl_->glClearColor(0, 0, 0, 1);
        qInfo() << "GlWindowVideoOutput initialized";
    }

    void paintGL() override { paintNow(); }

private:
    void paintNow()
    {
        if (gl_ == nullptr) {
            return;
        }
        gl_->glClear(GL_COLOR_BUFFER_BIT);
        if (implTexture_ == 0) {
            return;
        }
        program_.bind();
        const GLfloat pos[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        const GLfloat uv[] = {0, 0, 1, 0, 0, 1, 1, 1};
        program_.setAttributeArray("aPosition", pos, 2);
        program_.setAttributeArray("aTexCoord", uv, 2);
        program_.enableAttributeArray("aPosition");
        program_.enableAttributeArray("aTexCoord");
        program_.setUniformValue(uTexture_, 0);
        gl_->glActiveTexture(GL_TEXTURE0);
        gl_->glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(implTexture_));
        if (configured_ != implTexture_) {
            gl_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl_->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            configured_ = implTexture_;
        }
        gl_->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        program_.disableAttributeArray("aPosition");
        program_.disableAttributeArray("aTexCoord");
        program_.release();

        ++paintCount_;
        const qint64 now = static_cast<qint64>(steadyNowUs());
        if (statStart_ == 0) {
            statStart_ = now;
        } else if (now - statStart_ >= 1'000'000) {
            qInfo() << "GlWindowVideoOutput paint fps" << paintCount_;
            paintCount_ = 0;
            statStart_ = now;
        }
    }

    QOpenGLFunctions* gl_ = nullptr;
    QOpenGLShaderProgram program_;
    int uTexture_ = -1;
    std::uint32_t implTexture_ = 0;
    std::uint32_t configured_ = 0;
    int implWidth_ = 0;
    int implHeight_ = 0;
    qint64 statStart_ = 0;
    int paintCount_ = 0;
};

class GlWindowSurface final : public QAbstractVideoSurface {
public:
    explicit GlWindowSurface(VideoWindow* window, QObject* parent = nullptr)
        : QAbstractVideoSurface(parent)
        , window_(window)
    {
    }

    QList<QVideoFrame::PixelFormat> supportedPixelFormats(
        QAbstractVideoBuffer::HandleType handleType) const override
    {
        if (handleType == QAbstractVideoBuffer::GLTextureHandle) {
            return {QVideoFrame::Format_ARGB32, QVideoFrame::Format_RGB32};
        }
        return {};
    }

    bool start(const QVideoSurfaceFormat& format) override
    {
        if (format.frameSize().isEmpty()) {
            return false;
        }
        qInfo() << "GlWindowSurface start" << format.frameSize();
        return QAbstractVideoSurface::start(format);
    }

    bool present(const QVideoFrame& frame) override
    {
        if (!frame.isValid() || window_ == nullptr) {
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
            const std::uint32_t texture =
                static_cast<std::uint32_t>(frame.handle().toULongLong());
            if (texture != 0) {
                window_->setFrame(texture, frame.width(), frame.height());
            }
        }
        const qint64 now = static_cast<qint64>(steadyNowUs());
        if (statStart_ == 0) {
            statStart_ = now;
        } else if (now - statStart_ >= 1'000'000) {
            qInfo() << "GlWindowSurface present fps" << presentCount_;
            presentCount_ = 0;
            statStart_ = now;
        }
        return true;
    }

    void setPresentHandler(IVideoOutput::FramePresentHandler handler)
    {
        presentHandler_ = std::move(handler);
    }

private:
    VideoWindow* window_ = nullptr;
    IVideoOutput::FramePresentHandler presentHandler_;
    qint64 statStart_ = 0;
    int presentCount_ = 0;
};

class GlWindowVideoOutput final : public IVideoOutput {
public:
    QString name() const override { return QStringLiteral("glwindow"); }
    bool isGpu() const override { return true; }

    void attach(QMediaPlayer* player, QObject* context) override
    {
        if (window_ == nullptr) {
            window_ = new VideoWindow;
        }
        if (widget_ == nullptr) {
            widget_ = QWidget::createWindowContainer(window_, nullptr);
        }
        if (surface_ == nullptr) {
            surface_.reset(new GlWindowSurface(window_, context));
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
        window_ = nullptr;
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
    VideoWindow* window_ = nullptr;
    QWidget* widget_ = nullptr;
    std::unique_ptr<GlWindowSurface> surface_;
    FramePresentHandler framePresentHandler_;
};

} // namespace

std::unique_ptr<IVideoOutput> createGlWindowVideoOutput(QObject* context)
{
    return std::make_unique<GlWindowVideoOutput>();
}

} // namespace syncplayer::player
