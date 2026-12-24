#pragma once

#include <string>
#include <vector>

#include "FrameDescriptor.h"

namespace syncplayer::player::render {

// present 的返回语义（第57章 §4.1）。
enum class PresentResult {
    Presented,
    Dropped,
    Unsupported,
    Failed,
};

// 能力声明（第57章 §4.2）：surfaces 为空表示只支持 CPU 帧。
struct PresenterCaps {
    std::vector<SurfaceType> surfaces;
    std::vector<PixelFormat> formats;
};

// 呈现配置（第57章 §4.3）：targetHandle 为窗口/离屏目标，nullptr 表示离屏。
struct PresenterConfig {
    void* targetHandle = nullptr;
    int width = 0;
    int height = 0;
    bool enableGpu = true;
};

// 视频呈现接口（第57章）。所有方法在呈现线程单线程串行调用，不抛异常。
class IVideoRenderer
{
public:
    virtual ~IVideoRenderer() = default;

    // 设置呈现目标与期望尺寸；返回 true 后才可 present。
    virtual bool configure(const PresenterConfig& config) = 0;
    // 提交一帧；无拷贝表面消费后 releaseSurface 恰好一次。
    virtual PresentResult present(const FrameDescriptor& frame) = 0;
    // 清空在途帧与当前画面，语义幂等。
    virtual void flush() = 0;
    // 轮播切换保留末帧：true 时把当前画面固化到渲染器自持快照并持续呈现，
    // 避免解码器关闭后 dmabuf/交换链纹理失效导致黑屏；false 释放快照。
    // 新素材首帧 present 成功时实现方应自动释放快照。
    virtual void setHoldFrame(bool) {}
    // hold 期间的重绘入口：把快照重新上屏（窗口型渲染器使用）。
    virtual void repaintHeldFrame() {}
    // 报告支持的表面类型与像素格式；永不失败。
    virtual PresenterCaps caps() const = 0;
    // 实际呈现面的 8x8 灰度签名（nibble 串）；不支持时返回空。
    // ptsSeconds 非空时回填该签名对应帧的 pts（秒）。
    virtual std::string presentedSignature(double* ptsSeconds = nullptr) const
    {
        if (ptsSeconds != nullptr) {
            *ptsSeconds = -1.0;
        }
        return {};
    }
};

} // namespace syncplayer::player::render
