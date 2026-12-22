#include "SharePanel/Group/GroupProtocol.h"

#include <algorithm>
#include <utility>

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>

#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/Core/ProtocolCodec.h"
#include "SharePanel/Group/GroupAuthExecutor.h"

namespace sc {
namespace {

const QByteArray kMagic(kGroupControlMagic);

QByteArray toQByteArray(const Bytes& bytes) {
    return QByteArray(reinterpret_cast<const char*>(bytes.data()),
                      static_cast<qsizetype>(bytes.size()));
}

Bytes fromQByteArray(const QByteArray& bytes) {
    return Bytes(bytes.begin(), bytes.end());
}

QJsonObject peerToJson(const GroupPeerInfo& peer) {
    QJsonObject value;
    value.insert(QStringLiteral("guid"), QString::fromStdString(peer.guid));
    value.insert(QStringLiteral("name"), QString::fromStdString(peer.name));
    value.insert(QStringLiteral("alias"), QString::fromStdString(peer.alias));
    value.insert(QStringLiteral("groupId"), static_cast<int>(peer.groupId));
    value.insert(QStringLiteral("transport"),
                 QString::fromStdString(groupTransportName(peer.transport)));
    value.insert(QStringLiteral("transportAddress"),
                 QString::fromStdString(peer.transportAddress));
    value.insert(QStringLiteral("udpClientId"),
                 static_cast<int>(peer.udpClientId));
    value.insert(QStringLiteral("tcpConnectionId"),
                 static_cast<qint64>(peer.tcpConnectionId));
    value.insert(QStringLiteral("online"), peer.online);
    value.insert(QStringLiteral("lastSeenUs"),
                 static_cast<qint64>(peer.lastSeenUs));
    value.insert(QStringLiteral("primary"), peer.primary);
    value.insert(QStringLiteral("roleId"), static_cast<int>(peer.roleId));
    value.insert(QStringLiteral("roleName"), QString::fromStdString(peer.roleName));
    return value;
}

bool jsonToPeer(const QJsonValue& value, GroupPeerInfo* peer) {
    if (!value.isObject() || !peer) {
        return false;
    }
    const QJsonObject object = value.toObject();
    peer->guid = object.value(QStringLiteral("guid")).toString().toStdString();
    peer->name = object.value(QStringLiteral("name")).toString().toStdString();
    peer->alias = object.value(QStringLiteral("alias")).toString().toStdString();
    if (peer->alias.empty()) {
        peer->alias = peer->name;
    }
    peer->groupId =
        static_cast<std::uint32_t>(object.value(QStringLiteral("groupId")).toInt());
    const auto transport = object.value(QStringLiteral("transport")).toString();
    if (transport == QLatin1String("Udp")) {
        peer->transport = GroupTransport::Udp;
    } else if (transport == QLatin1String("Tcp")) {
        peer->transport = GroupTransport::Tcp;
    } else if (transport == QLatin1String("Mqtt")) {
        peer->transport = GroupTransport::Mqtt;
    } else if (transport == QLatin1String("WebSocket")) {
        peer->transport = GroupTransport::WebSocket;
    } else {
        peer->transport = GroupTransport::Unknown;
    }
    peer->transportAddress =
        object.value(QStringLiteral("transportAddress")).toString().toStdString();
    peer->udpClientId = static_cast<std::uint32_t>(
        object.value(QStringLiteral("udpClientId")).toInt());
    peer->tcpConnectionId = static_cast<std::uint64_t>(
        object.value(QStringLiteral("tcpConnectionId")).toVariant().toULongLong());
    peer->online = object.value(QStringLiteral("online")).toBool();
    peer->lastSeenUs = static_cast<std::uint64_t>(
        object.value(QStringLiteral("lastSeenUs")).toVariant().toULongLong());
    peer->primary = object.value(QStringLiteral("primary")).toBool();
    peer->roleId = static_cast<std::uint32_t>(
        object.value(QStringLiteral("roleId")).toVariant().toUInt());
    peer->roleName =
        object.value(QStringLiteral("roleName")).toString().toStdString();
    return !peer->guid.empty();
}

PayloadSection makeJsonSection(const QJsonObject& value,
                               PayloadSectionTag tag) {
    const QJsonDocument document(value);
    const QByteArray json = document.toJson(QJsonDocument::Compact);
    PayloadSection section;
    section.header.tag = static_cast<std::uint16_t>(tag);
    section.header.flags = SectionCritical | SectionInline;
    section.header.length = static_cast<std::uint32_t>(json.size());
    section.value.assign(json.begin(), json.end());
    return section;
}

const PayloadSection* findSection(const BusinessPayload& payload,
                                  PayloadSectionTag tag) {
    for (const auto& section : payload.sections) {
        if (section.header.tag == static_cast<std::uint16_t>(tag)) {
            return &section;
        }
    }
    return nullptr;
}

} // namespace

const char* groupTransportName(GroupTransport transport) {
    switch (transport) {
    case GroupTransport::Udp:
        return "Udp";
    case GroupTransport::Tcp:
        return "Tcp";
    case GroupTransport::Mqtt:
        return "Mqtt";
    case GroupTransport::WebSocket:
        return "WebSocket";
    case GroupTransport::Unknown:
        break;
    }
    return "Unknown";
}

bool encodeGroupControl(const QJsonObject& value, Bytes* out) {
    if (!out) {
        return false;
    }
    const QJsonDocument document(value);
    const QByteArray json = document.toJson(QJsonDocument::Compact);
    QByteArray wire = kMagic;
    wire.append(json);
    *out = fromQByteArray(wire);
    return true;
}

bool decodeGroupControl(const Bytes& wire, QJsonObject* out) {
    if (!out) {
        return false;
    }
    const QByteArray data = toQByteArray(wire);
    if (!data.startsWith(kMagic)) {
        return false;
    }
    const QByteArray json = data.mid(kMagic.size());
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(json, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        return false;
    }
    *out = document.object();
    return true;
}

bool isGroupControl(const Bytes& wire) {
    return toQByteArray(wire).startsWith(kMagic);
}

bool buildGroupDataMessage(const GroupDataRouting& routing,
                           const Bytes& body,
                           Bytes* out) {
    if (!out || routing.kind.empty() || body.size() > 0xFFFFFFFFull) {
        return false;
    }

    QJsonObject meta;
    meta.insert(QStringLiteral("kind"), QString::fromStdString(routing.kind));
    if (routing.requestId != 0) {
        meta.insert(QStringLiteral("requestId"),
                    static_cast<qint64>(routing.requestId));
    }
    if (!routing.guid.empty()) {
        meta.insert(QStringLiteral("guid"), QString::fromStdString(routing.guid));
    }
    if (!routing.targetGuid.empty()) {
        meta.insert(QStringLiteral("targetGuid"),
                    QString::fromStdString(routing.targetGuid));
    }
    if (!routing.senderGuid.empty()) {
        meta.insert(QStringLiteral("senderGuid"),
                    QString::fromStdString(routing.senderGuid));
    }
    if (routing.kind == kGroupDataSendResponse) {
        meta.insert(QStringLiteral("ok"), routing.ok);
        meta.insert(QStringLiteral("error"),
                    QString::fromStdString(routing.error));
    }
    if (!routing.application.isEmpty()) {
        meta.insert(QStringLiteral("application"), routing.application);
    }

    BusinessPayload business;
    business.header.encoding = static_cast<std::uint8_t>(PayloadEncoding::Raw);
    business.sections.push_back(
        makeJsonSection(meta, PayloadSectionTag::Meta));

    PayloadSection bodySection;
    bodySection.header.tag =
        static_cast<std::uint16_t>(PayloadSectionTag::Body);
    bodySection.header.flags = SectionCritical | SectionInline;
    bodySection.header.length = static_cast<std::uint32_t>(body.size());
    bodySection.value = body;
    business.sections.push_back(bodySection);

    Message message;
    message.header.type = static_cast<std::uint8_t>(MessageType::Data);
    message.header.delivery =
        static_cast<std::uint8_t>(DeliveryMode::Unicast);
    message.header.qos = static_cast<std::uint8_t>(QosLevel::AckNack);
    message.header.priority = 4;
    message.destination.destinationId = kAllReceivers;
    message.businessPayload = business;

    ProtocolCodec codec;
    const auto encoded = codec.encodeFullMessage(message);
    if (!encoded.ok()) {
        return false;
    }
    *out = encoded.value;
    return true;
}

bool decodeGroupDataMessage(const Bytes& wire,
                            GroupDataRouting* routing,
                            Bytes* body) {
    if (!routing || !body) {
        return false;
    }

    ProtocolCodec codec;
    const auto decoded = codec.decodeFullMessage(wire);
    if (!decoded.ok()) {
        return false;
    }
    const Message& message = decoded.value;
    if (message.header.type !=
        static_cast<std::uint8_t>(MessageType::Data)) {
        return false;
    }

    const PayloadSection* meta =
        findSection(message.businessPayload, PayloadSectionTag::Meta);
    const PayloadSection* payload =
        findSection(message.businessPayload, PayloadSectionTag::Body);
    if (!meta || !payload) {
        return false;
    }

    const QByteArray metaBytes(
        reinterpret_cast<const char*>(meta->value.data()),
        static_cast<qsizetype>(meta->value.size()));
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(metaBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        return false;
    }
    const QJsonObject value = document.object();
    GroupDataRouting parsed;
    parsed.kind = value.value(QStringLiteral("kind")).toString().toStdString();
    if (parsed.kind.rfind("group.data.", 0) != 0) {
        return false;
    }
    parsed.requestId = static_cast<std::uint64_t>(
        value.value(QStringLiteral("requestId")).toVariant().toULongLong());
    parsed.guid =
        value.value(QStringLiteral("guid")).toString().toStdString();
    parsed.targetGuid =
        value.value(QStringLiteral("targetGuid")).toString().toStdString();
    parsed.senderGuid =
        value.value(QStringLiteral("senderGuid")).toString().toStdString();
    parsed.ok = value.value(QStringLiteral("ok")).toBool();
    parsed.error =
        value.value(QStringLiteral("error")).toString().toStdString();
    parsed.application =
        value.value(QStringLiteral("application")).toObject();

    *routing = std::move(parsed);
    *body = payload->value;
    return true;
}

GroupServerController::GroupServerController(
    std::shared_ptr<GroupDirectory> directory,
    GroupSender sender)
    : directory_(std::move(directory)),
      sender_(std::move(sender)),
      sharedState_(groupSharedState()) {}

GroupServerController::GroupServerController(
    std::shared_ptr<GroupDirectory> directory,
    GroupSender sender,
    std::shared_ptr<GroupSharedState> sharedState)
    : directory_(std::move(directory)),
      sender_(std::move(sender)),
      sharedState_(sharedState ? std::move(sharedState) : groupSharedState()) {}

const std::shared_ptr<GroupSharedState>&
GroupServerController::sharedState() const {
    return sharedState_;
}

void GroupServerController::handleDisconnect(GroupTransport transport,
                                             std::uint64_t connectionId) {
    if (!sharedState_) {
        return;
    }
    GroupSessionRecord removed;
    if (!sharedState_->removeSessionByConnection(transport, connectionId,
                                                  &removed)) {
        return;
    }
    // The database keeps a projection of the online members for the
    // administrative views; it has to follow the shared state.
    if (directory_) {
        std::string error;
        directory_->unregister(removed.guid, &error);
    }
}

bool GroupServerController::resolveSession(const std::string& guid,
                                           GroupSessionRecord* session,
                                           GroupPeerInfo* peer,
                                           bool* fromSharedState,
                                           std::string* error) const {
    if (fromSharedState) {
        *fromSharedState = false;
    }
    if (guid.empty()) {
        if (error) {
            *error = "guid must not be empty";
        }
        return false;
    }

    if (sharedState_) {
        GroupSessionRecord found;
        if (sharedState_->findByGuid(guid, &found)) {
            if (fromSharedState) {
                *fromSharedState = true;
            }
            if (session) {
                *session = found;
            }
            if (peer) {
                *peer = groupPeerFromSession(found);
            }
            return true;
        }
    }

    // Fall back to the database projection. It covers sessions established
    // before the shared state was populated, for example by a peer that
    // authenticated through another listener of the same process.
    GroupPeerInfo stored;
    if (!directory_ || !directory_->findPeerByGuid(guid, &stored, error) ||
        !stored.online) {
        return false;
    }
    if (session) {
        GroupSessionRecord fallback;
        fallback.guid = stored.guid;
        fallback.groupId = stored.groupId;
        fallback.displayName = stored.name;
        fallback.alias = stored.alias;
        fallback.transport = stored.transport;
        fallback.route.transport = stored.transport;
        fallback.route.udpClientId = stored.udpClientId;
        fallback.route.tcpConnectionId = stored.tcpConnectionId;
        fallback.lastSeenUs = stored.lastSeenUs;
        *session = fallback;
    }
    if (peer) {
        *peer = stored;
    }
    return true;
}

bool GroupServerController::resolveTargetSession(std::uint32_t requesterGroupId,
                                                  const std::string& targetGuid,
                                                  GroupPeerInfo* target,
                                                  std::string* error) const {
    if (targetGuid.empty()) {
        if (error) {
            *error = "guid must not be empty";
        }
        return false;
    }

    if (sharedState_) {
        GroupSessionRecord found;
        if (sharedState_->findByGuid(targetGuid, &found)) {
            if (found.groupId != requesterGroupId) {
                if (error) {
                    *error = "cross-group delivery denied";
                }
                return false;
            }
            if (target) {
                *target = groupPeerFromSession(found);
            }
            return true;
        }
    }

    if (!directory_) {
        if (error) {
            *error = "group directory is not available";
        }
        return false;
    }
    return directory_->resolveTarget(requesterGroupId, targetGuid, target, error);
}

void GroupServerController::setAuthExecutor(
    std::shared_ptr<GroupAuthExecutor> executor) {
    authExecutor_ = std::move(executor);
}

void GroupServerController::registerSession(const std::string& account,
                                            const GroupPeerInfo& peer,
                                            const GroupRoute& route) {
    if (!sharedState_) {
        return;
    }
    // Register the session in the shared state. The database row written by
    // authenticate() is the online projection of it.
    GroupSessionRecord session;
    session.guid = peer.guid;
    session.groupId = peer.groupId;
    session.account = account;
    session.displayName = peer.name;
    session.alias = peer.alias;
    session.transport = route.transport;
    session.route = route;

    GroupSessionRecord replaced;
    if (sharedState_->upsertSession(session, &replaced) &&
        !replaced.guid.empty() && sender_) {
        // The previous connection of this guid is superseded. Tell it so the
        // client can stop using the stale session.
        QJsonObject notice;
        notice.insert(QStringLiteral("kind"),
                      QString::fromLatin1(kGroupSessionReplaced));
        notice.insert(QStringLiteral("guid"),
                      QString::fromStdString(replaced.guid));
        notice.insert(QStringLiteral("groupId"),
                      static_cast<int>(replaced.groupId));
        Bytes noticeWire;
        if (encodeGroupControl(notice, &noticeWire)) {
            sender_(groupPeerFromSession(replaced), noticeWire);
        }
    }
}

bool GroupServerController::buildAuthResponse(bool ok,
                                              const std::string& error,
                                              const GroupPeerInfo& peer,
                                              std::int64_t requestId,
                                              Bytes* out) {
    if (!out) {
        return false;
    }
    QJsonObject value;
    value.insert(QStringLiteral("kind"), QStringLiteral("group.auth.resp"));
    value.insert(QStringLiteral("requestId"),
                 static_cast<qint64>(requestId));
    value.insert(QStringLiteral("ok"), ok);
    value.insert(QStringLiteral("error"), QString::fromStdString(error));
    if (ok) {
        value.insert(QStringLiteral("groupId"), static_cast<int>(peer.groupId));
        value.insert(QStringLiteral("guid"), QString::fromStdString(peer.guid));
        value.insert(QStringLiteral("name"), QString::fromStdString(peer.name));
        value.insert(QStringLiteral("alias"),
                     QString::fromStdString(peer.alias));
        value.insert(QStringLiteral("primary"), peer.primary);
        value.insert(QStringLiteral("clientRoleId"),
                     static_cast<int>(peer.roleId));
        value.insert(QStringLiteral("clientRoleName"),
                     QString::fromStdString(peer.roleName));
    }
    return encodeGroupControl(value, out);
}

bool GroupServerController::handle(const Bytes& request,
                                   const GroupRoute& route,
                                   Bytes* response,
                                   const GroupResponseSink& deferred) {
    if (response) {
        response->clear();
    }

    GroupDataRouting dataRequest;
    Bytes dataBody;
    if (decodeGroupDataMessage(request, &dataRequest, &dataBody)) {
        if (dataRequest.kind != kGroupDataSendRequest) {
            return true;
        }

        GroupPeerInfo requester;
        std::string error;
        if (!resolveSession(dataRequest.guid, nullptr, &requester, nullptr, &error)) {
            GroupDataRouting failure;
            failure.kind = kGroupDataSendResponse;
            failure.requestId = dataRequest.requestId;
            failure.ok = false;
            failure.error = error;
            Bytes failureWire;
            if (response &&
                buildGroupDataMessage(failure, {}, &failureWire)) {
                *response = std::move(failureWire);
            }
            return true;
        }

        GroupPeerInfo target;
        if (!resolveTargetSession(requester.groupId, dataRequest.targetGuid,
                                   &target, &error)) {
            GroupDataRouting failure;
            failure.kind = kGroupDataSendResponse;
            failure.requestId = dataRequest.requestId;
            failure.ok = false;
            failure.error = error;
            Bytes failureWire;
            if (response &&
                buildGroupDataMessage(failure, {}, &failureWire)) {
                *response = std::move(failureWire);
            }
            return true;
        }

        GroupDataRouting deliver;
        deliver.kind = kGroupDataDeliver;
        deliver.requestId = dataRequest.requestId;
        deliver.senderGuid = dataRequest.guid;
        deliver.targetGuid = dataRequest.targetGuid;
        deliver.application = dataRequest.application;
        Bytes deliverWire;
        if (!buildGroupDataMessage(deliver, dataBody, &deliverWire)) {
            GroupDataRouting failure;
            failure.kind = kGroupDataSendResponse;
            failure.requestId = dataRequest.requestId;
            failure.ok = false;
            failure.error = "encode group data deliver failed";
            Bytes failureWire;
            if (response &&
                buildGroupDataMessage(failure, {}, &failureWire)) {
                *response = std::move(failureWire);
            }
            return true;
        }

        const bool delivered = sender_ ? sender_(target, deliverWire) : false;
        GroupDataRouting result;
        result.kind = kGroupDataSendResponse;
        result.requestId = dataRequest.requestId;
        result.ok = delivered;
        result.error = delivered ? std::string{} : std::string("group delivery failed");
        Bytes resultWire;
        if (response && buildGroupDataMessage(result, {}, &resultWire)) {
            *response = std::move(resultWire);
        }
        return true;
    }

    if (!isGroupControl(request)) {
        return false;
    }

    QJsonObject incoming;
    if (!decodeGroupControl(request, &incoming)) {
        return true;
    }

    const auto kind = incoming.value(QStringLiteral("kind")).toString();
    const auto requestId = static_cast<qint64>(
        incoming.value(QStringLiteral("requestId")).toVariant().toULongLong());

    auto respond = [response, requestId](const QString& responseKind,
                                         bool ok,
                                         const std::string& error,
                                         const QJsonObject& extra) {
        if (!response) {
            return;
        }
        QJsonObject value = extra;
        value.insert(QStringLiteral("kind"), responseKind);
        value.insert(QStringLiteral("requestId"), requestId);
        value.insert(QStringLiteral("ok"), ok);
        value.insert(QStringLiteral("error"), QString::fromStdString(error));
        encodeGroupControl(value, response);
    };

    if (kind == QLatin1String("group.auth.req")) {
        const auto account =
            incoming.value(QStringLiteral("account")).toString().toStdString();
        const auto password =
            incoming.value(QStringLiteral("password")).toString().toStdString();
        const auto guid =
            incoming.value(QStringLiteral("guid")).toString().toStdString();
        const auto name =
            incoming.value(QStringLiteral("name")).toString().toStdString();

        if (authExecutor_ && deferred) {
            // The password derivation is by far the most expensive part of
            // the request, so it runs on a worker thread. The answer travels
            // back through the deferred sink.
            GroupAuthRequest authRequest;
            authRequest.account = account;
            authRequest.password = password;
            authRequest.guid = guid;
            authRequest.name = name;
            authRequest.route = route;

            const bool queued = authExecutor_->submit(
                authRequest,
                [this, requestId, account, route, deferred](
                    const GroupAuthResult& result) {
                    if (result.ok) {
                        registerSession(account, result.peer, route);
                    }
                    Bytes answer;
                    if (buildAuthResponse(result.ok, result.error, result.peer,
                                          requestId, &answer)) {
                        deferred(answer);
                    }
                });
            if (!queued) {
                Bytes answer;
                if (buildAuthResponse(false,
                                      "too many pending authentications",
                                      GroupPeerInfo{}, requestId, &answer) &&
                    response) {
                    *response = std::move(answer);
                }
            }
            return true;
        }

        GroupPeerInfo peer;
        std::string error;
        const bool ok =
            directory_ &&
            directory_->authenticate(account, password, guid, name, route,
                                     &peer, &error);
        if (ok) {
            registerSession(account, peer, route);
        }
        Bytes answer;
        if (buildAuthResponse(ok, error, peer, requestId, &answer) && response) {
            *response = std::move(answer);
        }
        return true;
    }

    if (kind == QLatin1String("group.list.req")) {
        const auto guid =
            incoming.value(QStringLiteral("guid")).toString().toStdString();
        GroupPeerInfo requester;
        std::string error;
        bool fromSharedState = false;
        if (!resolveSession(guid, nullptr, &requester, &fromSharedState, &error)) {
            respond(QStringLiteral("group.list.resp"), false, error, {});
            return true;
        }

        // The member list follows the source of the requester: a session that
        // lives in the shared state is answered from it, a session that only
        // exists in the database projection is answered from the database.
        std::vector<GroupPeerInfo> peers;
        if (fromSharedState) {
            peers = sharedState_->listGroupPeers(requester.groupId, guid);
        } else if (directory_) {
            if (!directory_->listPeers(requester.groupId, guid, &peers, &error)) {
                respond(QStringLiteral("group.list.resp"), false, error, {});
                return true;
            }
        }

        QJsonArray array;
        for (const auto& peer : peers) {
            array.append(peerToJson(peer));
        }
        QJsonObject extra;
        extra.insert(QStringLiteral("clients"), array);
        respond(QStringLiteral("group.list.resp"), true, {}, extra);
        return true;
    }

    if (kind == QLatin1String("group.send.req")) {
        const auto guid =
            incoming.value(QStringLiteral("guid")).toString().toStdString();
        const auto targetGuid =
            incoming.value(QStringLiteral("targetGuid")).toString().toStdString();
        const QByteArray encodedPayload =
            QByteArray::fromBase64(
                incoming.value(QStringLiteral("payload")).toString().toLatin1());

        GroupPeerInfo requester;
        std::string error;
        if (!resolveSession(guid, nullptr, &requester, nullptr, &error)) {
            respond(QStringLiteral("group.send.resp"), false, error, {});
            return true;
        }

        GroupPeerInfo target;
        if (!resolveTargetSession(requester.groupId, targetGuid, &target,
                                   &error)) {
            respond(QStringLiteral("group.send.resp"), false, error, {});
            return true;
        }

        QJsonObject deliver;
        deliver.insert(QStringLiteral("kind"), QStringLiteral("group.deliver"));
        deliver.insert(QStringLiteral("targetGuid"),
                       QString::fromStdString(targetGuid));
        deliver.insert(QStringLiteral("senderGuid"),
                       QString::fromStdString(guid));
        deliver.insert(QStringLiteral("payload"),
                       QString::fromLatin1(encodedPayload.toBase64()));
        Bytes wire;
        if (!encodeGroupControl(deliver, &wire)) {
            respond(QStringLiteral("group.send.resp"), false,
                    "encode group deliver failed", {});
            return true;
        }

        const bool delivered = sender_ ? sender_(target, wire) : false;
        respond(QStringLiteral("group.send.resp"), delivered,
                delivered ? std::string{} : std::string("group delivery failed"),
                {});
        return true;
    }

    return true;
}

GroupClientController::GroupClientController(const GroupClientConfig& config)
    : config_(config) {
    state_.guid = config_.guid;
    state_.name = config_.name;
    state_.alias = config_.name;
    state_.account = config_.account;
}

Bytes GroupClientController::buildAuthRequest() const {
    QJsonObject value;
    value.insert(QStringLiteral("kind"), QStringLiteral("group.auth.req"));
    value.insert(QStringLiteral("requestId"),
                 static_cast<qint64>(requestSequence_.fetch_add(1)));
    value.insert(QStringLiteral("account"),
                 QString::fromStdString(config_.account));
    value.insert(QStringLiteral("password"),
                 QString::fromStdString(config_.password));
    value.insert(QStringLiteral("guid"), QString::fromStdString(config_.guid));
    value.insert(QStringLiteral("name"), QString::fromStdString(config_.name));

    Bytes out;
    encodeGroupControl(value, &out);
    return out;
}

Bytes GroupClientController::buildPeerListRequest() const {
    QJsonObject value;
    value.insert(QStringLiteral("kind"), QStringLiteral("group.list.req"));
    value.insert(QStringLiteral("requestId"),
                 static_cast<qint64>(requestSequence_.fetch_add(1)));
    value.insert(QStringLiteral("guid"), QString::fromStdString(config_.guid));

    Bytes out;
    encodeGroupControl(value, &out);
    return out;
}

Bytes GroupClientController::buildSendRequest(const std::string& targetGuid,
                                              const Bytes& payload) const {
    QJsonObject value;
    value.insert(QStringLiteral("kind"), QStringLiteral("group.send.req"));
    value.insert(QStringLiteral("requestId"),
                 static_cast<qint64>(requestSequence_.fetch_add(1)));
    value.insert(QStringLiteral("guid"), QString::fromStdString(config_.guid));
    value.insert(QStringLiteral("targetGuid"),
                 QString::fromStdString(targetGuid));
    value.insert(QStringLiteral("payload"),
                 QString::fromLatin1(toQByteArray(payload).toBase64()));

    Bytes out;
    encodeGroupControl(value, &out);
    return out;
}

Bytes GroupClientController::buildSendDataRequest(const std::string& targetGuid,
                                                  const Bytes& payload) const {
    GroupDataRouting routing;
    routing.kind = kGroupDataSendRequest;
    routing.requestId = requestSequence_.fetch_add(1);
    routing.guid = config_.guid;
    routing.targetGuid = targetGuid;

    Bytes out;
    buildGroupDataMessage(routing, payload, &out);
    return out;
}

bool GroupClientController::handle(const Bytes& wire) {
    if (!isGroupControl(wire)) {
        GroupDataRouting routing;
        Bytes body;
        if (!decodeGroupDataMessage(wire, &routing, &body)) {
            return false;
        }
        if (routing.kind == kGroupDataDeliver) {
            if (routing.targetGuid != config_.guid) {
                return true;
            }
            if (config_.dataMessageHandler) {
                config_.dataMessageHandler(routing.senderGuid, wire);
            } else if (config_.messageHandler) {
                config_.messageHandler(routing.senderGuid, body);
            }
            return true;
        }
        if (routing.kind == kGroupDataSendResponse) {
            if (config_.sendResultHandler) {
                config_.sendResultHandler(routing.ok, routing.error);
            }
            return true;
        }
        return true;
    }

    QJsonObject value;
    if (!decodeGroupControl(wire, &value)) {
        return true;
    }

    const auto kind = value.value(QStringLiteral("kind")).toString();
    const auto error =
        value.value(QStringLiteral("error")).toString().toStdString();

    if (kind == QLatin1String("group.auth.resp")) {
        const bool ok = value.value(QStringLiteral("ok")).toBool();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_.authenticated = ok;
            if (ok) {
                state_.groupId = static_cast<std::uint32_t>(
                    value.value(QStringLiteral("groupId")).toInt());
                state_.guid =
                    value.value(QStringLiteral("guid")).toString().toStdString();
                state_.name =
                    value.value(QStringLiteral("name")).toString().toStdString();
                state_.alias =
                    value.value(QStringLiteral("alias")).toString().toStdString();
                if (state_.guid.empty()) {
                    state_.guid = config_.guid;
                }
                if (state_.name.empty()) {
                    state_.name = config_.name;
                }
                if (state_.alias.empty()) {
                    state_.alias = state_.name;
                }
            }
        }
        if (config_.authHandler) {
            config_.authHandler(ok, state_.groupId, error);
        }
        return true;
    }

