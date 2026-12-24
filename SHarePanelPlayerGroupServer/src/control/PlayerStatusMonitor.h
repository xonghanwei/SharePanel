#pragma once

#include <QByteArray>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "control/PlayerStatusModel.h"

namespace spgs::control {

struct PlayerStatusMonitorOptions {
    std::uint32_t groupId = 0;
    std::uint32_t roomId = 1;
    std::uint32_t maxReplicas = 2;
    std::string configuredPrimaryGuid;
    std::int64_t statusTimeoutUs = 6'000'000; // 6s
};

struct PlayerStatusEvent {
    enum class Type {
        PrimaryOffline,
        PrimaryOnline,
        ReplicaOffline,
        ReplicaOnline,
    };

    Type type = Type::ReplicaOffline;
    PlayerAlarm alarm;
    QByteArray noticeJson; // Raw JSON for primary offline/online notices.
    std::int64_t sinceUs = 0;
};

// Per-room player status monitor. Implements the decided primary-offline
// policy: on primary loss, notify every replica in the room and wait for a new
// primary to come online (never promote a replica automatically).
struct PlayerStatusReportResult {
    QByteArray respJson;
    std::vector<PlayerStatusEvent> events;
};

class PlayerStatusMonitor final {
public:
    explicit PlayerStatusMonitor(PlayerStatusMonitorOptions options);

    // Returns player.status.resp JSON and any edge-triggered primary events.
    PlayerStatusReportResult onReport(std::uint64_t clientId,
                                      const PlayerStatusSnapshot& snapshot,
                                      std::int64_t nowUs);

    // Checks for status timeouts and returns edge-triggered events.
    std::vector<PlayerStatusEvent> tick(std::int64_t nowUs);

    PlayerStatusView view(std::size_t memberCount, bool uplinkConnected) const;

    bool waitingNewPrimary() const noexcept { return waitingNewPrimary_; }
    bool primaryOnline() const noexcept { return primaryOnline_; }
    const std::string& activePrimaryGuid() const noexcept
    {
        return activePrimaryGuid_;
    }
    std::uint32_t maxReplicas() const noexcept { return options_.maxReplicas; }
    std::size_t replicaCount() const;
    std::vector<std::string> onlineGuids() const;
    std::uint64_t clientIdForGuid(const std::string& guid) const;
    std::string guidForClientId(std::uint64_t clientId) const;
    void removeClient(std::uint64_t clientId);

private:
    PlayerStatusMonitorOptions options_;
    std::map<std::string, PlayerStatusSnapshot> members_;
    std::map<std::string, std::uint64_t> clientIds_;
    std::map<std::uint64_t, std::string> guidByClientId_;
    std::map<std::string, PlayerAlarm> activeAlarms_;

    std::string activePrimaryGuid_;
    bool primarySeen_ = false;
    bool primaryOnline_ = false;
    bool waitingNewPrimary_ = false;
    std::int64_t offlineSinceUs_ = 0;
};

} // namespace spgs::control
