#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <QJsonObject>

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
