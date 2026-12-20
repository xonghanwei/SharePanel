#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <QtGlobal>

#include "SharePanel/Core/BusinessPayload.h"
#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/Core/Interfaces.h"
#include "SharePanel/Core/Message.h"
#include "SharePanel/Core/Types.h"
#include "SharePanel/Group/GroupSharedState.h"
#include "SharePanel/Group/GroupStoreOptions.h"
#include "SharePanel/Group/GroupTypes.h"
#include "SharePanel/Identity/ClientId.h"
#include "SharePanel/Load/LoadCodec.h"
#include "SharePanel/Load/LoadCodecRegistry.h"

namespace sc {

class GroupClientController;
class GroupDirectory;
class GroupServerController;
class ICloudTransport;
class WebSocketCloudServer;
class LocalClient;
class LocalServer;
class TcpClientChannel;
class TcpServerChannel;

namespace sdk {

class GroupAdminServiceImpl;

enum class Status : std::uint8_t {
    Ok = 0,
    InvalidArgument = 1,
    NotStarted = 2,
    AlreadyStarted = 3,
    ConnectFailed = 4,
    ConnectionRejected = 5,
    SendFailed = 6,
    InternalError = 7,
    Busy = 8,
    AuthenticationFailed = 9,
    GroupNotFound = 10,
    ClientNotRegistered = 11,
    CrossGroupDenied = 12,
    SessionExpired = 13,
    DatabaseError = 14,
    PermissionDenied = 15,
    AlreadyExists = 16
};

const char* statusName(Status status);

enum class LogLevel : std::uint8_t {
    Debug = 0,
    Info = 1,
    Warning = 2,
    Error = 3
};

const char* logLevelName(LogLevel level);

using LogSink =
    std::function<void(LogLevel level, const std::string& component,
                       const std::string& message)>;

struct Result {
    Status status = Status::Ok;
    std::string message;

    Result() = default;
    Result(Status statusValue, std::string detail = {});

    bool ok() const { return status == Status::Ok; }
    explicit operator bool() const { return ok(); }
};

using PayloadDataset = BusinessPayload;
using PayloadDatasetSection = PayloadSection;
using PayloadDatasetHeader = PayloadHeader;
using PayloadDatasetCodec = IBusinessPayloadCodec;
using DefaultPayloadDatasetCodec = BusinessPayloadCodec;
using PayloadCompression = sc::PayloadCompression;

using LoadCodec = sc::load::ILoadDataCodec;
using DefaultLoadCodec = sc::load::LoadDataCodec;
using LoadCodecRegistry = sc::load::ILoadCodecRegistry;
using DefaultLoadCodecRegistry = sc::load::LoadCodecRegistry;

enum class RejectReason : std::uint8_t {
    None = 0,
    ClientLimitReached = 1
};

enum class HeartbeatStatus : std::uint8_t {
    Reply = 0,
    Timeout = 1
};

struct HeartbeatOptions {
    bool enabled = false;
    std::uint32_t intervalMs = kDefaultHeartbeatIntervalMs;
    std::uint32_t timeoutMultiplier = 3;
    Bytes payload;
    Bytes replySuffix = Bytes{'!', '!'};
};

using HeartbeatHandler =
    std::function<void(HeartbeatStatus status,
                       const Bytes& payload,
                       std::uint64_t rttUs,
                       std::uint32_t missed)>;

struct HeartbeatState {
    bool enabled = false;
    bool alive = false;
    std::uint64_t lastSentUs = 0;
    std::uint64_t lastReplyUs = 0;
    std::uint64_t lastRttUs = 0;
    std::uint32_t missed = 0;
};

struct MetricsSnapshot {
    std::uint64_t rxBytes = 0;
    std::uint64_t txBytes = 0;
    std::uint64_t dropped = 0;
};

enum class SendQueueState : std::uint8_t {
    Stopped = 0,
    Running = 1,
    Paused = 2
};

struct SendQueueRequest {
    DeliveryMode delivery = DeliveryMode::Broadcast;
    std::uint32_t targetId = 0;
    std::uint32_t groupId = 0;
    std::uint32_t destinationId = 0;
    QosLevel qos = QosLevel::AckNack;
    std::uint8_t priority = 4;
};

struct SendQueueOptions {
    std::uint32_t count = 1;
    std::uint32_t intervalMs = 3000;
    std::uint32_t delayMs = 0;
};

struct SendQueueStats {
    std::uint64_t enqueued = 0;
    std::uint64_t sent = 0;
    std::uint64_t failed = 0;
    std::uint64_t cancelled = 0;
    std::size_t pending = 0;
    SendQueueState state = SendQueueState::Stopped;
};

using SendQueueSender = std::function<Result(
    const PayloadDataset&, const SendQueueRequest&)>;

class ISendQueue {
public:
    virtual ~ISendQueue() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;
    virtual bool pause() = 0;
    virtual bool resume() = 0;
    virtual void clear() = 0;

