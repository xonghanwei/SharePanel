#include "syncplayer/session/ServerHeartbeatScheduler.h"

#include <algorithm>

namespace syncplayer::session {
namespace {

using protocol::Guid;

std::vector<Guid> toVector(const std::set<Guid>& values)
{
    return std::vector<Guid>(values.begin(), values.end());
}

} // namespace

ServerHeartbeatScheduler::ServerHeartbeatScheduler(IServerHeartbeatSink& sink,
                                                   ServerHeartbeatConfig config)
    : sink_(sink)
    , config_(config)
{
    if (config_.roundIntervalUs == 0) {
        config_.roundIntervalUs = 1;
    }
    if (config_.responseWindowUs == 0) {
        config_.responseWindowUs = 1;
    }
    if (config_.maxMissedRounds <= 0) {
        config_.maxMissedRounds = 1;
    }
}

void ServerHeartbeatScheduler::tick(protocol::MonoUs nowMonoUs)
{
    if (active_ && nowMonoUs < roundDeadlineMonoUs_) {
        return;
    }
    if (active_) {
        finishRound(nowMonoUs);
    }
    if (!active_ && nowMonoUs >= nextRoundAtMonoUs_) {
        startRound(nowMonoUs);
    }
}

void ServerHeartbeatScheduler::startRound(protocol::MonoUs nowMonoUs)
{
    const std::vector<Guid> targets = sink_.activeSessions();

    if (targets.empty()) {
        expected_.clear();
        received_.clear();
        active_ = false;
        nextRoundAtMonoUs_ = nowMonoUs + config_.roundIntervalUs;
        return;
    }

    ++roundId_;
    if (roundId_ == 0) {
        ++roundId_;
    }

    expected_ = std::set<Guid>(targets.begin(), targets.end());
    received_.clear();
    active_ = true;
    roundStartedAtMonoUs_ = nowMonoUs;
    roundDeadlineMonoUs_ = nowMonoUs + config_.responseWindowUs;

    sink_.onHeartbeatQuery(roundId_, targets);
}

void ServerHeartbeatScheduler::finishRound(protocol::MonoUs nowMonoUs)
{
    std::vector<Guid> evictList;
    for (const Guid& sessionId : expected_) {
        if (received_.find(sessionId) != received_.end()) {
            missed_[sessionId] = 0;
            continue;
        }
        int& miss = missed_[sessionId];
        if (miss < config_.maxMissedRounds) {
            ++miss;
        }
        if (miss >= config_.maxMissedRounds) {
            evictList.push_back(sessionId);
        }
    }

    const std::vector<Guid> expected = toVector(expected_);
    const std::vector<Guid> received = toVector(received_);
    std::vector<Guid> missing;
    std::set_difference(expected_.begin(), expected_.end(),
                        received_.begin(), received_.end(),
                        std::back_inserter(missing));
    active_ = false;
    sink_.onHeartbeatRoundFinished(roundId_, expected, received, missing);

    for (const Guid& sessionId : evictList) {
        missed_.erase(sessionId);
        expected_.erase(sessionId);
        received_.erase(sessionId);
        sink_.evictSession(sessionId);
    }

    // 缺口重询在窗口结束后立即开始，默认节奏为每 30 秒一轮。
    nextRoundAtMonoUs_ = nowMonoUs;
    (void)roundStartedAtMonoUs_;
}

bool ServerHeartbeatScheduler::onReply(const Guid& sessionId, const protocol::HeartbeatReply& reply)
{
    if (!active_ || reply.roundId != roundId_) {
        return false;
    }
    if (expected_.find(sessionId) == expected_.end()) {
        return false;
    }
    return received_.insert(sessionId).second;
}

void ServerHeartbeatScheduler::onSessionOnline(const Guid& sessionId)
{
    // 每轮目标从 sink 实时拉取，这里只清理历史的缺失计数，避免沿用旧状态。
    if (!protocol::isNullGuid(sessionId)) {
        missed_[sessionId] = 0;
    }
}

void ServerHeartbeatScheduler::onSessionRemoved(const Guid& sessionId)
{
    missed_.erase(sessionId);
    expected_.erase(sessionId);
    received_.erase(sessionId);
}

void ServerHeartbeatScheduler::reset()
{
    active_ = false;
    roundId_ = 0;
    expected_.clear();
    received_.clear();
    missed_.clear();
    roundStartedAtMonoUs_ = 0;
    roundDeadlineMonoUs_ = 0;
    nextRoundAtMonoUs_ = 0;
}

int ServerHeartbeatScheduler::missedRounds(const Guid& sessionId) const noexcept
{
    const auto entry = missed_.find(sessionId);
    return entry == missed_.end() ? 0 : entry->second;
}

std::vector<protocol::Guid> ServerHeartbeatScheduler::expectedSessions() const
{
    return toVector(expected_);
}

std::vector<protocol::Guid> ServerHeartbeatScheduler::receivedSessions() const
{
    return toVector(received_);
}

std::vector<protocol::Guid> ServerHeartbeatScheduler::missingSessions() const
{
    std::vector<Guid> missing;
    std::set_difference(expected_.begin(), expected_.end(),
                        received_.begin(), received_.end(),
                        std::back_inserter(missing));
    return missing;
}

} // namespace syncplayer::session
