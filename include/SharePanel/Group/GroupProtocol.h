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
#include "SharePanel/Group/GroupTypes.h"

namespace sc {

inline constexpr const char* kGroupControlMagic = "SPGROUP1\n";

bool encodeGroupControl(const QJsonObject& value, Bytes* out);
bool decodeGroupControl(const Bytes& wire, QJsonObject* out);
bool isGroupControl(const Bytes& wire);

inline constexpr const char* kGroupDataSendRequest = "group.data.req";
inline constexpr const char* kGroupDataDeliver = "group.data.deliver";
inline constexpr const char* kGroupDataSendResponse = "group.data.send.resp";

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

class GroupServerController final {
public:
    GroupServerController(std::shared_ptr<GroupDirectory> directory,
                          GroupSender sender);

    bool handle(const Bytes& request,
                const GroupRoute& route,
                Bytes* response);

private:
    std::shared_ptr<GroupDirectory> directory_;
    GroupSender sender_;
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
