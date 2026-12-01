#pragma once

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
#include "SharePanel/Identity/ClientId.h"

namespace sc {

class LocalClient;
class LocalServer;
class TcpClientChannel;
class TcpServerChannel;

namespace sdk {

enum class Status : std::uint8_t {
    Ok = 0,
    InvalidArgument = 1,
    NotStarted = 2,
    AlreadyStarted = 3,
    ConnectFailed = 4,
    ConnectionRejected = 5,
    SendFailed = 6,
    InternalError = 7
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
};

struct TcpServerOptions {
    std::uint16_t port = 0;
    std::size_t maxClientCount = 35;
    quint32 maxFrameBytes = 16u * 1024u * 1024u;
    std::size_t maxPendingFramesPerClient = 16384;
    std::size_t maxPendingBytesPerClient = 64u * 1024u * 1024u;
    TcpDataHandler dataHandler;
    TcpErrorHandler errorHandler;
};

struct TcpClientOptions {
    std::string host = "127.0.0.1";
    std::uint16_t port = 0;
    quint32 maxFrameBytes = 16u * 1024u * 1024u;
    TcpDataHandler dataHandler;
    TcpErrorHandler errorHandler;
    TcpRejectHandler rejectHandler;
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
    explicit ClientHandle(std::shared_ptr<LocalClient> impl);
    std::shared_ptr<LocalClient> impl_;
    std::shared_ptr<SendQueue> sendQueue_;
};

class TcpServerHandle {
public:
    TcpServerHandle() = default;

    void setDataHandler(TcpDataHandler handler);
    void setErrorHandler(TcpErrorHandler handler);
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
    Result send(const Bytes& payload);
    Result close();
    bool isConnected() const;
    bool connectionRejected() const;
    std::string rejectionReason() const;
    TcpClientChannel* raw() const;
    explicit operator bool() const { return impl_ != nullptr; }

private:
    friend class SharePanelSdk;
    explicit TcpClientHandle(std::shared_ptr<TcpClientChannel> impl);
    std::shared_ptr<TcpClientChannel> impl_;
};

class SharePanelSdk final {
public:
    static constexpr std::size_t kMaxClientCount = 35;
    static constexpr const char* kRejectReasonClientLimit =
        "client_limit_reached";

    static const char* version();

    static void setLogSink(LogSink sink);

    static Result startUdpServer(const UdpServerOptions& options,
                                 ServerHandle* out);
    static Result connectUdpClient(const UdpClientOptions& options,
                                   ClientHandle* out);

    static Result startTcpServer(const TcpServerOptions& options,
                                 TcpServerHandle* out);
    static Result connectTcpClient(const TcpClientOptions& options,
                                   TcpClientHandle* out);

    static Bytes makePayload(const Bytes& body);
    static Bytes makePayload(const std::string& text);
    static std::shared_ptr<PayloadDatasetCodec> makeDefaultPayloadDatasetCodec();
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
