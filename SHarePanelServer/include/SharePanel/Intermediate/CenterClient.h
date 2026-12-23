#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

#include <QByteArray>
#include <QJsonObject>
#include <QObject>

#include "SharePanel/Core/Types.h"
#include "SharePanel/Intermediate/CrossGroupProtocol.h"

class QTcpSocket;
class QTimer;

namespace sc::intermediate {

// Exchange protocol kinds shared with the central server.
inline constexpr const char* kExchangePublishRequestKind =
    "group.exchange.publish.req";
inline constexpr const char* kExchangePublishResponseKind =
    "group.exchange.publish.resp";
inline constexpr const char* kExchangeDeliverKind = "group.exchange.deliver";

// Identity of the intermediate server towards the central server.
struct IntermediateUplinkConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 0;
    std::string account;
    std::string password;
    std::string guid;
    std::string name = "sharepanel-intermediate";
    // Role claimed in group.auth.req. The default keeps the explicit
    // group-server whitelist path. An empty value omits `role`, so a bound
    // management client can be promoted through group_servers.
    std::string authRole = "group_server";
    // Ingress address and dispatch token reported to the upper server so
    // clients of this group can be told where to (re)connect.
    std::string clientHost = "127.0.0.1";
    std::uint16_t clientPort = 0;
    std::string dispatchToken;
    // Group the intermediate server serves; it is attached to every uplink
// request.
    std::uint32_t sourceGroupId = 0;
    int connectTimeoutMs = 5000;
    int responseTimeoutMs = 5000;
    // Maximum number of publish requests that may be in flight at the same
    // time.
    std::size_t maxPendingRequests = 4096;
    int reconnectDelayMs = 1000;
    bool autoReconnect = true;
};

// Answer of the central server for one publish request.
struct CenterPublishResult {
    bool ok = false;
    std::string messageId;
    std::uint32_t onlineTargets = 0;
    std::uint32_t delivered = 0;
    std::string error;
};

using CenterPublishHandler = std::function<void(std::uint64_t requestId,
                                                const CenterPublishResult&)>;
using CenterStateHandler =
    std::function<void(bool connected, const std::string& error)>;
// Body of a `group.data.deliver` frame addressed to this group server itself.
using CenterGroupDataHandler =
    std::function<void(const Bytes& body, const std::string& senderGuid)>;
using CenterDeliverHandler = std::function<void(const Bytes& wire)>;

// Answer of the upper server for one cross group forward request.
struct CenterForwardResult {
    bool ok = false;
    std::string messageId;
    std::uint32_t targetGroupId = 0;
    std::string error;
};

using CenterForwardHandler = std::function<void(std::uint64_t requestId,
                                                const CenterForwardResult&)>;

// Invoked for every `group.cross.deliver` frame of the center.
using CenterCrossDeliverHandler = std::function<void(const Bytes& wire)>;

// Answer of the upper server for the offline notice of this instance.
using CenterOfflineHandler = std::function<void(bool ok, const std::string& error)>;

// Client side of the uplink link between an intermediate server and the
// central server.
//
// The type lives in the server SDK on purpose: the intermediate server
// must not include
// the client SDK headers, otherwise both SDKs would define the same types
// and clash at link time. The client speaks the shared group control
// protocol over a plain TCP socket:
//
//   intermediate -> center : group.auth.req
//   center -> intermediate : group.auth.resp
//   intermediate -> center : group.exchange.publish.req
//   center -> intermediate : group.exchange.publish.resp
//   center -> intermediate : group.exchange.deliver
class CenterClient final : public QObject {
public:
    explicit CenterClient(IntermediateUplinkConfig config,
                                 QObject* parent = nullptr);
    ~CenterClient() override;

    // Opens the link and authenticates towards the central server.
    void start();

    // Closes the link. No reconnection attempt is scheduled afterwards.
    void close();

    bool connected() const;
    bool authenticated() const;
    std::size_t pendingCount() const;

