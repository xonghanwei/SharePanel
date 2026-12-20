#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <QJsonObject>

#include "SharePanel/Group/GroupDirectory.h"
#include "SharePanel/Group/GroupSharedState.h"
#include "SharePanel/Group/GroupTypes.h"

namespace sc {

class GroupAuthExecutor;

inline constexpr const char* kGroupControlMagic = "SPGROUP1\n";

bool encodeGroupControl(const QJsonObject& value, Bytes* out);
bool decodeGroupControl(const Bytes& wire, QJsonObject* out);
bool isGroupControl(const Bytes& wire);

inline constexpr const char* kGroupDataSendRequest = "group.data.req";
inline constexpr const char* kGroupDataDeliver = "group.data.deliver";
inline constexpr const char* kGroupDataSendResponse = "group.data.send.resp";

// Sent to the previous connection of a guid when a new session replaces it.
inline constexpr const char* kGroupSessionReplaced = "group.session.replaced";

struct GroupDataRouting {
    std::string kind;
    std::uint64_t requestId = 0;
    std::string guid;
    std::string targetGuid;
    std::string senderGuid;
    bool ok = false;
    std::string error;
    QJsonObject application;
};

bool buildGroupDataMessage(const GroupDataRouting& routing,
                           const Bytes& body,
                           Bytes* out);
bool decodeGroupDataMessage(const Bytes& wire,
                            GroupDataRouting* routing,
                            Bytes* body);

using GroupSender =
    std::function<bool(const GroupPeerInfo& target, const Bytes& payload)>;

// Receives a response that is produced after handle() has returned, for
// example the answer of an asynchronous authentication. It runs on the
// thread that produced the response, so the SDK has to marshal it back to
// the network thread.
using GroupResponseSink = std::function<void(const Bytes& response)>;

class GroupServerController final {
public:
    GroupServerController(std::shared_ptr<GroupDirectory> directory,
                          GroupSender sender);

    // Uses the process-wide shared state by default. The overload allows
    // tests and embedded deployments to provide an isolated registry.
    GroupServerController(std::shared_ptr<GroupDirectory> directory,
                          GroupSender sender,
                          std::shared_ptr<GroupSharedState> sharedState);

    // Enables the asynchronous credential check. Without an executor the
    // controller verifies the credentials inline, which blocks the network
    // event loop for the duration of the password derivation.
    void setAuthExecutor(std::shared_ptr<GroupAuthExecutor> executor);

    // `deferred` receives the responses that cannot be produced inline. When
    // it is empty the controller answers inline even with an executor.
    bool handle(const Bytes& request,
                const GroupRoute& route,
                Bytes* response,
                const GroupResponseSink& deferred = {});

    // Drops the session bound to a closed transport connection and removes
    // its online projection from the database.
    void handleDisconnect(GroupTransport transport, std::uint64_t connectionId);

    const std::shared_ptr<GroupSharedState>& sharedState() const;

private:
    // Registers a successful authentication in the shared state and notifies
    // a session that it has been replaced.
    void registerSession(const std::string& account,
                         const GroupPeerInfo& peer,
                         const GroupRoute& route);

    static bool buildAuthResponse(bool ok,
                                  const std::string& error,
                                  const GroupPeerInfo& peer,
                                  std::int64_t requestId,
                                  Bytes* out);

    bool resolveSession(const std::string& guid,
                        GroupSessionRecord* session,
                        GroupPeerInfo* peer,
                        bool* fromSharedState,
                        std::string* error) const;
    bool resolveTargetSession(std::uint32_t requesterGroupId,
                              const std::string& targetGuid,
                              GroupPeerInfo* target,
                              std::string* error) const;

    std::shared_ptr<GroupDirectory> directory_;
    GroupSender sender_;
    std::shared_ptr<GroupSharedState> sharedState_;
    std::shared_ptr<GroupAuthExecutor> authExecutor_;
};

class GroupClientController final {
public:
    explicit GroupClientController(const GroupClientConfig& config);

    Bytes buildAuthRequest() const;
    Bytes buildPeerListRequest() const;
    Bytes buildSendRequest(const std::string& targetGuid,
                           const Bytes& payload) const;
    Bytes buildSendDataRequest(const std::string& targetGuid,
                               const Bytes& payload) const;

    bool handle(const Bytes& wire);
    GroupClientState state() const;

private:
    mutable std::mutex mutex_;
    GroupClientConfig config_;
    GroupClientState state_;
    mutable std::atomic<std::uint64_t> requestSequence_{1};
};

} // namespace sc
