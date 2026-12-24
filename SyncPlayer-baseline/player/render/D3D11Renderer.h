#pragma once

#include <memory>

#include "IVideoRenderer.h"

struct ID3D11Device;

namespace syncplayer::player::render {

// Windows D3D11 呈现器（第59章）：接收硬解纹理或 CPU 帧，经视频处理器转换/缩放后
// 提交到目标窗口交换链。仅 Windows 编译；其它平台为桩实现。
class D3D11Renderer final : public IVideoRenderer
{
public:
    D3D11Renderer();
    ~D3D11Renderer() override;

    bool configure(const PresenterConfig& config) override;
    PresentResult present(const FrameDescriptor& frame) override;
    void flush() override;
    // 轮播切换保留末帧：hold 期间重绘最后一帧，避免交换链被清空。
    void setHoldFrame(bool hold) override;
    void repaintHeldFrame() override;
    PresenterCaps caps() const override;

    // 提供（非接口）：当前 D3D11 设备；非 Windows 或未创建时返回 nullptr。
    ID3D11Device* device() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace syncplayer::player::render
