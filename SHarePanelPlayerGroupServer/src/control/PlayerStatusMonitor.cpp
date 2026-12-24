#include "control/PlayerStatusMonitor.h"

#include <algorithm>

namespace spgs::control {

PlayerStatusMonitor::PlayerStatusMonitor(PlayerStatusMonitorOptions options)
    : options_(std::move(options))
    , activePrimaryGuid_(options_.configuredPrimaryGuid)
{
}

PlayerStatusReportResult PlayerStatusMonitor::onReport(
    std::uint64_t clientId,
    const PlayerStatusSnapshot& snapshot,
    std::int64_t nowUs)
{
    PlayerStatusReportResult result;
    const auto reject = [&](const std::string& error = {}) {
        result.respJson = encodeStatusResp(false, nowUs, activePrimaryGuid_,
                                           primaryOnline_, waitingNewPrimary_,
                                           error);
        return result;
    };
    if (snapshot.guid.empty()) {
        return reject();
    }
    if (snapshot.groupId != 0 && snapshot.groupId != options_.groupId) {
        return reject();
    }

    auto existingClient = guidByClientId_.find(clientId);
    if (existingClient != guidByClientId_.end() &&
        existingClient->second != snapshot.guid) {
        members_.erase(existingClient->second);
        clientIds_.erase(existingClient->second);
    }
    // Enforce the configured cap on distinct independent replica endpoints.
    // Re-reporting from an already admitted GUID (including a reconnect with a
    // new clientId) does not consume an additional slot.
    if (!snapshot.primary && clientIds_.find(snapshot.guid) == clientIds_.end() &&
        replicaCount() >= options_.maxReplicas) {
        return reject("replica limit reached (max=" +
                      std::to_string(options_.maxReplicas) + ")");
    }

    PlayerStatusSnapshot stored = snapshot;
    stored.groupId = options_.groupId;
    stored.roomId = options_.roomId;
    stored.lastSeenUs = nowUs;
    members_[stored.guid] = stored;
    clientIds_[stored.guid] = clientId;
    guidByClientId_[clientId] = stored.guid;
    activeAlarms_.erase("REPLICA_OFFLINE:" + stored.guid);

    if (stored.primary) {
        primarySeen_ = true;
        const bool wasWaiting = waitingNewPrimary_;
        activePrimaryGuid_ = stored.guid;
        primaryOnline_ = true;
        waitingNewPrimary_ = false;
        activeAlarms_.erase("PRIMARY_OFFLINE");
        if (wasWaiting) {
            // A new primary has taken over; RoomManager propagates the online
            // notice to all replicas through its status event handler.
            PlayerStatusEvent event;
            event.type = PlayerStatusEvent::Type::PrimaryOnline;
            event.sinceUs = nowUs;
            event.noticeJson = encodePrimaryOnline(options_.groupId,
                                                   options_.roomId,
                                                   stored.guid, nowUs);
            result.events.push_back(event);
        }
    }
    result.respJson = encodeStatusResp(true, nowUs, activePrimaryGuid_,
                                       primaryOnline_, waitingNewPrimary_);
    return result;
}

std::vector<PlayerStatusEvent> PlayerStatusMonitor::tick(std::int64_t nowUs)
{
    std::vector<PlayerStatusEvent> events;
    std::vector<std::string> expired;
    for (const auto& entry : members_) {
        if (nowUs - entry.second.lastSeenUs > options_.statusTimeoutUs) {
            expired.push_back(entry.first);
        }
    }
    if (expired.empty()) {
        return events;
    }
    for (const std::string& guid : expired) {
        const auto member = members_.find(guid);
        if (member == members_.end()) {
            continue;
        }
        const auto client = clientIds_.find(guid);
        if (client != clientIds_.end()) {
            guidByClientId_.erase(client->second);
            clientIds_.erase(client);
        }
        members_.erase(member);

        if (primaryOnline_ && guid == activePrimaryGuid_) {
            primaryOnline_ = false;
            waitingNewPrimary_ = true;
            offlineSinceUs_ = nowUs;
            PlayerStatusEvent event;
            event.type = PlayerStatusEvent::Type::PrimaryOffline;
            event.sinceUs = nowUs;
            event.alarm.code = "PRIMARY_OFFLINE";
            event.alarm.severity = "critical";
            event.alarm.guid = guid;
            event.alarm.sinceUs = nowUs;
            event.alarm.message = kPrimaryOfflineMessage;
            event.noticeJson = encodePrimaryOffline(options_.groupId,
                                                    options_.roomId,
                                                    guid, nowUs,
                                                    "status report timeout");
            activeAlarms_[event.alarm.code] = event.alarm;
            events.push_back(event);
        } else {
            PlayerStatusEvent event;
            event.type = PlayerStatusEvent::Type::ReplicaOffline;
            event.sinceUs = nowUs;
            event.alarm.code = "REPLICA_OFFLINE";
            event.alarm.severity = "warning";
            event.alarm.guid = guid;
            event.alarm.sinceUs = nowUs;
            event.alarm.message = "player status report timeout";
            activeAlarms_[event.alarm.code + ":" + guid] = event.alarm;
            events.push_back(event);
        }
    }
    return events;
}

PlayerStatusView PlayerStatusMonitor::view(std::size_t memberCount,
                                           bool uplinkConnected) const
{
    PlayerStatusView out;
    out.groupId = options_.groupId;
    out.roomId = options_.roomId;
    out.primaryGuid = activePrimaryGuid_;
    out.primaryOnline = primaryOnline_;
    out.waitingNewPrimary = waitingNewPrimary_;
    out.memberCount = memberCount;
    out.replicaCount = replicaCount();
    out.maxReplicas = options_.maxReplicas;
    out.uplinkConnected = uplinkConnected;
    for (const auto& entry : members_) {
        out.members.push_back(entry.second);
    }
    for (const auto& entry : activeAlarms_) {
        out.alarms.push_back(entry.second);
    }
    return out;
}

std::size_t PlayerStatusMonitor::replicaCount() const
{
    std::size_t count = 0;
    for (const auto& entry : members_) {
        if (!entry.second.primary) {
            ++count;
        }
    }
    return count;
}

std::vector<std::string> PlayerStatusMonitor::onlineGuids() const
{
    std::vector<std::string> guids;
    guids.reserve(clientIds_.size());
    for (const auto& entry : clientIds_) {
        guids.push_back(entry.first);
    }
    return guids;
}

std::uint64_t PlayerStatusMonitor::clientIdForGuid(const std::string& guid) const
{
    const auto it = clientIds_.find(guid);
    return it == clientIds_.end() ? 0 : it->second;
}

std::string PlayerStatusMonitor::guidForClientId(std::uint64_t clientId) const
{
    const auto it = guidByClientId_.find(clientId);
    return it == guidByClientId_.end() ? std::string{} : it->second;
}

void PlayerStatusMonitor::removeClient(std::uint64_t clientId)
{
    const auto it = guidByClientId_.find(clientId);
    if (it == guidByClientId_.end()) {
        return;
    }
    const std::string guid = it->second;
    guidByClientId_.erase(it);
    clientIds_.erase(guid);
    members_.erase(guid);
}

} // namespace spgs::control
