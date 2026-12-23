#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <QJsonObject>

#include "SharePanel/Core/Types.h"
#include "SharePanel/Forward/ForwardingRule.h"
#include "SharePanel/Group/GroupTypes.h"

namespace sc {
class GroupDirectory;
}

namespace sc::intermediate {

// ---------------------------------------------------------------------------
// Protocol kinds of the intermediate server.
//
// The group server and the intermediate server are the same process: it does
// not run the credential handshake (`group.auth.req`). The upper server
// authenticates the clients and dispatches them here, therefore the members
// use their own join handshake.
// ---------------------------------------------------------------------------

inline constexpr const char* kIntermediateJoinRequest = "group.join.req";
inline constexpr const char* kIntermediateJoinResponse = "group.join.resp";
inline constexpr const char* kIntermediateListRequest = "group.list.req";
inline constexpr const char* kIntermediateListResponse = "group.list.resp";
inline constexpr const char* kIntermediateSendRequest = "group.send.req";
inline constexpr const char* kIntermediateSendResponse = "group.send.resp";
inline constexpr const char* kIntermediateDeliver = "group.deliver";

// One member of the served group as seen by the intermediate server.
struct IntermediateMember {
    std::string guid;
    std::string name;
    std::string alias;
    // Connection of the member on this intermediate server; 0 means that the
    // member is not connected here.
    std::uint64_t connectionId = 0;
    bool primary = false;
    std::uint32_t roleId = 0;
    std::string roleName;
};

// The group view of the intermediate server.
//
// The intermediate server does not authenticate anybody: the upper server
// authenticates the client and dispatches it here. The registry therefore
// only tracks the members that joined through this intermediate server.
class IntermediateMemberRegistry final {
public:
    // Registers a member that joined through this intermediate server.
    void join(const std::string& guid, const std::string& name,
              const std::string& alias, std::uint64_t connectionId,
              bool primary = false, std::uint32_t roleId = 0,
              const std::string& roleName = {});

    // Removes the member of the given connection.
    void leave(std::uint64_t connectionId);

    bool find(const std::string& guid, IntermediateMember* out) const;
    bool findByConnection(std::uint64_t connectionId,
                          IntermediateMember* out) const;

    // The members that are connected to this intermediate server.
    std::vector<IntermediateMember> onlineMembers(
        const std::string& excludeGuid) const;

    std::size_t size() const { return members_.size(); }

private:
    std::unordered_map<std::string, IntermediateMember> members_;
    std::unordered_map<std::uint64_t, std::string> byConnection_;
};

// Protocol handling of the intermediate server.
//
// The intermediate server is created by the upper server with the group
// information (group id and the members of the group). It never checks
// credentials: a member is admitted when it was authenticated upstream and
// the member belongs to the served group.
class IntermediateGroupProtocol final {
public:
    // Delivers a frame to a member that is connected to this server.
    using Sender =
        std::function<bool(std::uint64_t connectionId, const Bytes& wire)>;

    // Invoked once the upper server answers a cross group forward request.
    // The client response is not written until this callback runs, so a
    // missing or disconnected target group server becomes visible as a
    // normal send failure instead of a silent success.
    using CrossGroupResultHandler =
        std::function<void(bool ok, const std::string& error)>;

    // A message whose target is not a member of this group. The callback
    // wraps the original client frame with group metadata and hands it to
    // the upper server. Returns true when the message was accepted for cross
    // group forwarding; the client is answered by resultHandler.
    struct CrossGroupRequest {
        std::uint64_t connectionId = 0;
        std::uint64_t requestId = 0;
        std::string targetGuid;
        IntermediateMember sender;
        std::string messageKind;
        Bytes originalFrame;
        CrossGroupResultHandler resultHandler;
    };
    using CrossGroupForwarder =
        std::function<bool(const CrossGroupRequest& request)>;

    IntermediateGroupProtocol(std::shared_ptr<GroupDirectory> directory,
                              std::uint32_t groupId,
                              std::string dispatchToken = {});

    void setSender(Sender sender);

    // Installs the cross group forwarder. When unset, a message with a
    // target outside this group is rejected as before.
    void setCrossGroupForwarder(CrossGroupForwarder forwarder);

    // Additional rules are appended to the chain after the built-in
    // guid/group rule. Indexes are zero-based in insertion order.
    std::size_t addForwardingRule(
        std::unique_ptr<forward::IForwardingRule> rule);
    std::size_t forwardingRuleCount() const;
    void selectForwardingRules(std::initializer_list<std::size_t> indexes);
    void selectForwardingRules(const std::vector<std::size_t>& indexes);
    void selectAllForwardingRules();

    // Handles one frame. Returns true when the frame was consumed.
    bool handle(std::uint64_t connectionId, const Bytes& request,
                Bytes* response);

    IntermediateMemberRegistry& registry() { return registry_; }
    const IntermediateMemberRegistry& registry() const { return registry_; }

private:
    bool handleJoin(std::uint64_t connectionId, const QJsonObject& incoming,
                    Bytes* response);
    bool handleList(std::uint64_t connectionId, const QJsonObject& incoming,
                    Bytes* response);
    bool handleSend(std::uint64_t connectionId, const Bytes& request,
                    const QJsonObject& incoming, Bytes* response);
    bool handleData(std::uint64_t connectionId, const Bytes& request,
                    Bytes* response);

    void sendCrossGroupResult(std::uint64_t connectionId,
                              std::uint64_t requestId,
                              const std::string& messageKind,
                              bool ok,
                              const std::string& error);

    bool admit(const std::string& guid, const std::string& name,
               IntermediateMember* out, std::string* error) const;

    std::shared_ptr<GroupDirectory> directory_;
    std::uint32_t groupId_ = 0;
    std::string dispatchToken_;
    IntermediateMemberRegistry registry_;
    forward::ForwardingRuleSet forwardingRules_;
    Sender sender_;
    CrossGroupForwarder crossGroupForwarder_;
};

} // namespace sc::intermediate
