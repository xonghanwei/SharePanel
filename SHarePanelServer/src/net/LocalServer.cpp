#include "SharePanel/Net/LocalServer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <mutex>
#include <utility>
#include <vector>

#include <QAbstractSocket>
#include <QCoreApplication>
#include <QEvent>
#include <QHostAddress>
#include <QThread>
#include <QTimer>
#include <QUdpSocket>

#include "SharePanel/Core/BusinessPayload.h"
#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/Core/MessageFragmenter.h"
#include "SharePanel/Core/MessageReassembler.h"
#include "SharePanel/Flow/PriorityProtocol.h"
#include "SharePanel/Net/UdpDataChannel.h"

namespace sc {
namespace {

std::uint64_t nowUs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

priority::ReasonCode reasonForStatus(flow::ArbiterStatus status) {
    switch (status) {
    case flow::ArbiterStatus::InvalidMessage:
        return priority::ReasonCode::InvalidMessage;
    case flow::ArbiterStatus::ClientNotRegistered:
        return priority::ReasonCode::ClientNotRegistered;
    case flow::ArbiterStatus::IntervalViolation:
        return priority::ReasonCode::IntervalViolation;
    case flow::ArbiterStatus::DuplicateSequence:
        return priority::ReasonCode::DuplicateSequence;
    case flow::ArbiterStatus::QuotaExceeded:
        return priority::ReasonCode::QuotaExceeded;
    case flow::ArbiterStatus::Banned:
        return priority::ReasonCode::Banned;
    case flow::ArbiterStatus::Ok:
        return priority::ReasonCode::None;
    }
    return priority::ReasonCode::InvalidMessage;
}

ErrorCode errorForTransform(TransformStatus status) {
    switch (status) {
    case TransformStatus::Ok:
        return ErrorCode::Ok;
    case TransformStatus::InvalidArgument:
        return ErrorCode::InvalidArgument;
    case TransformStatus::InvalidData:
        return ErrorCode::InvalidPayload;
    case TransformStatus::InternalError:
        return ErrorCode::InternalError;
    }
    return ErrorCode::InternalError;
}

std::filesystem::path journalDirectory() {
    return std::filesystem::temp_directory_path() / "sharepanel-server";
}

} // namespace

struct UdpSendTarget {
    std::string host;
    std::uint16_t port = 0;
};

struct UdpSendTask {
    std::vector<UdpSendTarget> targets;
    std::shared_ptr<const Bytes> payload;
};

class LocalServerSendShard final : public QObject {
public:
    LocalServerSendShard(std::size_t index, MetricsCollector* metrics, QObject* parent = nullptr)
        : QObject(parent), index_(index), metrics_(metrics) {}

    void enqueue(const std::string& host, std::uint16_t port,
                 const Bytes& payload) {
        enqueueBatch(std::vector<UdpSendTarget>{{host, port}},
                     std::make_shared<Bytes>(payload));
    }

    void enqueueBatch(std::vector<UdpSendTarget> targets,
                      std::shared_ptr<const Bytes> payload) {
        if (stopping_.load() || targets.empty() || !payload) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() >= kMaxQueueSize) {
            queue_.pop_front();
            if (metrics_) {
                metrics_->onDrop("shard_queue_overflow");
            }
        }
        queue_.push_back(UdpSendTask{std::move(targets), std::move(payload)});
    }

    void initialize() {
        socket_ = std::make_unique<QUdpSocket>(this);
        socket_->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption,
                                 4 * 1024 * 1024);
        socket_->bind(QHostAddress(QHostAddress::AnyIPv4), 0);

        timer_ = std::make_unique<QTimer>(this);
        timer_->setTimerType(Qt::PreciseTimer);
        QObject::connect(timer_.get(), &QTimer::timeout, this,
                         [this]() { drain(); });
        timer_->start(0);
    }

    void shutdown() {
        stopping_.store(true);
        if (timer_) {
            timer_->stop();
        }
        if (socket_) {
            socket_->close();
        }
    }

    void shutdownAndDestroy() {
        shutdown();
        deleteLater();
        QCoreApplication::sendPostedEvents(this, QEvent::DeferredDelete);
    }

