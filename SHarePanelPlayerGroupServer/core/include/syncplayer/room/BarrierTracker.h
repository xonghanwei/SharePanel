#pragma once

#include <cstdint>

#include "syncplayer/room/RoomState.h"

namespace syncplayer::room {

// 单轮屏障：Ready 与 Stopped 共用。
// 期望掩码为 0 时立即满足；重复回复幂等。
class BarrierTracker {
public:
    void reset(Epoch epoch, PlaybackId playbackId, std::uint8_t expectedMask);
    // 从持久化快照恢复：receivedMask 会被裁剪到 expectedMask 内。
    void restore(Epoch epoch,
                 PlaybackId playbackId,
                 std::uint8_t expectedMask,
                 std::uint8_t receivedMask);
    void clear();

    bool active() const noexcept { return active_; }
    Epoch epoch() const noexcept { return epoch_; }
    PlaybackId playbackId() const noexcept { return playbackId_; }
    std::uint8_t expectedMask() const noexcept { return expectedMask_; }
    std::uint8_t receivedMask() const noexcept { return receivedMask_; }
    std::uint8_t missingMask() const noexcept
    {
        return static_cast<std::uint8_t>(expectedMask_ &
                                         static_cast<std::uint8_t>(~receivedMask_));
    }
    bool satisfied() const noexcept { return missingMask() == 0; }
    bool isExpected(SessionId sessionId) const noexcept;

    // 校验 epoch、playbackId 与 sessionId 是否属于 expectedMask。
    RoomStatus acknowledge(SessionId sessionId, Epoch epoch, PlaybackId playbackId);

    // 会话加入后修正期望掩码，保留已收位。
    void setExpectedMask(std::uint8_t expectedMask);

    // 真实适配器撤销就绪：只清除已收位，保留期望位。
    void clearReceived(SessionId sessionId);

    // 会话离开/踢出：同时清除期望位与已收位。
    void revoke(SessionId sessionId);

private:
    bool active_ = false;
    Epoch epoch_ = 0;
    PlaybackId playbackId_ = 0;
    std::uint8_t expectedMask_ = 0;
    std::uint8_t receivedMask_ = 0;
};

} // namespace syncplayer::room
