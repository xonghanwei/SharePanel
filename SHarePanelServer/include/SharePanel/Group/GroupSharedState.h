#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "SharePanel/Group/GroupTypes.h"

namespace sc {

// One authenticated client session held in the shared runtime state.
//
// The record is the authoritative in-memory description of an online member.
// The database keeps a projection of it for administrative queries only.
struct GroupSessionRecord {
    std::string guid;
    std::uint32_t groupId = 0;
    std::string account;
    std::string displayName;
    std::string alias;
    GroupTransport transport = GroupTransport::Unknown;
    GroupRoute route;
    // Increments every time the guid re-authenticates. A stale connection
    // whose generation no longer matches is not allowed to act on behalf of
    // the session.
    std::uint64_t generation = 0;
    std::uint64_t connectedAtUs = 0;
    std::uint64_t lastSeenUs = 0;
};

// Thread-safe registry of the online group members.
//
// The state is shared by every transport listener inside one process so that
// the TCP, UDP, WebSocket and MQTT group servers observe the same sessions.
// Lookups never touch the database and never block on I/O.
class GroupSharedState final {
public:
    GroupSharedState() = default;

    GroupSharedState(const GroupSharedState&) = delete;
    GroupSharedState& operator=(const GroupSharedState&) = delete;

    // Registers a session. When the guid already owns a session, the older
    // session is replaced ("latest session wins") and returned through
    // `replaced` so the caller can close the stale connection.
    bool upsertSession(const GroupSessionRecord& record,
                       GroupSessionRecord* replaced);

    // Removes the session of a guid. The record is returned through
    // `removed` when the guid owned a session.
    bool removeSession(const std::string& guid, GroupSessionRecord* removed);

    // Removes the session bound to a transport connection. Used by the
    // disconnect path so an offline client stops receiving traffic.
    bool removeSessionByConnection(GroupTransport transport,
                                   std::uint64_t connectionId,
                                   GroupSessionRecord* removed);

    bool findByGuid(const std::string& guid, GroupSessionRecord* out) const;

    bool findByConnection(GroupTransport transport,
                          std::uint64_t connectionId,
                          GroupSessionRecord* out) const;

    // Lists the online members of a group. `excludeGuid` is omitted from the
    // result, which lets the requester hide itself.
    std::vector<GroupSessionRecord> listGroupMembers(
        std::uint32_t groupId,
        const std::string& excludeGuid) const;

    // Lists the online members of a group as peer records.
    std::vector<GroupPeerInfo> listGroupPeers(std::uint32_t groupId,
                                              const std::string& excludeGuid) const;

    std::size_t groupMemberCount(std::uint32_t groupId) const;
    std::size_t sessionCount() const;
    std::vector<std::uint32_t> groupIds() const;

    // Permission/session version counter per group. Account deletion or
    // program type changes bump the version so affected sessions can be
    // revoked or forced to re-authenticate.
    std::uint64_t permissionVersion(std::uint32_t groupId) const;
    void bumpPermissionVersion(std::uint32_t groupId);

    // Drops every session of a group. Used when a group is deleted or when
    // its program type changes.
    std::size_t removeGroupSessions(std::uint32_t groupId);

    void reset();

private:
    static std::uint64_t connectionKey(GroupTransport transport,
                                       std::uint64_t connectionId);

    mutable std::mutex mutex_;
    std::unordered_map<std::string, GroupSessionRecord> sessions_;
    std::unordered_map<std::uint64_t, std::string> connectionIndex_;
    std::map<std::uint32_t, std::vector<std::string>> groupMembers_;
    std::map<std::uint32_t, std::uint64_t> permissionVersions_;
    std::uint64_t generationCounter_ = 0;
};

// Process-wide shared state. All group listeners of one process register
// their sessions here.
std::shared_ptr<GroupSharedState> groupSharedState();

// Converts a session record into the peer representation used by the wire
// protocol and the administrative views.
GroupPeerInfo groupPeerFromSession(const GroupSessionRecord& session);

} // namespace sc