    // Publishes a payload towards the central server. The handler is invoked
    // exactly once: synchronously when the request is rejected before it
    // left the intermediate server, asynchronously with the answer of the
// center.
    void publish(const std::string& exchangeId,
                 const std::string& payloadType,
                 const std::string& selector,
                 const Bytes& payload,
                 std::uint32_t sourceGroupId,
                 std::uint32_t targetGroupId,
                 std::uint64_t requestId,
                 CenterPublishHandler handler);

    // Invoked whenever the link state changes.
    void setStateHandler(CenterStateHandler handler);

    // Invoked for every `group.exchange.deliver` frame of the center.
    void setDeliverHandler(CenterDeliverHandler handler);

    // Invoked for `group.data.deliver` frames addressed to this group server
    // (e.g. a control-plane message from a client of the upper server).
    void setGroupDataHandler(CenterGroupDataHandler handler);

    // Forwards an original client frame to the upper server, which resolves
    // the target group from the database. The handler is invoked exactly
    // once, with the answer of the upper server or a local failure.
    void forwardCrossGroup(const std::string& senderGuid,
                           const std::string& targetGuid,
                           const std::string& messageKind,
                           const Bytes& originalFrame,
                           std::uint64_t requestId,
                           CenterForwardHandler handler);

    // Invoked for every `group.cross.deliver` frame of the center.
    void setCrossDeliverHandler(CenterCrossDeliverHandler handler);

    // Tells the upper server that this instance goes offline on purpose (a
    // planned restart or a planned shutdown). The upper server removes the
    // instance from its dispatch table, so no new member is sent to a group
    // server that is about to stop. The handler is invoked exactly once:
    // synchronously when the notice cannot be sent and asynchronously with
    // the answer of the upper server.
    void notifyOffline(CenterOfflineHandler handler);

    struct Stats {
        std::uint64_t published = 0;
        std::uint64_t completed = 0;
        std::uint64_t failed = 0;
        std::uint64_t rejected = 0;
        std::uint64_t reconnects = 0;
        std::size_t pending = 0;
        bool connected = false;
        bool authenticated = false;
    };

    Stats stats() const;

private:
    using Clock = std::chrono::steady_clock;

    struct Pending {
        CenterPublishHandler handler;
        Clock::time_point deadline;
    };

    struct CrossPending {
        CenterForwardHandler handler;
        Clock::time_point deadline;
    };

    struct OfflinePending {
        CenterOfflineHandler handler;
        Clock::time_point deadline;
    };

    void openSocket();
    void handleConnected();
    void handleDisconnected();
    void handleReadyRead();
    void handleTimeout();
    void scheduleReconnect();
    void sendAuth();
    bool sendControl(const QJsonObject& value);
    void handleControl(const QJsonObject& value, const Bytes& wire);
    void completePending(std::uint64_t requestId, const CenterPublishResult& result);
    void completeCrossPending(std::uint64_t requestId,
                              const CenterForwardResult& result);
    void completeOfflinePending(std::uint64_t requestId,
                                bool ok,
                                const std::string& error);
    void failAllPending(const std::string& error);
    void setConnectedState(bool connected, const std::string& error);

    IntermediateUplinkConfig config_;
    QTcpSocket* socket_ = nullptr;
    QTimer* timeoutTimer_ = nullptr;
    QTimer* reconnectTimer_ = nullptr;
    QByteArray buffer_;

    bool connected_ = false;
    bool authenticated_ = false;
    bool closed_ = false;
    // Set when the center rejected the credentials: reconnecting
    // would only repeat the rejection.
    bool authRejected_ = false;

    std::unordered_map<std::uint64_t, Pending> pending_;
    std::unordered_map<std::uint64_t, CrossPending> crossPending_;
    std::unordered_map<std::uint64_t, OfflinePending> offlinePending_;
    std::uint64_t nextOfflineRequestId_ = 1;
    CenterStateHandler stateHandler_;
    CenterDeliverHandler deliverHandler_;
    CenterGroupDataHandler groupDataHandler_;
    CenterCrossDeliverHandler crossDeliverHandler_;

    Stats stats_;
};

} // namespace sc::intermediate
