#pragma once

#include <cstdint>
#include <set>
#include <vector>

#include "syncplayer/servercatalog/RoomState.h"

namespace syncplayer::servercatalog {

// 单轮屏障：Ready 与 Stopped 共用（v5.6）。
// 期望集合为空时立即满足；重复回复幂等。全部按会话标识记账，无位掩码。
class BarrierTracker {
public:
    void reset(Epoch epoch, PlaybackId playbackId, std::vector<Guid> expectedSessions);
    // 从持久化快照恢复：received 会被裁剪到 expected 内。
    void restore(Epoch epoch,
                 PlaybackId playbackId,
                 std::vector<Guid> expectedSessions,
                 std::vector<Guid> receivedSessions);
    void clear();

    bool active() const noexcept { return active_; }
    Epoch epoch() const noexcept { return epoch_; }
    PlaybackId playbackId() const noexcept { return playbackId_; }
    std::vector<Guid> expectedSessions() const;
    std::vector<Guid> receivedSessions() const;
    std::vector<Guid> missingSessions() const;
    bool satisfied() const noexcept;
    bool isExpected(Guid sessionId) const;

    // 校验 epoch、playbackId 与 Guid 是否属于期望集合。
    RoomStatus acknowledge(Guid sessionId, Epoch epoch, PlaybackId playbackId);

    // 会话加入后修正期望集合，保留已收到的 id。
    void setExpectedSessions(std::vector<Guid> expectedSessions);

    // 真实适配器撤销就绪：只清除已收 id，保留期望。
    void clearReceived(Guid sessionId);

    // 会话离开/踢出：同时清除期望与已收。
    void revoke(Guid sessionId);

private:
    bool active_ = false;
    Epoch epoch_ = 0;
    PlaybackId playbackId_ = 0;
    std::set<Guid> expected_;
    std::set<Guid> received_;
};

} // namespace syncplayer::servercatalog