private:
    static constexpr std::size_t kMaxQueueSize = 8192;
    static constexpr std::size_t kBatchSize = 2048;

    void drain() {
        if (!socket_) {
            return;
        }
        std::vector<UdpSendTask> batch;
        batch.reserve(kBatchSize);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            while (!queue_.empty() && batch.size() < kBatchSize) {
                batch.push_back(std::move(queue_.front()));
                queue_.pop_front();
            }
        }

        for (const auto& task : batch) {
            if (!task.payload || task.payload->empty()) {
                continue;
            }
            const QByteArray datagram(
                reinterpret_cast<const char*>(task.payload->data()),
                static_cast<qsizetype>(task.payload->size()));
            for (const auto& target : task.targets) {
                const qint64 written = socket_->writeDatagram(
                    datagram,
                    QHostAddress(QString::fromStdString(target.host)),
                    target.port);
                if (written > 0 && metrics_) {
                    metrics_->onTx(static_cast<std::uint64_t>(written));
                }
            }
        }
    }

    std::size_t index_ = 0;
    MetricsCollector* metrics_ = nullptr;
    std::atomic<bool> stopping_{false};
    std::mutex mutex_;
    std::deque<UdpSendTask> queue_;
    std::unique_ptr<QUdpSocket> socket_;
    std::unique_ptr<QTimer> timer_;
};

namespace {

std::size_t endpointShardIndex(const std::string& host, std::uint16_t port,
                               std::size_t shardCount) {
    std::uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : host) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    hash ^= port;
    hash *= 1099511628211ULL;
    return static_cast<std::size_t>(hash % shardCount);
}

} // namespace

LocalServer::LocalServer(std::shared_ptr<ProtocolCodec> codec,
                         std::size_t ioShardCount)
    : codec_(std::move(codec)),
      reassembler_(std::make_shared<MessageReassembler>(codec_)),
      ioShardCount_(std::clamp<std::size_t>(ioShardCount, 1, 8)),
      sessions_(std::make_shared<SessionRegistry>()),
      groups_(std::make_shared<GroupRegistry>()),
      routeTable_(std::make_shared<RouteTable>(sessions_, groups_)),
      messageRouter_(std::make_shared<MessageRouter>(routeTable_)),
      journal_(journalDirectory()),
      messageForwarder_(std::make_shared<forward::MessageForwarder>(
          std::make_shared<forward::SystemForwardClock>(),
          std::make_shared<forward::AtomicSequenceAllocator>(),
          std::make_shared<forward::InMemoryLastMessageStore>(),
          std::make_shared<forward::StableBodyComparator>(),
          std::make_shared<forward::ServerMessageNormalizer>(codec_),
          std::make_shared<forward::FunctionalTargetProvider>(
              [this]() { return forwardTargets(); }),
          std::make_shared<forward::FunctionalBroadcaster>(
              [this](const std::vector<forward::Endpoint>& targets,
                     const Bytes& wireMessage) {
                  return broadcastTo(targets, wireMessage);
              }))) {
    transformChain_.add(std::make_shared<PassthroughTransform>());
}

LocalServer::~LocalServer() {
    stop();
}

bool LocalServer::start(std::uint16_t port) {
    if (running_) {
        return true;
    }

    for (std::size_t i = 0; i < ioShardCount_; ++i) {
        auto shard = std::make_unique<LocalServerSendShard>(i, &metrics_);
        LocalServerSendShard* shardPtr = shard.get();
        QThread* thread = new QThread();
        shardPtr->moveToThread(thread);
        QObject::connect(thread, &QThread::started, shardPtr,
                         [shardPtr]() { shardPtr->initialize(); });
        thread->start();
        sendShards_.push_back(std::move(shard));
        sendThreads_.push_back(thread);
    }

    channel_ = std::make_unique<UdpDataChannel>(port);
    channel_->setDatagramHandler([this](const std::string& host,
                                        std::uint16_t fromPort,
                                        const Bytes& datagram) {
        onDatagram(host, fromPort, datagram);
    });

    if (!channel_->start()) {
        channel_.reset();
        stopSendShards();
        return false;
    }

    running_ = true;
    log("server started on port " + std::to_string(channel_->localPort()));
    return true;
}

