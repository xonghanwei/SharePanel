#include "SharePanel/Intermediate/CenterExchangeRouter.h"

#include <chrono>
#include <utility>

#include <QByteArray>
#include <QJsonObject>

#include "SharePanel/Group/GroupDirectory.h"
#include "SharePanel/Group/GroupProtocol.h"

namespace sc::intermediate {

CenterExchangeRouter::CenterExchangeRouter() {
    forwardingRules_.add(std::make_unique<forward::GroupForwardingRule>(
        [this](std::uint32_t groupId,
               forward::ForwardingCandidate* out) {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto found = groupServers_.find(groupId);
            if (found == groupServers_.end() ||
                degradedGroups_.find(groupId) != degradedGroups_.end()) {
                return false;
            }
            if (out) {
                out->guid.clear();
                out->groupId = groupId;
                out->connectionId = found->second;
                out->online = true;
            }
            return true;
        }));
}

namespace {

std::string makeMessageId(std::uint64_t requestId) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const auto ticks =
        std::chrono::duration_cast<std::chrono::microseconds>(now).count();
    return "ex-" + std::to_string(ticks) + "-" +
           std::to_string(requestId);
}

} // namespace

void CenterExchangeRouter::setGroupServerAccounts(
    std::vector<std::string> accounts) {
    std::lock_guard<std::mutex> lock(mutex_);
    groupServerAccounts_.clear();
    for (auto& account : accounts) {
        groupServerAccounts_.insert(std::move(account));
    }
}

void CenterExchangeRouter::setDirectory(
    std::shared_ptr<GroupDirectory> directory) {
    std::lock_guard<std::mutex> lock(mutex_);
    directory_ = std::move(directory);
}

void CenterExchangeRouter::setLogHandler(
    std::function<void(const std::string&)> handler) {
    std::lock_guard<std::mutex> lock(mutex_);
    logHandler_ = std::move(handler);
}

std::size_t CenterExchangeRouter::addForwardingRule(
    std::unique_ptr<forward::IForwardingRule> rule) {
    return forwardingRules_.add(std::move(rule));
}

std::size_t CenterExchangeRouter::forwardingRuleCount() const {
    return forwardingRules_.size();
}

void CenterExchangeRouter::selectForwardingRules(
    std::initializer_list<std::size_t> indexes) {
    forwardingRules_.select(indexes);
}

void CenterExchangeRouter::selectForwardingRules(
    const std::vector<std::size_t>& indexes) {
    forwardingRules_.select(indexes);
}

void CenterExchangeRouter::selectAllForwardingRules() {
    forwardingRules_.selectAll();
}

void CenterExchangeRouter::log(const std::string& event) const {
    std::function<void(const std::string&)> handler;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        handler = logHandler_;
    }
    if (handler) {
        handler(event);
    }
}

bool CenterExchangeRouter::registerFromAuth(std::uint64_t clientId,
                                            const Bytes& request,
                                            const Bytes& response,
                                            bool allowBoundClient) {
    if (!isGroupControl(request) || !isGroupControl(response)) {
        return false;
    }

    QJsonObject authRequest;
    if (!decodeGroupControl(request, &authRequest) ||
        authRequest.value(QStringLiteral("kind")).toString() !=
            QLatin1String("group.auth.req")) {
        return false;
    }

    QJsonObject authResponse;
    if (!decodeGroupControl(response, &authResponse) ||
        !authResponse.value(QStringLiteral("ok")).toBool()) {
        return false;
    }

    const auto account =
        authRequest.value(QStringLiteral("account")).toString().toStdString();
    const auto groupId = static_cast<std::uint32_t>(
        authResponse.value(QStringLiteral("groupId")).toVariant().toUInt());
    if (groupId == 0) {
        return false;
    }

    bool wasDegraded = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!allowBoundClient &&
            groupServerAccounts_.find(account) == groupServerAccounts_.end()) {
            return false;
        }

        const auto existing = groupServers_.find(groupId);
        if (existing != groupServers_.end() && existing->second != clientId) {
            ++stats_.duplicateGroup;
            return false;
        }

        // A connection may serve only one group.
        const auto previous = clientGroups_.find(clientId);
        if (previous != clientGroups_.end() && previous->second != groupId) {
            groupServers_.erase(previous->second);
        }

        groupServers_[groupId] = clientId;
        clientGroups_[clientId] = groupId;
        // A group server that registers itself again works: the report of a
        // client that found it unusable is outdated.
        wasDegraded = degradedGroups_.erase(groupId) > 0;

        // The group server reports the ingress address and dispatch token that
        // clients of the group need in order to (re)connect to it.
        GroupServerInfo info;
        info.host = authRequest.value(QStringLiteral("clientHost"))
                        .toString().toStdString();
        info.port = static_cast<std::uint16_t>(
            authRequest.value(QStringLiteral("clientPort")).toVariant().toUInt());
        info.dispatchToken = authRequest.value(QStringLiteral("dispatchToken"))
                                 .toString().toStdString();
        groupServerInfo_[groupId] = std::move(info);

        ++stats_.registered;
    }

    if (wasDegraded) {
        log("group server of group " + std::to_string(groupId) +
            " registered itself again, the upper server dispatches to it once "
            "more");
    }
    return true;
}

