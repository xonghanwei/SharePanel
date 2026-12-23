#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "SharePanel/Core/Message.h"
#include "SharePanel/Core/MessageHeader.h"
#include "SharePanel/Core/Types.h"

namespace sc {

struct EndpointInfo {
    std::string host;
    std::uint16_t port = 0;
    std::uint64_t lastSeenUs = 0;
};

class SessionRegistry final {
public:
    bool registerClient(std::uint32_t id,
                        const std::string& host,
                        std::uint16_t port,
                        std::uint64_t nowUs);
    bool unregisterClient(std::uint32_t id);
    bool touch(std::uint32_t id, std::uint64_t nowUs);

    bool contains(std::uint32_t id) const;
    bool get(std::uint32_t id, EndpointInfo& endpoint) const;

    std::vector<EndpointInfo> snapshot() const;
    void snapshot(std::vector<EndpointInfo>& targets) const;
    void snapshot(std::vector<std::uint32_t>& targets) const;

    std::size_t pruneExpired(std::uint64_t nowUs, std::uint64_t timeoutUs);

private:
    mutable std::mutex mutex_;
    std::map<std::uint32_t, EndpointInfo> clients_;
};

class GroupRegistry final {
public:
    bool joinGroup(std::uint32_t clientId,
                   std::uint32_t groupId,
                   std::uint64_t nowUs);
    bool leaveGroup(std::uint32_t clientId, std::uint32_t groupId);
    bool isMember(std::uint32_t clientId, std::uint32_t groupId) const;

    std::vector<std::uint32_t> members(std::uint32_t groupId) const;
    void members(std::uint32_t groupId,
                 std::vector<std::uint32_t>& targets) const;
    std::vector<std::uint32_t> groupsOf(std::uint32_t clientId) const;
    void groupsOf(std::uint32_t clientId,
                  std::vector<std::uint32_t>& targets) const;

    std::size_t removeClient(std::uint32_t clientId);

private:
    mutable std::mutex mutex_;
    std::map<std::uint32_t, std::map<std::uint32_t, std::uint64_t>> groups_;
    std::map<std::uint32_t, std::set<std::uint32_t>> memberships_;
};

struct RouteKey {
    std::uint32_t sourceId = 0;
    std::uint32_t targetId = 0;
    std::uint32_t groupId = 0;
    std::uint32_t destinationId = 0;
    DeliveryMode delivery = DeliveryMode::Unicast;
    QosLevel qos = QosLevel::AckNack;
};

struct RouteResolution {
    bool ok = false;
    std::vector<std::uint32_t> targets;
    std::string reason;
};

class RouteTable final {
public:
    RouteTable();
    RouteTable(std::shared_ptr<SessionRegistry> sessions,
               std::shared_ptr<GroupRegistry> groups);

    RouteResolution resolve(const RouteKey& key) const;
    std::vector<std::uint32_t> resolveTargets(const RouteKey& key) const;
    std::vector<std::uint32_t> filterByDestination(
        const std::vector<std::uint32_t>& targets,
        std::uint32_t destinationId) const;

    std::shared_ptr<SessionRegistry> sessions() const { return sessions_; }
    std::shared_ptr<GroupRegistry> groups() const { return groups_; }

private:
    std::vector<std::uint32_t> onlineIds() const;

    std::shared_ptr<SessionRegistry> sessions_;
    std::shared_ptr<GroupRegistry> groups_;
};

class MessageRouter final {
public:
    explicit MessageRouter(std::shared_ptr<RouteTable> table,
                           bool includeSourceReceipt = true);
    explicit MessageRouter(RouteTable table,
                           bool includeSourceReceipt = true);
    MessageRouter();

    std::vector<std::uint32_t> route(const Message& message) const;
    std::shared_ptr<RouteTable> routeTable() const { return table_; }

private:
    std::shared_ptr<RouteTable> table_;
    bool includeSourceReceipt_ = true;
};

} // namespace sc
