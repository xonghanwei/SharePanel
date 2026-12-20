#include "SharePanel/SDK/SharePanelSdk.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <unordered_set>
#include <utility>

#include <QUrl>

#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/Core/CloudEnvelope.h"
#include "SharePanel/Core/ProtocolCodec.h"
#include "SharePanel/Group/GroupAuthExecutor.h"
#include "SharePanel/Group/GroupDirectory.h"
#include "SharePanel/Load/LoadCodec.h"
#include "SharePanel/Load/LoadCodecRegistry.h"
#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/Net/CloudTransports.h"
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

Status administratorStatus(const std::string& error) {
    if (error.find("super admin credentials") != std::string::npos ||
        error.find("super admin account and password") != std::string::npos) {
        return Status::PermissionDenied;
    }
    if (error.find("already exists") != std::string::npos) {
        return Status::AlreadyExists;
    }
    if (error.find("must not be empty") != std::string::npos ||
        error.find("reserved") != std::string::npos ||
        error.find("cannot be deleted") != std::string::npos) {
        return Status::InvalidArgument;
    }
    return Status::DatabaseError;
}

Status clientAccountStatus(const std::string& error) {
    if (error.find("group not found") != std::string::npos) {
        return Status::GroupNotFound;
    }
    if (error.find("not found") != std::string::npos ||
        error.find("must not contain") != std::string::npos ||
        error.find("already has a primary") != std::string::npos ||
        error.find("does not match") != std::string::npos) {
        return Status::InvalidArgument;
    }
    return administratorStatus(error);
}

Status programTypeStatus(const std::string& error) {
    if (error.find("program type not found") != std::string::npos ||
        error.find("in use") != std::string::npos ||
        error.find("must not be zero") != std::string::npos ||
        error.find("4-digit") != std::string::npos ||
        error.find("range exhausted") != std::string::npos) {
        return Status::InvalidArgument;
    }
    if (error.find("program type id already exists") != std::string::npos) {
        return Status::AlreadyExists;
    }
    return administratorStatus(error);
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

TcpHeartbeatOptions toTcpHeartbeat(const HeartbeatOptions& options) {
    TcpHeartbeatOptions tcp;
    tcp.enabled = options.enabled;
    tcp.intervalMs = options.intervalMs;
    tcp.timeoutMultiplier = options.timeoutMultiplier;
    tcp.payload = options.payload;
    tcp.replySuffix = options.replySuffix;
    return tcp;
}

HeartbeatOptions toSdkHeartbeat(const TcpHeartbeatOptions& options) {
    HeartbeatOptions sdk;
    sdk.enabled = options.enabled;
    sdk.intervalMs = options.intervalMs;
    sdk.timeoutMultiplier = options.timeoutMultiplier;
    sdk.payload = options.payload;
    sdk.replySuffix = options.replySuffix;
    return sdk;
}

HeartbeatStatus toSdkHeartbeatStatus(TcpHeartbeatStatus status) {
    return status == TcpHeartbeatStatus::Timeout ? HeartbeatStatus::Timeout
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

bool encodeCloudMessage(const Bytes& payload, TransportType transport,
                        Bytes* out, std::string* error,
                        std::string* envelopeIdOut);

Status statusFromGroupError(const std::string& error) {
    if (error.find("cross-group") != std::string::npos) {
        return Status::CrossGroupDenied;
    }
    if (error.find("not found") != std::string::npos ||
        error.find("account") != std::string::npos) {
        return Status::GroupNotFound;
    }
    if (error.find("guid") != std::string::npos ||
        error.find("client") != std::string::npos) {
        return Status::ClientNotRegistered;
    }
    if (error.find("password") != std::string::npos ||
        error.find("auth") != std::string::npos) {
        return Status::AuthenticationFailed;
    }
    return Status::InternalError;
}

std::shared_ptr<GroupDirectory> openGroupDirectory(
    const GroupServerOptions& options,
    std::string* error) {
    if (!options.enabled) {
        return nullptr;
    }
    return GroupDirectory::open(options.databaseStoreOptions(), error);
}

std::shared_ptr<GroupClientController> makeGroupClientController(
    const GroupClientProfile& profile) {
    if (profile.guid.empty() || profile.account.empty() ||
        profile.password.empty()) {
        return nullptr;
    }
    return std::make_shared<GroupClientController>(profile);
}

bool sendUdpGroupControl(LocalClient* client, const Bytes& payload) {
    if (!client) {
        return false;
    }
    return client->send(payload, DeliveryMode::Unicast, kServerId, 0, 0,
                        QosLevel::BestEffort, 4);
}

Result publishCloudControl(ICloudTransport* client,
                           WebSocketCloudServer* server,
                           const std::string& topic,
                           TransportType transport,
                           const Bytes& payload) {
    Bytes wire;
    std::string error;
    std::string envelopeId;
    if (!encodeCloudMessage(payload, transport, &wire, &error, &envelopeId)) {
        return failure("GroupControl", Status::InternalError, error);
    }

    CloudPublishResult published;
    if (client) {
        published = client->publish(envelopeId, wire);
    } else if (server) {
        const bool ok = server->publish(topic, wire);
        published.accepted = ok;
        published.error = ok ? ErrorCode::Ok : ErrorCode::InternalError;
        published.message = ok ? std::string{} : std::string("websocket publish failed");
    } else {
        return failure("GroupControl", Status::NotStarted,
                       "cloud transport is not started");
    }

    if (!published.ok()) {
        const auto status = published.error == ErrorCode::RateLimited
                                ? Status::Busy
                                : Status::SendFailed;
        return failure("GroupControl", status, published.message);
    }
    return {};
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
    case Status::Busy: return "Busy";
    case Status::AuthenticationFailed: return "AuthenticationFailed";
    case Status::GroupNotFound: return "GroupNotFound";
    case Status::ClientNotRegistered: return "ClientNotRegistered";
    case Status::CrossGroupDenied: return "CrossGroupDenied";
    case Status::SessionExpired: return "SessionExpired";
    case Status::DatabaseError: return "DatabaseError";
    case Status::PermissionDenied: return "PermissionDenied";
    case Status::AlreadyExists: return "AlreadyExists";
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

class GroupAdminServiceImpl final {
public:
    explicit GroupAdminServiceImpl(std::shared_ptr<GroupDirectory> directory)
        : directory_(std::move(directory)) {}

    std::shared_ptr<GroupDirectory> directory() const { return directory_; }

private:
    std::shared_ptr<GroupDirectory> directory_;
};

GroupAdminHandle::GroupAdminHandle(
    std::shared_ptr<GroupAdminServiceImpl> impl)
    : impl_(std::move(impl)) {}

Result GroupAdminHandle::authenticateSuperAdmin(const std::string& account,
                                                const std::string& password) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    std::string error;
    if (!impl_->directory()->verifySuperAdmin(account, password, &error)) {
        return failure("GroupAdminHandle", Status::PermissionDenied, error);
    }
    return {};
}

Result GroupAdminHandle::authenticateClient(const std::string& account,
                                            const std::string& password,
                                            const std::string& guid,
                                            ClientAccountInfo* out) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    std::uint32_t groupId = 0;
    std::string displayName;
    std::string error;
    if (!impl_->directory()->verifyClientCredentials(
            account, password, guid, &groupId, &displayName, &error)) {
        return failure("GroupAdminHandle", Status::PermissionDenied, error);
    }
    if (out) {
        out->account = account;
        out->guid = guid;
        out->groupId = groupId;
        out->displayName = displayName;
        out->enabled = true;
    }
    return {};
}

Result GroupAdminHandle::createGroup(const std::string& superAdminAccount,
                                     const std::string& superAdminPassword,
                                     const std::string& account,
                                     const std::string& password,
                                     const std::string& displayName,
                                     std::uint32_t groupId,
                                     GroupInfo* out,
                                     std::uint32_t programTypeId) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    std::string error;
    if (!impl_->directory()->createGroup(superAdminAccount, superAdminPassword,
                                         account, password, displayName,
                                         groupId, out, &error, programTypeId)) {
        return failure("GroupAdminHandle", administratorStatus(error), error);
    }
    return {};
}

