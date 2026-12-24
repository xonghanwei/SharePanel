#pragma once

#include <cstdint>
#include <string>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::player {

// 后端播放器的真实状态。适配层不假设后端是 SuperPlayer/FFmpeg；
// 具体后端负责把解码/音频/时钟状态映射到这里。
enum class EngineState {
    Idle,
    Preparing,
    Ready,
    Playing,
    Paused,
    Stopped,
    Error,
};

const char* engineStateName(EngineState state) noexcept;

struct EngineStatus {
    EngineState state = EngineState::Idle;
    protocol::PositionUs positionUs = 0;
    protocol::PositionUs durationUs = 0;
    // 当前素材已呈现过至少一帧可显示画面。
    bool firstFrameReady = false;
    // 素材是否含音频轨；false 时允许使用视频/墙钟作为主时钟。
    bool hasAudioTrack = false;
    // 音频输出设备是否已成功打开。
    bool audioOutputOpen = false;
    // 主时钟是否健康：音频时钟推进，或无音频时视频位置持续推进。
    bool clockQualityOk = false;
    // 最近实际呈现帧的 PTS（微秒，内容身份）与呈现时刻（本地 steady 微秒，0=未知）。
    protocol::PositionUs lastFramePtsUs = 0;
    protocol::MonoUs lastFramePresentUs = 0;
    std::uint64_t presentedFrames = 0;
    std::uint64_t droppedFrames = 0;
};

class IPlayerEngineListener {
public:
    virtual ~IPlayerEngineListener() = default;

    // 必须在适配层所在事件线程回调；状态只在实际跃迁时通知。
    virtual void onEngineStateChanged(EngineState state,
                                      protocol::PositionUs positionUs)
    {
        (void)state;
        (void)positionUs;
    }

    // 当前素材第一次出现有效画面。
    virtual void onEngineFirstFrame() {}

    virtual void onEngineError(const std::string& message) { (void)message; }
};

// 后端播放器最小控制面。所有方法/回调要求在同一个事件线程串行调用。
// open 是异步的：返回 true 只表示已受理，随后通过状态回调进入 Preparing/Ready。
class IPlayerEngine {
public:
    virtual ~IPlayerEngine() = default;

    virtual void setListener(IPlayerEngineListener* listener) = 0;
    virtual bool open(const std::string& materialPath,
                      protocol::PositionUs startPositionUs) = 0;
    virtual bool play() = 0;
    // 定点起播：positionUs 是“此刻主时钟应处的内容位置”。起播晚于计划时由调用方前推。
    virtual bool playAt(protocol::PositionUs positionUs)
    {
        (void)positionUs;
        return play();
    }
    virtual bool pause() = 0;
    virtual bool seek(protocol::PositionUs positionUs) = 0;
    // 精确寻址：定位后丢弃目标点之前的帧，首个呈现帧即目标帧。
    virtual bool seekExact(protocol::PositionUs positionUs) { return seek(positionUs); }
    // 逐帧步进（仅暂停态）：前进/后退一帧并呈现；后端不支持时返回 false。
    virtual bool stepFrameForward() { return false; }
    virtual bool stepFrameBackward() { return false; }
    // 帧级纠偏：平移主时钟（正=内容向前追赶，负=内容向后倒退），不重新定位。
    virtual bool nudgeClock(std::int64_t deltaUs)
    {
        (void)deltaUs;
        return false;
    }
    // stop 必须在实际停止后回调 onEngineStateChanged(Stopped, ...)。
    virtual bool stop() = 0;
    // 预热下一条素材（不打断当前播放）：提前打开解码器并解出首帧，
    // 切换时只做输出切换。startPositionUs 为该素材的起播位置。
    virtual bool preload(const std::string& materialPath,
                         protocol::PositionUs startPositionUs)
    {
        (void)materialPath;
        (void)startPositionUs;
        return false;
    }
    // 清屏：停止/播放结束后丢弃当前画面，UI 进入黑色待机。
    virtual void clearFrame() {}
    // 轮播切换保留末帧：true 时停止/打开新素材不清屏，冻结到新素材首帧呈现。
    virtual void holdLastFrame(bool on) { (void)on; }
    virtual bool setMuted(bool muted) = 0;
    virtual bool setVolume(std::uint8_t volume) = 0;
    // 本端倍速：只影响本地播放，不参与同步协议；后端不支持时返回 false。
    virtual bool setRate(double rate)
    {
        (void)rate;
        return false;
    }
    virtual EngineStatus status() const = 0;
    // 不早于 positionUs 的最近关键帧位置；后端无索引时返回 0 表示未知。
    virtual protocol::PositionUs nextKeyframeUs(protocol::PositionUs positionUs) const
    {
        (void)positionUs;
        return 0;
    }
};

} // namespace syncplayer::player