void LocalServer::stop() {
    if (!running_) {
        return;
    }
    channel_->stop();
    channel_.reset();
    stopSendShards();
    running_ = false;
    log("server stopped");
}

void LocalServer::stopSendShards() {
    for (auto& shard : sendShards_) {
        if (!shard) {
            continue;
        }
        LocalServerSendShard* shardPtr = shard.get();
        const bool invoked = QMetaObject::invokeMethod(
            shardPtr,
            [shardPtr]() { shardPtr->shutdownAndDestroy(); },
            Qt::BlockingQueuedConnection);
        if (invoked) {
            shard.release();
        }
    }
    for (QThread* thread : sendThreads_) {
        if (thread) {
            thread->quit();
            thread->wait();
        }
    }
    sendShards_.clear();
    for (QThread* thread : sendThreads_) {
        delete thread;
    }
    sendThreads_.clear();
}

bool LocalServer::isRunning() const {
    return running_;
}

void LocalServer::setMessageHandler(MessageHandler handler) {
    messageHandler_ = std::move(handler);
}

void LocalServer::setLogHandler(LogHandler handler) {
    logHandler_ = std::move(handler);
}

void LocalServer::setPriorityResultHandler(PriorityResultHandler handler) {
    priorityResultHandler_ = std::move(handler);
}

flow::PriorityArbiter& LocalServer::priorityArbiter() {
    return priorityArbiter_;
}

std::shared_ptr<SessionRegistry> LocalServer::sessionRegistry() const {
    return sessions_;
}

std::shared_ptr<GroupRegistry> LocalServer::groupRegistry() const {
    return groups_;
}

std::shared_ptr<RouteTable> LocalServer::routeTable() const {
    return routeTable_;
}

bool LocalServer::sendControlPayload(std::uint32_t clientId,
                                     const Bytes& payload) {
    std::string host;
    std::uint16_t port = 0;
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        const auto it = clients_.find(clientId);
        if (it == clients_.end()) {
            return false;
        }
        host = it->second.first;
        port = it->second.second;
    }
    return sendDatagram(host, port, payload);
}

AckNackSnapshot LocalServer::ackNackSnapshot() const {
    std::lock_guard<std::mutex> lock(ackNackMutex_);
    return ackNackEngine_.snapshot();
}

void LocalServer::registerPendingMessage(const Bytes& wireMessage) {
    if (wireMessage.size() < sizeof(MessageHeader)) {
        return;
    }
    Bytes headerBytes(wireMessage.begin(),
                      wireMessage.begin() + sizeof(MessageHeader));
    auto header = codec_->decodeHeader(headerBytes);
    if (!header.ok() || header.value.messageId == 0 ||
        header.value.qos == static_cast<std::uint8_t>(QosLevel::BestEffort)) {
        return;
    }
    std::lock_guard<std::mutex> lock(ackNackMutex_);
    ackNackEngine_.onMessageSent(header.value.messageId, wireMessage, nowUs());
}

bool LocalServer::acceptReceivedMessage(std::uint32_t sourceId,
                                        MessageId messageId, QosLevel qos,
                                        std::uint64_t receiveUs) {
    if (messageId == 0 || qos == QosLevel::BestEffort) {
        return true;
    }
    std::lock_guard<std::mutex> lock(ackNackMutex_);
    return ackNackEngine_.onMessageReceived(sourceId, messageId, receiveUs) !=
           AckNackStatus::Duplicate;
}

bool LocalServer::sendDatagram(const std::string& host, std::uint16_t port,
                               const Bytes& datagram) {
    if (sendShards_.empty()) {
        return false;
    }
    const auto index = endpointShardIndex(host, port, sendShards_.size());
    sendShards_[index]->enqueue(host, port, datagram);
    return true;
}

