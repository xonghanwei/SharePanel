#pragma once

// [SYNCPLAYER v2-gpu] 新增文件：GPU 直绘控件（基于 QOpenGLWidget）。
// 直接使用解码器输出的 GL 纹理句柄，不经过 QVideoFrame::map() 的 FBO 读回。

#include <QOpenGLWidget>

#include <cstdint>

namespace syncplayer::player {

// 由抽象层调用的纹理更新接口：传入 GL 纹理 ID 与画面尺寸。
class GlVideoWidget : public QOpenGLWidget {
    Q_OBJECT

public:
    explicit GlVideoWidget(QWidget* parent = nullptr);
    ~GlVideoWidget() override;

    // 更新当前纹理。handle 为 GLuint；上层保证纹理在本控件 context 可见。
    void setTexture(std::uint32_t texture, int width, int height,
                    bool textureIsExternalOes);

    // 在解码线程 present() 内同步提交当前帧：纹理句柄仍有效时立即上传/绘制，
    // 避免异步 update() 时纹理已被解码器复用造成花屏/不连续。
    void presentFrame(std::uint32_t texture, int width, int height);

protected:
    void initializeGL() override;
    void resizeGL(int w, int h) override;
    void paintGL() override;

private:
    class Impl;
    Impl* impl_;
};

} // namespace syncplayer::player
