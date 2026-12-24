#pragma once

#include <cstdint>
#include <iterator>
#include <map>
#include <set>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::session {

struct ServerHeartbeatConfig {
    protocol::MonoUs roundIntervalUs = 30'000'000;
    protocol::MonoUs responseWindowUs = 30'000'000;
    int maxMissedRounds = 3;
};

class IServerHeartbeatSink {
public:
    virtual ~IServerHeartbeatSink() = default;

    // v5.6：返回本轮需要查询的在线会话标识；逐连接单播，不再提供位图。
    virtual std::vector<protocol::Guid> activeSessions() const = 0;
    virtual void onHeartbeatQuery(std::uint32_t roundId,
                                  const std::vector<protocol::Guid>& targets) = 0;
    // 连续缺失达到阈值；实现方关闭对应连接并回收会话（只引用）。
    virtual void evictSession(const protocol::Guid& sessionId) = 0;
    virtual void onHeartbeatRoundFinished(std::uint32_t roundId,
                                          const std::vector<protocol::Guid>& expected,
                                          const std::vector<protocol::Guid>& received,
                                          const std::vector<protocol::Guid>& missing)
    {
        (void)roundId;
        (void)expected;
        (void)received;
        (void)missing;
    }
};

// 会话/连接层心跳轮次（v5.6）：按会话标识集合记账，无位掩码；与房间无关。
// 所有方法要求在房间执行线程串行调用。
class ServerHeartbeatScheduler {
public:
    explicit ServerHeartbeatScheduler(IServerHeartbeatSink& sink, ServerHeartbeatConfig config = {});

    // 推进时钟：到达响应窗口时结算上一轮，必要时立即开启下一轮。
    void tick(protocol::MonoUs nowMonoUs);
    // 只接受当前轮次、期望集合内且尚未回复的会话。
    bool onReply(const protocol::Guid& sessionId, const protocol::HeartbeatReply& reply);
    // 新连接加入或 Resume 成功后调用；本轮目标每轮重新从 sink 拉取，这里保留接口。
    void onSessionOnline(const protocol::Guid& sessionId);
    void onSessionRemoved(const protocol::Guid& sessionId);
    void reset();

    bool roundActive() const noexcept { return active_; }
    std::uint32_t roundId() const noexcept { return roundId_; }
    std::vector<protocol::Guid> expectedSessions() const;
    std::vector<protocol::Guid> receivedSessions() const;
    std::vector<protocol::Guid> missingSessions() const;
    bool complete() const noexcept { return received_ == expected_; }
    int missedRounds(const protocol::Guid& sessionId) const noexcept;

    const ServerHeartbeatConfig& config() const noexcept { return config_; }

private:
    void startRound(protocol::MonoUs nowMonoUs);
    void finishRound(protocol::MonoUs nowMonoUs);

    IServerHeartbeatSink& sink_;
    ServerHeartbeatConfig config_;

    bool active_ = false;
    std::uint32_t roundId_ = 0;
    std::set<protocol::Guid> expected_;
    std::set<protocol::Guid> received_;
    std::map<protocol::Guid, int> missed_;
    protocol::MonoUs roundStartedAtMonoUs_ = 0;
    protocol::MonoUs roundDeadlineMonoUs_ = 0;
    protocol::MonoUs nextRoundAtMonoUs_ = 0;
};

} // namespace syncplayer::session
