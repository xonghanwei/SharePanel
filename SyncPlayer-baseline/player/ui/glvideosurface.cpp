#include "glvideosurface.h"

#include <QDateTime>
#include <QDebug>
#include <QElapsedTimer>
#include <QOpenGLShaderProgram>
#include <QVector3D>

#include <algorithm>

#include "syncplayer/log/Log.h"

extern "C" {
#include <libavutil/frame.h>
}

namespace {

const char* kVertexShader = R"(attribute vec2 aPos;
attribute vec2 aTex;
varying vec2 vTex;
void main() {
    vTex = aTex;
    gl_Position = vec4(aPos, 0.0, 1.0);
}
)";

const char* kFragmentShader = R"(#ifdef GL_ES
precision highp float;
#endif
varying vec2 vTex;
uniform sampler2D uTexY;
uniform sampler2D uTexUV;
uniform vec3 uScale;
uniform vec3 uBias;
uniform vec3 uRowR;
uniform vec3 uRowG;
uniform vec3 uRowB;
void main() {
    float luma = texture2D(uTexY, vTex).r;
    vec2 chroma = texture2D(uTexUV, vTex).ra;
    vec3 value = vec3(luma, chroma.x, chroma.y) * uScale + uBias;
    vec3 rgb = vec3(dot(uRowR, value), dot(uRowG, value), dot(uRowB, value));
    gl_FragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}
)";

} // namespace

GLVideoSurface::GLVideoSurface(QWidget* parent)
    : QOpenGLWidget(parent)
{
    setAttribute(Qt::WA_OpaquePaintEvent);
    setAttribute(Qt::WA_NoSystemBackground);
}

GLVideoSurface::~GLVideoSurface()
{
    makeCurrent();
    releaseTextures();
    delete m_program;
    m_program = nullptr;
    doneCurrent();
}

void GLVideoSurface::setFrame(const VideoFrame& frame)
{
    if (frame.yuvFrame == nullptr) {
        return;
    }
    m_frame = frame;
    m_dirty = true;
    update();
}

void GLVideoSurface::clearFrame()
{
    m_frame = VideoFrame();
    m_hasFrame = false;
    m_dirty = false;
    update();
}

void GLVideoSurface::initializeGL()
{
    initializeOpenGLFunctions();
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    if (!ensureProgram()) {
        emit failed();
        return;
    }
    m_ready = true;
    emit ready();
}

bool GLVideoSurface::ensureProgram()
{
    if (m_program != nullptr) {
        return true;
    }
    auto* program = new QOpenGLShaderProgram(this);
    if (!program->addShaderFromSourceCode(QOpenGLShader::Vertex, kVertexShader) ||
        !program->addShaderFromSourceCode(QOpenGLShader::Fragment, kFragmentShader)) {
        qWarning() << "GLVideoSurface: 着色器编译失败" << program->log();
        delete program;
        return false;
    }
    program->bindAttributeLocation("aPos", 0);
    program->bindAttributeLocation("aTex", 1);
    if (!program->link()) {
        qWarning() << "GLVideoSurface: 着色器链接失败" << program->log();
        delete program;
        return false;
    }
    m_uniformScale = program->uniformLocation("uScale");
    m_uniformBias = program->uniformLocation("uBias");
    m_uniformRowR = program->uniformLocation("uRowR");
    m_uniformRowG = program->uniformLocation("uRowG");
    m_uniformRowB = program->uniformLocation("uRowB");
    program->bind();
    // 固定纹理单元：Y → 0，UV → 1
    program->setUniformValue("uTexY", 0);
    program->setUniformValue("uTexUV", 1);
    program->release();
    m_program = program;
    return true;
}

void GLVideoSurface::releaseTextures()
{
    if (m_textureY != 0) {
        glDeleteTextures(1, &m_textureY);
        m_textureY = 0;
    }
    if (m_textureUV != 0) {
        glDeleteTextures(1, &m_textureUV);
        m_textureUV = 0;
    }
    m_textureSize = QSize();
    m_hasFrame = false;
}

void GLVideoSurface::copyPlane(QByteArray& buffer, const unsigned char* source,
                               int rowBytes, int linesize, int rows)
{
    buffer.resize(qint64(rowBytes) * rows);
    unsigned char* destination = reinterpret_cast<unsigned char*>(buffer.data());
    for (int row = 0; row < rows; ++row) {
        std::copy_n(source + qint64(row) * linesize, rowBytes,
                    destination + qint64(row) * rowBytes);
    }
}

