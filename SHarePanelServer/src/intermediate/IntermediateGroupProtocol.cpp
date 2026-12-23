#include "SharePanel/Intermediate/IntermediateGroupProtocol.h"

#include <algorithm>
#include <utility>

#include <QByteArray>
#include <QJsonArray>
#include <QString>

#include "SharePanel/Group/GroupDirectory.h"
#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/Net/TcpControlChannel.h"

namespace sc::intermediate {
namespace {

// Compares two secrets without an early exit.
bool secretEquals(const std::string& left, const std::string& right) {
    if (left.size() != right.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (std::size_t i = 0; i < left.size(); ++i) {
        diff = static_cast<unsigned char>(diff |
                                         static_cast<unsigned char>(
                                             left[i] ^ right[i]));
    }
    return diff == 0;
}

QJsonObject memberToJson(const IntermediateMember& member) {
    QJsonObject value;
    value.insert(QStringLiteral("guid"), QString::fromStdString(member.guid));
    value.insert(QStringLiteral("name"), QString::fromStdString(member.name));
    value.insert(QStringLiteral("alias"), QString::fromStdString(member.alias));
    value.insert(QStringLiteral("primary"), member.primary);
    value.insert(QStringLiteral("roleId"), static_cast<int>(member.roleId));
    value.insert(QStringLiteral("roleName"), QString::fromStdString(member.roleName));
    return value;
}

} // namespace

// ---------------------------------------------------------------------------
// IntermediateMemberRegistry
// ---------------------------------------------------------------------------

void IntermediateMemberRegistry::join(const std::string& guid,
                                      const std::string& name,
                                      const std::string& alias,
                                      std::uint64_t connectionId,
                                      bool primary,
                                      std::uint32_t roleId,
                                      const std::string& roleName) {
    if (guid.empty()) {
        return;
    }
    IntermediateMember member;
    member.guid = guid;
    member.name = name;
    member.alias = alias.empty() ? name : alias;
    member.connectionId = connectionId;
    member.primary = primary;
    member.roleId = roleId;
    member.roleName = roleName;

    // A member that reconnects replaces its previous session.
    const auto existing = members_.find(guid);
    if (existing != members_.end()) {
        byConnection_.erase(existing->second.connectionId);
    }
    members_[guid] = std::move(member);
    byConnection_[connectionId] = guid;
}

void IntermediateMemberRegistry::leave(std::uint64_t connectionId) {
    const auto it = byConnection_.find(connectionId);
    if (it == byConnection_.end()) {
        return;
    }
    members_.erase(it->second);
    byConnection_.erase(it);
}

bool IntermediateMemberRegistry::find(const std::string& guid,
                                       IntermediateMember* out) const {
    if (guid.empty()) {
        return false;
    }
    const auto it = members_.find(guid);
    if (it == members_.end()) {
        return false;
    }
    if (out) {
        *out = it->second;
    }
    return true;
}

bool IntermediateMemberRegistry::findByConnection(
    std::uint64_t connectionId, IntermediateMember* out) const {
    const auto it = byConnection_.find(connectionId);
    if (it == byConnection_.end()) {
        return false;
    }
    return find(it->second, out);
}

std::vector<IntermediateMember> IntermediateMemberRegistry::onlineMembers(
    const std::string& excludeGuid) const {
    std::vector<IntermediateMember> out;
    for (const auto& entry : members_) {
        if (entry.first == excludeGuid) {
            continue;
        }
        if (entry.second.connectionId == 0) {
            continue;
        }
        out.push_back(entry.second);
    }
    std::sort(out.begin(), out.end(),
              [](const IntermediateMember& left, const IntermediateMember& right) {
                  return left.guid < right.guid;
              });
    return out;
}

// ---------------------------------------------------------------------------
// IntermediateGroupProtocol
// ---------------------------------------------------------------------------

IntermediateGroupProtocol::IntermediateGroupProtocol(
    std::shared_ptr<GroupDirectory> directory,
    std::uint32_t groupId,
    std::string dispatchToken)
    : directory_(std::move(directory)),
      groupId_(groupId),
      dispatchToken_(std::move(dispatchToken)) {
    forwardingRules_.add(
        std::make_unique<forward::GuidGroupForwardingRule>(
            [this](const std::string& guid,
                   forward::ForwardingCandidate* out) {
                IntermediateMember member;
                if (!registry_.find(guid, &member) ||
                    member.connectionId == 0) {
                    return false;
                }
                if (out) {
                    out->guid = member.guid;
                    out->groupId = groupId_;
                    out->connectionId = member.connectionId;
                    out->online = true;
                    out->roleId = member.roleId;
                    out->roleName = member.roleName;
                }
                return true;
            }));
}

void IntermediateGroupProtocol::setSender(Sender sender) {
    sender_ = std::move(sender);
}

void IntermediateGroupProtocol::setCrossGroupForwarder(
    CrossGroupForwarder forwarder) {
    crossGroupForwarder_ = std::move(forwarder);
}

std::size_t IntermediateGroupProtocol::addForwardingRule(
    std::unique_ptr<forward::IForwardingRule> rule) {
    return forwardingRules_.add(std::move(rule));
}

std::size_t IntermediateGroupProtocol::forwardingRuleCount() const {
    return forwardingRules_.size();
}

void IntermediateGroupProtocol::selectForwardingRules(
    std::initializer_list<std::size_t> indexes) {
    forwardingRules_.select(indexes);
}

void IntermediateGroupProtocol::selectForwardingRules(
    const std::vector<std::size_t>& indexes) {
    forwardingRules_.select(indexes);
}

void IntermediateGroupProtocol::selectAllForwardingRules() {
    forwardingRules_.selectAll();
}

bool IntermediateGroupProtocol::admit(const std::string& guid,
                                       const std::string& name,
                                       IntermediateMember* out,
                                       std::string* error) const {
    if (guid.empty()) {
        if (error) {
            *error = "guid must not be empty";
        }
        return false;
    }
    if (!directory_) {
        if (error) {
            *error = "group information is not available";
        }
        return false;
    }

    // The member was authenticated upstream before it was dispatched to this
    // intermediate server, so its member record has to exist already.
    GroupPeerInfo peer;
    std::string lookupError;
    if (!directory_->findPeerByGuid(guid, &peer, &lookupError)) {
        if (error) {
            *error = "member was not dispatched by the server";
        }
        return false;
    }
    if (peer.groupId != groupId_) {
        if (error) {
            *error = "client account does not belong to intermediate server group " +
                     std::to_string(groupId_);
        }
        return false;
    }

    if (out) {
        out->guid = peer.guid;
        out->name = peer.name.empty() ? name : peer.name;
        out->alias = peer.alias.empty() ? out->name : peer.alias;
        out->primary = peer.primary;
        out->roleId = peer.roleId;
        out->roleName = peer.roleName;
    }
    return true;
}

bool IntermediateGroupProtocol::handle(std::uint64_t connectionId,
                                       const Bytes& request,
                                       Bytes* response) {
    if (response) {
        response->clear();
    }

    GroupDataRouting dataRequest;
    Bytes dataBody;
    if (decodeGroupDataMessage(request, &dataRequest, &dataBody)) {
        if (dataRequest.kind != kGroupDataSendRequest) {
            return true;
        }
        return handleData(connectionId, request, response);
    }

    if (!isGroupControl(request)) {
        return false;
    }
    QJsonObject incoming;
    if (!decodeGroupControl(request, &incoming)) {
        return true;
    }

    const auto kind = incoming.value(QStringLiteral("kind")).toString();
    if (kind == QLatin1String(kIntermediateJoinRequest)) {
        return handleJoin(connectionId, incoming, response);
    }
    if (kind == QLatin1String(kIntermediateListRequest)) {
        return handleList(connectionId, incoming, response);
    }
    if (kind == QLatin1String(kIntermediateSendRequest)) {
        return handleSend(connectionId, request, incoming, response);
    }
    // Unknown control frames are left to the caller.
    return false;
}

bool IntermediateGroupProtocol::handleJoin(std::uint64_t connectionId,
                                           const QJsonObject& incoming,
                                           Bytes* response) {
    const auto requestId = static_cast<std::uint64_t>(
        incoming.value(QStringLiteral("requestId")).toVariant().toULongLong());
    const auto guid = incoming.value(QStringLiteral("guid")).toString().toStdString();
    const auto name = incoming.value(QStringLiteral("name")).toString().toStdString();
    const auto token = incoming.value(QStringLiteral("token")).toString().toStdString();

    auto respond = [response, requestId](bool ok, const std::string& error,
                                         const QJsonObject& extra) {
        if (!response) {
            return;
        }
        QJsonObject value = extra;
        value.insert(QStringLiteral("kind"),
                     QString::fromLatin1(kIntermediateJoinResponse));
        value.insert(QStringLiteral("requestId"), static_cast<qint64>(requestId));
        value.insert(QStringLiteral("ok"), ok);
        value.insert(QStringLiteral("error"), QString::fromStdString(error));
        encodeGroupControl(value, response);
    };

    // The dispatch token is handed out by the upper server together with the
    // dispatch instruction.
    if (!dispatchToken_.empty() && !secretEquals(dispatchToken_, token)) {
        respond(false, "invalid dispatch token", {});
        return true;
    }

    IntermediateMember member;
    std::string error;
    if (!admit(guid, name, &member, &error)) {
        respond(false, error, {});
        return true;
    }

    registry_.join(member.guid, member.name, member.alias, connectionId,
                   member.primary, member.roleId, member.roleName);

    QJsonObject extra;
    extra.insert(QStringLiteral("groupId"), static_cast<int>(groupId_));
    extra.insert(QStringLiteral("guid"), QString::fromStdString(member.guid));
    extra.insert(QStringLiteral("name"), QString::fromStdString(member.name));
    extra.insert(QStringLiteral("alias"), QString::fromStdString(member.alias));
    extra.insert(QStringLiteral("primary"), member.primary);
    extra.insert(QStringLiteral("roleId"), static_cast<int>(member.roleId));
    extra.insert(QStringLiteral("roleName"), QString::fromStdString(member.roleName));
    respond(true, {}, extra);
    return true;
}

bool IntermediateGroupProtocol::handleList(std::uint64_t connectionId,
                                           const QJsonObject& incoming,
                                           Bytes* response) {
    const auto requestId = static_cast<std::uint64_t>(
        incoming.value(QStringLiteral("requestId")).toVariant().toULongLong());
    const auto guid = incoming.value(QStringLiteral("guid")).toString().toStdString();

    auto respond = [response, requestId](bool ok, const std::string& error,
                                         const QJsonObject& extra) {
        if (!response) {
            return;
        }
        QJsonObject value = extra;
        value.insert(QStringLiteral("kind"),
                     QString::fromLatin1(kIntermediateListResponse));
        value.insert(QStringLiteral("requestId"), static_cast<qint64>(requestId));
        value.insert(QStringLiteral("ok"), ok);
        value.insert(QStringLiteral("error"), QString::fromStdString(error));
        encodeGroupControl(value, response);
    };

    IntermediateMember requester;
    if (!registry_.findByConnection(connectionId, &requester)) {
        respond(false, "member session is not authenticated", {});
        return true;
    }

    QJsonArray clients;
    for (const auto& member : registry_.onlineMembers(guid)) {
        clients.append(memberToJson(member));
    }
    QJsonObject extra;
    extra.insert(QStringLiteral("clients"), clients);
    respond(true, {}, extra);
    return true;
}

bool IntermediateGroupProtocol::handleSend(std::uint64_t connectionId,
                                           const Bytes& request,
                                           const QJsonObject& incoming,
                                           Bytes* response) {
    const auto requestId = static_cast<std::uint64_t>(
        incoming.value(QStringLiteral("requestId")).toVariant().toULongLong());
    const auto targetGuid =
        incoming.value(QStringLiteral("targetGuid")).toString().toStdString();
    const auto payload = incoming.value(QStringLiteral("payload")).toString().toLatin1();

    auto respond = [response, requestId](bool ok, const std::string& error) {
        if (!response) {
            return;
        }
        QJsonObject value;
        value.insert(QStringLiteral("kind"),
                     QString::fromLatin1(kIntermediateSendResponse));
        value.insert(QStringLiteral("requestId"), static_cast<qint64>(requestId));
        value.insert(QStringLiteral("ok"), ok);
        value.insert(QStringLiteral("error"), QString::fromStdString(error));
        encodeGroupControl(value, response);
    };

    IntermediateMember requester;
    if (!registry_.findByConnection(connectionId, &requester)) {
        respond(false, "member session is not authenticated");
        return true;
    }

    forward::ForwardingContext context;
    context.groupId = groupId_;
    context.senderGuid = requester.guid;
    context.senderRoleId = requester.roleId;
    context.senderRoleName = requester.roleName;
    forward::ForwardingRequest forwardingRequest;
    forwardingRequest.targetGuid = targetGuid;
    const auto decision = forwardingRules_.decide(context, forwardingRequest);
    if (decision.action == forward::ForwardingAction::Reject) {
        respond(false, decision.error.empty() ? "invalid forwarding target"
                                              : decision.error);
        return true;
    }
    if (decision.action == forward::ForwardingAction::UplinkForward) {
        // The target is not a member of this group. Hand the original frame
        // to the upper server, which resolves the target group from the
        // database. The client response is deferred until the upper server
        // answers, so an unreachable target group is reported as a failure.
        if (crossGroupForwarder_) {
            CrossGroupRequest cross;
            cross.connectionId = connectionId;
            cross.requestId = requestId;
            cross.targetGuid = decision.targetGuid;
            cross.sender = requester;
            cross.messageKind = kIntermediateSendRequest;
            cross.originalFrame = request;
            cross.resultHandler =
                [this, connectionId, requestId](bool ok,
                                                const std::string& error) {
                    sendCrossGroupResult(connectionId, requestId,
                                         kIntermediateSendRequest, ok, error);
                };
            if (crossGroupForwarder_(cross)) {
                return true;
            }
        }
        respond(false, "cross group forwarding is not available");
        return true;
    }

    IntermediateMember target;
    if (!registry_.find(decision.targetGuid, &target) ||
        target.connectionId == 0) {
        respond(false, "group delivery failed");
        return true;
    }

    QJsonObject deliver;
    deliver.insert(QStringLiteral("kind"), QString::fromLatin1(kIntermediateDeliver));
    deliver.insert(QStringLiteral("targetGuid"), QString::fromStdString(targetGuid));
    deliver.insert(QStringLiteral("senderGuid"), QString::fromStdString(requester.guid));
    deliver.insert(QStringLiteral("payload"), QString::fromLatin1(payload));
    Bytes wire;
    if (!encodeGroupControl(deliver, &wire)) {
        respond(false, "encode group deliver failed");
        return true;
    }

    const bool delivered = sender_ ? sender_(target.connectionId, wire) : false;
    respond(delivered, delivered ? std::string{} : std::string("group delivery failed"));
    return true;
}

bool IntermediateGroupProtocol::handleData(std::uint64_t connectionId,
                                           const Bytes& request,
                                           Bytes* response) {
    GroupDataRouting routing;
    Bytes body;
    if (!decodeGroupDataMessage(request, &routing, &body)) {
        return true;
    }

    auto respond = [response](std::uint64_t requestId, bool ok,
                              const std::string& error) {
        if (!response) {
            return;
        }
        GroupDataRouting result;
        result.kind = kGroupDataSendResponse;
        result.requestId = requestId;
        result.ok = ok;
        result.error = error;
        Bytes wire;
        if (buildGroupDataMessage(result, {}, &wire)) {
            *response = std::move(wire);
        }
    };

    IntermediateMember requester;
    if (!registry_.findByConnection(connectionId, &requester)) {
        respond(routing.requestId, false, "member session is not authenticated");
        return true;
    }

    forward::ForwardingContext context;
    context.groupId = groupId_;
    context.senderGuid = requester.guid;
    context.senderRoleId = requester.roleId;
    context.senderRoleName = requester.roleName;
    forward::ForwardingRequest forwardingRequest;
    forwardingRequest.targetGuid = routing.targetGuid;
    const auto decision = forwardingRules_.decide(context, forwardingRequest);
    if (decision.action == forward::ForwardingAction::Reject) {
        respond(routing.requestId, false,
                decision.error.empty() ? "invalid forwarding target"
                                       : decision.error);
        return true;
    }
    if (decision.action == forward::ForwardingAction::UplinkForward) {
        if (crossGroupForwarder_) {
            CrossGroupRequest cross;
            cross.connectionId = connectionId;
            cross.requestId = routing.requestId;
            cross.targetGuid = decision.targetGuid;
            cross.sender = requester;
            cross.messageKind = kGroupDataSendRequest;
            cross.originalFrame = request;
            cross.resultHandler =
                [this, connectionId, requestId = routing.requestId](
                    bool ok, const std::string& error) {
                    sendCrossGroupResult(connectionId, requestId,
                                         kGroupDataSendRequest, ok, error);
                };
            if (crossGroupForwarder_(cross)) {
                return true;
            }
        }
        respond(routing.requestId, false,
                "cross group forwarding is not available");
        return true;
    }

    IntermediateMember target;
    if (!registry_.find(decision.targetGuid, &target) ||
        target.connectionId == 0) {
        respond(routing.requestId, false, "group delivery failed");
        return true;
    }

    GroupDataRouting deliver;
    deliver.kind = kGroupDataDeliver;
    deliver.requestId = routing.requestId;
    deliver.senderGuid = requester.guid;
    deliver.targetGuid = routing.targetGuid;
    deliver.application = routing.application;
    Bytes deliverWire;
    if (!buildGroupDataMessage(deliver, body, &deliverWire)) {
        respond(routing.requestId, false, "encode group data deliver failed");
        return true;
    }

    const bool delivered = sender_ ? sender_(target.connectionId, deliverWire) : false;
    respond(routing.requestId, delivered,
            delivered ? std::string{} : std::string("group delivery failed"));
    return true;
}

void IntermediateGroupProtocol::sendCrossGroupResult(
    std::uint64_t connectionId,
    std::uint64_t requestId,
    const std::string& messageKind,
    bool ok,
    const std::string& error) {
    if (!sender_) {
        return;
    }

    Bytes wire;
    if (messageKind == kIntermediateSendRequest) {
        QJsonObject value;
        value.insert(QStringLiteral("kind"),
                     QString::fromLatin1(kIntermediateSendResponse));
        value.insert(QStringLiteral("requestId"), static_cast<qint64>(requestId));
        value.insert(QStringLiteral("ok"), ok);
        value.insert(QStringLiteral("error"), QString::fromStdString(error));
        if (!encodeGroupControl(value, &wire)) {
            return;
        }
    } else if (messageKind == kGroupDataSendRequest) {
        GroupDataRouting result;
        result.kind = kGroupDataSendResponse;
        result.requestId = requestId;
        result.ok = ok;
        result.error = error;
        if (!buildGroupDataMessage(result, {}, &wire)) {
            return;
        }
    } else {
        return;
    }

    sender_(connectionId, wire);
}

} // namespace sc::intermediate