void CenterExchangeRouter::unregisterConnection(std::uint64_t clientId) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = clientGroups_.find(clientId);
    if (found == clientGroups_.end()) {
        return;
    }
    const auto server = groupServers_.find(found->second);
    if (server != groupServers_.end() && server->second == clientId) {
        groupServers_.erase(server);
        groupServerInfo_.erase(found->second);
    }
    clientGroups_.erase(found);
}

bool CenterExchangeRouter::respond(std::uint64_t requestId,
                                   bool ok,
                                   const std::string& error,
                                   const std::string& messageId,
                                   Bytes* response) const {
    if (!response) {
        return false;
    }
    QJsonObject value;
    value.insert(QStringLiteral("kind"),
                 QString::fromLatin1(kExchangePublishResponseKind));
    value.insert(QStringLiteral("requestId"), static_cast<qint64>(requestId));
    value.insert(QStringLiteral("ok"), ok);
    value.insert(QStringLiteral("error"), QString::fromStdString(error));
    if (!messageId.empty()) {
        value.insert(QStringLiteral("messageId"),
                     QString::fromStdString(messageId));
    }
    return encodeGroupControl(value, response);
}

bool CenterExchangeRouter::respondCross(std::uint64_t requestId,
                                        bool ok,
                                        const std::string& error,
                                        const std::string& messageId,
                                        Bytes* response) const {
    if (!response) {
        return false;
    }
    QJsonObject value;
    value.insert(QStringLiteral("kind"),
                 QString::fromLatin1(kCrossForwardResponseKind));
    value.insert(QStringLiteral("requestId"), static_cast<qint64>(requestId));
    value.insert(QStringLiteral("ok"), ok);
    value.insert(QStringLiteral("error"), QString::fromStdString(error));
    if (!messageId.empty()) {
        value.insert(QStringLiteral("messageId"),
                     QString::fromStdString(messageId));
    }
    return encodeGroupControl(value, response);
}

