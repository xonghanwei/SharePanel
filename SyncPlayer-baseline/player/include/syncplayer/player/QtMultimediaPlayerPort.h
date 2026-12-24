#pragma once

// [SYNCPLAYER v2-gpu] 修改文件：新增 gpuVideoOutput 配置字段。
// 原始版本见 SyncPlayer-baseline/player/include/syncplayer/player/QtMultimediaPlayerPort.h。

#include <QImage>
#include <QObject>

#include <cstdint>
#include <functional>
#include <memory>

#include "syncplayer/player/IVideoOutput.h"
#include "syncplayer/sdk/IPlayerPort.h"

class QWidget;

namespace syncplayer::player {

struct QtMultimediaPlayerConfig {
    std::uint32_t prepareTimeoutMs = 30'000;
    std::uint32_t prerollUs = 150'000;
    std::uint32_t stopTimeoutMs = 1'000;
    // true=使用 QVideoWidget GPU 直绘（不走 FBO 读回），4K 必须开启。
    // false=使用抓帧回调（QImage 路径，便于诊断/截图）。
    bool gpuVideoOutput = true;
    // 渲染策略（对应 ANALYSIS-HARDWARE.md）；Auto 时按 gpuVideoOutput 推导。
    VideoOutputStrategy videoStrategy = VideoOutputStrategy::Auto;
    // 抓帧后端参数（GPU 模式下忽略）。
    int grabMaxWidth = 1280;
    int maxFps = 60;
};

// 基于 Qt Multimedia 的播放后端：Android 上由 Android MediaPlayer 实现，
// 桌面可用于联调。桌面可直接使用 QVideoWidget；Android 的 GLTextureHandle
// 帧由自建 QAbstractVideoSurface 映射为 QImage，经 setFrameCallback 回调。
class QtMultimediaPlayerPort final : public QObject, public sdk::IPlayerPort {
public:
    using ClockFn = std::function<protocol::MonoUs()>;

    QtMultimediaPlayerPort(ClockFn localNow,
                           ClockFn hostNow,
                           QtMultimediaPlayerConfig config = {},
                           QObject* parent = nullptr);
    ~QtMultimediaPlayerPort() override;

    QtMultimediaPlayerPort(const QtMultimediaPlayerPort&) = delete;
    QtMultimediaPlayerPort& operator=(const QtMultimediaPlayerPort&) = delete;

    void setListener(sdk::IPlayerPortListener* listener) override;
    bool prepare(const std::string& materialPath,
                 protocol::PositionUs startPositionUs) override;
    bool start(protocol::PositionUs positionUs,
               protocol::MonoUs startAtHostMonoUs) override;
    bool pause() override;
    bool resume() override;
    bool seek(protocol::PositionUs positionUs) override;
    bool seekExact(protocol::PositionUs positionUs) override;
    // 平滑纠偏：短时播放速率微调，避免打断 4K 解码管线。
    bool nudgeClock(std::int64_t deltaUs) override;
    bool stop() override;
    bool setMuted(bool muted) override;
    bool setVolume(std::uint8_t volume) override;
    sdk::PlayerPortStatus status() const override;

    // 视频输出控件；由端口持有，外壳只负责 reparent/显示，不负责销毁。
    QWidget* videoWidget() const;

    // 可选：把解码帧回调给 QImage 渲染路径（桌面联调）。
    void setFrameCallback(std::function<void(const QImage&)> callback);

    // 由外壳事件泵驱动：预热超时、定时起播、停止超时。
    void tick();

    // A1：把视频显示区域（Qt 逻辑像素）传给原生 SurfaceView。
    void setVideoGeometry(int x, int y, int width, int height);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace syncplayer::player