bool LocalServer::sendDatagramBatch(
    const std::vector<std::pair<std::string, std::uint16_t>>& targets,
    const Bytes& datagram) {
    if (sendShards_.empty() || targets.empty()) {
        return false;
    }

    std::map<std::size_t, std::vector<UdpSendTarget>> grouped;
    for (const auto& target : targets) {
        const auto index =
            endpointShardIndex(target.first, target.second, sendShards_.size());
        grouped[index].push_back(UdpSendTarget{target.first, target.second});
    }

    auto shared = std::make_shared<Bytes>(datagram);
    for (auto& [index, group] : grouped) {
        sendShards_[index]->enqueueBatch(std::move(group), shared);
    }
    return true;
}

void LocalServer::sendAckNack(MessageType type, MessageId messageId,
                              std::uint32_t targetId,
                              const std::string& host, std::uint16_t port) {
    Message control;
    control.header.senderId = kServerId;
    control.header.targetId = targetId;
    control.header.type = static_cast<std::uint8_t>(type);
    control.header.delivery = static_cast<std::uint8_t>(DeliveryMode::Unicast);
    control.header.qos = static_cast<std::uint8_t>(QosLevel::Reliable);
    control.header.seq = serverSeq_.fetch_add(1) + 1;
    control.header.messageId = messageId;
    control.header.timestampUs = nowUs();
    control.businessPayload = BusinessPayloadCodec::makeSimple(Bytes{});

    auto encoded = codec_->encodeFullMessage(control);
    if (!encoded.ok()) {
        return;
    }
    sendDatagram(host, port, encoded.value);
}

void LocalServer::sendConnectionReject(std::uint32_t clientId,
                                       const std::string& host,
                                       std::uint16_t port) {
    const auto now = nowUs();
    {
        std::lock_guard<std::mutex> lock(rejectMutex_);
        auto it = lastRejectUs_.find(clientId);
        if (it != lastRejectUs_.end() && now < it->second + 1000000ULL) {
            return;
        }
        lastRejectUs_[clientId] = now;
    }

    Message message;
    message.header.senderId = kServerId;
    message.header.targetId = clientId;
    message.header.type = static_cast<std::uint8_t>(MessageType::Error);
    message.header.delivery = static_cast<std::uint8_t>(DeliveryMode::Unicast);
    message.header.qos = static_cast<std::uint8_t>(QosLevel::Reliable);
    message.header.flags |= FlagControl;
    message.header.seq = serverSeq_.fetch_add(1) + 1;
    message.header.messageId = 0;
    message.header.timestampUs = now;

    const std::string reason = kRejectReasonClientLimit;
    message.businessPayload = BusinessPayloadCodec::makeSimple(
        Bytes(reason.begin(), reason.end()), PayloadEncoding::Raw);

    auto encoded = codec_->encodeFullMessage(message);
    if (encoded.ok()) {
        sendDatagram(host, port, encoded.value);
    }
}

void LocalServer::sendHeartbeatReply(const Message& message,
                                     const std::string& host,
                                     std::uint16_t port) {
    Bytes payload;
    if (!message.businessPayload.sections.empty()) {
        payload = message.businessPayload.sections.front().value;
    }

    Bytes suffix;
    {
        std::lock_guard<std::mutex> lock(heartbeatReplyMutex_);
        if (!heartbeatReplyEnabled_) {
            return;
        }
        suffix = heartbeatReplySuffix_;
    }
    payload.insert(payload.end(), suffix.begin(), suffix.end());

    Message reply;
    reply.header.senderId = kServerId;
    reply.header.targetId = message.header.senderId;
    reply.header.type = static_cast<std::uint8_t>(MessageType::Heartbeat);
    reply.header.delivery = static_cast<std::uint8_t>(DeliveryMode::Unicast);
    reply.header.qos = static_cast<std::uint8_t>(QosLevel::BestEffort);
    reply.header.flags |= FlagControl;
    reply.header.seq = heartbeatReplySeq_.fetch_add(1) + 1;
    reply.header.messageId = 0;
    reply.header.timestampUs = nowUs();
    reply.destination.destinationId = message.header.senderId;
    reply.businessPayload =
        BusinessPayloadCodec::makeSimple(payload, PayloadEncoding::Raw);

    auto encoded = codec_->encodeFullMessage(reply);
    if (encoded.ok()) {
        sendDatagram(host, port, encoded.value);
    }
}

