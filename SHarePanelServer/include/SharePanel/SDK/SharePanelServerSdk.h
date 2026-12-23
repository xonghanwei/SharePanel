#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <QtGlobal>

#include "SharePanel/Group/GroupSharedState.h"
#include "SharePanel/Group/GroupStoreOptions.h"
#include "SharePanel/SDK/SharePanelSdkTypes.h"

namespace sc {

class GroupDirectory;
class GroupServerController;
class ICloudTransport;
class LocalServer;
class TcpServerChannel;
class WebSocketCloudServer;

namespace intermediate {
class IntermediateServerRuntime;
} // namespace intermediate

namespace sdk {

class GroupAdminServiceImpl;

using GroupInfo = sc::GroupInfo;
using AdministratorInfo = sc::AdministratorInfo;
using ClientAccountInfo = sc::ClientAccountInfo;
using ProgramTypeInfo = sc::ProgramTypeInfo;
using GroupPeerInfo = sc::GroupPeerInfo;
using GroupRoute = sc::GroupRoute;

struct GroupServerOptions {
    bool enabled = false;
    std::string databasePath = "sharepanel_groups.sqlite3";
    // "sqlite" (default), "postgres", or any custom driver registered with
    // GroupDatabaseRegistry.
    std::string databaseDriver = "sqlite";
    PostgresStoreOptions postgres;
    bool autoMigrate = true;
    bool autoAssignGroupId = true;
    // Runtime state of the online group members. When it is empty the
    // process-wide registry is used, so every group listener of the process
    // observes the same sessions. Tests and embedded deployments can pass an
    // isolated registry instead.
    std::shared_ptr<GroupSharedState> sharedState;
    // Number of worker threads that verify the group credentials outside of
    // the network event loop. 0 keeps the inline verification, which blocks
    // the event loop for the duration of the password derivation.
    // Only the TCP and UDP group listeners support it, because they can
    // deliver a deferred answer to the connection that asked for it.
    std::size_t authExecutorThreads = 0;
    // Number of authentications that may wait in the executor at the same
    // time. A client that arrives when the queue is full is rejected.
    std::size_t authExecutorQueue = 256;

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
                               bool primary = false,
                               std::uint32_t roleId = kDefaultGroupRoleId);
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
    Result createRole(const std::string& superAdminAccount,
                      const std::string& superAdminPassword,
                      std::uint32_t groupId,
                      std::uint32_t roleId,
                      const std::string& name,
                      GroupRoleInfo* out = nullptr);
    Result listRoles(const std::string& superAdminAccount,
                     const std::string& superAdminPassword,
                     std::uint32_t groupId,
                     std::vector<GroupRoleInfo>* out);
    Result deleteRole(const std::string& superAdminAccount,
                      const std::string& superAdminPassword,
                      std::uint32_t groupId,
                      std::uint32_t roleId);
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
    friend class SharePanelServerSdk;
    explicit GroupAdminHandle(std::shared_ptr<GroupAdminServiceImpl> impl);
    std::shared_ptr<GroupAdminServiceImpl> impl_;
};

struct TcpServerStats {
    int clientCount = 0;
    std::size_t maxClientCount = 0;
    std::size_t rejectedConnections = 0;
    std::size_t slowClientDisconnects = 0;
    std::size_t pendingWriteBytes = 0;
};

using LogHandler = std::function<void(const std::string& line)>;
using ServerMessageHandler =
    std::function<void(const Message& message, const std::string& host,
                       std::uint16_t port)>;
using TcpDataHandler =
    std::function<void(std::uint64_t clientId, const Bytes& payload)>;
using TcpErrorHandler = std::function<void(const std::string& message)>;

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
    // Accounts whose uplink connections act as group servers. The upper
    // server registers one group server per group for cross group exchange.
    std::vector<std::string> groupServerAccounts;
    // Reports the events of the group servers (an instance was reported as
    // unusable, it works again, it goes offline) to the operator.
    std::function<void(const std::string&)> groupServerEventHandler;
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
    GroupServerOptions groupServer;
};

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
    MqttStats stats() const;
    bool healthy() const;
    Result close();
    ICloudTransport* raw() const;
    explicit operator bool() const { return impl_ != nullptr; }

