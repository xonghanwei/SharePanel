#include "SharePanel/Group/GroupProtocol.h"

#include <algorithm>
#include <utility>

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>

#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/Core/ProtocolCodec.h"

namespace sc {

using sp_index_type = decltype(QByteArray().size());

namespace {

const QByteArray kMagic(kGroupControlMagic);

QByteArray toQByteArray(const Bytes& bytes) {
    return QByteArray(reinterpret_cast<const char*>(bytes.data()),
                      static_cast<sp_index_type>(bytes.size()));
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
        static_cast<sp_index_type>(meta->value.size()));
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
                state_.roleId = static_cast<std::uint32_t>(
                    value.value(QStringLiteral("clientRoleId"))
                        .toVariant()
                        .toUInt());
                state_.roleName =
                    value.value(QStringLiteral("clientRoleName"))
                        .toString()
                        .toStdString();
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
