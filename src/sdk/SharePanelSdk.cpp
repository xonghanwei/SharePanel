#include "SharePanel/SDK/SharePanelSdk.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <utility>

#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/Core/ProtocolCodec.h"
#include "SharePanel/Net/LocalClient.h"
#include "SharePanel/Net/LocalServer.h"
#include "SharePanel/Net/TcpControlChannel.h"

namespace sc {
namespace sdk {
namespace {

std::mutex g_logMutex;
LogSink g_logSink;

void emitLog(LogLevel level, const char* component, const std::string& message) {
    LogSink sink;
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        sink = g_logSink;
    }
    if (sink) {
        sink(level, component, message);
    }
}

Result failure(const char* component, Status status, std::string message) {
    emitLog(LogLevel::Error, component,
            std::string(statusName(status)) + ": " + message);
    return {status, std::move(message)};
}

std::shared_ptr<ProtocolCodec> makeProtocolCodec(
    std::shared_ptr<PayloadDatasetCodec> payloadCodec) {
    auto codec = std::make_shared<ProtocolCodec>();
    if (payloadCodec) {
        codec->setBusinessPayloadCodec(std::move(payloadCodec));
    }
    return codec;
}

LogHandler makeLogHandler(const char* component, LogHandler userHandler) {
    return [component, userHandler](const std::string& line) {
        emitLog(LogLevel::Info, component, line);
        if (userHandler) {
            userHandler(line);
        }
    };
}

TcpErrorHandler makeTcpErrorHandler(const char* component,
                                    TcpErrorHandler userHandler) {
    return [component, userHandler](const std::string& message) {
        emitLog(LogLevel::Error, component, message);
        if (userHandler) {
            userHandler(message);
        }
    };
}

ClientRejectHandler makeRejectHandler(ClientRejectHandler userHandler) {
    return [userHandler](RejectReason reason) {
        emitLog(LogLevel::Warning, "UdpClient",
                std::string("connection rejected: ") +
                    (reason == RejectReason::ClientLimitReached
                         ? kRejectReasonClientLimit
                         : "unknown"));
        if (userHandler) {
            userHandler(reason);
        }
    };
}

TcpRejectHandler makeTcpRejectHandler(TcpRejectHandler userHandler) {
    return [userHandler](const std::string& reason) {
        emitLog(LogLevel::Warning, "TcpClient",
                "connection rejected: " + reason);
        if (userHandler) {
            userHandler(reason);
        }
    };
}

LocalClient::HeartbeatOptions toLocalHeartbeat(const HeartbeatOptions& options) {
    LocalClient::HeartbeatOptions local;
    local.enabled = options.enabled;
    local.intervalMs = options.intervalMs;
    local.timeoutMultiplier = options.timeoutMultiplier;
    local.payload = options.payload;
    local.replySuffix = options.replySuffix;
    return local;
}

HeartbeatOptions toSdkHeartbeat(const LocalClient::HeartbeatOptions& options) {
    HeartbeatOptions sdk;
    sdk.enabled = options.enabled;
    sdk.intervalMs = options.intervalMs;
    sdk.timeoutMultiplier = options.timeoutMultiplier;
    sdk.payload = options.payload;
    sdk.replySuffix = options.replySuffix;
    return sdk;
}

LocalClient::HeartbeatStatus toLocalHeartbeatStatus(HeartbeatStatus status) {
    return status == HeartbeatStatus::Timeout
               ? LocalClient::HeartbeatStatus::Timeout
               : LocalClient::HeartbeatStatus::Reply;
}

HeartbeatStatus toSdkHeartbeatStatus(LocalClient::HeartbeatStatus status) {
    return status == LocalClient::HeartbeatStatus::Timeout
               ? HeartbeatStatus::Timeout
               : HeartbeatStatus::Reply;
}

RejectReason toSdkReject(LocalClient::ConnectionRejectReason reason) {
    return reason == LocalClient::ConnectionRejectReason::ClientLimitReached
               ? RejectReason::ClientLimitReached
               : RejectReason::None;
}

MetricsSnapshot toSnapshot(MetricsCollector& collector) {
    MetricsSnapshot snapshot;
    snapshot.rxBytes = collector.rxBytes();
    snapshot.txBytes = collector.txBytes();
    snapshot.dropped = collector.dropped();
    return snapshot;
}

} // namespace

const char* statusName(Status status) {
    switch (status) {
    case Status::Ok: return "Ok";
    case Status::InvalidArgument: return "InvalidArgument";
    case Status::NotStarted: return "NotStarted";
    case Status::AlreadyStarted: return "AlreadyStarted";
    case Status::ConnectFailed: return "ConnectFailed";
    case Status::ConnectionRejected: return "ConnectionRejected";
    case Status::SendFailed: return "SendFailed";
    case Status::InternalError: return "InternalError";
    }
    return "Unknown";
}

const char* logLevelName(LogLevel level) {
    switch (level) {
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Info: return "INFO";
    case LogLevel::Warning: return "WARN";
    case LogLevel::Error: return "ERROR";
    }
    return "UNKNOWN";
}

Result::Result(Status statusValue, std::string detail)
    : status(statusValue), message(std::move(detail)) {}

ServerHandle::ServerHandle(std::shared_ptr<LocalServer> impl)
    : impl_(std::move(impl)) {}

void ServerHandle::setMessageHandler(ServerMessageHandler handler) {
    if (impl_) {
        impl_->setMessageHandler(std::move(handler));
    }
}

void ServerHandle::setLogHandler(LogHandler handler) {
    if (impl_) {
        impl_->setLogHandler(makeLogHandler("UdpServer", std::move(handler)));
    }
}

Result ServerHandle::stop() {
    if (!impl_) {
        return failure("ServerHandle", Status::NotStarted, "server handle is empty");
    }
    impl_->stop();
    return {};
}

bool ServerHandle::isRunning() const {
    return impl_ && impl_->isRunning();
}

std::size_t ServerHandle::clientCount() const {
    return impl_ ? impl_->clientCount() : 0;
}

std::size_t ServerHandle::maxClientCount() const {
    return impl_ ? impl_->maxClientCount() : 0;
}

void ServerHandle::setHeartbeatReplyEnabled(bool enabled) {
    if (impl_) {
        impl_->setHeartbeatReplyEnabled(enabled);
    }
}

bool ServerHandle::heartbeatReplyEnabled() const {
    return impl_ ? impl_->heartbeatReplyEnabled() : false;
}

void ServerHandle::setHeartbeatReplySuffix(const Bytes& suffix) {
    if (impl_) {
        impl_->setHeartbeatReplySuffix(suffix);
    }
}

Bytes ServerHandle::heartbeatReplySuffix() const {
    return impl_ ? impl_->heartbeatReplySuffix() : Bytes{};
}

MetricsSnapshot ServerHandle::metrics() const {
    return impl_ ? toSnapshot(impl_->metrics()) : MetricsSnapshot{};
}

LocalServer* ServerHandle::raw() const {
    return impl_ ? impl_.get() : nullptr;
}

ClientHandle::ClientHandle(std::shared_ptr<LocalClient> impl)
    : impl_(std::move(impl)) {
    if (impl_) {
        auto client = impl_;
        sendQueue_ = std::make_shared<SendQueue>(
            [client](const PayloadDataset& payload,
                     const SendQueueRequest& request) {
                const bool sent = client->sendPayload(
                    payload, request.delivery, request.targetId,
                    request.groupId, request.destinationId, request.qos,
                    request.priority);
                return sent
                           ? Result{}
                           : Result{Status::SendFailed,
                                    "queued message send failed"};
            });
        sendQueue_->start();
    }
}

void ClientHandle::setMessageHandler(ClientMessageHandler handler) {
    if (impl_) {
        impl_->setMessageHandler(std::move(handler));
    }
}

void ClientHandle::setRejectHandler(ClientRejectHandler handler) {
    if (!impl_) {
        return;
    }
    auto wrapped = makeRejectHandler(std::move(handler));
    impl_->setRejectHandler([wrapped](LocalClient::ConnectionRejectReason reason) {
        wrapped(toSdkReject(reason));
    });
}

void ClientHandle::setLogHandler(LogHandler handler) {
    if (impl_) {
        impl_->setLogHandler(makeLogHandler("UdpClient", std::move(handler)));
    }
}

Result ClientHandle::publish(const Bytes& payload,
                             DeliveryMode delivery,
                             std::uint32_t targetId,
                             std::uint32_t groupId,
                             std::uint32_t destinationId,
                             QosLevel qos,
                             std::uint8_t priority) {
    if (!impl_) {
        return failure("ClientHandle", Status::NotStarted, "client handle is empty");
    }
    if (!impl_->send(payload, delivery, targetId, groupId, destinationId,
                     qos, priority)) {
        return failure("ClientHandle", Status::SendFailed,
                       "client send failed");
    }
    return {};
}

Result ClientHandle::publish(const PayloadDataset& payload,
                             DeliveryMode delivery,
                             std::uint32_t targetId,
                             std::uint32_t groupId,
                             std::uint32_t destinationId,
                             QosLevel qos,
                             std::uint8_t priority) {
    if (!impl_) {
        return failure("ClientHandle", Status::NotStarted, "client handle is empty");
    }
    if (!impl_->sendPayload(payload, delivery, targetId, groupId,
                            destinationId, qos, priority)) {
        return failure("ClientHandle", Status::SendFailed,
                       "payload dataset send failed");
    }
    return {};
}

Result ClientHandle::requestPriority(std::uint8_t desiredLevel,
                                     std::uint32_t dataSizeHint) {
    if (!impl_) {
        return failure("ClientHandle", Status::NotStarted, "client handle is empty");
    }
    if (!impl_->requestPriority(desiredLevel, dataSizeHint)) {
        return failure("ClientHandle", Status::SendFailed,
                       "priority request failed");
    }
    return {};
}

bool ClientHandle::hasPriorityGrant() const {
    return impl_ && impl_->hasPriorityGrant();
}

Result ClientHandle::sendWithPriority(const Bytes& payload,
                                      DeliveryMode delivery,
                                      std::uint32_t targetId,
                                      std::uint32_t groupId,
                                      std::uint32_t destinationId,
                                      QosLevel qos) {
    if (!impl_) {
        return failure("ClientHandle", Status::NotStarted, "client handle is empty");
    }
    if (!impl_->sendWithPriority(payload, delivery, targetId, groupId,
                                 destinationId, qos)) {
        return failure("ClientHandle", Status::SendFailed,
                       "priority send failed");
    }
    return {};
}

Result ClientHandle::sendWithPriority(const PayloadDataset& payload,
                                      DeliveryMode delivery,
                                      std::uint32_t targetId,
                                      std::uint32_t groupId,
                                      std::uint32_t destinationId,
                                      QosLevel qos) {
    if (!impl_) {
        return failure("ClientHandle", Status::NotStarted, "client handle is empty");
    }
    if (!impl_->sendWithPriority(payload, delivery, targetId, groupId,
                                 destinationId, qos)) {
        return failure("ClientHandle", Status::SendFailed,
                       "payload dataset priority send failed");
    }
    return {};
}

Result ClientHandle::joinGroup(std::uint32_t groupId) {
    if (!impl_) {
        return failure("ClientHandle", Status::NotStarted, "client handle is empty");
    }
    if (!impl_->joinGroup(groupId)) {
        return failure("ClientHandle", Status::SendFailed, "join group failed");
    }
    return {};
}

Result ClientHandle::leaveGroup(std::uint32_t groupId) {
    if (!impl_) {
        return failure("ClientHandle", Status::NotStarted, "client handle is empty");
    }
    if (!impl_->leaveGroup(groupId)) {
        return failure("ClientHandle", Status::SendFailed, "leave group failed");
    }
    return {};
}

Result ClientHandle::disconnect() {
    if (!impl_) {
        return failure("ClientHandle", Status::NotStarted, "client handle is empty");
    }
    if (sendQueue_) {
        sendQueue_->stop();
        sendQueue_->clear();
    }
    impl_->disconnect();
    return {};
}

bool ClientHandle::connectionRejected() const {
    return impl_ && impl_->connectionRejected();
}

RejectReason ClientHandle::rejectionReason() const {
    return impl_ ? toSdkReject(impl_->rejectionReason()) : RejectReason::None;
}

ISendQueue* ClientHandle::sendQueue() const {
    return sendQueue_.get();
}

void ClientHandle::setHeartbeatOptions(const HeartbeatOptions& options) {
    if (impl_) {
        impl_->setHeartbeatOptions(toLocalHeartbeat(options));
    }
}

HeartbeatOptions ClientHandle::heartbeatOptions() const {
    return impl_ ? toSdkHeartbeat(impl_->heartbeatOptions()) : HeartbeatOptions{};
}

void ClientHandle::setHeartbeatHandler(HeartbeatHandler handler) {
    if (!impl_) {
        return;
    }
    auto localHandler =
        [handler](LocalClient::HeartbeatStatus status,
                  const Bytes& payload, std::uint64_t rttUs,
                  std::uint32_t missed) {
            if (handler) {
                handler(toSdkHeartbeatStatus(status), payload, rttUs, missed);
            }
        };
    impl_->setHeartbeatHandler(std::move(localHandler));
}

bool ClientHandle::sendHeartbeatNow() {
    return impl_ && impl_->sendHeartbeatNow();
}

HeartbeatState ClientHandle::heartbeatState() const {
    HeartbeatState state;
    if (!impl_) {
        return state;
    }
    state.enabled = impl_->heartbeatEnabled();
    state.alive = impl_->heartbeatAlive();
    state.lastSentUs = impl_->lastHeartbeatUs();
    state.lastReplyUs = impl_->lastHeartbeatReplyUs();
    state.lastRttUs = impl_->lastHeartbeatRttUs();
    state.missed = impl_->missedHeartbeats();
    return state;
}

std::uint32_t ClientHandle::clientId() const {
    return impl_ ? impl_->clientId() : 0;
}

std::uint16_t ClientHandle::localPort() const {
    return impl_ ? impl_->localPort() : 0;
}

MetricsSnapshot ClientHandle::metrics() const {
    return impl_ ? toSnapshot(impl_->metrics()) : MetricsSnapshot{};
}

LocalClient* ClientHandle::raw() const {
    return impl_ ? impl_.get() : nullptr;
}

TcpServerHandle::TcpServerHandle(std::shared_ptr<TcpServerChannel> impl)
    : impl_(std::move(impl)) {}

void TcpServerHandle::setDataHandler(TcpDataHandler handler) {
    if (!impl_) {
        return;
    }
    impl_->setDataHandler([handler](quint64 clientId, const QByteArray& payload) {
        if (handler) {
            handler(clientId, qByteArrayToBytes(payload));
        }
    });
}

void TcpServerHandle::setErrorHandler(TcpErrorHandler handler) {
    if (impl_) {
        impl_->setErrorHandler(
            makeTcpErrorHandler("TcpServer", std::move(handler)));
    }
}

Result TcpServerHandle::broadcast(const Bytes& payload) {
    if (!impl_) {
        return failure("TcpServerHandle", Status::NotStarted,
                   "tcp server handle is empty");
    }
    if (!impl_->broadcast(bytesToQByteArray(payload))) {
        return failure("TcpServerHandle", Status::SendFailed,
                       "tcp broadcast failed");
    }
    return {};
}

Result TcpServerHandle::close() {
    if (!impl_) {
        return failure("TcpServerHandle", Status::NotStarted,
                   "tcp server handle is empty");
    }
    impl_->close();
    return {};
}

TcpServerStats TcpServerHandle::stats() const {
    TcpServerStats stats;
    if (!impl_) {
        return stats;
    }
    stats.clientCount = impl_->clientCount();
    stats.maxClientCount = impl_->maxClientCount();
    stats.rejectedConnections = impl_->rejectedConnectionCount();
    stats.slowClientDisconnects = impl_->slowClientDisconnectCount();
    stats.pendingWriteBytes = impl_->pendingWriteBytes();
    return stats;
}

TcpServerChannel* TcpServerHandle::raw() const {
    return impl_ ? impl_.get() : nullptr;
}

TcpClientHandle::TcpClientHandle(std::shared_ptr<TcpClientChannel> impl)
    : impl_(std::move(impl)) {}

void TcpClientHandle::setDataHandler(TcpDataHandler handler) {
    if (!impl_) {
        return;
    }
    impl_->setDataHandler([handler](quint64 clientId, const QByteArray& payload) {
        if (handler) {
            handler(clientId, qByteArrayToBytes(payload));
        }
    });
}

void TcpClientHandle::setErrorHandler(TcpErrorHandler handler) {
    if (impl_) {
        impl_->setErrorHandler(
            makeTcpErrorHandler("TcpClient", std::move(handler)));
    }
}

void TcpClientHandle::setRejectHandler(TcpRejectHandler handler) {
    if (impl_) {
        impl_->setRejectHandler(makeTcpRejectHandler(std::move(handler)));
    }
}

Result TcpClientHandle::send(const Bytes& payload) {
    if (!impl_) {
        return failure("TcpClientHandle", Status::NotStarted,
                   "tcp client handle is empty");
    }
    if (!impl_->send(bytesToQByteArray(payload))) {
        return failure("TcpClientHandle", Status::SendFailed,
                       "tcp send failed");
    }
    return {};
}

Result TcpClientHandle::close() {
    if (!impl_) {
        return failure("TcpClientHandle", Status::NotStarted,
                   "tcp client handle is empty");
    }
    impl_->close();
    return {};
}

bool TcpClientHandle::isConnected() const {
    return impl_ && impl_->isConnected();
}

bool TcpClientHandle::connectionRejected() const {
    return impl_ && impl_->connectionRejected();
}

std::string TcpClientHandle::rejectionReason() const {
    return impl_ ? impl_->rejectionReason() : std::string{};
}

TcpClientChannel* TcpClientHandle::raw() const {
    return impl_ ? impl_.get() : nullptr;
}

const char* SharePanelSdk::version() {
    return "1.0.0";
}

void SharePanelSdk::setLogSink(LogSink sink) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logSink = std::move(sink);
}

