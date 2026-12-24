#pragma once

#include <memory>

#include "IVideoRenderer.h"

namespace syncplayer::player::render {

// Linux 零拷贝呈现器（第56章 §7.1 扩展）：把 FFmpeg DRM_PRIME(NV12) 的 dmabuf
// 导入 EGLImage，用 YUV 着色器直接绘制到视频控件对应的原生 X11 窗口。
// 同时兼容 CPU NV12 与 RGBA8 帧作为回退；仅 Linux 编译实际实现，其它平台为桩。
class EglDmabufRenderer final : public IVideoRenderer
{
public:
    EglDmabufRenderer();
    ~EglDmabufRenderer() override;

    bool configure(const PresenterConfig& config) override;
    PresentResult present(const FrameDescriptor& frame) override;
    void flush() override;
    // 轮播切换保留末帧：把末帧固化到自持 RGBA 快照纹理并持续上屏。
    void setHoldFrame(bool hold) override;
    void repaintHeldFrame() override;
    PresenterCaps caps() const override;
    // 实际呈现面的 8x8 灰度签名（250 ms 节流），供解码侧做同帧比对。
    std::string presentedSignature(double* ptsSeconds = nullptr) const override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace syncplayer::player::render
