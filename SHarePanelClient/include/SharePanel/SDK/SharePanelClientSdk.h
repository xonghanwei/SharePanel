#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <QtGlobal>

#include "SharePanel/SDK/GroupRecovery.h"
#include "SharePanel/SDK/SharePanelSdkTypes.h"

namespace sc {

class GroupClientController;
class ICloudTransport;
class LocalClient;
class TcpClientChannel;

namespace sdk {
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

using LogHandler = std::function<void(const std::string& line)>;
using ClientMessageHandler = std::function<void(const Message& message)>;
using ClientRejectHandler = std::function<void(RejectReason reason)>;
using TcpDataHandler =
    std::function<void(std::uint64_t clientId, const Bytes& payload)>;
using TcpErrorHandler = std::function<void(const std::string& message)>;
using TcpRejectHandler = std::function<void(const std::string& reason)>;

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
};

using MqttClientOptions = MqttOptions;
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

    friend class SharePanelClientSdk;
    MqttHandle(std::shared_ptr<ICloudTransport> impl,
               std::string publishTopic,
               std::string subscribeTopic,
               std::shared_ptr<GroupClientController> groupClient = nullptr);

    std::shared_ptr<ICloudTransport> impl_;
    std::shared_ptr<State> state_;
    std::string publishTopic_;
    std::string subscribeTopic_;
    std::shared_ptr<GroupClientController> groupClient_;
};

using MqttClientHandle = MqttHandle;

struct WebSocketOptions {
    std::string url = "ws://127.0.0.1:19010";
    std::string topic = "sharepanel/ws";
    std::string subscribeTopic;
    int timeoutMs = 5000;
    std::size_t maxClients = 35;
    quint32 maxFrameBytes = 16u * 1024u * 1024u;
    GroupClientProfile groupClient;
};

using WebSocketClientOptions = WebSocketOptions;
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
    Result close();
    explicit operator bool() const { return client_ != nullptr; }

private:
    struct State;

    friend class SharePanelClientSdk;
    WebSocketHandle(std::shared_ptr<ICloudTransport> client,
                    std::string publishTopic,
                    std::string subscribeTopic,
                    std::shared_ptr<GroupClientController> groupClient = nullptr);

    std::shared_ptr<ICloudTransport> client_;
    std::shared_ptr<State> state_;
    std::string publishTopic_;
    std::string subscribeTopic_;
    std::shared_ptr<GroupClientController> groupClient_;
};

using WebSocketClientHandle = WebSocketHandle;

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
    friend class SharePanelClientSdk;
    explicit ClientHandle(std::shared_ptr<LocalClient> impl,
                          std::shared_ptr<GroupClientController> groupClient = nullptr);
    std::shared_ptr<LocalClient> impl_;
    std::shared_ptr<SendQueue> sendQueue_;
    std::shared_ptr<GroupClientController> groupClient_;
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
    friend class SharePanelClientSdk;
    explicit TcpClientHandle(
        std::shared_ptr<TcpClientChannel> impl,
        std::shared_ptr<GroupClientController> groupClient = nullptr);
    std::shared_ptr<TcpClientChannel> impl_;
    std::shared_ptr<GroupClientController> groupClient_;
};

// Client-only facade of the SharePanel SDK. It never exposes server side
// entry points (no group database, no listener management).
class SharePanelClientSdk final {
public:
    static constexpr std::size_t kMaxClientCount = 35;
    static constexpr const char* kRejectReasonClientLimit =
        "client_limit_reached";

    static const char* version();

    static void setLogSink(LogSink sink);

    static Result connectUdpClient(const UdpClientOptions& options,
                                   ClientHandle* out);
    static Result connectTcpClient(const TcpClientOptions& options,
                                   TcpClientHandle* out);
    static Result connectMqttClient(const MqttClientOptions& options,
                                    MqttClientHandle* out);
    static Result connectWebSocketClient(const WebSocketClientOptions& options,
                                         WebSocketClientHandle* out);

    // Creates a client session that follows the upper server's dispatch
    // instruction and rebuilds the group-server connection after a restart.
    static std::unique_ptr<GroupRecoverySession> makeGroupRecoverySession(
        GroupRecoveryOptions options) {
        return std::make_unique<GroupRecoverySession>(std::move(options));
    }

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