private:
    struct State;

    friend class SharePanelServerSdk;
    MqttHandle(std::shared_ptr<ICloudTransport> impl,
               std::string publishTopic,
               std::string subscribeTopic,
               std::shared_ptr<GroupDirectory> groupDirectory = nullptr);

    std::shared_ptr<ICloudTransport> impl_;
    std::shared_ptr<State> state_;
    std::string publishTopic_;
    std::string subscribeTopic_;
    std::shared_ptr<GroupServerController> groupServer_;
};

using MqttServerHandle = MqttHandle;

struct WebSocketOptions {
    std::string url = "ws://127.0.0.1:19010";
    std::string topic = "sharepanel/ws";
    std::string subscribeTopic;
    int timeoutMs = 5000;
    std::size_t maxClients = 35;
    quint32 maxFrameBytes = 16u * 1024u * 1024u;
    GroupServerOptions groupServer;
};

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
    WebSocketStats stats() const;
    bool healthy() const;
    int clientCount() const;
    Result close();
    explicit operator bool() const { return server_ != nullptr; }

private:
    struct State;

    friend class SharePanelServerSdk;
    WebSocketHandle(std::shared_ptr<WebSocketCloudServer> server,
                    std::string publishTopic,
                    std::string subscribeTopic,
                    std::shared_ptr<GroupDirectory> groupDirectory = nullptr);

    std::shared_ptr<WebSocketCloudServer> server_;
    std::shared_ptr<State> state_;
    std::string publishTopic_;
    std::string subscribeTopic_;
    std::shared_ptr<GroupServerController> groupServer_;
};

using WebSocketServerHandle = WebSocketHandle;

// ---------------------------------------------------------------------------
// Intermediate server (中间服务器)
//
// An intermediate server is an independent process that serves exactly one
// group. It forwards the traffic between the members of that group and
// aggregates the group's outbound traffic towards a central server.
//
// Division of labour:
//
//   * the upper server (center / management side) authenticates the clients
//     and dispatches them to a group server;
//   * the group server is the intermediate server (分组服务器 = 中间服务器,
//     one and the same process). It is created with the group information
//     and does **not** authenticate anybody: a member is admitted when it
//     was authenticated upstream.
//
// It is therefore not a gateway: an intermediate server does forward traffic
// between the members of its group.
// ---------------------------------------------------------------------------

// One exchange channel cached by the intermediate server.
//
// The authoritative configuration is maintained in the central server; the
// intermediate server keeps a local copy so that invalid requests are
// rejected before they reach the center.
struct IntermediateExchangeChannelOptions {
    std::string exchangeId;
    bool enabled = true;
    // Accepted payload types. An empty list accepts every payload type.
    std::vector<std::string> allowedTypes;
    std::size_t maxPayloadBytes = 262144;
    // Target selector of the central exchange hub: "primary", "secondary" or
    // "all_online".
    std::string defaultSelector = "primary";
    std::uint32_t rateLimitPerMin = 60;
};

struct IntermediateServerOptions {
    // Identity of the group this intermediate server serves. It is handed
    // over by the upper server when the intermediate server is created.
    std::uint32_t groupId = 0;

    // Optional dispatch token: the upper server hands it out together with
    // the dispatch instruction, the client presents it in `group.join.req`.
    // An empty token disables the check.
    std::string dispatchToken;

    // Client ingress.
    std::uint16_t clientPort = 0;
    std::size_t maxClientCount = 35;
    quint32 maxFrameBytes = 16u * 1024u * 1024u;
    std::size_t maxPendingFramesPerClient = 16384;
    std::size_t maxPendingBytesPerClient = 64u * 1024u * 1024u;
    bool heartbeatReplyEnabled = true;
    Bytes heartbeatReplySuffix = Bytes{'!', '!'};

    // Group database backing the members of this group.
    GroupServerOptions groupServer;

    // Uplink towards the central server.
    bool uplinkEnabled = false;
    std::string centerHost = "127.0.0.1";
    std::uint16_t centerPort = 0;
    std::string centerAccount;
    std::string centerPassword;
    std::string centerGuid;
    std::string centerName;
    // Role claimed by the uplink. "group_server" uses the explicit whitelist;
    // an empty value omits `role` so the upper server can promote a bound
    // management client of this group through group_servers.
    std::string centerAuthRole = "group_server";
    // Ingress address reported to the upper server. Cross-machine embedding
    // must set this to the host reachable by the clients of this group.
    std::string centerClientHost = "127.0.0.1";

