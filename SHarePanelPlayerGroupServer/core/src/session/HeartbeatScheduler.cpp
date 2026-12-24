#include "syncplayer/session/HeartbeatScheduler.h"

#include <algorithm>

namespace syncplayer::session {
namespace {

using protocol::SessionId;

std::uint8_t bitFor(SessionId sessionId) noexcept
{
    return static_cast<std::uint8_t>(1u << sessionId);
}

} // namespace

HeartbeatScheduler::HeartbeatScheduler(IHeartbeatSink& sink, HeartbeatConfig config)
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
    missed_.fill(0);
}

void HeartbeatScheduler::tick(protocol::MonoUs nowMonoUs)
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

void HeartbeatScheduler::startRound(protocol::MonoUs nowMonoUs)
{
    const std::uint8_t activeMask = sink_.activeReplicaMask();

    std::uint8_t queryMask = 0;
    if (firstRound_) {
        firstRound_ = false;
    } else {
        queryMask = pendingQueryMask_;
        // 上一轮之后新上线的分播也必须被查询。
        queryMask = static_cast<std::uint8_t>(queryMask | (activeMask & ~knownMask_));
    }

    const std::uint8_t expected = queryMask == 0
        ? activeMask
        : static_cast<std::uint8_t>(queryMask & activeMask);
    pendingQueryMask_ = 0;

    if (expected == 0) {
        knownMask_ = 0;
        active_ = false;
        nextRoundAtMonoUs_ = nowMonoUs + config_.roundIntervalUs;
        return;
    }

    ++roundId_;
    if (roundId_ == 0) {
        ++roundId_;
    }

    expectedMask_ = expected;
    receivedMask_ = 0;
    xorState_ = static_cast<std::uint8_t>(1u ^ expectedMask_);
    knownMask_ = static_cast<std::uint8_t>(knownMask_ | activeMask);
    active_ = true;
    roundStartedAtMonoUs_ = nowMonoUs;
    roundDeadlineMonoUs_ = nowMonoUs + config_.responseWindowUs;

    sink_.onHeartbeatQuery(roundId_, queryMask);
}

void HeartbeatScheduler::finishRound(protocol::MonoUs nowMonoUs)
{
    const std::uint8_t expected = expectedMask_;
    const std::uint8_t missing = static_cast<std::uint8_t>(expected & ~receivedMask_);

    std::uint8_t evictMask = 0;
    for (SessionId sessionId = 0; sessionId <= protocol::kMaxReplicaSessionId; ++sessionId) {
        const std::uint8_t bit = bitFor(sessionId);
        if ((expected & bit) == 0) {
            continue;
        }
        if ((receivedMask_ & bit) != 0) {
            missed_[sessionId] = 0;
            continue;
        }
        if (missed_[sessionId] < config_.maxMissedRounds) {
            ++missed_[sessionId];
        }
        if (missed_[sessionId] >= config_.maxMissedRounds) {
            evictMask = static_cast<std::uint8_t>(evictMask | bit);
        }
    }

    pendingQueryMask_ = missing;
    active_ = false;
    sink_.onHeartbeatRoundFinished(roundId_, expected, receivedMask_, missing);

    for (SessionId sessionId = 0; sessionId <= protocol::kMaxReplicaSessionId; ++sessionId) {
        const std::uint8_t bit = bitFor(sessionId);
        if ((evictMask & bit) == 0) {
            continue;
        }
        missed_[sessionId] = 0;
        pendingQueryMask_ = static_cast<std::uint8_t>(pendingQueryMask_ & ~bit);
        knownMask_ = static_cast<std::uint8_t>(knownMask_ & ~bit);
        expectedMask_ = static_cast<std::uint8_t>(expectedMask_ & ~bit);
        receivedMask_ = static_cast<std::uint8_t>(receivedMask_ & ~bit);
        sink_.evictReplica(sessionId);
    }

    // 缺口重询在窗口结束后立即开始，默认节奏为每 30 秒一轮。
    nextRoundAtMonoUs_ = nowMonoUs;
    (void)roundStartedAtMonoUs_;
}

bool HeartbeatScheduler::onReply(const protocol::HeartbeatReply& reply)
{
    if (!active_ || reply.roundId != roundId_) {
        return false;
    }
    const std::uint8_t expected = static_cast<std::uint8_t>(reply.replyMask & expectedMask_);
    const std::uint8_t fresh = static_cast<std::uint8_t>(expected & ~receivedMask_);
    if (fresh == 0) {
        return false;
    }
    receivedMask_ = static_cast<std::uint8_t>(receivedMask_ | fresh);
    xorState_ = static_cast<std::uint8_t>(xorState_ ^ fresh);
    return true;
}

void HeartbeatScheduler::onSessionOnline(SessionId sessionId)
{
    if (sessionId > protocol::kMaxReplicaSessionId) {
        return;
    }
    const std::uint8_t bit = bitFor(sessionId);
    knownMask_ = static_cast<std::uint8_t>(knownMask_ & ~bit);
    pendingQueryMask_ = static_cast<std::uint8_t>(pendingQueryMask_ | bit);
}

void HeartbeatScheduler::onSessionRemoved(SessionId sessionId)
{
    if (sessionId > protocol::kMaxReplicaSessionId) {
        return;
    }
    const std::uint8_t bit = bitFor(sessionId);
    missed_[sessionId] = 0;
    expectedMask_ = static_cast<std::uint8_t>(expectedMask_ & ~bit);
    receivedMask_ = static_cast<std::uint8_t>(receivedMask_ & ~bit);
    pendingQueryMask_ = static_cast<std::uint8_t>(pendingQueryMask_ & ~bit);
    knownMask_ = static_cast<std::uint8_t>(knownMask_ & ~bit);
    xorState_ = static_cast<std::uint8_t>(1u ^ expectedMask_ ^ receivedMask_);
}

void HeartbeatScheduler::reset()
{
    active_ = false;
    firstRound_ = true;
    roundId_ = 0;
    expectedMask_ = 0;
    receivedMask_ = 0;
    xorState_ = 1;
    pendingQueryMask_ = 0;
    knownMask_ = 0;
    roundStartedAtMonoUs_ = 0;
    roundDeadlineMonoUs_ = 0;
    nextRoundAtMonoUs_ = 0;
    missed_.fill(0);
}

int HeartbeatScheduler::missedRounds(SessionId sessionId) const noexcept
{
    if (sessionId > protocol::kMaxReplicaSessionId) {
        return 0;
    }
    return missed_[sessionId];
}

} // namespace syncplayer::session
