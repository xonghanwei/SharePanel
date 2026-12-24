#pragma once

#include <QImage>
#include <QSize>

#include <functional>
#include <memory>

#include "syncplayer/player/PlayerEngine.h"
#include "videoframe.h"

class MediaContainer;

namespace syncplayer::player {

// 基于 SuperPlayer MediaContainer 的桌面后端。
// 只在 Windows + Qt5 + FFmpeg 构建中启用（见 player/CMakeLists.txt）。
class SuperPlayerEngine final : public IPlayerEngine {
public:
    SuperPlayerEngine();
    ~SuperPlayerEngine() override;

    SuperPlayerEngine(const SuperPlayerEngine&) = delete;
    SuperPlayerEngine& operator=(const SuperPlayerEngine&) = delete;

    void setListener(IPlayerEngineListener* listener) override;
    bool open(const std::string& materialPath,
              protocol::PositionUs startPositionUs) override;
    bool play() override;
    bool playAt(protocol::PositionUs positionUs) override;
    bool pause() override;
    bool seek(protocol::PositionUs positionUs) override;
    bool seekExact(protocol::PositionUs positionUs) override;
    // 逐帧步进（仅暂停态）：转发底层 MediaContainer，暂停态外返回 false。
    bool stepFrameForward() override;
    bool stepFrameBackward() override;
    bool nudgeClock(std::int64_t deltaUs) override;
    bool stop() override;
    // 预热下一条素材：用空闲解码实例提前打开、定位并解出首帧，切换时只做输出切换。
    bool preload(const std::string& materialPath,
                 protocol::PositionUs startPositionUs) override;
    bool setMuted(bool muted) override;
    bool setVolume(std::uint8_t volume) override;
    bool setRate(double rate) override;
    EngineStatus status() const override;
    protocol::PositionUs nextKeyframeUs(protocol::PositionUs positionUs) const override;

    // 视频帧回调；在播放器事件线程调用，用于 QWidget 绘制。
    // 帧内可能只有 CPU 图像（image）或只有 GPU 直绘数据（yuvFrame），两者至少有一个有效。
    void setFrameCallback(std::function<void(const VideoFrame&)> callback);

    // 显示区尺寸（设备像素）：解码端直接把画面缩放到该框内，避免 UI 线程缩放 4K 大图。
    void setVideoOutputSize(const QSize& size);

    // GPU 直绘开关：NV12 帧交给界面线程上传纹理，省掉解码线程的 CPU YUV→RGB。
    void setGpuOutputEnabled(bool enabled);

    // 最近一帧的源分辨率图像（快照用）；无帧时返回空图。
    QImage sourceFrameImage();

    // 停止后回显素材首帧（画面回到第一帧）。
    void clearFrame();
    // 轮播切换保留末帧：true 时停止/打开新素材不清屏，冻结到新素材首帧呈现。
    void holdLastFrame(bool on) override;

    // 底层 SuperPlayer MediaContainer 实例（供 PlaybackControlBar 直接绑定）。
    MediaContainer* mediaPlayer();

    // 切换预热实例后活动 MediaContainer 变化：UI 需重新绑定控制条信号。
    void setActivePlayerChangedCallback(std::function<void()> callback);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace syncplayer::player
