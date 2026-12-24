#include "syncplayer/servercatalog/BarrierTracker.h"

#include <algorithm>
#include <iterator>

namespace syncplayer::servercatalog {
namespace {

std::vector<Guid> toVector(const std::set<Guid>& values)
{
    return std::vector<Guid>(values.begin(), values.end());
}

void eraseSession(std::set<Guid>& values, Guid sessionId)
{
    values.erase(sessionId);
}

bool validSession(Guid sessionId) noexcept
{
    return !protocol::isNullGuid(sessionId);
}

} // namespace

void BarrierTracker::reset(Epoch epoch, PlaybackId playbackId,
                           std::vector<Guid> expectedSessions)
{
    active_ = true;
    epoch_ = epoch;
    playbackId_ = playbackId;
    expected_.clear();
    for (const Guid sessionId : expectedSessions) {
        if (validSession(sessionId)) {
            expected_.insert(sessionId);
        }
    }
    received_.clear();
}

void BarrierTracker::restore(Epoch epoch,
                             PlaybackId playbackId,
                             std::vector<Guid> expectedSessions,
                             std::vector<Guid> receivedSessions)
{
    reset(epoch, playbackId, std::move(expectedSessions));
    for (const Guid sessionId : receivedSessions) {
        if (expected_.find(sessionId) != expected_.end()) {
            received_.insert(sessionId);
        }
    }
}

void BarrierTracker::clear()
{
    active_ = false;
    epoch_ = 0;
    playbackId_ = 0;
    expected_.clear();
    received_.clear();
}

std::vector<Guid> BarrierTracker::expectedSessions() const
{
    return toVector(expected_);
}

std::vector<Guid> BarrierTracker::receivedSessions() const
{
    return toVector(received_);
}

std::vector<Guid> BarrierTracker::missingSessions() const
{
    std::vector<Guid> missing;
    std::set_difference(expected_.begin(), expected_.end(),
                        received_.begin(), received_.end(),
                        std::back_inserter(missing));
    return missing;
}

bool BarrierTracker::satisfied() const noexcept
{
    return received_ == expected_;
}

bool BarrierTracker::isExpected(Guid sessionId) const
{
    return expected_.find(sessionId) != expected_.end();
}

RoomStatus BarrierTracker::acknowledge(Guid sessionId, Epoch epoch,
                                       PlaybackId playbackId)
{
    if (!active_) {
        return {RoomError::InvalidPhase, "屏障未激活"};
    }
    if (epoch != epoch_) {
        return {RoomError::StaleEpoch, "屏障 epoch 不匹配"};
    }
    if (playbackId != playbackId_) {
        return {RoomError::StalePlayback, "屏障 playbackId 不匹配"};
    }
    if (!validSession(sessionId)) {
        return {RoomError::SessionInvalid, "sessionId 必须在 1..254"};
    }
    if (!isExpected(sessionId)) {
        return {RoomError::SessionNotExpected, "会话不在期望成员中"};
    }
    received_.insert(sessionId);
    return {};
}

void BarrierTracker::setExpectedSessions(std::vector<Guid> expectedSessions)
{
    expected_.clear();
    for (const Guid sessionId : expectedSessions) {
        if (validSession(sessionId)) {
            expected_.insert(sessionId);
        }
    }
    for (auto it = received_.begin(); it != received_.end();) {
        if (expected_.find(*it) == expected_.end()) {
            it = received_.erase(it);
        } else {
            ++it;
        }
    }
}

void BarrierTracker::clearReceived(Guid sessionId)
{
    eraseSession(received_, sessionId);
}

void BarrierTracker::revoke(Guid sessionId)
{
    eraseSession(expected_, sessionId);
    eraseSession(received_, sessionId);
}

} // namespace syncplayer::servercatalog
