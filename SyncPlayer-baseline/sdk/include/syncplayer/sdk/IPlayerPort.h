#pragma once

#include <cstdint>
#include <string>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::sdk {

enum class PlayerPortState {
    Idle,
    Preparing,
    Ready,
    Playing,
    Paused,
    Stopped,
    Error,
};

const char* playerPortStateName(PlayerPortState state) noexcept;

struct PlayerPortStatus {
    PlayerPortState state = PlayerPortState::Idle;
    protocol::PositionUs positionUs = 0;
    // 当前素材总时长（0=未知）：纠偏 seek 目标按此钳位，避免片尾出现不可达目标。
    protocol::PositionUs durationUs = 0;
    // 真实预热条件：首帧可显示、音频可用、时钟质量合格。
    bool firstFrameReady = false;
    bool audioAvailable = false;
    bool clockQualityOk = false;
    // 最近实际呈现帧的 PTS（内容身份）与呈现时刻（本地 steady 微秒，0=未知）。
    protocol::PositionUs lastFramePtsUs = 0;
    protocol::MonoUs lastFramePresentUs = 0;
    std::uint64_t presentedFrames = 0;
    std::uint64_t droppedFrames = 0;
};

class IPlayerPortListener {
public:
    virtual ~IPlayerPortListener() = default;

    virtual void onPlayerStateChanged(PlayerPortState state,
                                      protocol::PositionUs positionUs)
    {
        (void)state;
        (void)positionUs;
    }
    virtual void onPlayerError(const std::string& message) { (void)message; }
};

// 外部播放器的控制端口；Ready 必须由真实播放器状态驱动。
class IPlayerPort {
public:
    virtual ~IPlayerPort() = default;

    virtual void setListener(IPlayerPortListener* listener) = 0;
    virtual bool prepare(const std::string& materialPath,
                         protocol::PositionUs startPositionUs) = 0;
    virtual bool start(protocol::PositionUs positionUs,
                       protocol::MonoUs startAtServerMonoUs) = 0;
    virtual bool pause() = 0;
    virtual bool resume() = 0;
    virtual bool seek(protocol::PositionUs positionUs) = 0;
    // 精确寻址：用于暂停态加入，保证停在目标帧而不是前一关键帧附近的任意帧。
    virtual bool seekExact(protocol::PositionUs positionUs) { return seek(positionUs); }
    // 逐帧步进（仅暂停态）：前进/后退一帧并呈现；后端不支持时返回 false。
    virtual bool stepFrameForward() { return false; }
    virtual bool stepFrameBackward() { return false; }
    // 帧级纠偏：把主时钟平移 deltaUs（正=内容向前追赶，负=内容向后倒退）。
    // 必须用有符号类型：负数按无符号回绕会变成天文数字，主时钟被推到极早位置而卡死。
    virtual bool nudgeClock(std::int64_t deltaUs)
    {
        (void)deltaUs;
        return false;
    }
    virtual bool stop() = 0;
    // 轮播切换保留末帧：true 时停止/打开新素材不再清屏，画面冻结到新素材首帧呈现；
    // false 恢复“停止即清黑待机”。默认空实现，其他端口（如 Android Surface）无需改动。
    virtual void holdLastFrame(bool on) { (void)on; }
    // 预热下一条素材（不打断当前播放）：提前打开、定位并解出首帧，切换时只换输出。
    virtual bool preload(const std::string& materialPath,
                         protocol::PositionUs startPositionUs)
    {
        (void)materialPath;
        (void)startPositionUs;
        return false;
    }
    virtual bool setMuted(bool muted) = 0;
    virtual bool setVolume(std::uint8_t volume) = 0;
    // 本端倍速：只影响本地播放，不参与同步协议；后端不支持时返回 false。
    virtual bool setRate(double rate)
    {
        (void)rate;
        return false;
    }
    virtual PlayerPortStatus status() const = 0;
    // 不早于 positionUs 的最近关键帧位置；后端无关键帧索引时返回 0（未知）。
    virtual protocol::PositionUs nextKeyframeUs(protocol::PositionUs positionUs) const
    {
        (void)positionUs;
        return 0;
    }
};

} // namespace syncplayer::sdk