std::size_t LocalServer::retransmitDue(std::uint64_t nowUsValue) {
    std::vector<MessageId> due;
    AckNackSnapshot snapshot;
    {
        std::lock_guard<std::mutex> lock(ackNackMutex_);
        due = ackNackEngine_.dueRetransmissions(nowUsValue);
        snapshot = ackNackEngine_.snapshot();
    }
    if (due.empty()) {
        return 0;
    }

    const auto endpoints = forwardTargets();
    for (MessageId messageId : due) {
        for (const auto& pending : snapshot.pending) {
            if (pending.messageId == messageId) {
                broadcastTo(endpoints, pending.wireBytes);
                break;
            }
        }
    }
    return due.size();
}

std::vector<std::pair<std::string, std::uint16_t>>
LocalServer::routeTargets(const Message& message) const {
    std::vector<std::pair<std::string, std::uint16_t>> targets;
    if (!routeTable_) {
        return targets;
    }

    RouteKey key;
    key.sourceId = message.header.senderId;
    key.targetId = message.header.targetId;
    key.groupId = message.header.groupId;
    key.destinationId = message.destination.destinationId;
    key.delivery = static_cast<DeliveryMode>(message.header.delivery);
    key.qos = static_cast<QosLevel>(message.header.qos);

    const auto ids = routeTable_->resolveTargets(key);
    for (std::uint32_t clientId : ids) {
        if (clientId == message.header.senderId) {
            continue;
        }
        EndpointInfo endpoint;
        if (sessions_ && sessions_->get(clientId, endpoint)) {
            targets.emplace_back(endpoint.host, endpoint.port);
            continue;
        }
        std::lock_guard<std::mutex> lock(clientsMutex_);
        auto it = clients_.find(clientId);
        if (it != clients_.end()) {
            targets.push_back(it->second);
        }
    }
    return targets;
}

void LocalServer::setCloudTransport(std::shared_ptr<ICloudTransport> transport) {
    cloudTransport_ = std::move(transport);
}

ICloudTransport* LocalServer::cloudTransport() const {
    return cloudTransport_.get();
}

VoidResult LocalServer::publishCloud(const CloudEnvelope& envelope) {
    if (!cloudTransport_) {
        VoidResult result;
        result.error = ErrorCode::NotConnected;
        return result;
    }

    auto encoded = encodeCloudEnvelope(envelope);
    if (!encoded.ok()) {
        VoidResult result;
        result.error = encoded.error;
        return result;
    }
    auto transformed = transformChain_.encode(encoded.value);
    if (!transformed.ok()) {
        VoidResult result;
        result.error = errorForTransform(transformed.status);
        return result;
    }

    SyncRecord record;
    record.envelopeId = envelope.envelopeId;
    record.streamKey = std::to_string(envelope.streamKey);
    record.payload = transformed.value;
    record.createdUs = envelope.timestampUs;
    const auto stored = journal_.enqueue(record);
    if (stored != PersistenceStatus::Ok &&
        stored != PersistenceStatus::Duplicate) {
        VoidResult result;
        result.error = ErrorCode::PersistenceFailed;
        return result;
    }

    const auto published =
        cloudTransport_->publish(envelope.envelopeId, transformed.value);
    if (published.ok()) {
        journal_.remove(envelope.envelopeId);
    }

    VoidResult result;
    result.error = published.error;
    return result;
}

Result<CloudEnvelope> LocalServer::decodeCloudPayload(const Bytes& wire) const {
    auto transformed = transformChain_.decode(wire);
    if (!transformed.ok()) {
        return {errorForTransform(transformed.status), {}};
    }
    auto decoded = decodeCloudEnvelope(transformed.value);
    return {decoded.error, decoded.value};
}