Result SharePanelSdk::startUdpServer(const UdpServerOptions& options,
                                     ServerHandle* out) {
    if (!out) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "out must not be null");
    }
    *out = ServerHandle{};
    if (options.port == 0) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "port must not be zero");
    }

    auto codec = makeProtocolCodec(options.payloadCodec);
    const auto shards = std::clamp<std::size_t>(options.ioShardCount, 1, 8);
    auto server = std::make_shared<LocalServer>(codec, shards);
    server->setHeartbeatReplyEnabled(options.heartbeatReplyEnabled);
    server->setHeartbeatReplySuffix(options.heartbeatReplySuffix);
    if (options.messageHandler) {
        server->setMessageHandler(options.messageHandler);
    }
    server->setLogHandler(
        makeLogHandler("UdpServer", options.logHandler));
    if (!server->start(options.port)) {
        return failure("UdpServer", Status::InternalError,
                       "udp server start failed");
    }

    *out = ServerHandle(std::move(server));
    return {};
}

Result SharePanelSdk::connectUdpClient(const UdpClientOptions& options,
                                       ClientHandle* out) {
    if (!out) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "out must not be null");
    }
    *out = ClientHandle{};
    if (options.clientId == 0) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "clientId must not be zero");
    }
    if (options.serverPort == 0) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "serverPort must not be zero");
    }

    auto scopeIds = options.scopeIds;
    if (scopeIds.empty()) {
        scopeIds.push_back(options.clientId);
    }
    auto client = std::make_shared<LocalClient>(
        options.clientId, scopeIds, makeProtocolCodec(options.payloadCodec));
    if (options.messageHandler) {
        client->setMessageHandler(options.messageHandler);
    }
    client->setLogHandler(makeLogHandler("UdpClient", options.logHandler));
    client->setHeartbeatOptions(toLocalHeartbeat(options.heartbeat));
    if (options.heartbeatHandler) {
        auto heartbeatHandler = options.heartbeatHandler;
        client->setHeartbeatHandler(
            [heartbeatHandler](LocalClient::HeartbeatStatus status,
                               const Bytes& payload, std::uint64_t rttUs,
                               std::uint32_t missed) {
                heartbeatHandler(toSdkHeartbeatStatus(status), payload, rttUs,
                                 missed);
            });
    }
    auto rejectHandler = makeRejectHandler(options.rejectHandler);
    client->setRejectHandler(
        [rejectHandler](LocalClient::ConnectionRejectReason reason) {
            rejectHandler(toSdkReject(reason));
        });
    if (!client->start(options.localPort) ||
        !client->connectToServer(options.host, options.serverPort)) {
        return failure("UdpClient", Status::ConnectFailed,
                       "udp client connect failed");
    }

    *out = ClientHandle(std::move(client));
    return {};
}