Result GroupAdminHandle::setGroupProgramType(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    std::uint32_t groupId,
    std::uint32_t programTypeId) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    std::string error;
    if (!impl_->directory()->setGroupProgramType(
            superAdminAccount, superAdminPassword, groupId, programTypeId,
            &error)) {
        Status status = programTypeStatus(error);
        if (error.find("group not found") != std::string::npos) {
            status = Status::GroupNotFound;
        }
        return failure("GroupAdminHandle", status, error);
    }
    return {};
}

Result GroupAdminHandle::createGroup(const std::string& account,
                                     const std::string& password,
                                     const std::string& displayName,
                                     std::uint32_t groupId,
                                     GroupInfo* out) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    std::string error;
    if (!impl_->directory()->createGroup(account, password, displayName,
                                         groupId, out, &error)) {
        return failure("GroupAdminHandle", administratorStatus(error), error);
    }
    return {};
}

Result GroupAdminHandle::deleteAdministrator(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    const std::string& account) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    std::string error;
    if (!impl_->directory()->deleteAdministrator(superAdminAccount,
                                                 superAdminPassword, account,
                                                 &error)) {
        return failure("GroupAdminHandle", administratorStatus(error), error);
    }
    return {};
}

Result GroupAdminHandle::listAdministrators(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    std::vector<AdministratorInfo>* out) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    if (!out) {
        return failure("GroupAdminHandle", Status::InvalidArgument,
                       "out must not be null");
    }
    std::string error;
    if (!impl_->directory()->listAdministrators(superAdminAccount,
                                                superAdminPassword, out, &error)) {
        return failure("GroupAdminHandle", administratorStatus(error), error);
    }
    return {};
}

Result GroupAdminHandle::createClientAccount(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    const std::string& account,
    const std::string& guid,
    std::uint32_t groupId,
    const std::string& password,
    const std::string& displayName,
    ClientAccountInfo* out,
    std::uint32_t programTypeId,
    bool primary) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    std::string error;
    if (!impl_->directory()->createClientAccount(
            superAdminAccount, superAdminPassword, account, guid, groupId,
            password, displayName, out, &error, programTypeId, primary)) {
        return failure("GroupAdminHandle", clientAccountStatus(error), error);
    }
    return {};
}

Result GroupAdminHandle::listClientAccounts(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    std::uint32_t groupId,
    std::vector<ClientAccountInfo>* out) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    if (!out) {
        return failure("GroupAdminHandle", Status::InvalidArgument,
                       "out must not be null");
    }
    std::string error;
    if (!impl_->directory()->listClientAccounts(
            superAdminAccount, superAdminPassword, groupId, out, &error)) {
        return failure("GroupAdminHandle", clientAccountStatus(error), error);
    }
    return {};
}

Result GroupAdminHandle::deleteClientAccount(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    std::uint32_t groupId,
    const std::string& account) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    std::string error;
    if (!impl_->directory()->deleteClientAccount(
            superAdminAccount, superAdminPassword, groupId, account, &error)) {
        return failure("GroupAdminHandle", clientAccountStatus(error), error);
    }
    return {};
}

Result GroupAdminHandle::createProgramType(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    const std::string& name,
    const std::string& attributes,
    std::uint32_t requestedId,
    ProgramTypeInfo* out) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    std::string error;
    if (!impl_->directory()->createProgramType(
            superAdminAccount, superAdminPassword, name, attributes,
            requestedId, out, &error)) {
        return failure("GroupAdminHandle", programTypeStatus(error), error);
    }
    return {};
}

Result GroupAdminHandle::listProgramTypes(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    std::vector<ProgramTypeInfo>* out) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    if (!out) {
        return failure("GroupAdminHandle", Status::InvalidArgument,
                       "out must not be null");
    }
    std::string error;
    if (!impl_->directory()->listProgramTypes(
            superAdminAccount, superAdminPassword, out, &error)) {
        return failure("GroupAdminHandle", programTypeStatus(error), error);
    }
    return {};
}

Result GroupAdminHandle::deleteProgramType(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    std::uint32_t id) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    std::string error;
    if (!impl_->directory()->deleteProgramType(
            superAdminAccount, superAdminPassword, id, &error)) {
        return failure("GroupAdminHandle", programTypeStatus(error), error);
    }
    return {};
}

Result GroupAdminHandle::changeSuperAdminPassword(
    const std::string& account,
    const std::string& currentPassword,
    const std::string& newPassword) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    std::string error;
    if (!impl_->directory()->changeSuperAdminPassword(account, currentPassword,
                                                      newPassword, &error)) {
        return failure("GroupAdminHandle", administratorStatus(error), error);
    }
    return {};
}

Result GroupAdminHandle::listGroups(std::vector<GroupInfo>* out) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    if (!out) {
        return failure("GroupAdminHandle", Status::InvalidArgument,
                       "out must not be null");
    }
    *out = impl_->directory()->groups();
    return {};
}

Result GroupAdminHandle::listClients(const std::string& account,
                                     std::vector<GroupPeerInfo>* out) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    if (!out) {
        return failure("GroupAdminHandle", Status::InvalidArgument,
                       "out must not be null");
    }

    GroupInfo info;
    bool found = false;
    for (const auto& group : impl_->directory()->groups()) {
        if (group.account == account) {
            info = group;
            found = true;
            break;
        }
    }
    if (!found) {
        return failure("GroupAdminHandle", Status::GroupNotFound,
                       "group account not found");
    }

    std::string error;
    if (!impl_->directory()->listPeers(info.groupId, {}, out, &error)) {
        return failure("GroupAdminHandle", Status::DatabaseError, error);
    }
    return {};
}