    // Uplink policy limits.
    std::size_t uplinkQueueLimit = 4096;
    std::size_t maxPayloadBytes = 262144;
    std::uint32_t rateLimitPerMin = 60;
    std::uint32_t uplinkResponseTimeoutMs = 5000;
    std::uint32_t uplinkConnectTimeoutMs = 5000;

    // Exchange channels cached by the intermediate server. The authoritative
    // configuration lives in the central server; the local copy is used to
    // reject invalid requests before they are pushed to the center.
    std::vector<IntermediateExchangeChannelOptions> exchangeChannels;
};

struct IntermediateServerStats {
    std::uint32_t groupId = 0;
    std::size_t clientCount = 0;
    std::size_t maxClientCount = 0;
    // Members that joined this intermediate server.
    std::size_t memberCount = 0;
    std::uint64_t groupDeliveries = 0;
    std::uint64_t groupDeliveryFailures = 0;
    std::uint64_t uplinkPublished = 0;
    std::uint64_t uplinkRejected = 0;
    std::uint64_t uplinkFailed = 0;
    std::uint64_t uplinkAccepted = 0;
    std::uint64_t uplinkRateLimited = 0;
    std::uint64_t uplinkInvalid = 0;
    std::uint64_t uplinkQueueFull = 0;
    std::size_t uplinkPending = 0;
    bool uplinkConnected = false;
};

class IntermediateServerHandle {
public:
    IntermediateServerHandle() = default;

    // Members of the group may only reach other members of the same group.
    // Cross-group traffic has to travel through an exchange channel.
    void setDataHandler(TcpDataHandler handler);
    // Non-overriding tap: observes every inbound payload in addition to the
    // built-in group protocol handler, keeping group.join.req / group.send.req
    // / group.data.req intact.
    void setDataObserver(TcpDataHandler handler);
    // Non-overriding observer for business payloads delivered by the upper
    // server to this group server itself (e.g. a control-plane command from
    // a client of the upper server).
    void setUplinkDataObserver(TcpDataHandler handler);
    void setErrorHandler(TcpErrorHandler handler);

    Result sendTo(std::uint64_t clientId, const Bytes& payload);
    Result broadcast(const Bytes& payload);
    Result close();
    IntermediateServerStats stats() const;
    TcpServerChannel* raw() const;

    // Tells the upper server that this instance goes offline on purpose, so
    // that it stops dispatching new members to it. The handler is invoked
    // exactly once: synchronously when the notice cannot be sent and
    // asynchronously with the answer of the upper server.
    void notifyOffline(std::function<void(bool ok, const std::string& error)> handler);

    explicit operator bool() const { return impl_ != nullptr; }

private:
    friend class SharePanelServerSdk;
    explicit IntermediateServerHandle(std::shared_ptr<intermediate::IntermediateServerRuntime> impl);
    std::shared_ptr<intermediate::IntermediateServerRuntime> impl_;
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
    friend class SharePanelServerSdk;
    explicit ServerHandle(std::shared_ptr<LocalServer> impl);
    std::shared_ptr<LocalServer> impl_;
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
    friend class SharePanelServerSdk;
    explicit TcpServerHandle(std::shared_ptr<TcpServerChannel> impl);
    std::shared_ptr<TcpServerChannel> impl_;
};

// Server-only facade of the SharePanel SDK. It owns the group database and
// the transport listeners; no client entry points are exposed.
class SharePanelServerSdk final {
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
    static Result startTcpServer(const TcpServerOptions& options,
                                 TcpServerHandle* out);
    static Result startMqttServer(const MqttServerOptions& options,
                                  MqttServerHandle* out);
    static Result startWebSocketServer(const WebSocketServerOptions& options,
                                       WebSocketServerHandle* out);

    // Starts an intermediate server that serves a single group.
    static Result startIntermediateServer(const IntermediateServerOptions& options,
                               IntermediateServerHandle* out);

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
