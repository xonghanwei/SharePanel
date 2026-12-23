#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <QThread>

#include "SharePanel/Core/AckNack.h"
#include "SharePanel/Core/CloudEnvelope.h"
#include "SharePanel/Core/DataTransform.h"
#include "SharePanel/Core/Interfaces.h"
#include "SharePanel/Core/Message.h"
#include "SharePanel/Core/MetricsCollector.h"
#include "SharePanel/Core/ProtocolCodec.h"
#include "SharePanel/Core/Routing.h"
#include "SharePanel/Flow/PriorityArbiter.h"
#include "SharePanel/Forward/MessageForwarder.h"
#include "SharePanel/Net/CloudTransports.h"
#include "SharePanel/Persistence/OutboxInbox.h"

namespace sc {

class UdpDataChannel;
class LocalServerSendShard;
class MessageReassembler;

class LocalServer final {
public:
    static constexpr std::size_t kMaxClientCount = sc::kMaxClientCount;

    using MessageHandler = std::function<void(const Message& message,
                                              const std::string& host,
                                              std::uint16_t port)>;
    using LogHandler = std::function<void(const std::string& line)>;
    using PriorityResultHandler =
        std::function<void(const priority::PriorityResult& result)>;

    explicit LocalServer(std::shared_ptr<ProtocolCodec> codec =
                             std::make_shared<ProtocolCodec>(),
                         std::size_t ioShardCount = 8);
    ~LocalServer();

    bool start(std::uint16_t port);
    void stop();
    bool isRunning() const;

    void setMessageHandler(MessageHandler handler);
    void setLogHandler(LogHandler handler);
    void setPriorityResultHandler(PriorityResultHandler handler);
    void setMessageForwarder(std::shared_ptr<forward::IMessageForwarder> forwarder);
    forward::IMessageForwarder* messageForwarder() const;

    std::size_t clientCount() const;
    std::size_t maxClientCount() const;
    std::uint32_t lastFanoutTargetCount() const;
    MetricsCollector& metrics();
    flow::PriorityArbiter& priorityArbiter();

    void setHeartbeatReplyEnabled(bool enabled);
    bool heartbeatReplyEnabled() const;
    void setHeartbeatReplySuffix(const Bytes& suffix);
    Bytes heartbeatReplySuffix() const;

    std::shared_ptr<SessionRegistry> sessionRegistry() const;
    std::shared_ptr<GroupRegistry> groupRegistry() const;
    std::shared_ptr<RouteTable> routeTable() const;

    bool sendControlPayload(std::uint32_t clientId, const Bytes& payload);

    AckNackSnapshot ackNackSnapshot() const;
    std::size_t retransmitDue(std::uint64_t nowUs);

    void setCloudTransport(std::shared_ptr<ICloudTransport> transport);
    ICloudTransport* cloudTransport() const;
    VoidResult publishCloud(const CloudEnvelope& envelope);
    Result<CloudEnvelope> decodeCloudPayload(const Bytes& wire) const;
    void addDataTransform(std::shared_ptr<const IDataTransform> transform);

private:
    void onDatagram(const std::string& host, std::uint16_t port, const Bytes& datagram);
    void sendPriorityResult(const priority::PriorityResult& result,
                            const std::string& host,
                            std::uint16_t port);
    std::vector<forward::Endpoint> forwardTargets() const;
    std::vector<forward::SendOutcome> broadcastTo(
        const std::vector<forward::Endpoint>& targets,
        const Bytes& wireMessage);
    void registerPendingMessage(const Bytes& wireMessage);
    bool acceptReceivedMessage(std::uint32_t sourceId, MessageId messageId,
                               QosLevel qos, std::uint64_t nowUs);
    void sendAckNack(MessageType type, MessageId messageId,
                     std::uint32_t targetId,
                     const std::string& host, std::uint16_t port);
    void sendConnectionReject(std::uint32_t clientId,
                              const std::string& host, std::uint16_t port);
    void sendHeartbeatReply(const Message& message,
                            const std::string& host,
                            std::uint16_t port);
    bool sendDatagram(const std::string& host, std::uint16_t port,
                      const Bytes& datagram);
    bool sendDatagramBatch(
        const std::vector<std::pair<std::string, std::uint16_t>>& targets,
        const Bytes& datagram);
    void stopSendShards();
    std::vector<std::pair<std::string, std::uint16_t>>
    routeTargets(const Message& message) const;
    void log(const std::string& line) const;

    std::shared_ptr<ProtocolCodec> codec_;
    std::shared_ptr<MessageReassembler> reassembler_;
    std::unique_ptr<UdpDataChannel> channel_;
    std::size_t ioShardCount_ = 8;
    std::vector<std::unique_ptr<LocalServerSendShard>> sendShards_;
    std::vector<QThread*> sendThreads_;
    std::map<std::uint32_t, std::pair<std::string, std::uint16_t>> clients_;
    mutable std::mutex clientsMutex_;

    std::shared_ptr<SessionRegistry> sessions_;
    std::shared_ptr<GroupRegistry> groups_;
    std::shared_ptr<RouteTable> routeTable_;
    std::shared_ptr<MessageRouter> messageRouter_;
    AckNackEngine ackNackEngine_;
    mutable std::mutex ackNackMutex_;
    persistence::FileOutboxInbox journal_;
    std::shared_ptr<ICloudTransport> cloudTransport_;
    DataTransformChain transformChain_;
    std::atomic<std::uint64_t> serverSeq_{0};

    MessageHandler messageHandler_;
    LogHandler logHandler_;
    PriorityResultHandler priorityResultHandler_;
    MetricsCollector metrics_;
    flow::PriorityArbiter priorityArbiter_;
    std::atomic<std::uint64_t> prioritySeq_{0};
    std::shared_ptr<forward::IMessageForwarder> messageForwarder_;
    std::atomic<std::uint32_t> lastFanoutTargets_{0};
    mutable std::mutex rejectMutex_;
    std::unordered_map<std::uint32_t, std::uint64_t> lastRejectUs_;
    mutable std::mutex heartbeatReplyMutex_;
    bool heartbeatReplyEnabled_ = true;
    Bytes heartbeatReplySuffix_ = Bytes{'!', '!'};
    std::atomic<std::uint64_t> heartbeatReplySeq_{0};
    bool running_ = false;
};

} // namespace sc
