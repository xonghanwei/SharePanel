// [SYNCPLAYER v2-gpu] 新增文件：基于 QOpenGLWidget 的 GPU 直绘控件。
// 原始工程 SyncPlayer-baseline 无此文件；原实现依赖 QPainterVideoSurface，
// 在 Android 光栅绘制引擎下无法显示 GLTextureHandle 帧。

#include "syncplayer/player/GlVideoWidget.h"

#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QResizeEvent>
#include <QWidget>
#include <QDebug>
#include <QDateTime>

#include <QtGlobal>

namespace syncplayer::player {

class GlVideoWidget::Impl {
public:
    QOpenGLShaderProgram program;
    QOpenGLFunctions* gl = nullptr;
    std::uint32_t texture = 0;
    std::uint32_t configuredTexture = 0;
    int width = 0;
    int height = 0;
    bool externalOes = false;
    bool ready = false;
    int uTexture = -1;
    int uFlipV = -1;
    int uSwapRB = -1;
    qint64 statStartMs = 0;
    int paintCount = 0;
};

namespace {

constexpr const char* kVertexShader =
    "attribute vec2 aPosition;\n"
    "attribute vec2 aTexCoord;\n"
    "varying vec2 vTexCoord;\n"
    "void main() {\n"
    "    vTexCoord = aTexCoord;\n"
    "    gl_Position = vec4(aPosition, 0.0, 1.0);\n"
    "}\n";

// sampler2D 版本；uFlipV/uSwapRB 用于兼容 FBO 读回方向的纹理。
constexpr const char* kFragment2D =
    "precision mediump float;\n"
    "varying vec2 vTexCoord;\n"
    "uniform sampler2D uTexture;\n"
    "uniform float uFlipV;\n"
    "uniform float uSwapRB;\n"
    "void main() {\n"
    "    vec2 uv = vec2(vTexCoord.x, mix(vTexCoord.y, 1.0 - vTexCoord.y, uFlipV));\n"
    "    vec4 c = texture2D(uTexture, uv);\n"
    "    if (uSwapRB > 0.5) c = vec4(c.b, c.g, c.r, c.a);\n"
    "    gl_FragColor = c;\n"
    "}\n";

} // namespace

GlVideoWidget::GlVideoWidget(QWidget* parent)
    : QOpenGLWidget(parent)
    , impl_(new Impl)
{
    // 视频直绘不需要深度/模板缓冲；关闭可减少每帧 FBO 合成开销。
    QSurfaceFormat format = this->format();
    format.setDepthBufferSize(0);
    format.setStencilBufferSize(0);
    format.setSamples(0);
    setFormat(format);
}

GlVideoWidget::~GlVideoWidget()
{
    makeCurrent();
    delete impl_;
    impl_ = nullptr;
    doneCurrent();
}

void GlVideoWidget::setTexture(std::uint32_t texture, int width, int height,
                               bool textureIsExternalOes)
{
    // 注意：解码器的 GL 纹理句柄是瞬时的，paintGL() 异步执行时可能已被复用。
    // 这里只记录句柄并立即请求重绘；若后续观察到花屏，应改为 present() 内 FBO 拷贝。
    impl_->texture = texture;
    impl_->width = width;
    impl_->height = height;
    impl_->externalOes = textureIsExternalOes;
    update();
}

void GlVideoWidget::presentFrame(std::uint32_t texture, int width, int height)
{
    // 在 QVideoSurface::present() 调用栈内立即提交：makeCurrent 后在同一个
    // GL context 用 shader 绘制，帧不会被异步排到事件循环后面才使用。
    if (texture == 0 || width <= 0 || height <= 0) {
        return;
    }
    makeCurrent();
    impl_->texture = texture;
    impl_->width = width;
    impl_->height = height;
    paintGL();
    doneCurrent();
}

void GlVideoWidget::initializeGL()
{
    impl_->gl = context()->functions();
    impl_->gl->initializeOpenGLFunctions();

    if (!impl_->program.addShaderFromSourceCode(QOpenGLShader::Vertex,
                                                kVertexShader)) {
        qWarning() << "GlVideoWidget vertex shader:" << impl_->program.log();
    }
    if (!impl_->program.addShaderFromSourceCode(QOpenGLShader::Fragment,
                                                kFragment2D)) {
        qWarning() << "GlVideoWidget fragment shader:" << impl_->program.log();
    }
    if (!impl_->program.link()) {
        qWarning() << "GlVideoWidget link:" << impl_->program.log();
    }
    impl_->uTexture = impl_->program.uniformLocation("uTexture");
    impl_->uFlipV = impl_->program.uniformLocation("uFlipV");
    impl_->uSwapRB = impl_->program.uniformLocation("uSwapRB");
    impl_->ready = true;

    impl_->gl->glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    qInfo() << "GlVideoWidget initialized"
            << "externalOes" << impl_->externalOes;
}

void GlVideoWidget::resizeGL(int w, int h)
{
    if (impl_->gl != nullptr) {
        impl_->gl->glViewport(0, 0, w, h);
    }
}

void GlVideoWidget::paintGL()
{
    auto* gl = impl_->gl;
    if (gl == nullptr) {
        return;
    }
    gl->glClear(GL_COLOR_BUFFER_BIT);
    if (!impl_->ready || impl_->texture == 0) {
        return;
    }

    impl_->program.bind();
    const GLfloat positions[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    const GLfloat texCoords[] = {0, 0, 1, 0, 0, 1, 1, 1};
    impl_->program.setAttributeArray("aPosition", positions, 2);
    impl_->program.setAttributeArray("aTexCoord", texCoords, 2);
    impl_->program.enableAttributeArray("aPosition");
    impl_->program.enableAttributeArray("aTexCoord");
    impl_->program.setUniformValue(impl_->uTexture, 0);
    // 解码器 GL 纹理为标准自下而上存储，需垂直翻转才能与显示方向一致。
    impl_->program.setUniformValue(impl_->uFlipV, 1.0f);
    impl_->program.setUniformValue(impl_->uSwapRB, 0.0f);

    gl->glActiveTexture(GL_TEXTURE0);
    gl->glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(impl_->texture));
    // 纹理参数只在切换纹理时设置一次；每帧对 4K 纹理调用 glTexParameteri
    // 会触发驱动状态校验，是 GPU 满载的主要来源之一。
    if (impl_->configuredTexture != impl_->texture) {
        // NEAREST 实测未提升帧率（瓶颈在 4K 解码），保留 LINEAR 画质。
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        impl_->configuredTexture = impl_->texture;
    }
    gl->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    impl_->program.disableAttributeArray("aPosition");
    impl_->program.disableAttributeArray("aTexCoord");
    impl_->program.release();

    ++impl_->paintCount;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (impl_->statStartMs == 0) {
        impl_->statStartMs = nowMs;
    } else if (nowMs - impl_->statStartMs >= 1000) {
        qInfo() << "GlVideoWidget paint fps" << impl_->paintCount;
        impl_->paintCount = 0;
        impl_->statStartMs = nowMs;
    }
}

} // namespace syncplayer::player