bool CenterExchangeRouter::handlePublish(std::uint64_t clientId,
                                         const Bytes& request,
                                         Bytes* response,
                                         const CenterSendSink& sink) {
    if (!isGroupControl(request)) {
        return false;
    }

    QJsonObject incoming;
    if (!decodeGroupControl(request, &incoming) ||
        incoming.value(QStringLiteral("kind")).toString() !=
            QLatin1String(kExchangePublishRequestKind)) {
        return false;
    }

    const auto requestId = static_cast<std::uint64_t>(
        incoming.value(QStringLiteral("requestId")).toVariant().toULongLong());
    const auto targetGroupId = static_cast<std::uint32_t>(
        incoming.value(QStringLiteral("targetGroupId")).toVariant().toUInt());

    if (targetGroupId == 0) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.invalidRequest;
        }
        respond(requestId, false, "target group id is required", {}, response);
        return true;
    }

    // The source group is never trusted from the request: the upper server
    // knows which group the connection belongs to from its authentication.
    std::uint32_t sourceGroupId = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto sender = clientGroups_.find(clientId);
        if (sender != clientGroups_.end()) {
            sourceGroupId = sender->second;
        }
    }
    if (sourceGroupId == 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.invalidRequest;
        respond(requestId, false, "sender is not a registered group server", {},
                response);
        return true;
    }
    if (targetGroupId == sourceGroupId) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.invalidRequest;
        respond(requestId, false, "target group must differ from source group",
                {}, response);
        return true;
    }

    forward::ForwardingContext forwardContext;
    forwardContext.groupId = sourceGroupId;
    forward::ForwardingRequest forwardRequest;
    forwardRequest.targetGroupId = targetGroupId;
    const auto decision = forwardingRules_.decide(forwardContext, forwardRequest);
    if (decision.action != forward::ForwardingAction::LocalDeliver ||
        decision.targetConnectionId == 0) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.unregisteredTarget;
        }
        // Do not reveal whether the group exists; only that no group server
        // is reachable for it.
        respond(requestId, false, "target group server is not available", {},
                response);
        return true;
    }
    const std::uint64_t targetConnection = decision.targetConnectionId;

    const auto messageId = makeMessageId(requestId);

    QJsonObject deliver;
    deliver.insert(QStringLiteral("kind"),
                   QString::fromLatin1(kExchangeDeliverKind));
    deliver.insert(QStringLiteral("messageId"),
                   QString::fromStdString(messageId));
    deliver.insert(QStringLiteral("exchange"),
                   incoming.value(QStringLiteral("exchange")));
    deliver.insert(QStringLiteral("payloadType"),
                   incoming.value(QStringLiteral("payloadType")));
    deliver.insert(QStringLiteral("selector"),
                   incoming.value(QStringLiteral("selector")));
    deliver.insert(QStringLiteral("sourceGroupId"),
                   static_cast<int>(sourceGroupId));
    deliver.insert(QStringLiteral("targetGroupId"),
                   static_cast<int>(targetGroupId));
    deliver.insert(QStringLiteral("payload"),
                   incoming.value(QStringLiteral("payload")));

    Bytes deliverWire;
    if (!encodeGroupControl(deliver, &deliverWire)) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.invalidRequest;
        }
        respond(requestId, false, "encode group exchange deliver failed", {},
                response);
        return true;
    }

    const bool sent = sink && sink(targetConnection, deliverWire);
    if (!sent) {
        unregisterConnection(targetConnection);
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.deliveryFailed;
        respond(requestId, false, "target group server delivery failed", {},
                response);
        return true;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.routed;
    }

    if (!response) {
        return true;
    }
    QJsonObject reply;
    reply.insert(QStringLiteral("kind"),
                 QString::fromLatin1(kExchangePublishResponseKind));
    reply.insert(QStringLiteral("requestId"), static_cast<qint64>(requestId));
    reply.insert(QStringLiteral("ok"), true);
    reply.insert(QStringLiteral("error"), QString());
    reply.insert(QStringLiteral("messageId"),
                 QString::fromStdString(messageId));
    reply.insert(QStringLiteral("delivered"), 1);
    encodeGroupControl(reply, response);
    return true;
}

bool CenterExchangeRouter::handleCrossForward(std::uint64_t clientId,
                                              const Bytes& request,
                                              Bytes* response,
                                              const CenterSendSink& sink) {
    if (!isGroupControl(request)) {
        return false;
    }

    CrossGroupEnvelope envelope;
    if (!decodeCrossForward(request, &envelope)) {
        return false;
    }

    // Only a registered group server may forward a client message to the
    // upper server. The source group is taken from its registration, never
    // from the request.
    std::uint32_t sourceGroupId = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto sender = clientGroups_.find(clientId);
        if (sender != clientGroups_.end()) {
            sourceGroupId = sender->second;
        }
    }
    if (sourceGroupId == 0) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.invalidRequest;
        }
        respondCross(envelope.requestId, false,
                "sender is not a registered group server", {}, response);
        return true;
    }
    envelope.sourceGroupId = sourceGroupId;

    // Resolve the target group: first from the learned template, then from
    // the database. The upper server is the only component that knows the
    // group of every client.
    std::uint32_t targetGroupId = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto cached = targetGroupCache_.find(envelope.targetGuid);
        if (cached != targetGroupCache_.end()) {
            targetGroupId = cached->second;
            ++stats_.crossCacheHits;
        }
    }
    std::shared_ptr<GroupDirectory> directory;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        directory = directory_;
    }
    if (targetGroupId == 0 && directory) {
        GroupPeerInfo target;
        std::string error;
        if (directory->findPeerByGuid(envelope.targetGuid, &target, &error) &&
            target.groupId != 0) {
            targetGroupId = target.groupId;
            std::lock_guard<std::mutex> lock(mutex_);
            targetGroupCache_[envelope.targetGuid] = targetGroupId;
        }
    }

    if (targetGroupId == 0 || targetGroupId == sourceGroupId) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.crossTargetNotFound;
        }
        respondCross(envelope.requestId, false,
                "target group could not be resolved", {}, response);
        return true;
    }

    forward::ForwardingContext forwardContext;
    forwardContext.groupId = sourceGroupId;
    forwardContext.senderGuid = envelope.senderGuid;
    forward::ForwardingRequest forwardRequest;
    forwardRequest.targetGuid = envelope.targetGuid;
    forwardRequest.targetGroupId = targetGroupId;
    const auto decision = forwardingRules_.decide(forwardContext, forwardRequest);
    if (decision.action != forward::ForwardingAction::LocalDeliver ||
        decision.targetConnectionId == 0) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.unregisteredTarget;
        }
        respondCross(envelope.requestId, false,
                "target group server is not available", {}, response);
        return true;
    }
    const std::uint64_t targetConnection = decision.targetConnectionId;

    envelope.messageId = makeMessageId(envelope.requestId);
    envelope.targetGroupId = targetGroupId;

    Bytes deliverWire;
    if (!encodeCrossDeliver(envelope, &deliverWire)) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.invalidRequest;
        }
        respondCross(envelope.requestId, false, "encode cross group deliver failed",
                {}, response);
        return true;
    }

    if (!sink || !sink(targetConnection, deliverWire)) {
        unregisterConnection(targetConnection);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.deliveryFailed;
        }
        respondCross(envelope.requestId, false, "target group server delivery failed",
                {}, response);
        return true;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.crossForwarded;
    }
    if (!response) {
        return true;
    }
    QJsonObject reply;
    reply.insert(QStringLiteral("kind"),
                 QString::fromLatin1(kCrossForwardResponseKind));
    reply.insert(QStringLiteral("requestId"),
                 static_cast<qint64>(envelope.requestId));
    reply.insert(QStringLiteral("ok"), true);
    reply.insert(QStringLiteral("error"), QString());
    reply.insert(QStringLiteral("messageId"),
                 QString::fromStdString(envelope.messageId));
    reply.insert(QStringLiteral("targetGroupId"),
                 static_cast<int>(targetGroupId));
    encodeGroupControl(reply, response);
    return true;
}

