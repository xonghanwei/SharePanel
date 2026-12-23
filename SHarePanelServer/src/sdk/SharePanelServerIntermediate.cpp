// Server side glue of the intermediate server (分组服务器 = 中间服务器).
//
// SharePanelServerSdk.cpp is generated from the upstream repository by
// tools/split_sdk_sources.py, so everything that only exists in the server
// project lives in this file, which the script never touches.
#include "SharePanel/SDK/SharePanelServerSdk.h"

#include <utility>

#include <QJsonObject>

#include "SharePanel/Group/GroupDirectory.h"
#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/Intermediate/CenterClient.h"
#include "SharePanel/Intermediate/CrossGroupProtocol.h"
#include "SharePanel/Intermediate/ExchangeHandler.h"
#include "SharePanel/Intermediate/ExchangePolicy.h"
#include "SharePanel/Intermediate/ExchangeUplink.h"
#include "SharePanel/Intermediate/IntermediateGroupProtocol.h"
#include "SharePanel/Intermediate/IntermediateServerRuntime.h"
#include "SharePanel/Net/TcpControlChannel.h"

namespace sc::sdk {
namespace {

Bytes decodeBase64(const QString& encoded) {
    return qByteArrayToBytes(QByteArray::fromBase64(encoded.toLatin1()));
}

// The members of the group that the selector picks.
//
// The selector is validated by the exchange policy before it reaches this
// function. Unknown selectors resolve to no member rather than silently
// broadcasting to everybody.
std::vector<intermediate::IntermediateMember> selectMembers(
    const intermediate::IntermediateMemberRegistry& registry,
    const std::string& selector) {
    const std::vector<intermediate::IntermediateMember> members =
        registry.onlineMembers({});
    if (selector == intermediate::kExchangeSelectorAllOnline) {
        return members;
    }
    if (selector == intermediate::kExchangeSelectorPrimary ||
        selector == intermediate::kExchangeSelectorSecondary) {
        const bool wantPrimary =
            selector == intermediate::kExchangeSelectorPrimary;
        std::vector<intermediate::IntermediateMember> selected;
        for (const auto& member : members) {
            if (member.primary == wantPrimary) {
                selected.push_back(member);
            }
        }
        return selected;
    }

    std::uint32_t roleId = 0;
    if (intermediate::parseExchangeRoleIdSelector(selector, &roleId)) {
        std::vector<intermediate::IntermediateMember> selected;
        for (const auto& member : members) {
            if (member.roleId == roleId) {
                selected.push_back(member);
            }
        }
        return selected;
    }

    std::string roleName;
    if (intermediate::parseExchangeRoleNameSelector(selector, &roleName)) {
        std::vector<intermediate::IntermediateMember> selected;
        for (const auto& member : members) {
            if (member.roleName == roleName) {
                selected.push_back(member);
            }
        }
        return selected;
    }
    return {};
}

// Restores an exchange payload for one member: the central server only names
// the exchange and the selector, the group server turns it into the frame
// that its own members understand.
bool buildExchangeMemberFrame(const std::string& messageId,
                               const std::string& exchange,
                               const std::string& payloadType,
                               std::uint32_t sourceGroupId,
                               std::uint32_t targetGroupId,
                               const intermediate::IntermediateMember& member,
                               const Bytes& payload,
                               Bytes* out) {
    GroupDataRouting routing;
    routing.kind = kGroupDataDeliver;
    routing.requestId = 0;
    routing.targetGuid = member.guid;
    routing.application.insert(QStringLiteral("messageId"),
                                QString::fromStdString(messageId));
    routing.application.insert(QStringLiteral("exchange"),
                                QString::fromStdString(exchange));
    routing.application.insert(QStringLiteral("payloadType"),
                                QString::fromStdString(payloadType));
    routing.application.insert(QStringLiteral("sourceGroupId"),
                                static_cast<int>(sourceGroupId));
    routing.application.insert(QStringLiteral("targetGroupId"),
                                static_cast<int>(targetGroupId));
    return buildGroupDataMessage(routing, payload, out);
}

// Restores a cross group frame that the central server forwarded: the group
// information is dropped again and the original client frame is rebuilt for
// the member of this group.
bool buildRestoredMemberFrame(const intermediate::CrossGroupEnvelope& envelope,
                               const intermediate::IntermediateMember& member,
                               Bytes* out) {
    if (envelope.messageKind == kGroupDataSendRequest) {
        GroupDataRouting routing;
        Bytes body;
        if (!decodeGroupDataMessage(envelope.originalFrame, &routing, &body)) {
            return false;
        }
        GroupDataRouting deliver;
        deliver.kind = kGroupDataDeliver;
        deliver.requestId = routing.requestId;
        // The identity of the sender comes from the session of the upper
        // server, never from the frame of the client.
        deliver.senderGuid = envelope.senderGuid;
        deliver.targetGuid = member.guid;
        deliver.application = routing.application;
        return buildGroupDataMessage(deliver, body, out);
    }

    QJsonObject original;
    if (!decodeGroupControl(envelope.originalFrame, &original)) {
        return false;
    }
    QJsonObject deliver;
    deliver.insert(QStringLiteral("kind"),
                   QString::fromLatin1(intermediate::kIntermediateDeliver));
    deliver.insert(QStringLiteral("targetGuid"),
                   QString::fromStdString(member.guid));
    deliver.insert(QStringLiteral("senderGuid"),
                   QString::fromStdString(envelope.senderGuid));
    deliver.insert(QStringLiteral("payload"),
                   original.value(QStringLiteral("payload")).toString());
    return encodeGroupControl(deliver, out);
}

} // namespace

// ---------------------------------------------------------------------------
// IntermediateServerHandle
// ---------------------------------------------------------------------------

IntermediateServerHandle::IntermediateServerHandle(
    std::shared_ptr<intermediate::IntermediateServerRuntime> impl)
    : impl_(std::move(impl)) {}

void IntermediateServerHandle::setDataHandler(TcpDataHandler handler) {
    if (!impl_ || !impl_->raw()) {
        return;
    }
    // The SDK hands the payload as bytes, the channel delivers it as a byte
    // array.
    impl_->raw()->setDataHandler(
        [handler](quint64 clientId, const QByteArray& payload) {
            if (handler) {
                handler(clientId, qByteArrayToBytes(payload));
            }
        });
}

void IntermediateServerHandle::setDataObserver(TcpDataHandler handler) {
    if (!impl_ || !impl_->raw()) {
        return;
    }
    impl_->raw()->setDataObserver(
        [handler](quint64 clientId, const QByteArray& payload) {
            if (handler) {
                handler(clientId, qByteArrayToBytes(payload));
            }
        });
}

void IntermediateServerHandle::setUplinkDataObserver(TcpDataHandler handler) {
    if (!impl_) {
        return;
    }
    impl_->setUplinkDataObserver(
        [handler](quint64 clientId, const QByteArray& payload) {
            if (handler) {
                handler(clientId, qByteArrayToBytes(payload));
            }
        });
}

void IntermediateServerHandle::setErrorHandler(TcpErrorHandler handler) {
    if (impl_ && impl_->raw()) {
        impl_->raw()->setErrorHandler(std::move(handler));
    }
}

Result IntermediateServerHandle::sendTo(std::uint64_t clientId,
                                        const Bytes& payload) {
    if (!impl_) {
        return {Status::InvalidArgument, "intermediate server is not running"};
    }
    if (!impl_->sendTo(clientId, payload)) {
        return {Status::InvalidArgument, "unknown client id"};
    }
    return {};
}

Result IntermediateServerHandle::broadcast(const Bytes& payload) {
    if (!impl_) {
        return {Status::InvalidArgument, "intermediate server is not running"};
    }
    if (!impl_->broadcast(payload)) {
        return {Status::InternalError, "broadcast failed"};
    }
    return {};
}

Result IntermediateServerHandle::close() {
    if (!impl_) {
        return {};
    }
    impl_->close();
    return {};
}

void IntermediateServerHandle::notifyOffline(
    std::function<void(bool ok, const std::string& error)> handler) {
    if (!impl_) {
        if (handler) {
            handler(false, "intermediate server is not running");
        }
        return;
    }
    impl_->notifyOffline(std::move(handler));
}

IntermediateServerStats IntermediateServerHandle::stats() const {
    IntermediateServerStats out;
    if (!impl_) {
        return out;
    }
    const auto runtimeStats = impl_->stats();
    out.groupId = runtimeStats.groupId;
    out.clientCount = runtimeStats.clientCount;
    out.maxClientCount = runtimeStats.maxClientCount;
    out.memberCount = runtimeStats.memberCount;
    out.groupDeliveries = runtimeStats.groupDeliveries;
    out.groupDeliveryFailures = runtimeStats.groupDeliveryFailures;
    out.uplinkPublished = runtimeStats.uplinkPublished;
    out.uplinkRejected = runtimeStats.uplinkRejected;
    out.uplinkFailed = runtimeStats.uplinkFailed;
    out.uplinkAccepted = runtimeStats.uplinkAccepted;
    out.uplinkRateLimited = runtimeStats.uplinkRateLimited;
    out.uplinkInvalid = runtimeStats.uplinkInvalid;
    out.uplinkQueueFull = runtimeStats.uplinkQueueFull;
    out.uplinkPending = runtimeStats.uplinkPending;
    out.uplinkConnected = runtimeStats.uplinkConnected;
    return out;
}

TcpServerChannel* IntermediateServerHandle::raw() const {
    return impl_ ? impl_->raw() : nullptr;
}

// ---------------------------------------------------------------------------
// SharePanelServerSdk::startIntermediateServer
// ---------------------------------------------------------------------------

Result SharePanelServerSdk::startIntermediateServer(
    const IntermediateServerOptions& options,
    IntermediateServerHandle* out) {
    if (!out) {
        return {Status::InvalidArgument, "out must not be null"};
    }
    *out = IntermediateServerHandle{};
    if (options.groupId == 0) {
        return {Status::InvalidArgument, "group id must not be zero"};
    }
    if (options.clientPort == 0) {
        return {Status::InvalidArgument, "client port must not be zero"};
    }
    if (options.uplinkEnabled && options.centerClientHost.empty()) {
        return {Status::InvalidArgument,
                "center client host must not be empty when uplink is enabled"};
    }
    if (options.uplinkEnabled && options.centerAuthRole.empty() &&
        options.dispatchToken.empty()) {
        return {Status::InvalidArgument,
                "dispatch token is required for management binding promotion"};
    }
    if (!options.groupServer.enabled) {
        return {Status::InvalidArgument,
                "the group database of the group server must be enabled"};
    }

    std::string dbError;
    auto directory = GroupDirectory::open(
        options.groupServer.databaseStoreOptions(), &dbError);
    if (!directory) {
        return {Status::DatabaseError, dbError};
    }

    auto server = std::make_shared<TcpServerChannel>();
    server->setMaxClientCount(options.maxClientCount);
    server->setMaxFrameBytes(options.maxFrameBytes);
    server->setMaxPendingFramesPerClient(options.maxPendingFramesPerClient);
    server->setMaxPendingBytesPerClient(options.maxPendingBytesPerClient);
    server->setHeartbeatReplyEnabled(options.heartbeatReplyEnabled);
    server->setHeartbeatReplySuffix(options.heartbeatReplySuffix);

    auto runtime = std::make_shared<intermediate::IntermediateServerRuntime>(
        server, options.groupId);
    auto protocol = std::make_shared<intermediate::IntermediateGroupProtocol>(
        directory, options.groupId, options.dispatchToken);
    runtime->setGroupProtocol(protocol);
    protocol->setSender([server, runtime](std::uint64_t connectionId,
                                          const Bytes& wire) {
        const bool delivered =
            server->sendToClient(connectionId, bytesToQByteArray(wire));
        runtime->noteGroupDelivery(delivered);
        return delivered;
    });

    std::shared_ptr<intermediate::CenterClient> center;
    std::shared_ptr<intermediate::ExchangeUplink> uplink;

    if (options.uplinkEnabled) {
        intermediate::IntermediateUplinkConfig uplinkConfig;
        uplinkConfig.host = options.centerHost;
        uplinkConfig.port = options.centerPort;
        uplinkConfig.account = options.centerAccount;
        uplinkConfig.password = options.centerPassword;
        uplinkConfig.guid = options.centerGuid;
        uplinkConfig.name = options.centerName.empty()
                                ? ("sharepanel-group-" +
                                   std::to_string(options.groupId))
                                : options.centerName;
        uplinkConfig.authRole = options.centerAuthRole;
        uplinkConfig.clientHost = options.centerClientHost;
        uplinkConfig.clientPort = options.clientPort;
        uplinkConfig.dispatchToken = options.dispatchToken;
        uplinkConfig.sourceGroupId = options.groupId;
        uplinkConfig.connectTimeoutMs =
            static_cast<int>(options.uplinkConnectTimeoutMs);
        uplinkConfig.responseTimeoutMs =
            static_cast<int>(options.uplinkResponseTimeoutMs);
        uplinkConfig.maxPendingRequests = options.uplinkQueueLimit;

        center = std::make_shared<intermediate::CenterClient>(uplinkConfig);
        uplink = std::make_shared<intermediate::ExchangeUplink>(
            center, options.uplinkQueueLimit, options.maxPayloadBytes,
            options.rateLimitPerMin);
        for (const auto& channel : options.exchangeChannels) {
            intermediate::ExchangeChannel cached;
            cached.exchangeId = channel.exchangeId;
            cached.enabled = channel.enabled;
            cached.allowedTypes = channel.allowedTypes;
            cached.maxPayloadBytes = channel.maxPayloadBytes;
            cached.defaultSelector = channel.defaultSelector;
            cached.rateLimitPerMin = channel.rateLimitPerMin;
            uplink->policy().upsert(cached);
        }
        // A message whose target lives in another group is handed to the
        // upper server, which resolves the target group from the database.
        protocol->setCrossGroupForwarder(
            [center](const intermediate::IntermediateGroupProtocol::
                          CrossGroupRequest& request) {
                center->forwardCrossGroup(
                    request.sender.guid, request.targetGuid,
                    request.messageKind, request.originalFrame, request.requestId,
                    [request](std::uint64_t, const intermediate::CenterForwardResult& result) {
                        request.resultHandler(result.ok, result.error);
                    });
                return true;
            });

        // The central server delivers the payloads of the exchange channels to
        // the members of this group.
        center->setDeliverHandler([protocol, runtime, server](const Bytes& wire) {
            QJsonObject value;
            if (!decodeGroupControl(wire, &value) ||
                value.value(QStringLiteral("kind")).toString() !=
                    QLatin1String(intermediate::kExchangeDeliverKind)) {
                return;
            }
            const auto messageId =
                value.value(QStringLiteral("messageId")).toString().toStdString();
            const auto exchange =
                value.value(QStringLiteral("exchange")).toString().toStdString();
            const auto payloadType =
                value.value(QStringLiteral("payloadType")).toString().toStdString();
            const auto selector =
                value.value(QStringLiteral("selector")).toString().toStdString();
            const auto sourceGroupId = static_cast<std::uint32_t>(
                value.value(QStringLiteral("sourceGroupId")).toVariant().toUInt());
            const auto targetGroupId = static_cast<std::uint32_t>(
                value.value(QStringLiteral("targetGroupId")).toVariant().toUInt());
            const Bytes payload =
                decodeBase64(value.value(QStringLiteral("payload")).toString());

            for (const auto& member : selectMembers(protocol->registry(),
                                                  selector)) {
                Bytes memberWire;
                if (!buildExchangeMemberFrame(messageId, exchange, payloadType,
                                             sourceGroupId, targetGroupId,
                                             member, payload, &memberWire)) {
                    continue;
                }
                if (server->sendToClient(member.connectionId,
                                        bytesToQByteArray(memberWire))) {
                    runtime->noteGroupDelivery(true);
                } else {
                    runtime->noteGroupDelivery(false);
                }
            }
        });

        // A client of the upper server may address this group server itself
        // with a group.data.req; the central server routes the resulting
        // group.data.deliver frame to our uplink connection.
        center->setGroupDataHandler([runtime](const Bytes& body,
                                              const std::string& senderGuid) {
            runtime->noteUplinkData(body, senderGuid);
        });

        // The central server forwards the messages of the members whose
        // target lives in another group.
        center->setCrossDeliverHandler([protocol, server](const Bytes& wire) {
            intermediate::CrossGroupEnvelope envelope;
            if (!decodeCrossDeliver(wire, &envelope)) {
                return;
            }
            intermediate::IntermediateMember member;
            if (envelope.targetGuid.empty() ||
                !protocol->registry().find(envelope.targetGuid, &member)) {
                return;
            }
            Bytes memberWire;
            if (!buildRestoredMemberFrame(envelope, member, &memberWire)) {
                return;
            }
            server->sendToClient(member.connectionId,
                                 bytesToQByteArray(memberWire));
        });

        center->start();
    }

    // The handler exists even without an uplink: it answers the publish
    // requests of the members with a clear error instead of leaving them
    // without an answer.
    auto exchangeHandler = std::make_shared<intermediate::ExchangeHandler>(
        protocol, uplink, options.groupId);
    runtime->setExchangeHandler(exchangeHandler);

    // The group protocol answers the members, the exchange handler consumes
    // the publish requests of the members.
    server->setDataHandler(
        [protocol, exchangeHandler, server](std::uint64_t clientId,
                                            const QByteArray& payload) {
            const Bytes bytes = qByteArrayToBytes(payload);
            if (exchangeHandler) {
                const intermediate::ExchangeResponseSink sink =
                    [server](std::uint64_t target, const Bytes& wire) {
                        server->sendToClient(target, bytesToQByteArray(wire));
                    };
                if (exchangeHandler->handle(clientId, bytes, sink)) {
                    return;
                }
            }
            Bytes response;
            if (protocol->handle(clientId, bytes, &response) &&
                !response.empty()) {
                server->sendToClient(clientId, bytesToQByteArray(response));
            }
        });
    server->setDisconnectHandler(
        [protocol](std::uint64_t clientId) {
            protocol->registry().leave(clientId);
        });

    if (!server->start(options.clientPort)) {
        return {Status::InternalError, "group server start failed"};
    }

    *out = IntermediateServerHandle(runtime);
    return {};
}

} // namespace sc::sdk