Result GroupAdminHandle::close() {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    impl_.reset();
    return {};
}

GroupAdminStats GroupAdminHandle::stats() const {
    GroupAdminStats stats;
    if (!impl_) {
        return stats;
    }
    stats.groups = impl_->directory()->groupCount();
    stats.clients = impl_->directory()->peerCount();
    stats.authSuccesses = impl_->directory()->authSuccesses();
    stats.authFailures = impl_->directory()->authFailures();
    stats.adminAuthSuccesses = impl_->directory()->adminAuthSuccesses();
    stats.adminAuthFailures = impl_->directory()->adminAuthFailures();
    return stats;
}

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

ClientHandle::ClientHandle(std::shared_ptr<LocalClient> impl,
                           std::shared_ptr<GroupClientController> groupClient)
    : impl_(std::move(impl)),
      groupClient_(std::move(groupClient)) {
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
    if (!impl_) {
        return;
    }
    auto groupClient = groupClient_;
    impl_->setMessageHandler(
        [handler = std::move(handler), groupClient](const Message& message) {
            if (groupClient && groupClient->handle(message.logicalPayload)) {
                return;
            }
            if (handler) {
                handler(message);
            }
        });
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

Result ClientHandle::requestGroupClients() {
    if (!impl_ || !groupClient_) {
        return failure("ClientHandle", Status::NotStarted,
                       "group client profile is not configured");
    }
    if (!sendUdpGroupControl(impl_.get(),
                             groupClient_->buildPeerListRequest())) {
        return failure("ClientHandle", Status::SendFailed,
                       "group client list request failed");
    }
    return {};
}

Result ClientHandle::sendToGroupClient(const std::string& targetGuid,
                                       const Bytes& payload) {
    if (!impl_ || !groupClient_) {
        return failure("ClientHandle", Status::NotStarted,
                       "group client profile is not configured");
    }
    if (!groupClient_->state().authenticated) {
        return failure("ClientHandle", Status::AuthenticationFailed,
                       "client is not authenticated");
    }
    if (targetGuid.empty()) {
        return failure("ClientHandle", Status::InvalidArgument,
                       "targetGuid must not be empty");
    }
    if (!sendUdpGroupControl(
            impl_.get(),
            groupClient_->buildSendRequest(targetGuid, payload))) {
        return failure("ClientHandle", Status::SendFailed,
                       "group client send request failed");
    }
    return {};
}

GroupAuthState ClientHandle::groupAuthState() const {
    return groupClient_ ? groupClient_->state() : GroupAuthState{};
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

void TcpServerHandle::setHeartbeatReplyEnabled(bool enabled) {
    if (impl_) {
        impl_->setHeartbeatReplyEnabled(enabled);
    }
}

bool TcpServerHandle::heartbeatReplyEnabled() const {
    return impl_ ? impl_->heartbeatReplyEnabled() : true;
}

void TcpServerHandle::setHeartbeatReplySuffix(const Bytes& suffix) {
    if (impl_) {
        impl_->setHeartbeatReplySuffix(suffix);
    }
}

Bytes TcpServerHandle::heartbeatReplySuffix() const {
    return impl_ ? impl_->heartbeatReplySuffix() : Bytes{};
}

Result TcpServerHandle::sendTo(std::uint64_t clientId, const Bytes& payload) {
    if (!impl_) {
        return failure("TcpServerHandle", Status::NotStarted,
                       "tcp server handle is empty");
    }
    if (!impl_->sendToClient(static_cast<quint64>(clientId),
                             bytesToQByteArray(payload))) {
        return failure("TcpServerHandle", Status::InvalidArgument,
                       "tcp client " + std::to_string(clientId) +
                           " is not connected");
    }
    return {};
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

TcpClientHandle::TcpClientHandle(
    std::shared_ptr<TcpClientChannel> impl,
    std::shared_ptr<GroupClientController> groupClient)
    : impl_(std::move(impl)),
      groupClient_(std::move(groupClient)) {}

void TcpClientHandle::setDataHandler(TcpDataHandler handler) {
    if (!impl_) {
        return;
    }
    auto groupClient = groupClient_;
    impl_->setDataHandler(
        [handler = std::move(handler), groupClient](quint64 clientId,
                                                    const QByteArray& payload) {
            const Bytes bytes = qByteArrayToBytes(payload);
            if (groupClient && groupClient->handle(bytes)) {
                return;
            }
            if (handler) {
                handler(clientId, bytes);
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

void TcpClientHandle::setHeartbeatOptions(const HeartbeatOptions& options) {
    if (impl_) {
        impl_->setHeartbeatOptions(toTcpHeartbeat(options));
    }
}

HeartbeatOptions TcpClientHandle::heartbeatOptions() const {
    return impl_ ? toSdkHeartbeat(impl_->heartbeatOptions())
                 : HeartbeatOptions{};
}

void TcpClientHandle::setHeartbeatHandler(HeartbeatHandler handler) {
    if (!impl_) {
        return;
    }
    impl_->setHeartbeatHandler(
        [handler](TcpHeartbeatStatus status, const Bytes& payload,
                  std::uint64_t rttUs, std::uint32_t missed) {
            if (handler) {
                handler(toSdkHeartbeatStatus(status), payload, rttUs, missed);
            }
        });
}

bool TcpClientHandle::sendHeartbeatNow() {
    return impl_ && impl_->sendHeartbeatNow();
}

HeartbeatState TcpClientHandle::heartbeatState() const {
    HeartbeatState state;
    if (!impl_) {
        return state;
    }
    const auto local = impl_->heartbeatState();
    state.enabled = local.enabled;
    state.alive = local.alive;
    state.lastSentUs = local.lastSentUs;
    state.lastReplyUs = local.lastReplyUs;
    state.lastRttUs = local.lastRttUs;
    state.missed = local.missed;
    return state;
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

Result TcpClientHandle::requestGroupClients() {
    if (!impl_ || !groupClient_) {
        return failure("TcpClientHandle", Status::NotStarted,
                       "group client profile is not configured");
    }
    if (!impl_->send(bytesToQByteArray(groupClient_->buildPeerListRequest()))) {
        return failure("TcpClientHandle", Status::SendFailed,
                       "group client list request failed");
    }
    return {};
}

Result TcpClientHandle::sendToGroupClient(const std::string& targetGuid,
                                          const Bytes& payload) {
    if (!impl_ || !groupClient_) {
        return failure("TcpClientHandle", Status::NotStarted,
                       "group client profile is not configured");
    }
    if (!groupClient_->state().authenticated) {
        return failure("TcpClientHandle", Status::AuthenticationFailed,
                       "client is not authenticated");
    }
    if (targetGuid.empty()) {
        return failure("TcpClientHandle", Status::InvalidArgument,
                       "targetGuid must not be empty");
    }
    if (!impl_->send(bytesToQByteArray(
            groupClient_->buildSendRequest(targetGuid, payload)))) {
        return failure("TcpClientHandle", Status::SendFailed,
                       "group client send request failed");
    }
    return {};
}

Result TcpClientHandle::sendToGroupClientData(const std::string& targetGuid,
                                              const Bytes& payload) {
    if (!impl_ || !groupClient_) {
        return failure("TcpClientHandle", Status::NotStarted,
                       "group client profile is not configured");
    }
    if (!groupClient_->state().authenticated) {
        return failure("TcpClientHandle", Status::AuthenticationFailed,
                       "client is not authenticated");
    }
    if (targetGuid.empty()) {
        return failure("TcpClientHandle", Status::InvalidArgument,
                       "targetGuid must not be empty");
    }
    const Bytes wire = groupClient_->buildSendDataRequest(targetGuid, payload);
    if (wire.empty()) {
        return failure("TcpClientHandle", Status::InvalidArgument,
                       "group data message encode failed");
    }
    if (!impl_->send(bytesToQByteArray(wire))) {
        return failure("TcpClientHandle", Status::SendFailed,
                       "group data send failed");
    }
    return {};
}

GroupAuthState TcpClientHandle::groupAuthState() const {
    return groupClient_ ? groupClient_->state() : GroupAuthState{};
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

struct MqttHandle::State {
    MqttDataHandler dataHandler;
    MqttTopicDataHandler topicDataHandler;
    std::mutex envelopeMutex;
    std::unordered_set<std::string> seenEnvelopeIds;
    std::atomic<std::uint64_t> published{0};
    std::atomic<std::uint64_t> publishBytes{0};
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> receiveBytes{0};
    std::atomic<std::uint64_t> decodeFailures{0};
};

namespace {

std::uint64_t nowUs() {
    using clock = std::chrono::steady_clock;
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            clock::now().time_since_epoch())
            .count());
}

std::uint64_t nextEnvelopeIdNumber() {
    static std::atomic<std::uint64_t> counter{0};
    return counter.fetch_add(1) + 1;
}

CloudTransportConfig makeMqttConfig(const MqttOptions& options) {
    CloudTransportConfig config;
    config.type = CloudProtocol::Mqtt;
    config.endpoint = options.brokerUri;
    config.topic = options.topic;
    config.timeoutMs = options.timeoutMs;
    config.enableTls = options.enableTls;
    config.qos = options.qos;
    config.maxInFlight = options.maxInFlight;
    config.maxQueuedPublishes = options.maxQueuedPublishes;
    config.ackTimeoutMs = options.ackTimeoutMs;
    config.persistDirectory = options.persistDirectory;
    if (!options.clientId.empty()) {
        config.headers["clientId"] = options.clientId;
    }
    return config;
}

bool encodeCloudMessage(const Bytes& payload, TransportType transport,
                        Bytes* out, std::string* error,
                        std::string* envelopeIdOut) {
    if (!out) {
        if (error) {
            *error = "out must not be null";
        }
        return false;
    }

    CloudEnvelope envelope;
    const auto number = nextEnvelopeIdNumber();
    envelope.transportType = transport;
    envelope.envelopeId = "sp-cloud-" + std::to_string(number);
    envelope.envelopeIdNum = number;
    envelope.timestampUs = nowUs();
    envelope.logicalPayload = payload;

    const auto encoded = encodeCloudEnvelope(envelope);
    if (!encoded.ok()) {
        if (error) {
            *error = errorName(encoded.error);
        }
        return false;
    }
    *out = encoded.value;
    if (envelopeIdOut) {
        *envelopeIdOut = envelope.envelopeId;
    }
    return true;
}

bool encodeMqttMessage(const Bytes& payload, Bytes* out, std::string* error,
                       std::string* envelopeIdOut) {
    return encodeCloudMessage(payload, TransportType::Mqtt, out, error,
                              envelopeIdOut);
}

std::string mqttSubscribeTopic(const MqttOptions& options) {
    return options.subscribeTopic.empty() ? options.topic
                                          : options.subscribeTopic;
}

Result connectMqttTransport(const MqttOptions& options,
                            std::shared_ptr<ICloudTransport>* out,
                            const char* component) {
    if (!out) {
        return failure(component, Status::InvalidArgument,
                       "transport output must not be null");
    }
    if (options.topic.empty()) {
        return failure(component, Status::InvalidArgument,
                       "mqtt topic must not be empty");
    }

    auto transport = std::make_shared<MqttCloudTransport>(makeMqttConfig(options));
    const auto connected = transport->connect();
    if (!connected.ok()) {
        return failure(component, Status::ConnectFailed,
                       errorName(connected.error));
    }

    *out = std::move(transport);
    return {};
}

} // namespace

MqttHandle::MqttHandle(
    std::shared_ptr<ICloudTransport> impl,
    std::string publishTopic,
    std::string subscribeTopic,
    std::shared_ptr<GroupDirectory> groupDirectory,
    std::shared_ptr<GroupClientController> groupClient)
    : impl_(std::move(impl)),
      state_(std::make_shared<State>()),
      publishTopic_(std::move(publishTopic)),
      subscribeTopic_(std::move(subscribeTopic)),
      groupClient_(std::move(groupClient)) {
    if (!impl_) {
        return;
    }
    if (groupDirectory) {
        GroupRoute route;
        route.transport = GroupTransport::Mqtt;
        route.topic = publishTopic_;
        auto publishTopic = publishTopic_;
        groupServer_ = std::make_shared<GroupServerController>(
            std::move(groupDirectory),
            [this, publishTopic](const GroupPeerInfo&, const Bytes& payload) {
                return publishCloudControl(impl_.get(), nullptr, publishTopic,
                                           TransportType::Mqtt, payload)
                    .ok();
            });
    }

    auto state = state_;
    auto* groupServer = groupServer_.get();
    auto* groupClientPtr = groupClient_.get();
    auto serverTopic = publishTopic_;
    impl_->subscribe(subscribeTopic_,
                     [state, groupServer, groupClientPtr, serverTopic](
                         const std::string& topic, const Bytes& payload) {
                         const auto decoded = decodeCloudEnvelope(payload);
                         if (!decoded.ok()) {
                             ++state->decodeFailures;
                             return;
                         }
                         {
                             std::lock_guard<std::mutex> lock(
                                 state->envelopeMutex);
                             if (!state->seenEnvelopeIds.insert(
                                      decoded.value.envelopeId)
                                      .second) {
                                 return;
                             }
                         }
                         ++state->received;
                         state->receiveBytes +=
                             decoded.value.logicalPayload.size();

                         if (state->topicDataHandler &&
                             state->topicDataHandler(
                                 topic, decoded.value.logicalPayload)) {
                             return;
                         }

                         GroupRoute route;
                         route.transport = GroupTransport::Mqtt;
                         route.topic = serverTopic;
                         Bytes response;
                         if (groupServer &&
                             groupServer->handle(decoded.value.logicalPayload,
                                                 route, &response)) {
                             return;
                         }
                         if (groupClientPtr &&
                             groupClientPtr->handle(decoded.value.logicalPayload)) {
                             return;
                         }
                         if (state->dataHandler) {
                             state->dataHandler(decoded.value.logicalPayload);
                         }
                     });
}

void MqttHandle::setDataHandler(MqttDataHandler handler) {
    if (state_) {
        state_->dataHandler = std::move(handler);
    }
}

void MqttHandle::setTopicDataHandler(MqttTopicDataHandler handler) {
    if (state_) {
        state_->topicDataHandler = std::move(handler);
    }
}

Result MqttHandle::publish(const Bytes& payload) {
    if (!impl_) {
        return failure("MqttHandle", Status::NotStarted,
                       "mqtt handle is empty");
    }

    Bytes wire;
    std::string error;
    std::string envelopeId;
    if (!encodeMqttMessage(payload, &wire, &error, &envelopeId)) {
        return failure("MqttHandle", Status::InternalError, error);
    }

    const auto published = impl_->publish(envelopeId, wire);
    if (!published.ok()) {
        const auto status = published.error == ErrorCode::RateLimited
                                ? Status::Busy
                                : Status::SendFailed;
        return failure("MqttHandle", status, published.message);
    }

    if (state_) {
        ++state_->published;
        state_->publishBytes += payload.size();
    }
    return {};
}

Result MqttHandle::publish(const std::string& text) {
    Bytes payload(text.size());
    if (!text.empty()) {
        std::memcpy(payload.data(), text.data(), text.size());
    }
    return publish(payload);
}

Result MqttHandle::publishToTopic(const std::string& topic,
                                  const Bytes& payload) {
    if (!impl_) {
        return failure("MqttHandle", Status::NotStarted,
                       "mqtt handle is empty");
    }
    if (topic.empty()) {
        return failure("MqttHandle", Status::InvalidArgument,
                       "topic must not be empty");
    }
    if (topic.find('+') != std::string::npos ||
        topic.find('#') != std::string::npos) {
        return failure("MqttHandle", Status::InvalidArgument,
                       "publish topic must not contain wildcards");
    }

    Bytes wire;
    std::string error;
    std::string envelopeId;
    if (!encodeMqttMessage(payload, &wire, &error, &envelopeId)) {
        return failure("MqttHandle", Status::InternalError, error);
    }

    const auto published = impl_->publishTo(topic, envelopeId, wire);
    if (!published.ok()) {
        const auto status = published.error == ErrorCode::RateLimited
                                ? Status::Busy
                                : Status::SendFailed;
        return failure("MqttHandle", status, published.message);
    }

    if (state_) {
        ++state_->published;
        state_->publishBytes += payload.size();
    }
    return {};
}

Result MqttHandle::publishToTopic(const std::string& topic,
                                  const std::string& text) {
    Bytes payload(text.size());
    if (!text.empty()) {
        std::memcpy(payload.data(), text.data(), text.size());
    }
    return publishToTopic(topic, payload);
}

Result MqttHandle::requestGroupClients() {
    if (!groupClient_) {
        return failure("MqttHandle", Status::NotStarted,
                       "group client profile is not configured");
    }
    return publishCloudControl(impl_.get(), nullptr, publishTopic_,
                               TransportType::Mqtt,
                               groupClient_->buildPeerListRequest());
}

Result MqttHandle::sendToGroupClient(const std::string& targetGuid,
                                     const Bytes& payload) {
    if (!groupClient_) {
        return failure("MqttHandle", Status::NotStarted,
                       "group client profile is not configured");
    }
    if (!groupClient_->state().authenticated) {
        return failure("MqttHandle", Status::AuthenticationFailed,
                       "client is not authenticated");
    }
    if (targetGuid.empty()) {
        return failure("MqttHandle", Status::InvalidArgument,
                       "targetGuid must not be empty");
    }
    return publishCloudControl(impl_.get(), nullptr, publishTopic_,
                               TransportType::Mqtt,
                               groupClient_->buildSendRequest(targetGuid,
                                                              payload));
}

GroupAuthState MqttHandle::groupAuthState() const {
    return groupClient_ ? groupClient_->state() : GroupAuthState{};
}

MqttStats MqttHandle::stats() const {
    MqttStats stats;
    if (state_) {
        stats.published = state_->published.load();
        stats.publishBytes = state_->publishBytes.load();
        stats.received = state_->received.load();
        stats.receiveBytes = state_->receiveBytes.load();
        stats.decodeFailures = state_->decodeFailures.load();
    }
    if (impl_) {
        const auto transport = impl_->stats();
        stats.accepted = transport.accepted;
        stats.acked = transport.acked;
        stats.retransmitted = transport.retransmitted;
        stats.rateLimited = transport.rateLimited;
        stats.persisted = transport.persisted;
        stats.expired = transport.expired;
        stats.queued = transport.queued;
        stats.inFlight = transport.inFlight;
        stats.healthy = transport.healthy;
        stats.latencyMs = transport.latencyMs;
    }
    return stats;
}

bool MqttHandle::healthy() const {
    return impl_ && impl_->healthy();
}

Result MqttHandle::close() {
    if (!impl_) {
        return failure("MqttHandle", Status::NotStarted,
                       "mqtt handle is empty");
    }
    impl_->close();
    return {};
}

ICloudTransport* MqttHandle::raw() const {
    return impl_ ? impl_.get() : nullptr;
}

Result SharePanelSdk::startMqttServer(const MqttServerOptions& options,
                                      MqttServerHandle* out) {
    if (!out) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "out must not be null");
    }
    *out = MqttServerHandle{};

    std::shared_ptr<ICloudTransport> transport;
    auto result = connectMqttTransport(options, &transport, "MqttServer");
    if (!result.ok()) {
        return result;
    }

    std::string error;
    auto directory = openGroupDirectory(options.groupServer, &error);
    if (options.groupServer.enabled && !directory) {
        return failure("MqttServer", Status::DatabaseError, error);
    }

    *out = MqttHandle(std::move(transport), options.topic,
                      mqttSubscribeTopic(options), std::move(directory));
    return {};
}

Result SharePanelSdk::connectMqttClient(const MqttClientOptions& options,
                                        MqttClientHandle* out) {
    if (!out) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "out must not be null");
    }
    *out = MqttClientHandle{};

    std::shared_ptr<ICloudTransport> transport;
    auto result = connectMqttTransport(options, &transport, "MqttClient");
    if (!result.ok()) {
        return result;
    }

    auto groupClient = makeGroupClientController(options.groupClient);
    auto handle = MqttHandle(std::move(transport), options.topic,
                             mqttSubscribeTopic(options), nullptr,
                             std::move(groupClient));
    if (options.groupClient.guid.empty() && options.groupClient.account.empty()) {
        *out = std::move(handle);
        return {};
    }
    if (!handle.groupClient_) {
        return failure("MqttClient", Status::InvalidArgument,
                       "group guid, account and password are required");
    }

    auto authResult = publishCloudControl(handle.impl_.get(), nullptr,
                                          handle.publishTopic_,
                                          TransportType::Mqtt,
                                          handle.groupClient_->buildAuthRequest());
    if (!authResult.ok()) {
        return authResult;
    }

    *out = std::move(handle);
    return {};
}

struct WebSocketHandle::State {
    WebSocketDataHandler dataHandler;
    std::mutex envelopeMutex;
    std::unordered_set<std::string> seenEnvelopeIds;
    std::atomic<std::uint64_t> published{0};
    std::atomic<std::uint64_t> publishBytes{0};
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> receiveBytes{0};
    std::atomic<std::uint64_t> decodeFailures{0};
};

namespace {

CloudTransportConfig makeWebSocketConfig(const WebSocketOptions& options) {
    CloudTransportConfig config;
    config.type = CloudProtocol::WebSocket;
    config.endpoint = options.url;
    config.topic = options.topic;
    config.timeoutMs = options.timeoutMs;
    return config;
}

std::string webSocketSubscribeTopic(const WebSocketOptions& options) {
    return options.subscribeTopic.empty() ? options.topic
                                          : options.subscribeTopic;
}

bool parseWebSocketListenAddress(const std::string& url,
                                  std::string* host, quint16* port,
                                  std::string* error) {
    const QUrl parsed(QString::fromStdString(url));
    if (!parsed.isValid() || parsed.host().isEmpty()) {
        if (error) {
            *error = "invalid websocket url";
        }
        return false;
    }
    if (host) {
        *host = parsed.host().toStdString();
    }
    if (port) {
        const int defaultPort = parsed.scheme() == QStringLiteral("wss") ? 443 : 80;
        const int value = parsed.port(defaultPort);
        *port = static_cast<quint16>(value);
    }
    return true;
}

} // namespace

WebSocketHandle::WebSocketHandle(
    std::shared_ptr<ICloudTransport> client,
    std::shared_ptr<WebSocketCloudServer> server,
    std::string publishTopic,
    std::string subscribeTopic,
    std::shared_ptr<GroupDirectory> groupDirectory,
    std::shared_ptr<GroupClientController> groupClient)
    : client_(std::move(client)),
      server_(std::move(server)),
      state_(std::make_shared<State>()),
      publishTopic_(std::move(publishTopic)),
      subscribeTopic_(std::move(subscribeTopic)),
      groupClient_(std::move(groupClient)) {
    auto state = state_;
    auto* groupServerPtr = static_cast<GroupServerController*>(nullptr);

    if (server_ && groupDirectory) {
        GroupRoute route;
        route.transport = GroupTransport::WebSocket;
        route.topic = publishTopic_;
        auto publishTopic = publishTopic_;
        groupServer_ = std::make_shared<GroupServerController>(
            std::move(groupDirectory),
            [this, publishTopic](const GroupPeerInfo&, const Bytes& payload) {
                return publishCloudControl(nullptr, server_.get(), publishTopic,
                                           TransportType::WebSocket, payload)
                    .ok();
            });
    }
    groupServerPtr = groupServer_.get();

    auto* groupClientPtr = groupClient_.get();
    auto processTopic = publishTopic_;
    auto processLogical =
        [state, groupServerPtr, groupClientPtr, processTopic](
            const Bytes& logicalPayload) {
            GroupRoute route;
            route.transport = GroupTransport::WebSocket;
            route.topic = processTopic;
            Bytes response;
            if (groupServerPtr &&
                groupServerPtr->handle(logicalPayload, route, &response)) {
                return;
            }
            if (groupClientPtr && groupClientPtr->handle(logicalPayload)) {
                return;
            }
            if (state->dataHandler) {
                state->dataHandler(logicalPayload);
            }
        };

    if (client_) {
        client_->subscribe(subscribeTopic_,
                           [state, processLogical](const std::string&,
                                                   const Bytes& payload) {
                               const auto decoded = decodeCloudEnvelope(payload);
                               if (!decoded.ok()) {
                                   ++state->decodeFailures;
                                   return;
                               }
                               {
                                   std::lock_guard<std::mutex> lock(
                                       state->envelopeMutex);
                                   if (!state->seenEnvelopeIds.insert(
                                            decoded.value.envelopeId)
                                            .second) {
                                       return;
                                   }
                               }
                               ++state->received;
                               state->receiveBytes +=
                                   decoded.value.logicalPayload.size();
                               processLogical(decoded.value.logicalPayload);
                           });
    }

    if (server_) {
        server_->setDataHandler(
            [state, processLogical](const std::string&, const Bytes& payload) {
                ++state->received;
                state->receiveBytes += payload.size();
                const auto decoded = decodeCloudEnvelope(payload);
                if (!decoded.ok()) {
                    ++state->decodeFailures;
                    return;
                }
                std::lock_guard<std::mutex> lock(state->envelopeMutex);
                state->seenEnvelopeIds.insert(decoded.value.envelopeId);
                processLogical(decoded.value.logicalPayload);
            });
    }
}

void WebSocketHandle::setDataHandler(WebSocketDataHandler handler) {
    if (state_) {
        state_->dataHandler = std::move(handler);
    }
}

Result WebSocketHandle::publish(const Bytes& payload) {
    if (!client_ && !server_) {
        return failure("WebSocketHandle", Status::NotStarted,
                       "websocket handle is empty");
    }

    Bytes wire;
    std::string error;
    std::string envelopeId;
    if (!encodeCloudMessage(payload, TransportType::WebSocket, &wire, &error,
                            &envelopeId)) {
        return failure("WebSocketHandle", Status::InternalError, error);
    }

    CloudPublishResult published;
    if (client_) {
        published = client_->publish(envelopeId, wire);
    } else {
        if (server_->publish(publishTopic_, wire)) {
            published.accepted = true;
            published.error = ErrorCode::Ok;
        } else {
            published.error = ErrorCode::InternalError;
            published.message = "websocket publish failed";
        }
    }
    if (!published.ok()) {
        const auto status = published.error == ErrorCode::RateLimited
                                ? Status::Busy
                                : Status::SendFailed;
        return failure("WebSocketHandle", status, published.message);
    }

    if (state_) {
        ++state_->published;
        state_->publishBytes += payload.size();
    }
    return {};
}

Result WebSocketHandle::publish(const std::string& text) {
    Bytes payload(text.size());
    if (!text.empty()) {
        std::memcpy(payload.data(), text.data(), text.size());
    }
    return publish(payload);
}

Result WebSocketHandle::requestGroupClients() {
    if (!groupClient_) {
        return failure("WebSocketHandle", Status::NotStarted,
                       "group client profile is not configured");
    }
    return publishCloudControl(client_.get(), server_.get(), publishTopic_,
                               TransportType::WebSocket,
                               groupClient_->buildPeerListRequest());
}

Result WebSocketHandle::sendToGroupClient(const std::string& targetGuid,
                                          const Bytes& payload) {
    if (!groupClient_) {
        return failure("WebSocketHandle", Status::NotStarted,
                       "group client profile is not configured");
    }
    if (!groupClient_->state().authenticated) {
        return failure("WebSocketHandle", Status::AuthenticationFailed,
                       "client is not authenticated");
    }
    if (targetGuid.empty()) {
        return failure("WebSocketHandle", Status::InvalidArgument,
                       "targetGuid must not be empty");
    }
    return publishCloudControl(client_.get(), server_.get(), publishTopic_,
                               TransportType::WebSocket,
                               groupClient_->buildSendRequest(targetGuid,
                                                              payload));
}

GroupAuthState WebSocketHandle::groupAuthState() const {
    return groupClient_ ? groupClient_->state() : GroupAuthState{};
}

WebSocketStats WebSocketHandle::stats() const {
    WebSocketStats stats;
    if (state_) {
        stats.published = state_->published.load();
        stats.publishBytes = state_->publishBytes.load();
        stats.received = state_->received.load();
        stats.receiveBytes = state_->receiveBytes.load();
        stats.decodeFailures = state_->decodeFailures.load();
    }

    if (client_) {
        const auto transport = client_->stats();
        stats.accepted = transport.accepted;
        stats.rejected = transport.rejected;
        stats.rateLimited = transport.rateLimited;
        stats.published = transport.published;
        stats.received = transport.received;
        stats.healthy = transport.healthy;
        stats.latencyMs = transport.latencyMs;
    } else if (server_) {
        const auto transport = server_->stats();
        stats.accepted = transport.accepted;
        stats.rejected = transport.rejected;
        stats.rateLimited = transport.rateLimited;
        stats.published = transport.published;
        stats.received = transport.received;
        stats.clientCount = server_->clientCount();
        stats.healthy = transport.healthy;
        stats.latencyMs = transport.latencyMs;
    }
    return stats;
}

bool WebSocketHandle::healthy() const {
    return client_ ? client_->healthy() : (server_ && server_->healthy());
}

int WebSocketHandle::clientCount() const {
    return server_ ? server_->clientCount() : 0;
}

Result WebSocketHandle::close() {
    if (client_) {
        client_->close();
        return {};
    }
    if (server_) {
        server_->close();
        return {};
    }
    return failure("WebSocketHandle", Status::NotStarted,
                   "websocket handle is empty");
}

Result SharePanelSdk::startWebSocketServer(const WebSocketServerOptions& options,
                                           WebSocketServerHandle* out) {
    if (!out) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "out must not be null");
    }
    *out = WebSocketServerHandle{};

    std::string host;
    quint16 port = 0;
    std::string error;
    if (!parseWebSocketListenAddress(options.url, &host, &port, &error)) {
        return failure("SharePanelSdk", Status::InvalidArgument, error);
    }
    if (options.topic.empty()) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "websocket topic must not be empty");
    }

    auto server = std::make_shared<WebSocketCloudServer>();
    server->setMaxFrameBytes(options.maxFrameBytes);
    if (!server->listen(host, port, options.maxClients)) {
        return failure("SharePanelSdk", Status::ConnectFailed,
                       "websocket server listen failed");
    }

    std::string dbError;
    auto directory = openGroupDirectory(options.groupServer, &dbError);
    if (options.groupServer.enabled && !directory) {
        return failure("WebSocketServer", Status::DatabaseError, dbError);
    }

    *out = WebSocketHandle(nullptr, server, options.topic,
                           webSocketSubscribeTopic(options),
                           std::move(directory));
    return {};
}

