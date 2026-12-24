#pragma once

#include <cstdint>
#include <functional>
#include <memory>

#include <syncplayer/sdk/IPlayerPort.h>

namespace syncplayer {
namespace player {

struct FfmpegSoftPlayerConfig {
    using ClockFn = std::function<std::int64_t()>;

    ClockFn localNow;
    ClockFn hostNow;
    bool attachSurfaceView = true;
    int renderWidth = 1280;
    int renderHeight = 720;
};

class FfmpegSoftPlayerPort final : public sdk::IPlayerPort {
public:
    explicit FfmpegSoftPlayerPort(FfmpegSoftPlayerConfig config);
    ~FfmpegSoftPlayerPort() override;

    void setListener(sdk::IPlayerPortListener* listener) override;
    bool prepare(const std::string& materialPath,
                 protocol::PositionUs startPositionUs) override;
    bool start(protocol::PositionUs positionUs,
               protocol::MonoUs startAtServerMonoUs) override;
    bool pause() override;
    bool resume() override;
    bool seek(protocol::PositionUs positionUs) override;
    bool seekExact(protocol::PositionUs positionUs) override;
    bool nudgeClock(std::int64_t deltaUs) override;
    bool stop() override;
    bool setMuted(bool muted) override;
    bool setVolume(std::uint8_t volume) override;
    sdk::PlayerPortStatus status() const override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace player
} // namespace syncplayer
