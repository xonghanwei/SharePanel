#include "SharePanel/Core/Routing.h"

#include <algorithm>
#include <utility>

namespace sc {
namespace {

std::vector<std::uint32_t> sortedUnique(std::vector<std::uint32_t> ids) {
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

} // namespace

bool SessionRegistry::registerClient(std::uint32_t id,
                                     const std::string& host,
                                     std::uint16_t port,
                                     std::uint64_t nowUs) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = clients_.find(id);
    if (it != clients_.end()) {
        it->second.host = host;
        it->second.port = port;
        it->second.lastSeenUs = nowUs;
        return false;
    }
    EndpointInfo endpoint;
    endpoint.host = host;
    endpoint.port = port;
    endpoint.lastSeenUs = nowUs;
    clients_.emplace(id, endpoint);
    return true;
}

bool SessionRegistry::unregisterClient(std::uint32_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    return clients_.erase(id) != 0;
}

bool SessionRegistry::touch(std::uint32_t id, std::uint64_t nowUs) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = clients_.find(id);
    if (it == clients_.end()) {
        return false;
    }
    it->second.lastSeenUs = nowUs;
    return true;
}

bool SessionRegistry::contains(std::uint32_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return clients_.find(id) != clients_.end();
}

bool SessionRegistry::get(std::uint32_t id, EndpointInfo& endpoint) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = clients_.find(id);
    if (it == clients_.end()) {
        return false;
    }
    endpoint = it->second;
    return true;
}

std::vector<EndpointInfo> SessionRegistry::snapshot() const {
    std::vector<EndpointInfo> result;
    snapshot(result);
    return result;
}

void SessionRegistry::snapshot(std::vector<EndpointInfo>& targets) const {
    std::lock_guard<std::mutex> lock(mutex_);
    targets.clear();
    targets.reserve(clients_.size());
    for (const auto& entry : clients_) {
        targets.push_back(entry.second);
    }
}

void SessionRegistry::snapshot(std::vector<std::uint32_t>& targets) const {
    std::lock_guard<std::mutex> lock(mutex_);
    targets.clear();
    targets.reserve(clients_.size());
    for (const auto& entry : clients_) {
        targets.push_back(entry.first);
    }
}

std::size_t SessionRegistry::pruneExpired(std::uint64_t nowUs,
                                          std::uint64_t timeoutUs) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t removed = 0;
    for (auto it = clients_.begin(); it != clients_.end();) {
        const std::uint64_t lastSeenUs = it->second.lastSeenUs;
        const bool expired = nowUs >= lastSeenUs &&
                             (nowUs - lastSeenUs) >= timeoutUs;
        if (expired) {
            it = clients_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

bool GroupRegistry::joinGroup(std::uint32_t clientId,
                              std::uint32_t groupId,
                              std::uint64_t nowUs) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& group = groups_[groupId];
    if (group.find(clientId) != group.end()) {
        return false;
    }
    group.emplace(clientId, nowUs);
    memberships_[clientId].insert(groupId);
    return true;
}

bool GroupRegistry::leaveGroup(std::uint32_t clientId,
                               std::uint32_t groupId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto groupIt = groups_.find(groupId);
    if (groupIt == groups_.end()) {
        return false;
    }
    const std::size_t erased = groupIt->second.erase(clientId);
    if (groupIt->second.empty()) {
        groups_.erase(groupIt);
    }
    auto memberIt = memberships_.find(clientId);
    if (memberIt != memberships_.end()) {
        memberIt->second.erase(groupId);
        if (memberIt->second.empty()) {
            memberships_.erase(memberIt);
        }
    }
    return erased != 0;
}

bool GroupRegistry::isMember(std::uint32_t clientId,
                             std::uint32_t groupId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto groupIt = groups_.find(groupId);
    return groupIt != groups_.end() &&
           groupIt->second.find(clientId) != groupIt->second.end();
}

std::vector<std::uint32_t> GroupRegistry::members(std::uint32_t groupId) const {
    std::vector<std::uint32_t> result;
    members(groupId, result);
    return result;
}

void GroupRegistry::members(std::uint32_t groupId,
                            std::vector<std::uint32_t>& targets) const {
    std::lock_guard<std::mutex> lock(mutex_);
    targets.clear();
    auto it = groups_.find(groupId);
    if (it == groups_.end()) {
        return;
    }
    targets.reserve(it->second.size());
    for (const auto& entry : it->second) {
        targets.push_back(entry.first);
    }
}

std::vector<std::uint32_t> GroupRegistry::groupsOf(
    std::uint32_t clientId) const {
    std::vector<std::uint32_t> result;
    groupsOf(clientId, result);
    return result;
}

void GroupRegistry::groupsOf(std::uint32_t clientId,
                             std::vector<std::uint32_t>& targets) const {
    std::lock_guard<std::mutex> lock(mutex_);
    targets.clear();
    auto it = memberships_.find(clientId);
    if (it == memberships_.end()) {
        return;
    }
    targets.assign(it->second.begin(), it->second.end());
}

std::size_t GroupRegistry::removeClient(std::uint32_t clientId) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t removed = 0;
    for (auto it = groups_.begin(); it != groups_.end();) {
        if (it->second.erase(clientId) != 0) {
            ++removed;
        }
        if (it->second.empty()) {
            it = groups_.erase(it);
        } else {
            ++it;
        }
    }
    memberships_.erase(clientId);
    return removed;
}