    virtual std::uint64_t enqueue(const PayloadDataset& payload,
                                  const SendQueueOptions& options,
                                  const SendQueueRequest& request = {}) = 0;
    virtual std::uint64_t enqueue(const Bytes& payload,
                                  const SendQueueOptions& options,
                                  const SendQueueRequest& request = {}) = 0;
    virtual std::uint64_t enqueue(const std::string& payload,
                                  const SendQueueOptions& options,
                                  const SendQueueRequest& request = {}) = 0;
    virtual bool cancel(std::uint64_t taskId) = 0;
    virtual SendQueueStats stats() const = 0;
};

class SendQueue final : public ISendQueue {
public:
    explicit SendQueue(SendQueueSender sender);
    ~SendQueue() override;

    bool start() override;
    void stop() override;
    bool pause() override;
    bool resume() override;
    void clear() override;

    std::uint64_t enqueue(const PayloadDataset& payload,
                          const SendQueueOptions& options,
                          const SendQueueRequest& request = {}) override;
    std::uint64_t enqueue(const Bytes& payload,
                          const SendQueueOptions& options,
                          const SendQueueRequest& request = {}) override;
    std::uint64_t enqueue(const std::string& payload,
                          const SendQueueOptions& options,
                          const SendQueueRequest& request = {}) override;
    bool cancel(std::uint64_t taskId) override;
    SendQueueStats stats() const override;

private:
    struct Task {
        std::uint64_t id = 0;
        PayloadDataset payload;
        SendQueueRequest request;
        SendQueueOptions options;
        std::uint32_t sent = 0;
        std::uint64_t nextSendUs = 0;
    };

    void run();

    SendQueueSender sender_;
    std::thread worker_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Task> tasks_;
    SendQueueState state_ = SendQueueState::Stopped;
    bool stopping_ = false;
    std::uint64_t nextTaskId_ = 1;
    SendQueueStats stats_;
};

struct TcpServerStats {
    int clientCount = 0;
    std::size_t maxClientCount = 0;
    std::size_t rejectedConnections = 0;
    std::size_t slowClientDisconnects = 0;
    std::size_t pendingWriteBytes = 0;
};

using GroupInfo = sc::GroupInfo;
using AdministratorInfo = sc::AdministratorInfo;
using ClientAccountInfo = sc::ClientAccountInfo;
using ProgramTypeInfo = sc::ProgramTypeInfo;
using GroupPeerInfo = sc::GroupPeerInfo;
using GroupClientProfile = sc::GroupClientConfig;
using GroupAuthHandler = sc::GroupAuthHandler;
using GroupPeerListHandler = sc::GroupPeerListHandler;
using GroupMessageHandler = sc::GroupMessageHandler;
using GroupSendResultHandler = sc::GroupSendResultHandler;
using GroupAuthState = sc::GroupClientState;

struct GroupServerOptions {
    bool enabled = false;
    std::string databasePath = "sharepanel_groups.sqlite3";
    // "sqlite" (default), "postgres", or any custom driver registered with
    // GroupDatabaseRegistry.
    std::string databaseDriver = "sqlite";
    PostgresStoreOptions postgres;
    bool autoMigrate = true;
    bool autoAssignGroupId = true;
    // Number of worker threads that verify the group credentials outside of
    // the network event loop. 0 keeps the inline verification, which blocks
    // the event loop for the duration of the password derivation.
    // Only the TCP and UDP group listeners support it, because they can
    // deliver a deferred answer to the connection that asked for it.
    std::size_t authExecutorThreads = 0;
    // Number of authentications that may wait in the executor at the same
    // time. A client that arrives when the queue is full is rejected.
    std::size_t authExecutorQueue = 256;
    // Runtime state of the online group members. When it is empty the
    // process-wide registry is used, so every group listener of the process
    // observes the same sessions. Tests and embedded deployments can pass an
    // isolated registry instead.
    std::shared_ptr<GroupSharedState> sharedState;