Result SharePanelSdk::startTcpServer(const TcpServerOptions& options,
                                     TcpServerHandle* out) {
    if (!out) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "out must not be null");
    }
    *out = TcpServerHandle{};
    if (options.port == 0) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "port must not be zero");
    }

    auto server = std::make_shared<TcpServerChannel>();
    server->setMaxClientCount(options.maxClientCount);
    server->setMaxFrameBytes(options.maxFrameBytes);
    server->setMaxPendingFramesPerClient(options.maxPendingFramesPerClient);
    server->setMaxPendingBytesPerClient(options.maxPendingBytesPerClient);
    if (options.dataHandler) {
        server->setDataHandler(
            [handler = options.dataHandler](quint64 clientId,
                                            const QByteArray& payload) {
                handler(clientId, qByteArrayToBytes(payload));
            });
    }
    server->setErrorHandler(
        makeTcpErrorHandler("TcpServer", options.errorHandler));
    if (!server->start(options.port)) {
        return failure("TcpServer", Status::InternalError,
                       "tcp server start failed");
    }

    *out = TcpServerHandle(std::move(server));
    return {};
}

Result SharePanelSdk::connectTcpClient(const TcpClientOptions& options,
                                       TcpClientHandle* out) {
    if (!out) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "out must not be null");
    }
    *out = TcpClientHandle{};
    if (options.host.empty() || options.port == 0) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "host and port are required");
    }

    auto client = std::make_shared<TcpClientChannel>();
    client->setMaxFrameBytes(options.maxFrameBytes);
    if (options.dataHandler) {
        client->setDataHandler(
            [handler = options.dataHandler](quint64 clientId,
                                            const QByteArray& payload) {
                handler(clientId, qByteArrayToBytes(payload));
            });
    }
    client->setErrorHandler(
        makeTcpErrorHandler("TcpClient", options.errorHandler));
    client->setRejectHandler(makeTcpRejectHandler(options.rejectHandler));
    if (!client->connectTo(options.host, options.port)) {
        return failure("TcpClient", Status::ConnectFailed,
                       "tcp client connect failed");
    }

    *out = TcpClientHandle(std::move(client));
    return {};
}