void GLVideoSurface::uploadFrame()
{
    m_dirty = false;
    m_hasFrame = false;
    if (m_frame.yuvFrame == nullptr) {
        return;
    }
    const AVFrame* frame = static_cast<const AVFrame*>(m_frame.yuvFrame.get());
    if (frame == nullptr || frame->data[0] == nullptr || frame->data[1] == nullptr) {
        return;
    }
    const int width = frame->width;
    const int height = frame->height;
    if (width <= 1 || height <= 1) {
        return;
    }

    const int chromaWidth = (width + 1) / 2;
    const int chromaHeight = (height + 1) / 2;
    const int uvRowBytes = chromaWidth * 2;

    const unsigned char* yData = frame->data[0];
    const unsigned char* uvData = frame->data[1];
    if (frame->linesize[0] != width) {
        copyPlane(m_planeY, yData, width, frame->linesize[0], height);
        yData = reinterpret_cast<const unsigned char*>(m_planeY.constData());
    }
    if (frame->linesize[1] != uvRowBytes) {
        copyPlane(m_planeUV, uvData, uvRowBytes, frame->linesize[1], chromaHeight);
        uvData = reinterpret_cast<const unsigned char*>(m_planeUV.constData());
    }

    if (m_textureY == 0) {
        glGenTextures(1, &m_textureY);
    }
    if (m_textureUV == 0) {
        glGenTextures(1, &m_textureUV);
    }
    // ES2 没有 GL_UNPACK_ROW_LENGTH：行跨距已由 copyPlane 统一成紧密布局。
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    const bool resized = m_textureSize != QSize(width, height);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_textureY);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (resized) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, width, height, 0, GL_LUMINANCE,
                     GL_UNSIGNED_BYTE, yData);
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_LUMINANCE,
                        GL_UNSIGNED_BYTE, yData);
    }

    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_textureUV);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (resized) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE_ALPHA, chromaWidth, chromaHeight, 0,
                     GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, uvData);
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, chromaWidth, chromaHeight,
                        GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE, uvData);
    }

    if (resized) {
        m_textureSize = QSize(width, height);
    }
    m_hasFrame = true;
}

void GLVideoSurface::paintGL()
{
    QElapsedTimer paintTimer;
    paintTimer.start();
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (!m_ready || m_program == nullptr) {
        return;
    }
    if (m_dirty) {
        uploadFrame();
    }
    if (!m_hasFrame || m_textureSize.isEmpty()) {
        return;
    }

    // 等比缩放到控件内（黑边由 glClear 提供）。
    const qreal dpr = devicePixelRatioF() > 0.0 ? devicePixelRatioF() : 1.0;
    const int surfaceW = qMax(1, qRound(width() * dpr));
    const int surfaceH = qMax(1, qRound(height() * dpr));
    const qreal scale = qMin(qreal(surfaceW) / m_textureSize.width(),
                             qreal(surfaceH) / m_textureSize.height());
    const int drawW = qMax(1, qRound(m_textureSize.width() * scale));
    const int drawH = qMax(1, qRound(m_textureSize.height() * scale));
    glViewport((surfaceW - drawW) / 2, (surfaceH - drawH) / 2, drawW, drawH);

    // 颜色空间：按帧标注选 BT.601/709/2020，并区分 limited/full range。
    float kr = 0.2126f;
    float kb = 0.0722f;
    if (m_frame.yuvMatrix == 0) {
        kr = 0.299f;
        kb = 0.114f;
    } else if (m_frame.yuvMatrix == 2) {
        kr = 0.2627f;
        kb = 0.0593f;
    }
    const float kg = 1.0f - kr - kb;
    const float rv = 2.0f * (1.0f - kr);
    const float gu = 2.0f * kb * (1.0f - kb) / kg;
    const float gv = 2.0f * kr * (1.0f - kr) / kg;
    const float bu = 2.0f * (1.0f - kb);

    QVector3D rangeScale(1.0f, 1.0f, 1.0f);
    QVector3D rangeBias(0.0f, -0.5f, -0.5f);
    if (!m_frame.yuvFullRange) {
        rangeScale = QVector3D(255.0f / 219.0f, 255.0f / 224.0f, 255.0f / 224.0f);
        rangeBias = QVector3D(-16.0f / 219.0f, -128.0f / 224.0f, -128.0f / 224.0f);
    }

    static const GLfloat positions[] = {-1.0f, -1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f};
    static const GLfloat texCoords[] = {0.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f};

    m_program->bind();
    m_program->setUniformValue(m_uniformScale, rangeScale);
    m_program->setUniformValue(m_uniformBias, rangeBias);
    m_program->setUniformValue(m_uniformRowR, QVector3D(1.0f, 0.0f, rv));
    m_program->setUniformValue(m_uniformRowG, QVector3D(1.0f, -gu, -gv));
    m_program->setUniformValue(m_uniformRowB, QVector3D(1.0f, bu, 0.0f));

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_textureY);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, m_textureUV);

    m_program->enableAttributeArray(0);
    m_program->setAttributeArray(0, positions, 2);
    m_program->enableAttributeArray(1);
    m_program->setAttributeArray(1, texCoords, 2);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    m_program->disableAttributeArray(0);
    m_program->disableAttributeArray(1);
    m_program->release();

    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);

    // 绘制耗时诊断：GPU 路径下这里应接近 0（仅纹理上传 + 一次四边形绘制）。
    const qint64 paintUs = paintTimer.nsecsElapsed() / 1000;
    ++m_statFrames;
    m_statTotalUs += paintUs;
    m_statMaxUs = qMax(m_statMaxUs, paintUs);
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (m_statFrames > 0 && nowMs - m_statLastMs >= 2000) {
        m_statLastMs = nowMs;
        SP_LOG_DEBUG(QStringLiteral("Ui"),
                     QStringLiteral("GPU 绘制耗时：平均 %1 ms，最大 %2 ms（%3 帧，纹理 %4x%5）")
                         .arg(double(m_statTotalUs) / 1000.0 / double(m_statFrames), 0, 'f', 2)
                         .arg(double(m_statMaxUs) / 1000.0, 0, 'f', 2)
                         .arg(m_statFrames)
                         .arg(m_textureSize.width())
                         .arg(m_textureSize.height()));
        m_statFrames = 0;
        m_statTotalUs = 0;
        m_statMaxUs = 0;
    }
}
