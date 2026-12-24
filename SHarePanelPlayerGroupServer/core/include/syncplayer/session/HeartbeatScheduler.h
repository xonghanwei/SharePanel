#pragma once

#include <array>
#include <cstdint>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::session {

struct HeartbeatConfig {
    protocol::MonoUs roundIntervalUs = 30'000'000;
    protocol::MonoUs responseWindowUs = 30'000'000;
    int maxMissedRounds = 3;
};

class IHeartbeatSink {
public:
    virtual ~IHeartbeatSink() = default;

    virtual std::uint8_t activeReplicaMask() const = 0;
    virtual void onHeartbeatQuery(std::uint32_t roundId, std::uint8_t queryMask) = 0;
    // 连续缺失达到阈值；实现方必须原子更新房间掩码并关闭连接。
    virtual void evictReplica(protocol::SessionId sessionId) = 0;
    virtual void onHeartbeatRoundFinished(std::uint32_t roundId,
                                          std::uint8_t expectedMask,
                                          std::uint8_t receivedMask,
                                          std::uint8_t missingMask)
    {
        (void)roundId;
        (void)expectedMask;
        (void)receivedMask;
        (void)missingMask;
    }
};

// 单房间 XOR 心跳轮次。所有方法要求在房间执行线程串行调用。
class HeartbeatScheduler {
public:
    explicit HeartbeatScheduler(IHeartbeatSink& sink, HeartbeatConfig config = {});

    // 推进时钟：到达响应窗口时结算上一轮，必要时立即开启下一轮。
    void tick(protocol::MonoUs nowMonoUs);
    // 只接受当前轮次、带新增位的回复。
    bool onReply(const protocol::HeartbeatReply& reply);
    // 新连接加入或 Resume 成功后调用，确保下一轮查询该分播。
    void onSessionOnline(protocol::SessionId sessionId);
    void onSessionRemoved(protocol::SessionId sessionId);
    void reset();

    bool roundActive() const noexcept { return active_; }
    std::uint32_t roundId() const noexcept { return roundId_; }
    std::uint8_t expectedMask() const noexcept { return expectedMask_; }
    std::uint8_t receivedMask() const noexcept { return receivedMask_; }
    std::uint8_t missingMask() const noexcept
    {
        return static_cast<std::uint8_t>(expectedMask_ & ~receivedMask_);
    }
    bool complete() const noexcept { return xorState_ == 1; }
    int missedRounds(protocol::SessionId sessionId) const noexcept;

    const HeartbeatConfig& config() const noexcept { return config_; }

private:
    void startRound(protocol::MonoUs nowMonoUs);
    void finishRound(protocol::MonoUs nowMonoUs);

    IHeartbeatSink& sink_;
    HeartbeatConfig config_;

    bool active_ = false;
    bool firstRound_ = true;
    std::uint32_t roundId_ = 0;
    std::uint8_t expectedMask_ = 0;
    std::uint8_t receivedMask_ = 0;
    std::uint8_t xorState_ = 1;
    std::uint8_t pendingQueryMask_ = 0;
    std::uint8_t knownMask_ = 0;
    protocol::MonoUs roundStartedAtMonoUs_ = 0;
    protocol::MonoUs roundDeadlineMonoUs_ = 0;
    protocol::MonoUs nextRoundAtMonoUs_ = 0;
    std::array<int, protocol::kMaxReplicaSessionId + 1> missed_{};
};

} // namespace syncplayer::session