std::shared_ptr<PayloadDatasetCodec>
SharePanelSdk::makeDefaultPayloadDatasetCodec() {
    return std::make_shared<DefaultPayloadDatasetCodec>();
}

PayloadDataset SharePanelSdk::makePayloadDataset(const Bytes& body,
                                                 PayloadEncoding encoding) {
    return BusinessPayloadCodec::makeSimple(body, encoding);
}

PayloadDataset SharePanelSdk::makePayloadDataset(const std::string& text,
                                                 PayloadEncoding encoding) {
    Bytes body(text.size());
    if (!text.empty()) {
        std::memcpy(body.data(), text.data(), text.size());
    }
    return makePayloadDataset(body, encoding);
}

Bytes SharePanelSdk::makePayload(const Bytes& body) {
    const auto business = makePayloadDataset(body);
    if (business.sections.empty()) {
        return {};
    }
    return business.sections.front().value;
}

Bytes SharePanelSdk::makePayload(const std::string& text) {
    Bytes body(text.size());
    if (!text.empty()) {
        std::memcpy(body.data(), text.data(), text.size());
    }
    return makePayload(body);
}

Bytes SharePanelSdk::encodeMessage(const Message& message) {
    ProtocolCodec codec;
    const auto result = codec.encodeFullMessage(message);
    if (!result.ok()) {
        emitLog(LogLevel::Error, "Codec",
                std::string("encode failed: ") + errorName(result.error));
        return {};
    }
    return result.value;
}

bool SharePanelSdk::decodeMessage(const Bytes& wire,
                                  Message* out,
                                  std::string* error) {
    if (!out) {
        if (error) {
            *error = "out must not be null";
        }
        emitLog(LogLevel::Error, "Codec", "decode failed: out must not be null");
        return false;
    }
    ProtocolCodec codec;
    const auto result = codec.decodeFullMessage(wire);
    if (!result.ok()) {
        const auto reason = std::string(errorName(result.error));
        if (error) {
            *error = reason;
        }
        emitLog(LogLevel::Error, "Codec", "decode failed: " + reason);
        return false;
    }
    *out = result.value;
    return true;
}

std::uint32_t SharePanelSdk::clientIdFromGuid(const identity::ClientGuid& guid) {
    return LocalClient::clientIdFromGuid(guid);
}

} // namespace sdk
} // namespace sc
