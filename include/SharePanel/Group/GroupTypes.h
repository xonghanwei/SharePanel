#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "SharePanel/Core/Types.h"

namespace sc {

enum class GroupTransport : std::uint8_t {
    Unknown = 0,
    Udp = 1,
    Tcp = 2,
    Mqtt = 3,
    WebSocket = 4
};

const char* groupTransportName(GroupTransport transport);

inline constexpr const char* kSuperAdminAccount = "admin";
inline constexpr const char* kSuperAdminInitialPassword = "admin";

// Roles are scoped to a group. Every group gets this role on creation and
// client accounts that do not specify a role are bound to it.
inline constexpr std::uint32_t kDefaultGroupRoleId = 1;
inline constexpr const char* kDefaultGroupRoleName = "default";
// A group may have at most one client account bound to this role.
inline constexpr const char* kManagementRoleName = "管理端";

struct GroupInfo {
    std::string account;
    std::uint32_t groupId = 0;
    std::string displayName;
    std::uint32_t programTypeId = 0;
};

struct AdministratorInfo {
    std::string account;
    std::string displayName;
    bool superAdmin = false;
    bool enabled = true;
    std::uint32_t groupId = 0;
};

struct ClientAccountInfo {
    std::string account;
    std::string guid;
    std::uint32_t groupId = 0;
    std::string displayName;
    bool enabled = true;
    std::uint32_t programTypeId = 0;
    // true = primary (主), false = secondary (从). A group allows at most one primary.
    bool primary = false;
    // Group-scoped forwarding role bound by the administrator.
    std::uint32_t roleId = kDefaultGroupRoleId;
    std::string roleName;
};

struct ProgramTypeInfo {
    std::uint32_t id = 0;
    std::string name;
    // Free-form attributes stored as a JSON object string (key -> value).
    std::string attributes;
    std::uint64_t createdUs = 0;
};

// Forwarding role defined by a group. roleId is unique inside the group.
struct GroupRoleInfo {
    std::uint32_t groupId = 0;
    std::uint32_t roleId = 0;
    std::string name;
    std::uint64_t createdUs = 0;
};

// Binding that promotes a management-role client to the group server of its
// group. Credentials stay in client_accounts; this table only records the
// trusted (group, account, guid) tuple.
struct GroupServerBindingInfo {
    std::uint32_t groupId = 0;
    std::string account;
    std::string guid;
    bool enabled = true;
    std::uint64_t createdUs = 0;
};

struct GroupPeerInfo {
    std::string guid;
    std::string name;
    // Server-assigned, group-unique display name. Falls back to name when
    // there is no conflict inside the group.
    std::string alias;
    std::uint32_t groupId = 0;
    GroupTransport transport = GroupTransport::Unknown;
    std::string transportAddress;
    std::uint32_t udpClientId = 0;
    std::uint64_t tcpConnectionId = 0;
    bool online = false;
    std::uint64_t lastSeenUs = 0;
    // Resolved from the client account at authentication time.
    bool primary = false;
    std::uint32_t roleId = 0;
    std::string roleName;
};

struct GroupRoute {
    GroupTransport transport = GroupTransport::Unknown;
    std::uint32_t udpClientId = 0;
    std::string host;
    std::uint16_t port = 0;
    std::uint64_t tcpConnectionId = 0;
    std::string topic;
};

using GroupAuthHandler = std::function<void(bool ok,
                                            std::uint32_t groupId,
                                            const std::string& error)>;
using GroupPeerListHandler =
    std::function<void(const std::vector<GroupPeerInfo>& peers,
                       const std::string& error)>;
using GroupMessageHandler =
    std::function<void(const std::string& senderGuid, const Bytes& payload)>;
using GroupDataMessageHandler =
    std::function<void(const std::string& senderGuid, const Bytes& wire)>;
using GroupSendResultHandler = std::function<void(bool ok,
                                                  const std::string& error)>;
// Called when the server replaced the session of this client with a newer
// one, for example because the same guid re-authenticated on another
// connection.
using GroupSessionReplacedHandler = std::function<void(const std::string& guid)>;

struct GroupClientConfig {
    std::string guid;
    std::string name;
    std::string account;
    std::string password;

    GroupAuthHandler authHandler;
    GroupPeerListHandler peerListHandler;
    GroupMessageHandler messageHandler;
    GroupDataMessageHandler dataMessageHandler;
    GroupSendResultHandler sendResultHandler;
    GroupSessionReplacedHandler sessionReplacedHandler;
};

struct GroupClientState {
    bool authenticated = false;
    std::uint32_t groupId = 0;
    std::string guid;
    std::string name;
    // Alias assigned by the server for this group; equals name when unique.
    std::string alias;
    std::string account;
    // Server-assigned forwarding role for this client.
    std::uint32_t roleId = 0;
    std::string roleName;
};

} // namespace sc