    GroupStoreOptions databaseStoreOptions() const {
        GroupStoreOptions options;
        options.driver = databaseDriver;
        options.databasePath = databasePath;
        options.postgres = postgres;
        options.autoMigrate = autoMigrate;
        return options;
    }
};

struct GroupAdminStats {
    std::uint64_t groups = 0;
    std::uint64_t clients = 0;
    std::uint64_t authSuccesses = 0;
    std::uint64_t authFailures = 0;
    std::uint64_t adminAuthSuccesses = 0;
    std::uint64_t adminAuthFailures = 0;
};

class GroupAdminHandle {
public:
    GroupAdminHandle() = default;

    Result authenticateSuperAdmin(const std::string& account,
                                  const std::string& password);
    Result authenticateClient(const std::string& account,
                              const std::string& password,
                              const std::string& guid,
                              ClientAccountInfo* out = nullptr);
    Result createGroup(const std::string& superAdminAccount,
                       const std::string& superAdminPassword,
                       const std::string& account,
                       const std::string& password,
                       const std::string& displayName = {},
                       std::uint32_t groupId = 0,
                       GroupInfo* out = nullptr,
                       std::uint32_t programTypeId = 0);
    Result createGroup(const std::string& account,
                       const std::string& password,
                       const std::string& displayName = {},
                       std::uint32_t groupId = 0,
                       GroupInfo* out = nullptr);
    Result deleteAdministrator(const std::string& superAdminAccount,
                               const std::string& superAdminPassword,
                               const std::string& account);
    Result setGroupProgramType(const std::string& superAdminAccount,
                               const std::string& superAdminPassword,
                               std::uint32_t groupId,
                               std::uint32_t programTypeId);
    Result listAdministrators(const std::string& superAdminAccount,
                              const std::string& superAdminPassword,
                              std::vector<AdministratorInfo>* out);
    Result createClientAccount(const std::string& superAdminAccount,
                               const std::string& superAdminPassword,
                               const std::string& account,
                               const std::string& guid,
                               std::uint32_t groupId,
                               const std::string& password,
                               const std::string& displayName = {},
                               ClientAccountInfo* out = nullptr,
                               std::uint32_t programTypeId = 0,
                               bool primary = false);
    Result listClientAccounts(const std::string& superAdminAccount,
                              const std::string& superAdminPassword,
                              std::uint32_t groupId,
                              std::vector<ClientAccountInfo>* out);
    Result deleteClientAccount(const std::string& superAdminAccount,
                               const std::string& superAdminPassword,
                               std::uint32_t groupId,
                               const std::string& account);
    Result createProgramType(const std::string& superAdminAccount,
                             const std::string& superAdminPassword,
                             const std::string& name,
                             const std::string& attributes,
                             std::uint32_t requestedId = 0,
                             ProgramTypeInfo* out = nullptr);
    Result listProgramTypes(const std::string& superAdminAccount,
                            const std::string& superAdminPassword,
                            std::vector<ProgramTypeInfo>* out);
    Result deleteProgramType(const std::string& superAdminAccount,
                             const std::string& superAdminPassword,
                             std::uint32_t id);
    Result changeSuperAdminPassword(const std::string& account,
                                    const std::string& currentPassword,
                                    const std::string& newPassword);

