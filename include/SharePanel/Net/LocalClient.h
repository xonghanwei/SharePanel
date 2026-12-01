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

#include "SharePanel/Core/AckNack.h"
#include "SharePanel/Core/BusinessPayload.h"
#include "SharePanel/Core/CloudEnvelope.h"
#include "SharePanel/Core/DataTransform.h"
#include "SharePanel/Core/Message.h"
#include "SharePanel/Core/ProtocolCodec.h"
#include "SharePanel/Core/DestinationFilter.h"
#include "SharePanel/Core/MetricsCollector.h"
#include "SharePanel/Flow/PriorityClient.h"
#include "SharePanel/Identity/ClientId.h"
#include "SharePanel/Net/CloudTransports.h"
#include "SharePanel/Persistence/OutboxInbox.h"

namespace sc {

class UdpDataChannel;
class MessageFragmenter;
class MessageReassembler;

class LocalClient final {
public:
    using MessageHandler = std::function<void(const Message& message)>;
    using LogHandler = std::function<void(const std::string& line)>;
    using PriorityResultHandler = flow::PriorityClient::ResultHandler;

    enum class ConnectionRejectReason : std::uint8_t {
        None = 0,
        ClientLimitReached = 1
    };
    using RejectHandler =
        std::function<void(ConnectionRejectReason reason)>;

    struct HeartbeatOptions {
        bool enabled = false;
        std::uint32_t intervalMs = kDefaultHeartbeatIntervalMs;
        std::uint32_t timeoutMultiplier = 3;
        Bytes payload;
        Bytes replySuffix = Bytes{'!', '!'};
    };

    enum class HeartbeatStatus : std::uint8_t {
        Reply = 0,
        Timeout = 1
    };
    using HeartbeatHandler =
        std::function<void(HeartbeatStatus status,
                           const Bytes& payload,
                           std::uint64_t rttUs,
                           std::uint32_t missed)>;

    explicit LocalClient(std::uint32_t clientId,
                         std::vector<std::uint32_t> scopeIds = {},
                         std::shared_ptr<ProtocolCodec> codec =
                             std::make_shared<ProtocolCodec>());
    ~LocalClient();

    bool start(std::uint16_t localPort = 0);
    bool connectToServer(const std::string& host, std::uint16_t port);
    void disconnect();

    void setMessageHandler(MessageHandler handler);
    void setLogHandler(LogHandler handler);
    void setPriorityResultHandler(PriorityResultHandler handler);
    void setRejectHandler(RejectHandler handler);

    bool connectionRejected() const;
    ConnectionRejectReason rejectionReason() const;

    void setHeartbeatOptions(const HeartbeatOptions& options);
    HeartbeatOptions heartbeatOptions() const;
    void setHeartbeatHandler(HeartbeatHandler handler);
    bool sendHeartbeatNow();
    bool heartbeatEnabled() const;
    bool heartbeatAlive() const;
    std::uint64_t lastHeartbeatUs() const;
    std::uint64_t lastHeartbeatReplyUs() const;
    std::uint64_t lastHeartbeatRttUs() const;
    std::uint32_t missedHeartbeats() const;

    bool send(const Bytes& payload,
              DeliveryMode delivery,
              std::uint32_t targetId,
              std::uint32_t groupId,
              std::uint32_t destinationId,
              QosLevel qos = QosLevel::AckNack,
              std::uint8_t priority = 4);
    bool sendPayload(const BusinessPayload& payload,
                     DeliveryMode delivery,
                     std::uint32_t targetId,
                     std::uint32_t groupId,
                     std::uint32_t destinationId,
                     QosLevel qos = QosLevel::AckNack,
                     std::uint8_t priority = 4);

    bool requestPriority(std::uint8_t desiredLevel, std::uint32_t dataSizeHint);
    bool hasPriorityGrant() const;
    bool sendWithPriority(const Bytes& payload,
                          DeliveryMode delivery,
                          std::uint32_t targetId,
                          std::uint32_t groupId,
                          std::uint32_t destinationId,
                          QosLevel qos = QosLevel::AckNack);
    bool sendWithPriority(const BusinessPayload& payload,
                          DeliveryMode delivery,
                          std::uint32_t targetId,
                          std::uint32_t groupId,
                          std::uint32_t destinationId,
                          QosLevel qos = QosLevel::AckNack);

