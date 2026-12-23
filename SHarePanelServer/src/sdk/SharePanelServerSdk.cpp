#include "SharePanel/SDK/SharePanelServerSdk.h"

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
    bool primary,
    std::uint32_t roleId) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    std::string error;
    if (!impl_->directory()->createClientAccount(
            superAdminAccount, superAdminPassword, account, guid, groupId,
            password, displayName, out, &error, programTypeId, primary, roleId)) {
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

Result GroupAdminHandle::createRole(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    std::uint32_t groupId,
    std::uint32_t roleId,
    const std::string& name,
    GroupRoleInfo* out) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    std::string error;
    if (!impl_->directory()->createRole(
            superAdminAccount, superAdminPassword, groupId, roleId, name,
            out, &error)) {
        return failure("GroupAdminHandle", Status::InvalidArgument, error);
    }
    return {};
}

Result GroupAdminHandle::listRoles(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    std::uint32_t groupId,
    std::vector<GroupRoleInfo>* out) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    if (!out) {
        return failure("GroupAdminHandle", Status::InvalidArgument,
                       "out must not be null");
    }
    std::string error;
    if (!impl_->directory()->listRoles(
            superAdminAccount, superAdminPassword, groupId, out, &error)) {
        return failure("GroupAdminHandle", Status::InvalidArgument, error);
    }
    return {};
}

