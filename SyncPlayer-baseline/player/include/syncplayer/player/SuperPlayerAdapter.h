#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "syncplayer/player/PlayerEngine.h"
#include "syncplayer/sdk/IPlayerPort.h"

namespace syncplayer::player {

using AdapterClockFn = std::function<protocol::MonoUs()>;

struct SuperPlayerAdapterConfig {
    // 从 open 到 Ready 的最长等待；超时后进入 Error，不上报 Ready。
    protocol::MonoUs prepareTimeoutUs = 30'000'000;
};

// IPlayerPort 的通用实现：负责预热超时、Ready 门控、Scheduled 延迟起播、
// 状态映射与事件上报。具体播放器由 IPlayerEngine 注入。
class SuperPlayerAdapter final : public sdk::IPlayerPort,
                                 private IPlayerEngineListener {
public:
    // localClock：本地单调微秒；hostClock：主播单调微秒（Host 可直接复用 localClock）。
    // 未提供 hostClock 时退化为 localClock。
    explicit SuperPlayerAdapter(IPlayerEngine& engine,
                                AdapterClockFn localClock = {},
                                AdapterClockFn hostClock = {},
                                SuperPlayerAdapterConfig config = {});
    ~SuperPlayerAdapter() override;

    SuperPlayerAdapter(const SuperPlayerAdapter&) = delete;
    SuperPlayerAdapter& operator=(const SuperPlayerAdapter&) = delete;

    // IPlayerPort
    void setListener(sdk::IPlayerPortListener* listener) override;
    bool prepare(const std::string& materialPath,
                 protocol::PositionUs startPositionUs) override;
    bool start(protocol::PositionUs positionUs,
               protocol::MonoUs startAtServerMonoUs) override;
    bool pause() override;
    bool resume() override;
    bool seek(protocol::PositionUs positionUs) override;
    bool seekExact(protocol::PositionUs positionUs) override;
    bool stepFrameForward() override;
    bool stepFrameBackward() override;
    bool nudgeClock(std::int64_t deltaUs) override;
    bool stop() override;
    void holdLastFrame(bool on) override;
    bool preload(const std::string& materialPath,
                 protocol::PositionUs startPositionUs) override;
    bool setMuted(bool muted) override;
    bool setVolume(std::uint8_t volume) override;
    bool setRate(double rate) override;
    sdk::PlayerPortStatus status() const override;
    protocol::PositionUs nextKeyframeUs(protocol::PositionUs positionUs) const override;

    // 由事件循环周期调用（建议 10–20ms），驱动预热超时与待起播定时器。
    void tick();

    // 轮播切换保留末帧通知：hold 状态变化时回调 UI，用于渲染器固化/重绘末帧快照。
    using HoldFrameHandler = std::function<void(bool)>;
    void setHoldFrameHandler(HoldFrameHandler handler);

    const std::string& lastError() const noexcept { return lastError_; }
    sdk::PlayerPortState state() const noexcept { return state_; }
    bool startPending() const noexcept { return startPending_; }

private:
    // IPlayerEngineListener
    void onEngineStateChanged(EngineState state,
                              protocol::PositionUs positionUs) override;
    void onEngineFirstFrame() override;
    void onEngineError(const std::string& message) override;

    protocol::MonoUs nowLocal() const;
    protocol::MonoUs nowHost() const;
    void notifyState(sdk::PlayerPortState state, protocol::PositionUs positionUs);
    void evaluateReady();
    bool beginStart(protocol::PositionUs targetPositionUs);
    void fail(const std::string& message);
    protocol::PositionUs compensatePosition(protocol::PositionUs positionUs,
                                            protocol::MonoUs elapsedUs) const;

    IPlayerEngine& engine_;
    AdapterClockFn localClock_;
    AdapterClockFn hostClock_;
    SuperPlayerAdapterConfig config_;
    sdk::IPlayerPortListener* listener_ = nullptr;

    std::string lastError_;
    sdk::PlayerPortState state_ = sdk::PlayerPortState::Idle;
    bool prepared_ = false;
    bool started_ = false;
    bool stopping_ = false;
    bool firstFrameReady_ = false;
    bool errorNotified_ = false;
    // 轮播切换期间保留末帧：stop() 不再清屏，交给新素材首帧覆盖。
    bool holdLastFrame_ = false;
    HoldFrameHandler holdFrameHandler_;

    bool prepareDeadlineActive_ = false;
    protocol::MonoUs prepareDeadlineUs_ = 0;

    bool startPending_ = false;
    protocol::MonoUs startAtServerMonoUs_ = 0;
    protocol::PositionUs startPositionUs_ = 0;
    // Scheduled 早于预热完成时暂存起播请求，Ready 后立即执行：
    // 否则 start() 直接返回失败，整轮会停在首帧（表现为只播约 0.2 秒）。
    bool deferredStart_ = false;
    protocol::PositionUs deferredStartPositionUs_ = 0;
    protocol::MonoUs deferredStartAtUs_ = 0;
};

} // namespace syncplayer::player