    bool joinGroup(std::uint32_t groupId);
    bool leaveGroup(std::uint32_t groupId);

    static std::uint32_t clientIdFromGuid(const identity::ClientGuid& guid);

    AckNackSnapshot ackNackSnapshot() const;
    std::size_t retransmitDue(std::uint64_t nowUs);
    void addDataTransform(std::shared_ptr<const IDataTransform> transform);

    void setCloudTransport(std::shared_ptr<ICloudTransport> transport);
    ICloudTransport* cloudTransport() const;
    VoidResult publishCloud(const CloudEnvelope& envelope);
    Result<CloudEnvelope> decodeCloudPayload(const Bytes& wire) const;

    std::uint32_t clientId() const;
    std::uint16_t localPort() const;
    MetricsCollector& metrics();

private:
    struct DatagramTask {
        std::string host;
        std::uint16_t port = 0;
        Bytes payload;
    };

    void enqueueDatagram(const std::string& host, std::uint16_t port,
                         const Bytes& datagram);
    void receiveLoop();
    void stopReceiveWorker();
    void startHeartbeatWorker();
    void stopHeartbeatWorker();
    void heartbeatLoop();
    void touchBusinessSend();
    void handleHeartbeatReply(const Bytes& payload, std::uint64_t receiveUs);
    void processDatagram(const std::string& host, std::uint16_t port,
                         const Bytes& datagram);
    bool sendPreparedMessage(Message& message);
    bool sendGroupControl(MessageType type, std::uint32_t groupId);
    void registerPendingMessage(const Bytes& wireMessage,
                                std::uint32_t messageId,
                                QosLevel qos);
    bool acceptReceivedMessage(std::uint32_t sourceId, MessageId messageId,
                               QosLevel qos, std::uint64_t nowUsValue);
    void sendAckNack(MessageType type, MessageId messageId,
                     const std::string& host, std::uint16_t port);
    void log(const std::string& line) const;

    std::uint32_t clientId_;
    std::vector<std::uint32_t> scopeIds_;
    std::shared_ptr<ProtocolCodec> codec_;
    std::unique_ptr<UdpDataChannel> channel_;
    std::unique_ptr<MessageFragmenter> fragmenter_;
    std::shared_ptr<MessageReassembler> reassembler_;
    DestinationFilter filter_;
    ReceiverContext receiver_;
    MetricsCollector metrics_;
    AckNackEngine ackNackEngine_;
    mutable std::mutex ackNackMutex_;
    mutable std::mutex priorityMutex_;
    std::mutex receiveQueueMutex_;
    std::condition_variable receiveQueueCv_;
    std::deque<DatagramTask> receiveQueue_;
    std::thread receiveThread_;
    std::atomic<bool> receiveStopping_{false};
    DataTransformChain transformChain_;
    persistence::FileOutboxInbox journal_;
    std::shared_ptr<ICloudTransport> cloudTransport_;

    MessageHandler messageHandler_;
    LogHandler logHandler_;
    RejectHandler rejectHandler_;
    HeartbeatHandler heartbeatHandler_;
    std::atomic<std::uint8_t> rejectReason_{0};
    std::unique_ptr<flow::PriorityClient> priorityClient_;

    mutable std::mutex heartbeatMutex_;
    std::condition_variable heartbeatCv_;
    HeartbeatOptions heartbeatOptions_;
    std::thread heartbeatThread_;
    bool heartbeatStopping_ = false;
    std::atomic<std::uint64_t> lastBusinessSendUs_{0};
    std::atomic<std::uint64_t> lastHeartbeatSendUs_{0};
    std::atomic<std::uint64_t> lastHeartbeatReplyUs_{0};
    std::atomic<std::uint64_t> lastHeartbeatRttUs_{0};
    std::atomic<std::uint32_t> missedHeartbeats_{0};
    std::atomic<bool> heartbeatTimeoutNotified_{false};

    std::string serverHost_;
    std::uint16_t serverPort_ = 0;
    std::atomic<std::uint64_t> seq_{0};
    std::atomic<std::uint32_t> messageId_{0};
    std::atomic<bool> connected_{false};
};

} // namespace sc