    Result listGroups(std::vector<GroupInfo>* out);
    Result listClients(const std::string& account,
                       std::vector<GroupPeerInfo>* out);
    Result close();
    GroupAdminStats stats() const;
    explicit operator bool() const { return impl_ != nullptr; }

private:
    friend class SharePanelSdk;
    explicit GroupAdminHandle(std::shared_ptr<GroupAdminServiceImpl> impl);
    std::shared_ptr<GroupAdminServiceImpl> impl_;
};

struct MqttOptions {
    std::string brokerUri = "tcp://127.0.0.1:1883";
    std::string clientId;
    std::string topic = "sharepanel/mqtt";
    std::string subscribeTopic;
    int timeoutMs = 5000;
    bool enableTls = false;
    std::uint8_t qos = 0;
    std::uint16_t maxInFlight = 64;
    std::size_t maxQueuedPublishes = 4096;
    int ackTimeoutMs = 1000;
    std::string persistDirectory;
    GroupClientProfile groupClient;
    GroupServerOptions groupServer;
};

using MqttClientOptions = MqttOptions;
using MqttServerOptions = MqttOptions;
using MqttDataHandler = std::function<void(const Bytes& payload)>;
using MqttTopicDataHandler = std::function<bool(const std::string& topic,
                                                const Bytes& payload)>;

struct MqttStats {
    std::uint64_t published = 0;
    std::uint64_t publishBytes = 0;
    std::uint64_t received = 0;
    std::uint64_t receiveBytes = 0;
    std::uint64_t decodeFailures = 0;
    std::uint64_t accepted = 0;
    std::uint64_t acked = 0;
    std::uint64_t retransmitted = 0;
    std::uint64_t rateLimited = 0;
    std::uint64_t persisted = 0;
    std::uint64_t expired = 0;
    std::size_t queued = 0;
    std::size_t inFlight = 0;
    bool healthy = false;
    double latencyMs = 0.0;
};

class MqttHandle {
public:
    MqttHandle() = default;

    void setDataHandler(MqttDataHandler handler);
    void setTopicDataHandler(MqttTopicDataHandler handler);
    Result publish(const Bytes& payload);
    Result publish(const std::string& text);
    Result publishToTopic(const std::string& topic, const Bytes& payload);
    Result publishToTopic(const std::string& topic, const std::string& text);
    Result requestGroupClients();
    Result sendToGroupClient(const std::string& targetGuid,
                             const Bytes& payload);
    GroupAuthState groupAuthState() const;
    MqttStats stats() const;
    bool healthy() const;
    Result close();
    ICloudTransport* raw() const;
    explicit operator bool() const { return impl_ != nullptr; }

private:
    struct State;

    friend class SharePanelSdk;
    explicit MqttHandle(
        std::shared_ptr<ICloudTransport> impl,
        std::string publishTopic,
        std::string subscribeTopic,
        std::shared_ptr<GroupDirectory> groupDirectory = nullptr,
        std::shared_ptr<GroupClientController> groupClient = nullptr);

    std::shared_ptr<ICloudTransport> impl_;
    std::shared_ptr<State> state_;
    std::string publishTopic_;
    std::string subscribeTopic_;
    std::shared_ptr<GroupServerController> groupServer_;
    std::shared_ptr<GroupClientController> groupClient_;
};

using MqttClientHandle = MqttHandle;
using MqttServerHandle = MqttHandle;

struct WebSocketOptions {
    std::string url = "ws://127.0.0.1:19010";
    std::string topic = "sharepanel/ws";
    std::string subscribeTopic;
    int timeoutMs = 5000;
    std::size_t maxClients = 35;
    quint32 maxFrameBytes = 16u * 1024u * 1024u;
    GroupClientProfile groupClient;
    GroupServerOptions groupServer;
};

using WebSocketClientOptions = WebSocketOptions;
using WebSocketServerOptions = WebSocketOptions;
using WebSocketDataHandler = std::function<void(const Bytes& payload)>;

struct WebSocketStats {
    std::uint64_t published = 0;
    std::uint64_t publishBytes = 0;
    std::uint64_t received = 0;
    std::uint64_t receiveBytes = 0;
    std::uint64_t decodeFailures = 0;
    std::uint64_t accepted = 0;
    std::uint64_t rejected = 0;
    std::uint64_t rateLimited = 0;
    int clientCount = 0;
    bool healthy = false;
    double latencyMs = 0.0;
};

class WebSocketHandle {
public:
    WebSocketHandle() = default;

