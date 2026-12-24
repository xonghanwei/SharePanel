#pragma once

// [SYNCPLAYER v2-gpu] A1：原生 MediaCodec -> Surface 直出播放后端。
// 该后端不经过 QMediaPlayer / QVideoSurface，自己用 NDK MediaExtractor
// 解复用、MediaCodec 硬解，并把解码帧直接 releaseOutputBuffer(render=true)
// 送到 Android SurfaceView 的 Surface。用于绕开 Qt 5.15 Android 后端在
// 4K 帧投递上的瓶颈。
//
// 仅在 Android 平台编译使用；桌面平台保留头文件但实现为空操作。

#include <QObject>

#include <cstdint>
#include <functional>
#include <memory>

#include "syncplayer/sdk/IPlayerPort.h"

namespace syncplayer::player {

struct NativeSurfacePlayerConfig {
    using ClockFn = std::function<protocol::MonoUs()>;

    // 本地 steady 时钟（用于帧节奏/纠偏），主机时钟（用于按主时钟起播）。
    ClockFn localNow;
    ClockFn hostNow;

    // 是否把 SurfaceView 附加到 Activity decor。selftest 也可复用。
    bool attachSurfaceView = true;
    // 等待 SurfaceView 的 Surface 变为 valid 的最长时间。
    int surfaceWaitMs = 3000;
    std::uint32_t prepareTimeoutMs = 30'000;
};

// A1 播放器端口。与 QtMultimediaPlayerPort 并列实现 sdk::IPlayerPort，
// 由 QtMultimediaPlayerPort 在 videoStrategy=NativeSurface 时委托。
class NativeSurfacePlayerPort final : public QObject, public sdk::IPlayerPort {
public:
    explicit NativeSurfacePlayerPort(NativeSurfacePlayerConfig config,
                                     QObject* parent = nullptr);
    ~NativeSurfacePlayerPort() override;

    NativeSurfacePlayerPort(const NativeSurfacePlayerPort&) = delete;
    NativeSurfacePlayerPort& operator=(const NativeSurfacePlayerPort&) = delete;

    void setListener(sdk::IPlayerPortListener* listener) override;
    bool prepare(const std::string& materialPath,
                 protocol::PositionUs startPositionUs) override;
    bool start(protocol::PositionUs positionUs,
               protocol::MonoUs startAtHostMonoUs) override;
    bool pause() override;
    bool resume() override;
    bool seek(protocol::PositionUs positionUs) override;
    bool seekExact(protocol::PositionUs positionUs) override;
    bool nudgeClock(std::int64_t deltaUs) override;
    bool stop() override;
    bool setMuted(bool muted) override;
    bool setVolume(std::uint8_t volume) override;
    sdk::PlayerPortStatus status() const override;

    // 由外壳事件泵驱动：定时起播、纠偏窗口到期、预热超时。
    void tick();

    // 显示区域（Qt 逻辑像素）。未设置时按全屏 16:9 居中、顶部留 48px 状态条。
    void setVideoGeometry(int x, int y, int width, int height);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace syncplayer::player