void LocalServer::addDataTransform(
    std::shared_ptr<const IDataTransform> transform) {
    transformChain_.add(std::move(transform));
}

void LocalServer::setMessageForwarder(
    std::shared_ptr<forward::IMessageForwarder> forwarder) {
    messageForwarder_ = std::move(forwarder);
}

forward::IMessageForwarder* LocalServer::messageForwarder() const {
    return messageForwarder_.get();
}

std::vector<forward::Endpoint> LocalServer::forwardTargets() const {
    std::vector<forward::Endpoint> targets;
    if (sessions_) {
        for (const auto& endpoint : sessions_->snapshot()) {
            targets.push_back(forward::Endpoint{endpoint.host, endpoint.port});
        }
    }
    if (!targets.empty()) {
        return targets;
    }

    std::lock_guard<std::mutex> lock(clientsMutex_);
    targets.reserve(clients_.size());
    for (const auto& [clientId, endpoint] : clients_) {
        (void)clientId;
        targets.push_back(forward::Endpoint{endpoint.first, endpoint.second});
    }
    return targets;
}

std::vector<forward::SendOutcome> LocalServer::broadcastTo(
    const std::vector<forward::Endpoint>& targets,
    const Bytes& wireMessage) {
    registerPendingMessage(wireMessage);
    lastFanoutTargets_.store(static_cast<std::uint32_t>(targets.size()));
    std::vector<std::pair<std::string, std::uint16_t>> endpointPairs;
    endpointPairs.reserve(targets.size());
    for (const auto& target : targets) {
        endpointPairs.emplace_back(target.host, target.port);
    }
    const bool accepted = sendDatagramBatch(endpointPairs, wireMessage);

    std::vector<forward::SendOutcome> outcomes;
    outcomes.reserve(targets.size());
    for (const auto& target : targets) {
        forward::SendOutcome outcome;
        outcome.target = target;
        outcome.accepted = accepted;
        if (!accepted) {
            outcome.reason = forward::ForwardReason::BroadcastFailed;
        }
        outcomes.push_back(outcome);
    }
    return outcomes;
}

void LocalServer::sendPriorityResult(const priority::PriorityResult& result,
                                     const std::string& host,
                                     std::uint16_t port) {
    const auto seq = prioritySeq_.fetch_add(1) + 1;
    auto message = priority::makeResultMessage(result.clientId, result, nowUs(),
                                               seq, static_cast<std::uint32_t>(seq));
    if (!message.ok()) {
        metrics_.onDrop(errorName(message.error));
        return;
    }

    auto encoded = codec_->encodeFullMessage(message.value);
    if (!encoded.ok()) {
        metrics_.onDrop(errorName(encoded.error));
        return;
    }
    registerPendingMessage(encoded.value);

    sendDatagram(host, port, encoded.value);

    if (priorityResultHandler_) {
        priorityResultHandler_(result);
    }
}

std::size_t LocalServer::clientCount() const {
    std::lock_guard<std::mutex> lock(clientsMutex_);
    return clients_.size();
}

std::size_t LocalServer::maxClientCount() const {
    return kMaxClientCount;
}

void LocalServer::setHeartbeatReplyEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(heartbeatReplyMutex_);
    heartbeatReplyEnabled_ = enabled;
}

bool LocalServer::heartbeatReplyEnabled() const {
    std::lock_guard<std::mutex> lock(heartbeatReplyMutex_);
    return heartbeatReplyEnabled_;
}

void LocalServer::setHeartbeatReplySuffix(const Bytes& suffix) {
    std::lock_guard<std::mutex> lock(heartbeatReplyMutex_);
    heartbeatReplySuffix_ = suffix;
}

Bytes LocalServer::heartbeatReplySuffix() const {
    std::lock_guard<std::mutex> lock(heartbeatReplyMutex_);
    return heartbeatReplySuffix_;
}

