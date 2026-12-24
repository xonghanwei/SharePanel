#pragma once

#include <QJsonObject>

#include <cstdint>
#include <string>

#include "SharePanel/Core/Types.h"

namespace spgs::player {

// Playback state shared by the SharePanel AV server bridge and frame source.
struct PlayerPlaybackState {
    std::uint32_t groupId = 0;
    std::string primaryGuid;
    std::uint64_t epoch = 0;
    std::uint64_t playbackId = 0;
    std::uint64_t controlRev = 0;
    std::uint64_t hostSeq = 0;
    std::int64_t startAtHostMonoUs = 0;
    std::int64_t localStartAtMonoUs = 0;
    std::int64_t positionUs = 0;
    std::string cardId;
    std::string action;
    QJsonObject params;
    int avUnitId = 0;
    int avEvent = 0;
    int avValue = 0;
    int avAction = 0;
    std::string avApiName;
    bool prepared = false;
    bool playing = false;
    std::uint64_t appliedEvents = 0;
    std::uint64_t rejectedEvents = 0;
    std::string lastError;
    bool waitingNewPrimary = false;
    std::string primaryOfflineReason;
};

// Minimal endpoint contract expected by PlaybackFrameSource::reportFrame.
class PlayerEndpoint {
public:
    virtual ~PlayerEndpoint() = default;
    virtual bool ready() const = 0;
    virtual bool primary() const = 0;
    virtual const std::string& guid() const = 0;
    virtual std::uint32_t groupId() const = 0;
    virtual bool sendPayload(const sc::Bytes& wire, std::string* error) = 0;
};

} // namespace spgs::player