RouteTable::RouteTable()
    : RouteTable(std::make_shared<SessionRegistry>(),
                 std::make_shared<GroupRegistry>()) {}

RouteTable::RouteTable(std::shared_ptr<SessionRegistry> sessions,
                       std::shared_ptr<GroupRegistry> groups)
    : sessions_(std::move(sessions)), groups_(std::move(groups)) {}

std::vector<std::uint32_t> RouteTable::onlineIds() const {
    std::vector<std::uint32_t> ids;
    if (sessions_) {
        sessions_->snapshot(ids);
    }
    return ids;
}

std::vector<std::uint32_t> RouteTable::filterByDestination(
    const std::vector<std::uint32_t>& targets,
    std::uint32_t destinationId) const {
    if (destinationId == kAllReceivers) {
        return targets;
    }

    std::vector<std::uint32_t> filtered;
    filtered.reserve(targets.size());
    for (std::uint32_t clientId : targets) {
        if (clientId == destinationId) {
            filtered.push_back(clientId);
            continue;
        }
        if (groups_) {
            const auto scopeIds = groups_->groupsOf(clientId);
            if (std::find(scopeIds.begin(), scopeIds.end(), destinationId) !=
                scopeIds.end()) {
                filtered.push_back(clientId);
            }
        }
    }
    return filtered;
}

RouteResolution RouteTable::resolve(const RouteKey& key) const {
    RouteResolution resolution;
    std::vector<std::uint32_t> candidates;

    switch (key.delivery) {
    case DeliveryMode::Unicast:
        if (key.targetId == kServerId ||
            !sessions_ || !sessions_->contains(key.targetId)) {
            resolution.reason = "target_not_registered";
            return resolution;
        }
        candidates.push_back(key.targetId);
        break;

    case DeliveryMode::Multicast:
        if (!groups_) {
            resolution.reason = "group_registry_unavailable";
            return resolution;
        }
        candidates = groups_->members(key.groupId);
        {
            const auto online = onlineIds();
            candidates.erase(
                std::remove_if(candidates.begin(), candidates.end(),
                               [&online](std::uint32_t clientId) {
                                   return std::find(online.begin(), online.end(),
                                                    clientId) == online.end();
                               }),
                candidates.end());
        }
        break;

    case DeliveryMode::Broadcast:
        candidates = onlineIds();
        break;

    default:
        resolution.reason = "unsupported_delivery";
        return resolution;
    }

    resolution.targets =
        sortedUnique(filterByDestination(candidates, key.destinationId));
    resolution.ok = true;
    return resolution;
}

std::vector<std::uint32_t> RouteTable::resolveTargets(
    const RouteKey& key) const {
    return resolve(key).targets;
}

MessageRouter::MessageRouter()
    : MessageRouter(std::make_shared<RouteTable>()) {}

MessageRouter::MessageRouter(std::shared_ptr<RouteTable> table,
                             bool includeSourceReceipt)
    : table_(std::move(table)), includeSourceReceipt_(includeSourceReceipt) {}

MessageRouter::MessageRouter(RouteTable table, bool includeSourceReceipt)
    : MessageRouter(std::make_shared<RouteTable>(std::move(table)),
                    includeSourceReceipt) {}

std::vector<std::uint32_t> MessageRouter::route(const Message& message) const {
    if (!table_) {
        return {};
    }

    RouteKey key;
    key.sourceId = message.header.senderId;
    key.targetId = message.header.targetId;
    key.groupId = message.header.groupId;
    key.destinationId = message.destination.destinationId;
    key.delivery = static_cast<DeliveryMode>(message.header.delivery);
    key.qos = static_cast<QosLevel>(message.header.qos);

    std::vector<std::uint32_t> targets = table_->resolveTargets(key);

    if (includeSourceReceipt_ && key.sourceId != kServerId) {
        const auto sessions = table_->sessions();
        if (sessions && sessions->contains(key.sourceId)) {
            targets.push_back(key.sourceId);
        }
    }

    return sortedUnique(std::move(targets));
}

} // namespace sc