bool CenterExchangeRouter::groupServerInfo(std::uint32_t groupId,
                                         GroupServerInfo* out,
                                         bool includeDegraded) const {
    std::lock_guard<std::mutex> lock(mutex_);
    // A group server that was reported as unusable does not receive new
    // members: the clients have to wait until it works again. The members
    // that were dispatched to it before are an exception: they need the
    // address to come back and to tell the upper server that the instance
    // works again.
    if (!includeDegraded &&
        degradedGroups_.find(groupId) != degradedGroups_.end()) {
        return false;
    }
    const auto found = groupServerInfo_.find(groupId);
    if (found == groupServerInfo_.end()) {
        return false;
    }
    if (out) {
        *out = found->second;
    }
    return true;
}

bool CenterExchangeRouter::dispatchTokenMatches(std::uint32_t groupId,
                                               const std::string& token) const {
    if (token.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = groupServerInfo_.find(groupId);
    if (found == groupServerInfo_.end()) {
        return false;
    }
    return found->second.dispatchToken == token;
}

bool CenterExchangeRouter::isReturningMember(std::uint64_t clientId,
                                            std::uint32_t groupId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = authenticatedClients_.find(clientId);
    return found != authenticatedClients_.end() && found->second == groupId;
}

bool CenterExchangeRouter::isDegraded(std::uint32_t groupId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return degradedGroups_.find(groupId) != degradedGroups_.end();
}

void CenterExchangeRouter::rememberClient(std::uint64_t clientId,
                                          std::uint32_t groupId) {
    std::lock_guard<std::mutex> lock(mutex_);
    authenticatedClients_[clientId] = groupId;
}

bool CenterExchangeRouter::handleGroupServerReport(std::uint64_t clientId,
                                                   const Bytes& request,
                                                   Bytes* response) {
    if (!isGroupControl(request)) {
        return false;
    }
    QJsonObject incoming;
    if (!decodeGroupControl(request, &incoming) ||
        incoming.value(QStringLiteral("kind")).toString() !=
            QLatin1String("group.server.report")) {
        return false;
    }
    const auto requestId = static_cast<std::uint64_t>(
        incoming.value(QStringLiteral("requestId")).toVariant().toULongLong());
    const auto host =
        incoming.value(QStringLiteral("host")).toString().toStdString();
    const auto port = static_cast<std::uint16_t>(
        incoming.value(QStringLiteral("port")).toVariant().toUInt());
    const auto reason =
        incoming.value(QStringLiteral("reason")).toString().toStdString();
    const bool available = reason == "available";

    std::uint32_t groupId = 0;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Only an authenticated client may report: otherwise anybody could
        // keep the members of a group away from their group server.
        const auto authenticated = authenticatedClients_.find(clientId);
        if (authenticated == authenticatedClients_.end()) {
            respondReport(requestId, false, "the connection is not authenticated",
                          response);
            return true;
        }
        ++stats_.reportsReceived;

        // The member reports the group it belongs to. The instance may be
        // gone by now, so the group cannot be looked up in the registry of
        // the running instances any more. The report is only accepted when
        // it names the group the connection authenticated for.
        const auto reportedGroupId = static_cast<std::uint32_t>(
            incoming.value(QStringLiteral("groupId")).toVariant().toUInt());
        if (reportedGroupId != 0 && reportedGroupId == authenticated->second) {
            groupId = reportedGroupId;
        } else {
            for (const auto& entry : groupServerInfo_) {
                if (entry.second.host == host && entry.second.port == port &&
                    entry.first == authenticated->second) {
                    groupId = entry.first;
                    break;
                }
            }
        }
        if (groupId == 0) {
            // The instance is unknown: nothing to do, but the report is still
            // counted.
            respondReport(requestId, true, "unknown group server", response);
            return true;
        }

        if (available) {
            changed = degradedGroups_.erase(groupId) > 0;
        } else if (degradedGroups_.insert(groupId).second) {
            changed = true;
            ++stats_.instancesDegraded;
        }
    }

    if (changed) {
        if (available) {
            log("group server of group " + std::to_string(groupId) +
                " works again, the upper server dispatches to it once more");
        } else {
            log("group server of group " + std::to_string(groupId) + " at " +
                host + ":" + std::to_string(port) +
                " was reported as unusable (" + reason +
                "), the upper server stops dispatching to it");
        }
    }

    respondReport(requestId, true, changed ? "state updated" : "state unchanged",
                  response);
    return true;
}