Result SharePanelSdk::connectWebSocketClient(
    const WebSocketClientOptions& options, WebSocketClientHandle* out) {
    if (!out) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "out must not be null");
    }
    *out = WebSocketClientHandle{};
    if (options.topic.empty()) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "websocket topic must not be empty");
    }

    auto client =
        std::make_shared<WebSocketCloudTransport>(makeWebSocketConfig(options));
    const auto connected = client->connect();
    if (!connected.ok()) {
        return failure("SharePanelSdk", Status::ConnectFailed,
                       errorName(connected.error));
    }

    auto groupClient = makeGroupClientController(options.groupClient);
    auto handle = WebSocketHandle(client, nullptr, options.topic,
                                  webSocketSubscribeTopic(options), nullptr,
                                  std::move(groupClient));
    if (options.groupClient.guid.empty() && options.groupClient.account.empty()) {
        *out = std::move(handle);
        return {};
    }
    if (!handle.groupClient_) {
        return failure("WebSocketClient", Status::InvalidArgument,
                       "group guid, account and password are required");
    }

    auto authResult = publishCloudControl(handle.client_.get(), nullptr,
                                          handle.publishTopic_,
                                          TransportType::WebSocket,
                                          handle.groupClient_->buildAuthRequest());
    if (!authResult.ok()) {
        return authResult;
    }

    *out = std::move(handle);
    return {};
}