std::uint32_t LocalServer::lastFanoutTargetCount() const {
    return lastFanoutTargets_.load();
}

MetricsCollector& LocalServer::metrics() {
    return metrics_;
}

void LocalServer::log(const std::string& line) const {
    if (logHandler_) {
        logHandler_(line);
    }
}

void LocalServer::onDatagram(const std::string& host,
                             std::uint16_t fromPort,
                             const Bytes& datagram) {
    metrics_.onRx(datagram.size());

    Message message;
    if (datagram.size() < sizeof(MessageHeader)) {
        metrics_.onDrop("short_datagram");
        return;
    }

    Bytes headerBytes(datagram.begin(), datagram.begin() + sizeof(MessageHeader));
    auto headerResult = codec_->decodeHeader(headerBytes);
    if (!headerResult.ok()) {
        metrics_.onDrop(errorName(headerResult.error));
        return;
    }

    if (headerResult.value.fragmentCount > 1) {
        Message fragment;
        fragment.header = headerResult.value;
        fragment.wirePayload.assign(datagram.begin() + sizeof(MessageHeader), datagram.end());
        auto assembled = reassembler_->addFragment(fragment);
        if (!assembled.ok()) {
            return;
        }
        message = assembled.value;
    } else {
        auto decoded = codec_->decodeFullMessage(datagram);
        if (!decoded.ok()) {
            metrics_.onDrop(errorName(decoded.error));
            return;
        }
        message = decoded.value;
    }

    bool registered = false;
    {
        std::lock_guard<std::mutex> lock(clientsMutex_);
        auto it = clients_.find(message.header.senderId);
        if (it != clients_.end()) {
            it->second = {host, fromPort};
            registered = true;
        } else if (clients_.size() < kMaxClientCount) {
            clients_.emplace(message.header.senderId,
                             std::make_pair(host, fromPort));
            registered = true;
        }
    }
    if (!registered) {
        metrics_.onDrop("client_limit_reached");
        sendConnectionReject(message.header.senderId, host, fromPort);
        return;
    }
    if (sessions_) {
        sessions_->registerClient(message.header.senderId, host, fromPort,
                                  nowUs());
        sessions_->touch(message.header.senderId, nowUs());
    }
    if (groups_ && message.header.groupId != 0) {
        if (message.header.type ==
            static_cast<std::uint8_t>(MessageType::JoinGroup)) {
            groups_->joinGroup(message.header.senderId, message.header.groupId,
                               nowUs());
        } else if (message.header.type ==
                   static_cast<std::uint8_t>(MessageType::LeaveGroup)) {
            groups_->leaveGroup(message.header.senderId,
                                message.header.groupId);
        }
    }

    const std::uint64_t receiveUs = nowUs();
    priorityArbiter_.observeClient(message.header.senderId, receiveUs);

    if (message.header.type == static_cast<std::uint8_t>(MessageType::PriorityBid)) {
        auto bidResult = priority::bidFromMessage(message);
        if (!bidResult.ok()) {
            metrics_.onDrop(errorName(bidResult.error));
            return;
        }

        auto status = priorityArbiter_.submit(bidResult.value, receiveUs);
        if (status != flow::ArbiterStatus::Ok) {
            sendPriorityResult(
                priorityArbiter_.makeRejectResult(bidResult.value,
                                                  reasonForStatus(status),
                                                  receiveUs),
                host, fromPort);
            return;
        }

        for (const auto& outcome : priorityArbiter_.decide(receiveUs)) {
            sendPriorityResult(outcome.result, host, fromPort);
        }
        return;
    }

    if (message.header.type == static_cast<std::uint8_t>(MessageType::PriorityResult)) {
        return;
    }

    if (message.header.type == static_cast<std::uint8_t>(MessageType::Ack)) {
        std::lock_guard<std::mutex> lock(ackNackMutex_);
        ackNackEngine_.onAck(message.header.messageId, receiveUs);
        return;
    }
    if (message.header.type == static_cast<std::uint8_t>(MessageType::Nack)) {
        std::lock_guard<std::mutex> lock(ackNackMutex_);
        ackNackEngine_.onNack(message.header.messageId, receiveUs);
        return;
    }
    if (message.header.type == static_cast<std::uint8_t>(MessageType::JoinGroup) ||
        message.header.type == static_cast<std::uint8_t>(MessageType::LeaveGroup)) {
        sendAckNack(MessageType::Ack, message.header.messageId,
                    message.header.senderId, host, fromPort);
        return;
    }

    const auto qos = static_cast<QosLevel>(message.header.qos);
    if (!acceptReceivedMessage(message.header.senderId, message.header.messageId,
                               qos, receiveUs)) {
        metrics_.onDrop("duplicate_message");
        return;
    }
    if ((message.header.flags & FlagAckRequired) != 0 &&
        message.header.type == static_cast<std::uint8_t>(MessageType::Data)) {
        sendAckNack(MessageType::Ack, message.header.messageId,
                    message.header.senderId, host, fromPort);
    }

    if ((message.header.flags & FlagPriorityGrant) != 0) {
        std::uint64_t tokenId = 0;
        const bool hasToken = priority::tokenFromMessage(message, tokenId);
        const bool valid = hasToken &&
            priorityArbiter_.validateToken(tokenId, message.header.senderId,
                                           receiveUs, message.header.payloadLen);
        if (!valid) {
            metrics_.onDrop("priority_token_invalid");
            log("priority token rejected for client " +
                std::to_string(message.header.senderId));
            return;
        }
        priorityArbiter_.consumeToken(tokenId);
    }

    if (messageHandler_) {
        messageHandler_(message, host, fromPort);
    }

    if (message.header.type == static_cast<std::uint8_t>(MessageType::Heartbeat)) {
        if ((message.header.flags & FlagControl) != 0) {
            sendHeartbeatReply(message, host, fromPort);
        }
        return;
    }

    if (message.header.type == static_cast<std::uint8_t>(MessageType::Data)) {
        if (!messageForwarder_) {
            metrics_.onDrop("forwarder_missing");
            return;
        }

        forward::ForwardInput forwardInput;
        forwardInput.sourceEndpoint = forward::Endpoint{host, fromPort};
        forwardInput.sourceClientId = message.header.senderId;
        forwardInput.ingressUs = receiveUs;
        forwardInput.clientWireMessage = datagram;
        forwardInput.decodedMessage = message;

        const auto result = messageForwarder_->forward(forwardInput);
        if (result.status == forward::ForwardStatus::Forwarded ||
            result.status == forward::ForwardStatus::ForwardedPartial) {
            return;
        }

        metrics_.onDrop(forward::forwardStatusName(result.status));
        log("forward rejected: " + std::string(forward::forwardReasonName(result.reason)));
        return;
    }

    const auto targets = routeTargets(message);
    if (targets.empty() &&
        message.header.delivery == static_cast<std::uint8_t>(DeliveryMode::Unicast)) {
        metrics_.onDrop("target_offline");
    }

    MessageFragmenter fragmenter(codec_);
    for (const auto& target : targets) {
        message.header.fragmentIndex = 0;
        message.header.fragmentCount = 1;
        message.header.fragmentOffset = 0;

        auto encoded = codec_->encodeFullMessage(message);
        if (!encoded.ok()) {
            metrics_.onDrop(errorName(encoded.error));
            continue;
        }

        if (encoded.value.size() <= 1200) {
            sendDatagram(target.first, target.second, encoded.value);
            continue;
        }

        auto fragments = fragmenter.fragment(message, 1200);
        if (!fragments.ok()) {
            metrics_.onDrop(errorName(fragments.error));
            continue;
        }

        for (const auto& fragment : fragments.value) {
            auto header = codec_->encodeHeader(fragment.header);
            if (!header.ok()) {
                continue;
            }
            Bytes packet = header.value;
            packet.insert(packet.end(), fragment.wirePayload.begin(), fragment.wirePayload.end());
            sendDatagram(target.first, target.second, packet);
        }
    }
}

} // namespace sc
