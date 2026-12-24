#pragma once

#include <QByteArray>
#include <QOpenGLFunctions>
#include <QOpenGLWidget>
#include <QSize>

#include "videoframe.h"

class QOpenGLShaderProgram;

// GPU 视频呈现面：把 NV12 的 Y/UV 平面上传为两张纹理，由着色器完成 YUV→RGB 与缩放。
// 解码线程因此可以跳过 sws_scale（4K 素材实测约 30ms/帧），只保留硬件帧回读。
// 仅处理 NV12（8bit）；其它格式（如 10bit P010）由上层继续走 CPU 绘制。
class GLVideoSurface final : public QOpenGLWidget, protected QOpenGLFunctions {
    Q_OBJECT

public:
    explicit GLVideoSurface(QWidget* parent = nullptr);
    ~GLVideoSurface() override;

    // 提交一帧 NV12 数据：保存引用，下一次 paintGL 上传纹理并绘制。
    void setFrame(const VideoFrame& frame);
    void clearFrame();
    // OpenGL 着色器是否已就绪（未就绪时上层应保持 CPU 绘制）。
    bool isReady() const { return m_ready; }

signals:
    // OpenGL 上下文初始化完成，可开始接收帧。
    void ready();
    // 着色器/上下文初始化失败：上层应隐藏本控件并保持 CPU 绘制。
    void failed();

protected:
    void initializeGL() override;
    void paintGL() override;

private:
    bool ensureProgram();
    void releaseTextures();
    void uploadFrame();
    // 行跨距不为有效宽度时拷成紧密布局（GLES2 没有 GL_UNPACK_ROW_LENGTH）。
    static void copyPlane(QByteArray& buffer, const unsigned char* source,
                          int rowBytes, int linesize, int rows);

    bool m_ready = false;
    bool m_hasFrame = false;
    bool m_dirty = false;
    VideoFrame m_frame;
    QSize m_textureSize;

    QOpenGLShaderProgram* m_program = nullptr;
    unsigned int m_textureY = 0;
    unsigned int m_textureUV = 0;
    int m_uniformScale = -1;
    int m_uniformBias = -1;
    int m_uniformRowR = -1;
    int m_uniformRowG = -1;
    int m_uniformRowB = -1;
    QByteArray m_planeY;
    QByteArray m_planeUV;

    // 绘制耗时诊断（每 2 秒汇总一次）。
    qint64 m_statFrames = 0;
    qint64 m_statTotalUs = 0;
    qint64 m_statMaxUs = 0;
    qint64 m_statLastMs = 0;
};