void CenterExchangeRouter::respondReport(std::uint64_t requestId,
                                         bool ok,
                                         const std::string& error,
                                         Bytes* response) const {
    if (!response) {
        return;
    }
    QJsonObject value;
    value.insert(QStringLiteral("kind"),
                 QStringLiteral("group.server.report.resp"));
    value.insert(QStringLiteral("requestId"), static_cast<qint64>(requestId));
    value.insert(QStringLiteral("ok"), ok);
    value.insert(QStringLiteral("error"), QString::fromStdString(error));
    encodeGroupControl(value, response);
}

bool CenterExchangeRouter::handleGroupServerOffline(std::uint64_t clientId,
                                                     const Bytes& request,
                                                     Bytes* response) {
    if (!isGroupControl(request)) {
        return false;
    }
    QJsonObject incoming;
    if (!decodeGroupControl(request, &incoming) ||
        incoming.value(QStringLiteral("kind")).toString() !=
            QLatin1String("group.server.offline")) {
        return false;
    }
    const auto requestId = static_cast<std::uint64_t>(
        incoming.value(QStringLiteral("requestId")).toVariant().toULongLong());

    std::uint32_t groupId = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.offlineReceived;

        // Only a registered group server may announce its own shutdown: the
        // group is taken from the registration of the connection, never from
        // the frame.
        const auto client = clientGroups_.find(clientId);
        if (client == clientGroups_.end()) {
            respondOffline(requestId, false,
                           "the connection is not a group server", response);
            return true;
        }
        groupId = client->second;
        const auto server = groupServers_.find(groupId);
        if (server != groupServers_.end() && server->second == clientId) {
            groupServers_.erase(server);
        }
        groupServerInfo_.erase(groupId);
        clientGroups_.erase(client);
        // The instance is gone on purpose: the group is not degraded, it
        // simply has no group server at the moment. A new instance that
        // registers itself again makes the group dispatchable again.
        degradedGroups_.erase(groupId);
        ++stats_.instancesDrained;
    }

    log("group server of group " + std::to_string(groupId) +
        " goes offline on purpose, the upper server stops dispatching to it");

    respondOffline(requestId, true, "drained", response);
    return true;
}

void CenterExchangeRouter::respondOffline(std::uint64_t requestId,
                                          bool ok,
                                          const std::string& error,
                                          Bytes* response) const {
    if (!response) {
        return;
    }
    QJsonObject value;
    value.insert(QStringLiteral("kind"),
                 QStringLiteral("group.server.offline.resp"));
    value.insert(QStringLiteral("requestId"), static_cast<qint64>(requestId));
    value.insert(QStringLiteral("ok"), ok);
    value.insert(QStringLiteral("error"), QString::fromStdString(error));
    encodeGroupControl(value, response);
}

bool CenterExchangeRouter::hasGroupServer(std::uint32_t groupId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (degradedGroups_.find(groupId) != degradedGroups_.end()) {
        return false;
    }
    return groupServers_.find(groupId) != groupServers_.end();
}

std::vector<std::uint32_t> CenterExchangeRouter::degradedGroups() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::vector<std::uint32_t>(degradedGroups_.begin(),
                                      degradedGroups_.end());
}

CenterExchangeRouter::Stats CenterExchangeRouter::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    Stats result = stats_;
    result.groupServerCount = groupServers_.size();
    return result;
}

} // namespace sc::intermediate
