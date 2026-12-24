#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "SharePanel/Core/Types.h"
#include "control/PlayerCommandCodec.h"
#include "syncplayer/room/RoomPlaybackService.h"

namespace spgs::control {

struct ArbitrationResult {
    bool ok = false;
    std::string error;
    PlayerCommandEvent event;
    sc::Bytes eventWire; // BusinessPayload(PayloadEncoding::Json) ready for broadcast()
};

// Arbitrates LightShowServer card commands through the SyncPlayer room state
// machine (one Host + N Replicas) before producing a synchronized JSON event.
class CommandArbiter final {
public:
    CommandArbiter(syncplayer::room::RoomPlaybackService& rooms,
                   std::uint32_t groupId,
                   std::uint32_t roomId = 1,
                   DeviceAddressResolver addressResolver = {});

    ArbitrationResult arbitrate(const PlayerCommand& command);

    // Aggregates player acks into the group-level ack returned to LightShowServer.
    static GroupCommandAck aggregateAcks(std::uint64_t seq,
                                         std::uint32_t groupId,
                                         const std::string& cardId,
                                         const std::vector<PlayerCommandAck>& replies,
                                         std::size_t expectedPlayers);

    std::uint64_t controlRev() const noexcept { return controlRev_; }
    std::uint64_t hostSeq() const noexcept { return hostSeq_; }

private:
    syncplayer::room::RoomPlaybackService& rooms_;
    std::uint32_t groupId_ = 0;
    std::uint32_t roomId_ = 1;
    DeviceAddressResolver addressResolver_;
    std::uint64_t playbackId_ = 1;
    std::uint64_t controlRev_ = 0;
    std::uint64_t hostSeq_ = 0;
};

// Collects per-player acknowledgements for one in-flight command until either
// all expected players have replied or a player reported failure.
class CommandAckCollector final {
public:
    struct Outcome {
        bool complete = false;
        GroupCommandAck ack;
    };

    // Returns complete=true exactly once per seq when the group ack is ready.
    Outcome record(const PlayerCommandAck& ack,
                   std::size_t expectedPlayers,
                   std::uint32_t groupId);

    void remove(std::uint64_t seq);

private:
    struct Pending {
        std::string cardId;
        std::vector<PlayerCommandAck> replies;
        std::set<std::string> seenGuids;
    };
    std::map<std::uint64_t, Pending> pending_;
};

} // namespace spgs::control
