#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "SharePanel/Core/Types.h"
#include "SharePanel/Forward/ForwardingRule.h"
#include "SharePanel/Intermediate/CenterClient.h"
#include "SharePanel/Intermediate/CrossGroupProtocol.h"

namespace sc {
class GroupDirectory;
} // namespace sc

namespace sc::intermediate {

// Sends a control frame to one client connection of the central server.
using CenterSendSink =
    std::function<bool(std::uint64_t clientId, const Bytes& payload)>;

// Central side of the cross group exchange.
//
// The upper server keeps a one-to-one table of "group id -> group server
// (intermediate server) connection". A group server is recognised by the
// account it uses for the uplink authentication; the group id itself is the
// one the directory resolved during that authentication, so the server does
// not trust a group id claimed by a peer.
//
// When a publish request carries a target group id, the router looks up the
// single group server of that group and forwards the message to it. The
// group server then resolves the target members of its own group.
class CenterExchangeRouter final {
public:
    CenterExchangeRouter();

    // Accounts allowed to register as group servers. Any uplink connection
    // authenticated with one of these accounts is registered for the group
    // resolved by the directory.
    void setGroupServerAccounts(std::vector<std::string> accounts);

    // Directory used to resolve the target group from the target GUID.
    // Required by handleCrossForward; without it the lookup is refused.
    void setDirectory(std::shared_ptr<GroupDirectory> directory);

    // Reports the events of the group servers (an instance was reported as
    // unusable, it works again, it goes offline) to the operator. The events
    // are plain sentences; the handler must not block.
    void setLogHandler(std::function<void(const std::string&)> handler);

    // Additional rules are appended to the chain after the built-in
    // group rule. Indexes are zero-based in insertion order.
    std::size_t addForwardingRule(
        std::unique_ptr<forward::IForwardingRule> rule);
    std::size_t forwardingRuleCount() const;
    void selectForwardingRules(std::initializer_list<std::size_t> indexes);
    void selectForwardingRules(const std::vector<std::size_t>& indexes);
    void selectAllForwardingRules();

    // Registers a group server after a successful group.auth.resp.
    // `request` is the auth request, `response` is the auth response that
    // was sent back to the client. Returns false when the group already has
    // a different group server (one group -> at most one group server).
    // `allowBoundClient` skips the uplink-account whitelist for a client that
    // was promoted by a group_servers binding.
    bool registerFromAuth(std::uint64_t clientId,
                          const Bytes& request,
                          const Bytes& response,
                          bool allowBoundClient = false);

    // Removes the group server registered for this connection (if any).
    void unregisterConnection(std::uint64_t clientId);

    // Handles a group.exchange.publish.req. Returns true when the frame was
    // consumed. The publish response is always written to `response`.
    bool handlePublish(std::uint64_t clientId,
                       const Bytes& request,
                       Bytes* response,
                       const CenterSendSink& sink);

    // Handles a group.cross.forward.req: resolves the target group from the
    // cache or the database, fills targetGroupId and forwards a
    // group.cross.deliver to the target group server.
    bool handleCrossForward(std::uint64_t clientId,
                            const Bytes& request,
                            Bytes* response,
                            const CenterSendSink& sink);

    // Remembers a client that authenticated successfully. Only an
    // authenticated client may report the state of a group server.
    void rememberClient(std::uint64_t clientId, std::uint32_t groupId);

    // Handles a group.server.report of a client: the client tells the upper
    // server that a group server cannot be used. The upper server then stops
    // dispatching new members to it and stops routing cross group traffic to
    // it. The report is ignored when it comes from a connection that never
    // authenticated.
    bool handleGroupServerReport(std::uint64_t clientId,
                                 const Bytes& request,
                                 Bytes* response);

    // Handles a group.server.offline of a group server: the instance tells the
    // upper server that it goes offline on purpose (planned restart, planned
    // shutdown). The upper server removes it from its dispatch table at once,
    // so no new member is sent to an instance that is about to stop. The
    // notice is refused when the connection is not a registered group server.
    bool handleGroupServerOffline(std::uint64_t clientId,
                                   const Bytes& request,
                                   Bytes* response);