Result GroupAdminHandle::deleteRole(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    std::uint32_t groupId,
    std::uint32_t roleId) {
    if (!impl_) {
        return failure("GroupAdminHandle", Status::NotStarted,
                       "group admin handle is empty");
    }
    std::string error;
    if (!impl_->directory()->deleteRole(
            superAdminAccount, superAdminPassword, groupId, roleId, &error)) {
        return failure("GroupAdminHandle", Status::InvalidArgument, error);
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
    std::shared_ptr<GroupDirectory> groupDirectory)
    : impl_(std::move(impl)),
      state_(std::make_shared<State>()),
      publishTopic_(std::move(publishTopic)),
      subscribeTopic_(std::move(subscribeTopic)) {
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
    auto serverTopic = publishTopic_;
    impl_->subscribe(subscribeTopic_,
                     [state, groupServer, serverTopic](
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

Result SharePanelServerSdk::startMqttServer(const MqttServerOptions& options,
                                      MqttServerHandle* out) {
    if (!out) {
        return failure("SharePanelServerSdk", Status::InvalidArgument,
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
    std::shared_ptr<WebSocketCloudServer> server,
    std::string publishTopic,
    std::string subscribeTopic,
    std::shared_ptr<GroupDirectory> groupDirectory)
    : server_(std::move(server)),
      state_(std::make_shared<State>()),
      publishTopic_(std::move(publishTopic)),
      subscribeTopic_(std::move(subscribeTopic)) {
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

    auto processTopic = publishTopic_;
    auto processLogical =
        [state, groupServerPtr, processTopic](
            const Bytes& logicalPayload) {
            GroupRoute route;
            route.transport = GroupTransport::WebSocket;
            route.topic = processTopic;
            Bytes response;
            if (groupServerPtr &&
                groupServerPtr->handle(logicalPayload, route, &response)) {
                return;
            }
            if (state->dataHandler) {
                state->dataHandler(logicalPayload);
            }
        };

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
    if (!server_) {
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
    if (server_->publish(publishTopic_, wire)) {
        published.accepted = true;
        published.error = ErrorCode::Ok;
    } else {
        published.error = ErrorCode::InternalError;
        published.message = "websocket publish failed";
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

WebSocketStats WebSocketHandle::stats() const {
    WebSocketStats stats;
    if (state_) {
        stats.published = state_->published.load();
        stats.publishBytes = state_->publishBytes.load();
        stats.received = state_->received.load();
        stats.receiveBytes = state_->receiveBytes.load();
        stats.decodeFailures = state_->decodeFailures.load();
    }

    if (server_) {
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
    return server_ && server_->healthy();
}

int WebSocketHandle::clientCount() const {
    return server_ ? server_->clientCount() : 0;
}

Result WebSocketHandle::close() {
    if (server_) {
        server_->close();
        return {};
    }
    return failure("WebSocketHandle", Status::NotStarted,
                   "websocket handle is empty");
}

Result SharePanelServerSdk::startWebSocketServer(const WebSocketServerOptions& options,
                                           WebSocketServerHandle* out) {
    if (!out) {
        return failure("SharePanelServerSdk", Status::InvalidArgument,
                       "out must not be null");
    }
    *out = WebSocketServerHandle{};

    std::string host;
    quint16 port = 0;
    std::string error;
    if (!parseWebSocketListenAddress(options.url, &host, &port, &error)) {
        return failure("SharePanelServerSdk", Status::InvalidArgument, error);
    }
    if (options.topic.empty()) {
        return failure("SharePanelServerSdk", Status::InvalidArgument,
                       "websocket topic must not be empty");
    }

    auto server = std::make_shared<WebSocketCloudServer>();
    server->setMaxFrameBytes(options.maxFrameBytes);
    if (!server->listen(host, port, options.maxClients)) {
        return failure("SharePanelServerSdk", Status::ConnectFailed,
                       "websocket server listen failed");
    }

    std::string dbError;
    auto directory = openGroupDirectory(options.groupServer, &dbError);
    if (options.groupServer.enabled && !directory) {
        return failure("WebSocketServer", Status::DatabaseError, dbError);
    }

    *out = WebSocketHandle(server, options.topic,
                           webSocketSubscribeTopic(options),
                           std::move(directory));
    return {};
}

const char* SharePanelServerSdk::version() {
    return "1.0.0";
}

void SharePanelServerSdk::setLogSink(LogSink sink) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logSink = std::move(sink);
}

Result SharePanelServerSdk::openGroupDatabase(const GroupServerOptions& options,
                                        GroupAdminHandle* out) {
    if (!out) {
        return failure("SharePanelServerSdk", Status::InvalidArgument,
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

Result SharePanelServerSdk::startUdpServer(const UdpServerOptions& options,
                                     ServerHandle* out) {
    if (!out) {
        return failure("SharePanelServerSdk", Status::InvalidArgument,
                       "out must not be null");
    }
    *out = ServerHandle{};
    if (options.port == 0) {
        return failure("SharePanelServerSdk", Status::InvalidArgument,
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

std::shared_ptr<PayloadDatasetCodec>
SharePanelServerSdk::makeDefaultPayloadDatasetCodec() {
    return std::make_shared<DefaultPayloadDatasetCodec>();
}

std::shared_ptr<LoadCodec> SharePanelServerSdk::makeDefaultLoadCodec() {
    return std::make_shared<DefaultLoadCodec>();
}

std::shared_ptr<LoadCodec> SharePanelServerSdk::makeDefaultLoadDataCodec() {
    return makeDefaultLoadCodec();
}

std::shared_ptr<LoadCodecRegistry> SharePanelServerSdk::makeDefaultLoadCodecRegistry() {
    auto registry = std::make_shared<DefaultLoadCodecRegistry>();
    registry->registerCodec(1, "load-native-k1", makeDefaultLoadCodec());
    return registry;
}

PayloadDataset SharePanelServerSdk::makePayloadDataset(const Bytes& body,
                                                 PayloadEncoding encoding) {
    return BusinessPayloadCodec::makeSimple(body, encoding);
}

PayloadDataset SharePanelServerSdk::makePayloadDataset(const std::string& text,
                                                 PayloadEncoding encoding) {
    Bytes body(text.size());
    if (!text.empty()) {
        std::memcpy(body.data(), text.data(), text.size());
    }
    return makePayloadDataset(body, encoding);
}

Bytes SharePanelServerSdk::makePayload(const Bytes& body) {
    const auto business = makePayloadDataset(body);
    if (business.sections.empty()) {
        return {};
    }
    return business.sections.front().value;
}

Bytes SharePanelServerSdk::makePayload(const std::string& text) {
    Bytes body(text.size());
    if (!text.empty()) {
        std::memcpy(body.data(), text.data(), text.size());
    }
    return makePayload(body);
}

Bytes SharePanelServerSdk::encodeMessage(const Message& message) {
    ProtocolCodec codec;
    const auto result = codec.encodeFullMessage(message);
    if (!result.ok()) {
        emitLog(LogLevel::Error, "Codec",
                std::string("encode failed: ") + errorName(result.error));
        return {};
    }
    return result.value;
}

bool SharePanelServerSdk::decodeMessage(const Bytes& wire,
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

std::uint32_t SharePanelServerSdk::clientIdFromGuid(const identity::ClientGuid& guid) {
    return identity::deriveProtocolClientId(guid);
}

} // namespace sdk
} // namespace sc
