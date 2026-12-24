#pragma once

#include <QImage>

#include "IVideoRenderer.h"

namespace syncplayer::player::render {

// 离屏 CPU 呈现器（第58章）：把帧描述转换为可交给 UI 的 RGB 图像缓冲。
// 首期支持 I420/NV12/RGBA8/BGRA8；P010 及其它格式返回 Unsupported。
class OffscreenRenderer final : public IVideoRenderer
{
public:
    OffscreenRenderer() = default;
    ~OffscreenRenderer() override = default;

    bool configure(const PresenterConfig& config) override;
    PresentResult present(const FrameDescriptor& frame) override;
    void flush() override;
    // 轮播切换保留末帧：hold=1 时深拷贝当前图像作为定格缓存；hold=0 时释放。
    void setHoldFrame(bool hold) override;
    PresenterCaps caps() const override;

    // 提供（非接口）：最近一次呈现的图像；未呈现或已清空时为空图（第58章 §6.1）。
    // 保留期优先返回定格缓存，避免目标图被重建/覆盖时闪黑。
    const QImage& image() const
    {
        return (holdFrame_ && !holdImage_.isNull()) ? holdImage_ : targetImage_;
    }

private:
    static bool convertI420(const FrameDescriptor& frame, QImage& image);
    static bool convertNv12(const FrameDescriptor& frame, QImage& image);
    // 只缩不放：与解码端口径一致（第58章 V1.2 修订）。
    void fitToTarget(QImage& image) const;

    QImage targetImage_;
    // 轮播切换保留末帧：hold=1 时对 targetImage_ 的深拷贝，供 paintEvent 定格绘制。
    QImage holdImage_;
    int expectedWidth_ = 0;
    int expectedHeight_ = 0;
    bool configured_ = false;
    // 轮播切换保留末帧：为 true 时 flush/configure 都不清空定格画面。
    bool holdFrame_ = false;
};

} // namespace syncplayer::player::render