    if (kind == QLatin1String("group.list.resp")) {
        std::vector<GroupPeerInfo> peers;
        const bool ok = value.value(QStringLiteral("ok")).toBool();
        if (ok) {
            const QJsonArray array = value.value(QStringLiteral("clients")).toArray();
            for (const auto& item : array) {
                GroupPeerInfo peer;
                if (jsonToPeer(item, &peer)) {
                    peers.push_back(std::move(peer));
                }
            }
        }
        if (config_.peerListHandler) {
            config_.peerListHandler(peers, error);
        }
        return true;
    }

    if (kind == QLatin1String("group.deliver")) {
        const auto targetGuid =
            value.value(QStringLiteral("targetGuid")).toString().toStdString();
        if (targetGuid != config_.guid) {
            return true;
        }
        const auto senderGuid =
            value.value(QStringLiteral("senderGuid")).toString().toStdString();
        const QByteArray encoded =
            QByteArray::fromBase64(
                value.value(QStringLiteral("payload")).toString().toLatin1());
        if (config_.messageHandler) {
            config_.messageHandler(senderGuid, fromQByteArray(encoded));
        }
        return true;
    }

    if (kind == QLatin1String("group.send.resp")) {
        if (config_.sendResultHandler) {
            config_.sendResultHandler(value.value(QStringLiteral("ok")).toBool(),
                                      error);
        }
        return true;
    }

    if (kind == QLatin1String(kGroupSessionReplaced)) {
        // A newer session of the same guid took over. The connection that
        // receives this notice is no longer the active one.
        {
            std::lock_guard<std::mutex> lock(mutex_);
            state_.authenticated = false;
        }
        if (config_.sessionReplacedHandler) {
            config_.sessionReplacedHandler(
                value.value(QStringLiteral("guid")).toString().toStdString());
        }
        return true;
    }

    return true;
}

GroupClientState GroupClientController::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

} // namespace sc
