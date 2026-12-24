#include "syncplayer/room/BarrierTracker.h"

namespace syncplayer::room {
namespace {

std::uint8_t sessionBit(SessionId sessionId)
{
    return static_cast<std::uint8_t>(1u << sessionId);
}

} // namespace

void BarrierTracker::reset(Epoch epoch, PlaybackId playbackId, std::uint8_t expectedMask)
{
    active_ = true;
    epoch_ = epoch;
    playbackId_ = playbackId;
    expectedMask_ = expectedMask;
    receivedMask_ = 0;
}

void BarrierTracker::restore(Epoch epoch,
                             PlaybackId playbackId,
                             std::uint8_t expectedMask,
                             std::uint8_t receivedMask)
{
    active_ = true;
    epoch_ = epoch;
    playbackId_ = playbackId;
    expectedMask_ = expectedMask;
    receivedMask_ = static_cast<std::uint8_t>(receivedMask & expectedMask);
}

void BarrierTracker::clear()
{
    active_ = false;
    epoch_ = 0;
    playbackId_ = 0;
    expectedMask_ = 0;
    receivedMask_ = 0;
}

bool BarrierTracker::isExpected(SessionId sessionId) const noexcept
{
    if (sessionId > protocol::kMaxReplicaSessionId) {
        return false;
    }
    return (expectedMask_ & sessionBit(sessionId)) != 0;
}

RoomStatus BarrierTracker::acknowledge(SessionId sessionId, Epoch epoch, PlaybackId playbackId)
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
    if (sessionId > protocol::kMaxReplicaSessionId) {
        return {RoomError::SessionInvalid, "sessionId 必须在 0..7"};
    }
    if (!isExpected(sessionId)) {
        return {RoomError::SessionNotExpected, "会话不在 expectedMask 中"};
    }
    receivedMask_ = static_cast<std::uint8_t>(receivedMask_ | sessionBit(sessionId));
    return {};
}

void BarrierTracker::setExpectedMask(std::uint8_t expectedMask)
{
    expectedMask_ = expectedMask;
    receivedMask_ = static_cast<std::uint8_t>(receivedMask_ & expectedMask_);
}

void BarrierTracker::clearReceived(SessionId sessionId)
{
    if (sessionId > protocol::kMaxReplicaSessionId) {
        return;
    }
    const std::uint8_t bit = sessionBit(sessionId);
    receivedMask_ = static_cast<std::uint8_t>(receivedMask_ & static_cast<std::uint8_t>(~bit));
}

void BarrierTracker::revoke(SessionId sessionId)
{
    if (sessionId > protocol::kMaxReplicaSessionId) {
        return;
    }
    const std::uint8_t bit = sessionBit(sessionId);
    expectedMask_ = static_cast<std::uint8_t>(expectedMask_ & static_cast<std::uint8_t>(~bit));
    receivedMask_ = static_cast<std::uint8_t>(receivedMask_ & static_cast<std::uint8_t>(~bit));
}

} // namespace syncplayer::room