const char* SharePanelSdk::version() {
    return "1.0.0";
}

void SharePanelSdk::setLogSink(LogSink sink) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logSink = std::move(sink);
}

Result SharePanelSdk::openGroupDatabase(const GroupServerOptions& options,
                                        GroupAdminHandle* out) {
    if (!out) {
        return failure("SharePanelSdk", Status::InvalidArgument,
                       "out must not be null");
    }
    *out = GroupAdminHandle{};

    std::string error;
    auto directory =
        GroupDirectory::open(options.databaseStoreOptions(), &error);
    if (!directory) {
        return failure("GroupAdmin", Status::DatabaseError, error);
    }
    *out = GroupAdminHandle(
        std::make_shared<GroupAdminServiceImpl>(std::move(directory)));
    return {};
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

    std::string dbError;
    auto directory = openGroupDirectory(options.groupServer, &dbError);
    if (options.groupServer.enabled && !directory) {
        return failure("UdpServer", Status::DatabaseError, dbError);
    }

    auto codec = makeProtocolCodec(options.payloadCodec);
    const auto shards = std::clamp<std::size_t>(options.ioShardCount, 1, 8);
    auto server = std::make_shared<LocalServer>(codec, shards);
    server->setHeartbeatReplyEnabled(options.heartbeatReplyEnabled);
    server->setHeartbeatReplySuffix(options.heartbeatReplySuffix);

    std::shared_ptr<GroupServerController> groupServer;
    if (directory) {
        auto serverPtr = server;
        groupServer = std::make_shared<GroupServerController>(
            directory,
            [serverPtr](const GroupPeerInfo& target, const Bytes& payload) {
                if (target.transport != GroupTransport::Udp) {
                    return false;
                }
                return serverPtr->sendControlPayload(target.udpClientId,
                                                     payload);
            },
            options.groupServer.sharedState);
        if (options.groupServer.authExecutorThreads > 0) {
            groupServer->setAuthExecutor(std::make_shared<GroupAuthExecutor>(
                directory, options.groupServer.authExecutorThreads,
                options.groupServer.authExecutorQueue));
        }
    }

    auto userHandler = options.messageHandler;
    server->setMessageHandler(
        [server, groupServer, userHandler](const Message& message,
                                           const std::string& host,
                                           std::uint16_t port) {
            if (groupServer) {
                GroupRoute route;
                route.transport = GroupTransport::Udp;
                route.udpClientId = message.header.senderId;
                route.host = host;
                route.port = port;
                Bytes response;
                const sc::GroupResponseSink deferred =
                    [server, clientId = message.header.senderId](
                        const Bytes& answer) {
                        server->sendControlPayload(clientId, answer);
                    };
                if (groupServer->handle(message.logicalPayload, route, &response,
                                        deferred)) {
                    if (!response.empty()) {
                        server->sendControlPayload(message.header.senderId,
                                                   response);
                    }
                    return;
                }
            }
            if (userHandler) {
                userHandler(message, host, port);
            }
        });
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
    auto groupClient = makeGroupClientController(options.groupClient);
    client->setMessageHandler(
        [userHandler = options.messageHandler, groupClient](
            const Message& message) {
            if (groupClient && groupClient->handle(message.logicalPayload)) {
                return;
            }
            if (userHandler) {
                userHandler(message);
            }
        });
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

    auto handle = ClientHandle(client, groupClient);
    if (options.groupClient.guid.empty() && options.groupClient.account.empty()) {
        *out = std::move(handle);
        return {};
    }
    if (!groupClient) {
        return failure("UdpClient", Status::InvalidArgument,
                       "group guid, account and password are required");
    }
    if (!sendUdpGroupControl(client.get(),
                             groupClient->buildAuthRequest())) {
        return failure("UdpClient", Status::SendFailed,
                       "group authentication request failed");
    }

    *out = std::move(handle);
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

    std::string dbError;
    auto directory = openGroupDirectory(options.groupServer, &dbError);
    if (options.groupServer.enabled && !directory) {
        return failure("TcpServer", Status::DatabaseError, dbError);
    }

    auto server = std::make_shared<TcpServerChannel>();
    server->setMaxClientCount(options.maxClientCount);
    server->setMaxFrameBytes(options.maxFrameBytes);
    server->setMaxPendingFramesPerClient(options.maxPendingFramesPerClient);
    server->setMaxPendingBytesPerClient(options.maxPendingBytesPerClient);
    server->setHeartbeatReplyEnabled(options.heartbeatReplyEnabled);
    server->setHeartbeatReplySuffix(options.heartbeatReplySuffix);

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
        server->setDisconnectHandler([groupServer](quint64 clientId) {
            groupServer->handleDisconnect(GroupTransport::Tcp, clientId);
        });
    }

    server->setDataHandler(
        [server, groupServer, userHandler = options.dataHandler](
            quint64 clientId, const QByteArray& payload) {
            const Bytes bytes = qByteArrayToBytes(payload);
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
    auto groupClient = makeGroupClientController(options.groupClient);
    client->setDataHandler(
        [userHandler = options.dataHandler, groupClient](quint64 clientId,
                                                         const QByteArray& payload) {
            const Bytes bytes = qByteArrayToBytes(payload);
            if (groupClient && groupClient->handle(bytes)) {
                return;
            }
            if (userHandler) {
                userHandler(clientId, bytes);
            }
        });
    client->setErrorHandler(
        makeTcpErrorHandler("TcpClient", options.errorHandler));
    client->setRejectHandler(makeTcpRejectHandler(options.rejectHandler));
    client->setHeartbeatOptions(toTcpHeartbeat(options.heartbeat));
    if (options.heartbeatHandler) {
        auto heartbeatHandler = options.heartbeatHandler;
        client->setHeartbeatHandler(
            [heartbeatHandler](TcpHeartbeatStatus status,
                               const Bytes& payload, std::uint64_t rttUs,
                               std::uint32_t missed) {
                heartbeatHandler(toSdkHeartbeatStatus(status), payload, rttUs,
                                 missed);
            });
    }
    if (!client->connectTo(options.host, options.port)) {
        return failure("TcpClient", Status::ConnectFailed,
                       "tcp client connect failed");
    }

    auto handle = TcpClientHandle(client, groupClient);
    if (options.groupClient.guid.empty() && options.groupClient.account.empty()) {
        *out = std::move(handle);
        return {};
    }
    if (!groupClient) {
        return failure("TcpClient", Status::InvalidArgument,
                       "group guid, account and password are required");
    }
    if (!client->send(bytesToQByteArray(groupClient->buildAuthRequest()))) {
        return failure("TcpClient", Status::SendFailed,
                       "group authentication request failed");
    }

    *out = std::move(handle);
    return {};
}

std::shared_ptr<PayloadDatasetCodec>
SharePanelSdk::makeDefaultPayloadDatasetCodec() {
    return std::make_shared<DefaultPayloadDatasetCodec>();
}

std::shared_ptr<LoadCodec> SharePanelSdk::makeDefaultLoadCodec() {
    return std::make_shared<DefaultLoadCodec>();
}

std::shared_ptr<LoadCodec> SharePanelSdk::makeDefaultLoadDataCodec() {
    return makeDefaultLoadCodec();
}

std::shared_ptr<LoadCodecRegistry> SharePanelSdk::makeDefaultLoadCodecRegistry() {
    auto registry = std::make_shared<DefaultLoadCodecRegistry>();
    registry->registerCodec(1, "load-native-k1", makeDefaultLoadCodec());
    return registry;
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
