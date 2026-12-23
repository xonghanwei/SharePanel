// Group server entry point of the server SDK.
//
// SharePanelServerSdk.cpp is generated from the upstream repository by
// tools/split_sdk_sources.py, so the parts that only exist in the server
// project live in their own files, which the script never touches.
//
// This file provides the TCP group server of the upper server: it registers
// the group servers that uplink to it and routes the cross group traffic.
#include "SharePanel/SDK/SharePanelServerSdk.h"

#include <utility>

#include <QJsonObject>

#include "SharePanel/Group/GroupAuthExecutor.h"
#include "SharePanel/Group/GroupDirectory.h"
#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/Intermediate/CenterClient.h"
#include "SharePanel/Intermediate/CenterExchangeRouter.h"
#include "SharePanel/Intermediate/CrossGroupProtocol.h"
#include "SharePanel/Net/TcpControlChannel.h"

namespace sc::sdk {
namespace {

// Returns the kind of the frame when it is one of the cross group frames of
// the upper server, an empty string otherwise.
// The kind of a group control frame, empty when the frame is none.
std::string groupFrameKind(const Bytes& bytes) {
    if (!isGroupControl(bytes)) {
        return {};
    }
    QJsonObject decoded;
    if (!decodeGroupControl(bytes, &decoded)) {
        return {};
    }
    return decoded.value(QStringLiteral("kind")).toString().toStdString();
}

// The cross group frames belong to the exchange router: the group controller
// does not know them.
bool isExchangeFrame(const std::string& kind) {
    return kind == intermediate::kExchangePublishRequestKind ||
           kind == intermediate::kCrossForwardRequestKind;
}

} // namespace

Result SharePanelServerSdk::startTcpServer(const TcpServerOptions& options,
                                           TcpServerHandle* out) {
    if (!out) {
        return {Status::InvalidArgument, "out must not be null"};
    }
    *out = TcpServerHandle{};
    if (options.port == 0) {
        return {Status::InvalidArgument, "port must not be zero"};
    }

    std::string dbError;
    auto directory = GroupDirectory::open(
        options.groupServer.databaseStoreOptions(), &dbError);
    if (options.groupServer.enabled && !directory) {
        return {Status::DatabaseError, dbError};
    }

    auto server = std::make_shared<TcpServerChannel>();
    server->setMaxClientCount(options.maxClientCount);
    server->setMaxFrameBytes(options.maxFrameBytes);
    server->setMaxPendingFramesPerClient(options.maxPendingFramesPerClient);
    server->setMaxPendingBytesPerClient(options.maxPendingBytesPerClient);
    server->setHeartbeatReplyEnabled(options.heartbeatReplyEnabled);
    server->setHeartbeatReplySuffix(options.heartbeatReplySuffix);

    // The upper server keeps one group server per group and routes the cross
    // group traffic to it.
    std::shared_ptr<intermediate::CenterExchangeRouter> exchangeRouter;
    if (directory) {
        exchangeRouter = std::make_shared<intermediate::CenterExchangeRouter>();
        exchangeRouter->setGroupServerAccounts(options.groupServerAccounts);
        exchangeRouter->setDirectory(directory);
        if (options.groupServerEventHandler) {
            exchangeRouter->setLogHandler(options.groupServerEventHandler);
        }
    }

    std::shared_ptr<GroupServerController> groupServer;
    if (directory) {
        auto serverPtr = server;
        groupServer = std::make_shared<GroupServerController>(
            directory,
            [serverPtr](const GroupPeerInfo& target, const Bytes& payload) {
                if (target.transport != GroupTransport::Tcp) {
                    return false;
                }
                return serverPtr->sendToClient(target.tcpConnectionId,
                                               bytesToQByteArray(payload));
            },
            options.groupServer.sharedState);
        if (options.groupServer.authExecutorThreads > 0) {
            // The credential check runs on a worker thread; the answer is
            // marshalled back to the network thread by sendToClient().
            groupServer->setAuthExecutor(std::make_shared<GroupAuthExecutor>(
                directory, options.groupServer.authExecutorThreads,
                options.groupServer.authExecutorQueue));
        }
        // A closed connection releases the group session so the member stops
        // being listed as online.
        server->setDisconnectHandler([groupServer, exchangeRouter](
                                         quint64 clientId) {
            groupServer->handleDisconnect(GroupTransport::Tcp, clientId);
            if (exchangeRouter) {
                exchangeRouter->unregisterConnection(clientId);
            }
        });
    }

    const intermediate::CenterSendSink sink =
        [server](std::uint64_t clientId, const Bytes& payload) {
            return server->sendToClient(clientId, bytesToQByteArray(payload));
        };

    server->setDataHandler(
        [server, groupServer, exchangeRouter, sink, directory,
         userHandler = options.dataHandler](quint64 clientId,
                                           const QByteArray& payload) {
            const Bytes bytes = qByteArrayToBytes(payload);
            if (exchangeRouter) {
                // The cross group frames belong to the exchange router: the
                // group controller does not know them.
                const std::string frameKind = groupFrameKind(bytes);
                if (isExchangeFrame(frameKind)) {
                    Bytes response;
                    bool handled = false;
                    if (frameKind == intermediate::kExchangePublishRequestKind) {
                        handled = exchangeRouter->handlePublish(
                            clientId, bytes, &response, sink);
                    } else {
                        handled = exchangeRouter->handleCrossForward(
                            clientId, bytes, &response, sink);
                    }
                    if (handled) {
                        if (!response.empty()) {
                            server->sendToClient(clientId,
                                                 bytesToQByteArray(response));
                        }
                        return;
                    }
                }
                // A member reports that a group server cannot be used.
                if (frameKind == "group.server.report") {
                    Bytes response;
                    if (exchangeRouter->handleGroupServerReport(
                            clientId, bytes, &response)) {
                        if (!response.empty()) {
                            server->sendToClient(clientId,
                                                 bytesToQByteArray(response));
                        }
                        return;
                    }
                }
                // A group server announces that it goes offline on purpose.
                if (frameKind == "group.server.offline") {
                    Bytes response;
                    if (exchangeRouter->handleGroupServerOffline(
                            clientId, bytes, &response)) {
                        if (!response.empty()) {
                            server->sendToClient(clientId,
                                                 bytesToQByteArray(response));
                        }
                        return;
                    }
                }
            }
            if (groupServer) {
                GroupRoute route;
                route.transport = GroupTransport::Tcp;
                route.tcpConnectionId = clientId;
                Bytes response;
                // The sink carries the answers that are produced after
                // handle() returned, for example an asynchronous
                // authentication.
                const sc::GroupResponseSink deferred =
                    [server, clientId](const Bytes& answer) {
                        server->sendToClient(clientId,
                                             bytesToQByteArray(answer));
                    };
                if (groupServer->handle(bytes, route, &response, deferred)) {
                    if (exchangeRouter) {
                        // A group server registers itself with its uplink
                        // account; a member is told where to connect.
                        QJsonObject request;
                        QJsonObject reply;
                        if (decodeGroupControl(bytes, &request) &&
                            decodeGroupControl(response, &reply) &&
                            request.value(QStringLiteral("kind")).toString() ==
                                QLatin1String("group.auth.req") &&
                            reply.value(QStringLiteral("ok")).toBool()) {
                            const bool explicitGroupServer =
                                request.value(QStringLiteral("role"))
                                    .toString() ==
                                QLatin1String("group_server");
                            const auto authAccount =
                                request.value(QStringLiteral("account"))
                                    .toString()
                                    .toStdString();
                            const auto authGuid =
                                request.value(QStringLiteral("guid"))
                                    .toString()
                                    .toStdString();
                            const auto clientRoleName =
                                reply.value(QStringLiteral("clientRoleName"))
                                    .toString()
                                    .toStdString();
                            const auto clientHost =
                                request.value(QStringLiteral("clientHost"))
                                    .toString()
                                    .toStdString();
                            const auto clientPort =
                                request.value(QStringLiteral("clientPort"))
                                    .toVariant()
                                    .toUInt();
                            const auto dispatchToken =
                                request.value(QStringLiteral("dispatchToken"))
                                    .toString()
                                    .toStdString();

                            // A management-role client that is explicitly
                            // bound in group_servers becomes the group server
                            // of its own group. It must provide the ingress
                            // address and dispatch token just like an uplink
                            // group server, otherwise clients cannot reach it.
                            bool promotedGroupServer = false;
                            if (!explicitGroupServer &&
                                clientRoleName == kManagementRoleName &&
                                directory && !authAccount.empty() &&
                                !authGuid.empty() && !clientHost.empty() &&
                                clientPort != 0 && !dispatchToken.empty()) {
                                const auto groupId =
                                    static_cast<std::uint32_t>(
                                        reply.value(QStringLiteral("groupId"))
                                            .toVariant()
                                            .toUInt());
                                std::string bindingError;
                                if (groupId != 0 &&
                                    directory->isGroupServerBinding(
                                        groupId, authAccount, authGuid,
                                        &bindingError)) {
                                    promotedGroupServer =
                                        exchangeRouter->registerFromAuth(
                                            clientId, bytes, response, true);
                                }
                            }

                            if (explicitGroupServer) {
                                exchangeRouter->registerFromAuth(
                                    clientId, bytes, response);
                            } else if (!promotedGroupServer) {
                                const auto groupId = static_cast<std::uint32_t>(
                                    reply.value(QStringLiteral("groupId"))
                                        .toVariant()
                                        .toUInt());
                                // Only an authenticated member may report
                                // the state of a group server.
                                // A member that was dispatched to the instance
                                // before may come back even when the group was
                                // reported as unusable: the connection that
                                // already authenticated for the group, or the
                                // dispatch token the member still holds, prove
                                // that it belongs to the group. It needs the
                                // address to come back, otherwise it could
                                // never tell the upper server that the
                                // instance works again.
                                const bool returning =
                                    exchangeRouter->isReturningMember(clientId,
                                                                      groupId);
                                exchangeRouter->rememberClient(clientId,
                                                               groupId);
                                const bool mayComeBack =
                                    returning ||
                                    exchangeRouter->dispatchTokenMatches(
                                        groupId, dispatchToken);
                                intermediate::CenterExchangeRouter::
                                    GroupServerInfo info;
                                if (exchangeRouter->groupServerInfo(groupId,
                                                                    &info,
                                                                    mayComeBack) &&
                                    info.port != 0) {
                                    reply.insert(QStringLiteral("groupServerHost"),
                                                 QString::fromStdString(info.host));
                                    reply.insert(QStringLiteral("groupServerPort"),
                                                 static_cast<int>(info.port));
                                    reply.insert(QStringLiteral("dispatchToken"),
                                                 QString::fromStdString(
                                                     info.dispatchToken));
                                    Bytes enhanced;
                                    if (encodeGroupControl(reply, &enhanced)) {
                                        response = std::move(enhanced);
                                    }
                                }
                            }
                        }
                    }
                    if (!response.empty()) {
                        server->sendToClient(clientId,
                                             bytesToQByteArray(response));
                    }
                    return;
                }
            }
            if (userHandler) {
                userHandler(clientId, bytes);
            }
        });
    server->setErrorHandler(
        [userHandler = options.errorHandler](const std::string& message) {
            if (userHandler) {
                userHandler(message);
            }
        });
    if (!server->start(options.port)) {
        return {Status::InternalError, "tcp server start failed"};
    }

    *out = TcpServerHandle(std::move(server));
    return {};
}

} // namespace sc::sdk