    void setDataHandler(WebSocketDataHandler handler);
    Result publish(const Bytes& payload);
    Result publish(const std::string& text);
    Result requestGroupClients();
    Result sendToGroupClient(const std::string& targetGuid,
                             const Bytes& payload);
    GroupAuthState groupAuthState() const;
    WebSocketStats stats() const;
    bool healthy() const;
    int clientCount() const;
    Result close();
    explicit operator bool() const { return client_ || server_; }

private:
    struct State;

    friend class SharePanelSdk;
    WebSocketHandle(
        std::shared_ptr<ICloudTransport> client,
        std::shared_ptr<WebSocketCloudServer> server,
        std::string publishTopic,
        std::string subscribeTopic,
        std::shared_ptr<GroupDirectory> groupDirectory = nullptr,
        std::shared_ptr<GroupClientController> groupClient = nullptr);

    std::shared_ptr<ICloudTransport> client_;
    std::shared_ptr<WebSocketCloudServer> server_;
    std::shared_ptr<State> state_;
    std::string publishTopic_;
    std::string subscribeTopic_;
    std::shared_ptr<GroupServerController> groupServer_;
    std::shared_ptr<GroupClientController> groupClient_;
};

using WebSocketClientHandle = WebSocketHandle;
using WebSocketServerHandle = WebSocketHandle;

using LogHandler = std::function<void(const std::string& line)>;
using ServerMessageHandler =
    std::function<void(const Message& message, const std::string& host,
                       std::uint16_t port)>;
using ClientMessageHandler = std::function<void(const Message& message)>;
using ClientRejectHandler = std::function<void(RejectReason reason)>;
using TcpDataHandler =
    std::function<void(std::uint64_t clientId, const Bytes& payload)>;
using TcpErrorHandler = std::function<void(const std::string& message)>;
using TcpRejectHandler = std::function<void(const std::string& reason)>;

struct UdpServerOptions {
    std::uint16_t port = 0;
    std::size_t ioShardCount = 8;
    std::shared_ptr<PayloadDatasetCodec> payloadCodec;
    bool heartbeatReplyEnabled = true;
    Bytes heartbeatReplySuffix = Bytes{'!', '!'};
    ServerMessageHandler messageHandler;
    LogHandler logHandler;
    GroupServerOptions groupServer;
};

struct UdpClientOptions {
    std::uint32_t clientId = 0;
    std::vector<std::uint32_t> scopeIds;
    std::string host = "127.0.0.1";
    std::uint16_t serverPort = 0;
    std::uint16_t localPort = 0;
    std::shared_ptr<PayloadDatasetCodec> payloadCodec;
    HeartbeatOptions heartbeat;
    ClientMessageHandler messageHandler;
    ClientRejectHandler rejectHandler;
    HeartbeatHandler heartbeatHandler;
    LogHandler logHandler;
    GroupClientProfile groupClient;
};

struct TcpServerOptions {
    std::uint16_t port = 0;
    std::size_t maxClientCount = 35;
    quint32 maxFrameBytes = 16u * 1024u * 1024u;
    std::size_t maxPendingFramesPerClient = 16384;
    std::size_t maxPendingBytesPerClient = 64u * 1024u * 1024u;
    bool heartbeatReplyEnabled = true;
    Bytes heartbeatReplySuffix = Bytes{'!', '!'};
    TcpDataHandler dataHandler;
    TcpErrorHandler errorHandler;
    GroupServerOptions groupServer;
};

struct TcpClientOptions {
    std::string host = "127.0.0.1";
    std::uint16_t port = 0;
    quint32 maxFrameBytes = 16u * 1024u * 1024u;
    HeartbeatOptions heartbeat;
    TcpDataHandler dataHandler;
    TcpErrorHandler errorHandler;
    TcpRejectHandler rejectHandler;
    HeartbeatHandler heartbeatHandler;
    GroupClientProfile groupClient;
};

class ServerHandle {
public:
    ServerHandle() = default;

