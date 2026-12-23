#include "SharePanel/Group/GroupSharedState.h"

#include <algorithm>
#include <chrono>

namespace sc {
namespace {

std::uint64_t nowUs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

std::uint64_t sessionConnectionId(const GroupSessionRecord& session) {
    switch (session.transport) {
    case GroupTransport::Udp:
        return session.route.udpClientId;
    case GroupTransport::Tcp:
        return session.route.tcpConnectionId;
    case GroupTransport::Mqtt:
    case GroupTransport::WebSocket:
    case GroupTransport::Unknown:
        break;
    }
    return 0;
}

std::string transportAddress(const GroupRoute& route) {
    switch (route.transport) {
    case GroupTransport::Udp:
        return route.host + ":" + std::to_string(route.port);
    case GroupTransport::Tcp:
        return "tcp:" + std::to_string(route.tcpConnectionId);
    case GroupTransport::Mqtt:
        return "mqtt:" + route.topic;
    case GroupTransport::WebSocket:
        return "ws:" + route.topic;
    case GroupTransport::Unknown:
        break;
    }
    return {};
}

void removeGuid(std::vector<std::string>* members, const std::string& guid) {
    if (!members) {
        return;
    }
    members->erase(std::remove(members->begin(), members->end(), guid),
                   members->end());
}

} // namespace

std::uint64_t GroupSharedState::connectionKey(GroupTransport transport,
                                               std::uint64_t connectionId) {
    if (transport != GroupTransport::Tcp && transport != GroupTransport::Udp) {
        return 0;
    }
    return (static_cast<std::uint64_t>(transport) << 56) |
           (connectionId & 0x00FFFFFFFFFFFFFFull);
}

bool GroupSharedState::upsertSession(const GroupSessionRecord& record,
                                      GroupSessionRecord* replaced) {
    if (replaced) {
        *replaced = GroupSessionRecord{};
    }
    if (record.guid.empty()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    auto existing = sessions_.find(record.guid);
    if (existing != sessions_.end()) {
        if (replaced) {
            *replaced = existing->second;
        }
        const std::uint64_t oldKey = connectionKey(existing->second.transport,
                                                   sessionConnectionId(existing->second));
        if (oldKey != 0) {
            connectionIndex_.erase(oldKey);
        }
        removeGuid(&groupMembers_[existing->second.groupId], record.guid);
    }

    GroupSessionRecord stored = record;
    stored.generation = existing != sessions_.end()
                            ? existing->second.generation + 1
                            : ++generationCounter_;
    stored.connectedAtUs = existing != sessions_.end()
                               ? existing->second.connectedAtUs
                               : (stored.connectedAtUs != 0 ? stored.connectedAtUs : nowUs());
    if (stored.lastSeenUs == 0) {
        stored.lastSeenUs = stored.connectedAtUs;
    }

    sessions_[record.guid] = stored;
    groupMembers_[stored.groupId].push_back(record.guid);

    const std::uint64_t key =
        connectionKey(stored.transport, sessionConnectionId(stored));
    if (key != 0) {
        connectionIndex_[key] = record.guid;
    }
    return true;
}

bool GroupSharedState::removeSession(const std::string& guid,
                                     GroupSessionRecord* removed) {
    if (removed) {
        *removed = GroupSessionRecord{};
    }
    if (guid.empty()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(guid);
    if (it == sessions_.end()) {
        return false;
    }
    const GroupSessionRecord session = it->second;
    sessions_.erase(it);

    const std::uint64_t key =
        connectionKey(session.transport, sessionConnectionId(session));
    if (key != 0) {
        auto indexIt = connectionIndex_.find(key);
        if (indexIt != connectionIndex_.end() && indexIt->second == guid) {
            connectionIndex_.erase(indexIt);
        }
    }
    removeGuid(&groupMembers_[session.groupId], guid);

    if (removed) {
        *removed = session;
    }
    return true;
}

bool GroupSharedState::removeSessionByConnection(GroupTransport transport,
                                                 std::uint64_t connectionId,
                                                 GroupSessionRecord* removed) {
    if (removed) {
        *removed = GroupSessionRecord{};
    }
    const std::uint64_t key = connectionKey(transport, connectionId);
    if (key == 0) {
        return false;
    }

    std::string guid;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = connectionIndex_.find(key);
        if (it == connectionIndex_.end()) {
            return false;
        }
        guid = it->second;
    }
    return removeSession(guid, removed);
}

bool GroupSharedState::findByGuid(const std::string& guid,
                                  GroupSessionRecord* out) const {
    if (guid.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sessions_.find(guid);
    if (it == sessions_.end()) {
        return false;
    }
    if (out) {
        *out = it->second;
    }
    return true;
}

bool GroupSharedState::findByConnection(GroupTransport transport,
                                        std::uint64_t connectionId,
                                        GroupSessionRecord* out) const {
    const std::uint64_t key = connectionKey(transport, connectionId);
    if (key == 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto indexIt = connectionIndex_.find(key);
    if (indexIt == connectionIndex_.end()) {
        return false;
    }
    auto it = sessions_.find(indexIt->second);
    if (it == sessions_.end()) {
        return false;
    }
    if (out) {
        *out = it->second;
    }
    return true;
}

std::vector<GroupSessionRecord> GroupSharedState::listGroupMembers(
    std::uint32_t groupId,
    const std::string& excludeGuid) const {
    std::vector<GroupSessionRecord> members;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = groupMembers_.find(groupId);
    if (it == groupMembers_.end()) {
        return members;
    }
    members.reserve(it->second.size());
    for (const std::string& guid : it->second) {
        if (!excludeGuid.empty() && guid == excludeGuid) {
            continue;
        }
        auto sessionIt = sessions_.find(guid);
        if (sessionIt == sessions_.end()) {
            continue;
        }
        members.push_back(sessionIt->second);
    }
    return members;
}

std::vector<GroupPeerInfo> GroupSharedState::listGroupPeers(
    std::uint32_t groupId,
    const std::string& excludeGuid) const {
    const std::vector<GroupSessionRecord> members =
        listGroupMembers(groupId, excludeGuid);
    std::vector<GroupPeerInfo> peers;
    peers.reserve(members.size());
    for (const GroupSessionRecord& member : members) {
        peers.push_back(groupPeerFromSession(member));
    }
    return peers;
}

std::size_t GroupSharedState::groupMemberCount(std::uint32_t groupId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = groupMembers_.find(groupId);
    return it == groupMembers_.end() ? 0 : it->second.size();
}

std::size_t GroupSharedState::sessionCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sessions_.size();
}

std::vector<std::uint32_t> GroupSharedState::groupIds() const {
    std::vector<std::uint32_t> ids;
    std::lock_guard<std::mutex> lock(mutex_);
    ids.reserve(groupMembers_.size());
    for (const auto& entry : groupMembers_) {
        ids.push_back(entry.first);
    }
    return ids;
}

std::uint64_t GroupSharedState::permissionVersion(std::uint32_t groupId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = permissionVersions_.find(groupId);
    return it == permissionVersions_.end() ? 0 : it->second;
}

void GroupSharedState::bumpPermissionVersion(std::uint32_t groupId) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++permissionVersions_[groupId];
}

std::size_t GroupSharedState::removeGroupSessions(std::uint32_t groupId) {
    std::vector<std::string> guids;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = groupMembers_.find(groupId);
        if (it == groupMembers_.end()) {
            return 0;
        }
        guids = it->second;
    }

    std::size_t removed = 0;
    for (const std::string& guid : guids) {
        if (removeSession(guid, nullptr)) {
            ++removed;
        }
    }
    return removed;
}

void GroupSharedState::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_.clear();
    connectionIndex_.clear();
    groupMembers_.clear();
    permissionVersions_.clear();
    generationCounter_ = 0;
}

std::shared_ptr<GroupSharedState> groupSharedState() {
    static std::shared_ptr<GroupSharedState> state =
        std::make_shared<GroupSharedState>();
    return state;
}

GroupPeerInfo groupPeerFromSession(const GroupSessionRecord& session) {
    GroupPeerInfo peer;
    peer.guid = session.guid;
    peer.name = session.displayName;
    peer.alias = session.alias.empty() ? session.displayName : session.alias;
    peer.groupId = session.groupId;
    peer.transport = session.transport;
    peer.transportAddress = transportAddress(session.route);
    peer.udpClientId = session.route.udpClientId;
    peer.tcpConnectionId = session.route.tcpConnectionId;
    peer.online = true;
    peer.lastSeenUs = session.lastSeenUs;
    return peer;
}

} // namespace sc