    bool hasGroupServer(std::uint32_t groupId) const;

    // True when the group server of the group was reported as unusable.
    bool isDegraded(std::uint32_t groupId) const;

    // Dispatch information handed to clients of a group so they know which
    // group server to connect to after authentication. Returns false when no
    // group server is registered for the group or when the group server was
    // reported as unusable.
    //
    // `includeDegraded` gives the information of a group that was reported
    // as unusable as well. It is used for the members that were dispatched
    // to the instance before: they need the address to come back, otherwise
    // they could never tell the upper server that the instance works again.
    struct GroupServerInfo {
        std::string host;
        std::uint16_t port = 0;
        std::string dispatchToken;
    };
    bool groupServerInfo(std::uint32_t groupId,
                         GroupServerInfo* out,
                         bool includeDegraded = false) const;

    // True when the token is the dispatch token of the group server that is
    // registered for the group. A member that still holds it was dispatched
    // to that instance and may come back even when the group was reported as
    // unusable.
    bool dispatchTokenMatches(std::uint32_t groupId,
                              const std::string& token) const;

    // True when the connection already authenticated for the group. Such a
    // member was dispatched to the instance before and may come back even
    // when the group was reported as unusable.
    bool isReturningMember(std::uint64_t clientId,
                           std::uint32_t groupId) const;

    // The groups whose group server was reported as unusable. The upper
    // server does not dispatch new members to them.
    std::vector<std::uint32_t> degradedGroups() const;

    struct Stats {
        std::uint64_t registered = 0;
        std::uint64_t duplicateGroup = 0;
        std::uint64_t routed = 0;
        std::uint64_t unregisteredTarget = 0;
        std::uint64_t invalidRequest = 0;
        std::uint64_t deliveryFailed = 0;
        std::uint64_t crossForwarded = 0;
        std::uint64_t crossTargetNotFound = 0;
        std::uint64_t crossCacheHits = 0;
        std::uint64_t reportsReceived = 0;
        std::uint64_t instancesDegraded = 0;
        std::uint64_t offlineReceived = 0;
        std::uint64_t instancesDrained = 0;
        std::size_t groupServerCount = 0;
    };

    Stats stats() const;

private:
    struct Registration {
        std::uint32_t groupId = 0;
        std::uint64_t clientId = 0;
    };

    bool respond(std::uint64_t requestId,
                 bool ok,
                 const std::string& error,
                 const std::string& messageId,
                 Bytes* response) const;

    bool respondCross(std::uint64_t requestId,
                      bool ok,
                      const std::string& error,
                      const std::string& messageId,
                      Bytes* response) const;

    // The answer to a group.server.report.
    void respondReport(std::uint64_t requestId,
                       bool ok,
                       const std::string& error,
                       Bytes* response) const;

    // The answer to a group.server.offline.
    void respondOffline(std::uint64_t requestId,
                        bool ok,
                        const std::string& error,
                        Bytes* response) const;

    // Reports an event of the group servers to the operator.
    void log(const std::string& event) const;

    mutable std::mutex mutex_;
    forward::ForwardingRuleSet forwardingRules_;
    std::set<std::string> groupServerAccounts_;
    std::map<std::uint32_t, std::uint64_t> groupServers_;
    std::map<std::uint64_t, std::uint32_t> clientGroups_;
    std::map<std::uint32_t, GroupServerInfo> groupServerInfo_;
    // The groups whose group server was reported as unusable. The upper
    // server stops dispatching new members to them until a client reports
    // that the group server works again.
    std::set<std::uint32_t> degradedGroups_;
    // The clients that authenticated successfully; only they may report the
    // state of a group server.
    std::map<std::uint64_t, std::uint32_t> authenticatedClients_;
    // The events of the group servers, for the operator.
    std::function<void(const std::string&)> logHandler_;
    // targetGuid -> groupId template learned from database lookups, used to
    // short circuit repeated forwarding of the same target.
    std::unordered_map<std::string, std::uint32_t> targetGroupCache_;
    std::shared_ptr<GroupDirectory> directory_;
    Stats stats_;
};

} // namespace sc::intermediate