    void setMessageHandler(ServerMessageHandler handler);
    void setLogHandler(LogHandler handler);
    Result stop();
    bool isRunning() const;
    std::size_t clientCount() const;
    std::size_t maxClientCount() const;
    void setHeartbeatReplyEnabled(bool enabled);
    bool heartbeatReplyEnabled() const;
    void setHeartbeatReplySuffix(const Bytes& suffix);
    Bytes heartbeatReplySuffix() const;
    MetricsSnapshot metrics() const;
    LocalServer* raw() const;
    explicit operator bool() const { return impl_ != nullptr; }

private:
    friend class SharePanelSdk;
    explicit ServerHandle(std::shared_ptr<LocalServer> impl);
    std::shared_ptr<LocalServer> impl_;
};

class ClientHandle {
public:
    ClientHandle() = default;

    void setMessageHandler(ClientMessageHandler handler);
    void setRejectHandler(ClientRejectHandler handler);
    void setLogHandler(LogHandler handler);

    Result publish(const Bytes& payload,
                   DeliveryMode delivery = DeliveryMode::Broadcast,
                   std::uint32_t targetId = 0,
                   std::uint32_t groupId = 0,
                   std::uint32_t destinationId = 0,
                   QosLevel qos = QosLevel::AckNack,
                   std::uint8_t priority = 4);
    Result publish(const PayloadDataset& payload,
                   DeliveryMode delivery = DeliveryMode::Broadcast,
                   std::uint32_t targetId = 0,
                   std::uint32_t groupId = 0,
                   std::uint32_t destinationId = 0,
                   QosLevel qos = QosLevel::AckNack,
                   std::uint8_t priority = 4);
    Result requestPriority(std::uint8_t desiredLevel,
                           std::uint32_t dataSizeHint);
    bool hasPriorityGrant() const;
    Result sendWithPriority(const Bytes& payload,
                            DeliveryMode delivery,
                            std::uint32_t targetId,
                            std::uint32_t groupId,
                            std::uint32_t destinationId,
                            QosLevel qos = QosLevel::AckNack);
    Result sendWithPriority(const PayloadDataset& payload,
                            DeliveryMode delivery,
                            std::uint32_t targetId,
                            std::uint32_t groupId,
                            std::uint32_t destinationId,
                            QosLevel qos = QosLevel::AckNack);
    Result joinGroup(std::uint32_t groupId);
    Result leaveGroup(std::uint32_t groupId);
    Result requestGroupClients();
    Result sendToGroupClient(const std::string& targetGuid,
                             const Bytes& payload);
    GroupAuthState groupAuthState() const;
    Result disconnect();

    bool connectionRejected() const;
    RejectReason rejectionReason() const;
    ISendQueue* sendQueue() const;
    void setHeartbeatOptions(const HeartbeatOptions& options);
    HeartbeatOptions heartbeatOptions() const;
    void setHeartbeatHandler(HeartbeatHandler handler);
    bool sendHeartbeatNow();
    HeartbeatState heartbeatState() const;
    std::uint32_t clientId() const;
    std::uint16_t localPort() const;
    MetricsSnapshot metrics() const;
    LocalClient* raw() const;
    explicit operator bool() const { return impl_ != nullptr; }

private:
    friend class SharePanelSdk;
    explicit ClientHandle(std::shared_ptr<LocalClient> impl,
                          std::shared_ptr<GroupClientController> groupClient = nullptr);
    std::shared_ptr<LocalClient> impl_;
    std::shared_ptr<SendQueue> sendQueue_;
    std::shared_ptr<GroupClientController> groupClient_;
};

class TcpServerHandle {
public:
    TcpServerHandle() = default;

    void setDataHandler(TcpDataHandler handler);
    void setErrorHandler(TcpErrorHandler handler);
    void setHeartbeatReplyEnabled(bool enabled);
    bool heartbeatReplyEnabled() const;
    void setHeartbeatReplySuffix(const Bytes& suffix);
    Bytes heartbeatReplySuffix() const;
    Result sendTo(std::uint64_t clientId, const Bytes& payload);
    Result broadcast(const Bytes& payload);
    Result close();
    TcpServerStats stats() const;
    TcpServerChannel* raw() const;
    explicit operator bool() const { return impl_ != nullptr; }

private:
    friend class SharePanelSdk;
    explicit TcpServerHandle(std::shared_ptr<TcpServerChannel> impl);
    std::shared_ptr<TcpServerChannel> impl_;
};

class TcpClientHandle {
public:
    TcpClientHandle() = default;

    void setDataHandler(TcpDataHandler handler);
    void setErrorHandler(TcpErrorHandler handler);
    void setRejectHandler(TcpRejectHandler handler);
    void setHeartbeatOptions(const HeartbeatOptions& options);
    HeartbeatOptions heartbeatOptions() const;
    void setHeartbeatHandler(HeartbeatHandler handler);
    bool sendHeartbeatNow();
    HeartbeatState heartbeatState() const;
    Result send(const Bytes& payload);
    Result requestGroupClients();
    Result sendToGroupClient(const std::string& targetGuid,
                             const Bytes& payload);
    Result sendToGroupClientData(const std::string& targetGuid,
                                 const Bytes& payload);
    GroupAuthState groupAuthState() const;
    Result close();
    bool isConnected() const;
    bool connectionRejected() const;
    std::string rejectionReason() const;
    TcpClientChannel* raw() const;
    explicit operator bool() const { return impl_ != nullptr; }

private:
    friend class SharePanelSdk;
    explicit TcpClientHandle(
        std::shared_ptr<TcpClientChannel> impl,
        std::shared_ptr<GroupClientController> groupClient = nullptr);
    std::shared_ptr<TcpClientChannel> impl_;
    std::shared_ptr<GroupClientController> groupClient_;
};

class SharePanelSdk final {
public:
    static constexpr std::size_t kMaxClientCount = 35;
    static constexpr const char* kRejectReasonClientLimit =
        "client_limit_reached";

    static const char* version();

    static void setLogSink(LogSink sink);

    static Result openGroupDatabase(const GroupServerOptions& options,
                                    GroupAdminHandle* out);

    static Result startUdpServer(const UdpServerOptions& options,
                                 ServerHandle* out);
    static Result connectUdpClient(const UdpClientOptions& options,
                                   ClientHandle* out);

    static Result startTcpServer(const TcpServerOptions& options,
                                 TcpServerHandle* out);
    static Result connectTcpClient(const TcpClientOptions& options,
                                   TcpClientHandle* out);

    static Result startMqttServer(const MqttServerOptions& options,
                                  MqttServerHandle* out);
    static Result connectMqttClient(const MqttClientOptions& options,
                                    MqttClientHandle* out);

    static Result startWebSocketServer(const WebSocketServerOptions& options,
                                       WebSocketServerHandle* out);
    static Result connectWebSocketClient(const WebSocketClientOptions& options,
                                         WebSocketClientHandle* out);

    static Bytes makePayload(const Bytes& body);
    static Bytes makePayload(const std::string& text);
    static std::shared_ptr<PayloadDatasetCodec> makeDefaultPayloadDatasetCodec();

    static std::shared_ptr<LoadCodec> makeDefaultLoadCodec();
    static std::shared_ptr<LoadCodec> makeDefaultLoadDataCodec();
    static std::shared_ptr<LoadCodecRegistry> makeDefaultLoadCodecRegistry();

    static PayloadDataset makePayloadDataset(
        const Bytes& body,
        PayloadEncoding encoding = PayloadEncoding::Cbor);
    static PayloadDataset makePayloadDataset(
        const std::string& text,
        PayloadEncoding encoding = PayloadEncoding::Cbor);
    static Bytes encodeMessage(const Message& message);
    static bool decodeMessage(const Bytes& wire,
                              Message* out,
                              std::string* error = nullptr);
    static std::uint32_t clientIdFromGuid(const identity::ClientGuid& guid);
};

} // namespace sdk
} // namespace sc
