#include "SharePanel/Net/LocalClient.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <utility>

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
    return std::filesystem::temp_directory_path() / "sharepanel-client";
}

Bytes firstPayloadSection(const BusinessPayload& payload) {
    if (payload.sections.empty()) {
        return {};
    }
    return payload.sections.front().value;
}

bool endsWith(const Bytes& value, const Bytes& suffix) {
    if (suffix.size() > value.size()) {
        return false;
    }
    return std::equal(suffix.rbegin(), suffix.rend(), value.rbegin());
}

} // namespace

LocalClient::LocalClient(std::uint32_t clientId,
                         std::vector<std::uint32_t> scopeIds,
                         std::shared_ptr<ProtocolCodec> codec)
    : clientId_(clientId),
      scopeIds_(std::move(scopeIds)),
      codec_(std::move(codec)),
      reassembler_(std::make_shared<MessageReassembler>(codec_)),
      journal_(journalDirectory()),
      priorityClient_(std::make_unique<flow::PriorityClient>(
          clientId_, [this](const priority::PriorityBid& bid) {
              if (!connected_ || !channel_) {
                  return false;
              }
              auto message = priority::makeBidMessage(
                  clientId_, bid, nowUs(),
                  seq_.fetch_add(1) + 1,
                  static_cast<std::uint32_t>(messageId_.fetch_add(1) + 1));
              if (!message.ok()) {
                  return false;
              }
              auto encoded = codec_->encodeFullMessage(message.value);
              if (!encoded.ok()) {
                  return false;
              }
              if (!channel_->send(serverHost_, serverPort_, encoded.value)) {
                  return false;
              }
              metrics_.onTx(encoded.value.size());
              return true;
          })) {
    receiver_.localClientId = clientId_;
    receiver_.scopeIds = scopeIds_;
    transformChain_.add(std::make_shared<PassthroughTransform>());
}

LocalClient::~LocalClient() {
    stopReceiveWorker();
    disconnect();
}

bool LocalClient::start(std::uint16_t localPort) {
    if (channel_) {
        return true;
    }

    channel_ = std::make_unique<UdpDataChannel>(localPort);
    channel_->setDatagramHandler([this](const std::string& host,
                                        std::uint16_t port,
                                        const Bytes& datagram) {
        enqueueDatagram(host, port, datagram);
    });

    if (!channel_->start()) {
        channel_.reset();
        return false;
    }

    if (!receiveThread_.joinable()) {
        receiveStopping_.store(false);
        receiveThread_ = std::thread([this]() { receiveLoop(); });
    }

    fragmenter_ = std::make_unique<MessageFragmenter>(codec_);
    log("client " + std::to_string(clientId_) +
        " listening on " + std::to_string(channel_->localPort()));
    return true;
}

bool LocalClient::connectToServer(const std::string& host, std::uint16_t port) {
    if (!channel_ && !start(0)) {
        return false;
    }
    serverHost_ = host;
    serverPort_ = port;
    rejectReason_.store(0);
    connected_ = true;
    lastBusinessSendUs_.store(nowUs());
    startHeartbeatWorker();
    heartbeatCv_.notify_all();

    Message registration;
    registration.header.senderId = clientId_;
    registration.header.targetId = kServerId;
    registration.header.type = static_cast<std::uint8_t>(MessageType::Heartbeat);
    registration.header.delivery = static_cast<std::uint8_t>(DeliveryMode::Unicast);
    registration.header.qos = static_cast<std::uint8_t>(QosLevel::Reliable);
    registration.header.seq = seq_.fetch_add(1) + 1;
    registration.header.messageId = messageId_.fetch_add(1) + 1;
    registration.header.timestampUs = nowUs();
    registration.businessPayload = BusinessPayloadCodec::makeSimple(Bytes{});

    auto encoded = codec_->encodeFullMessage(registration);
    if (encoded.ok()) {
        channel_->send(serverHost_, serverPort_, encoded.value);
    }

    log("client " + std::to_string(clientId_) +
        " connected to " + host + ":" + std::to_string(port));
    return true;
}

void LocalClient::disconnect() {
    connected_ = false;
    heartbeatCv_.notify_all();
    stopHeartbeatWorker();
    if (channel_) {
        channel_->stop();
        channel_.reset();
    }
}

void LocalClient::setMessageHandler(MessageHandler handler) {
    messageHandler_ = std::move(handler);
}

void LocalClient::setLogHandler(LogHandler handler) {
    logHandler_ = std::move(handler);
}

void LocalClient::setPriorityResultHandler(PriorityResultHandler handler) {
    std::lock_guard<std::mutex> lock(priorityMutex_);
    if (priorityClient_) {
        priorityClient_->setResultHandler(std::move(handler));
    }
}

void LocalClient::setRejectHandler(RejectHandler handler) {
    rejectHandler_ = std::move(handler);
}

bool LocalClient::connectionRejected() const {
    return rejectionReason() != ConnectionRejectReason::None;
}

LocalClient::ConnectionRejectReason LocalClient::rejectionReason() const {
    return static_cast<ConnectionRejectReason>(rejectReason_.load());
}

void LocalClient::setHeartbeatOptions(const HeartbeatOptions& options) {
    HeartbeatOptions normalized = options;
    normalized.intervalMs =
        std::max<std::uint32_t>(normalized.intervalMs, kMinHeartbeatIntervalMs);
    normalized.timeoutMultiplier =
        std::max<std::uint32_t>(normalized.timeoutMultiplier, 1);

    {
        std::lock_guard<std::mutex> lock(heartbeatMutex_);
        heartbeatOptions_ = std::move(normalized);
        lastBusinessSendUs_.store(nowUs());
        missedHeartbeats_.store(0);
        heartbeatTimeoutNotified_.store(false);
    }
    heartbeatCv_.notify_all();
}

LocalClient::HeartbeatOptions LocalClient::heartbeatOptions() const {
    std::lock_guard<std::mutex> lock(heartbeatMutex_);
    return heartbeatOptions_;
}

void LocalClient::setHeartbeatHandler(HeartbeatHandler handler) {
    std::lock_guard<std::mutex> lock(heartbeatMutex_);
    heartbeatHandler_ = std::move(handler);
}

bool LocalClient::heartbeatEnabled() const {
    std::lock_guard<std::mutex> lock(heartbeatMutex_);
    return heartbeatOptions_.enabled;
}

bool LocalClient::heartbeatAlive() const {
    return heartbeatEnabled() && connected_.load() &&
           missedHeartbeats_.load() < heartbeatOptions_.timeoutMultiplier &&
           lastHeartbeatReplyUs_.load() != 0;
}

std::uint64_t LocalClient::lastHeartbeatUs() const {
    return lastHeartbeatSendUs_.load();
}

std::uint64_t LocalClient::lastHeartbeatReplyUs() const {
    return lastHeartbeatReplyUs_.load();
}

std::uint64_t LocalClient::lastHeartbeatRttUs() const {
    return lastHeartbeatRttUs_.load();
}

std::uint32_t LocalClient::missedHeartbeats() const {
    return missedHeartbeats_.load();
}

void LocalClient::startHeartbeatWorker() {
    {
        std::lock_guard<std::mutex> lock(heartbeatMutex_);
        if (heartbeatThread_.joinable()) {
            return;
        }
        heartbeatStopping_ = false;
    }
    heartbeatThread_ = std::thread([this]() { heartbeatLoop(); });
}

void LocalClient::stopHeartbeatWorker() {
    {
        std::lock_guard<std::mutex> lock(heartbeatMutex_);
        heartbeatStopping_ = true;
    }
    heartbeatCv_.notify_all();
    if (heartbeatThread_.joinable()) {
        heartbeatThread_.join();
    }
}

void LocalClient::touchBusinessSend() {
    lastBusinessSendUs_.store(nowUs());
    heartbeatCv_.notify_all();
}

void LocalClient::heartbeatLoop() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(heartbeatMutex_);
            heartbeatCv_.wait(lock, [this]() {
                return heartbeatStopping_ ||
                       (heartbeatOptions_.enabled && connected_.load());
            });
            if (heartbeatStopping_) {
                return;
            }
        }

        HeartbeatOptions options;
        {
            std::lock_guard<std::mutex> lock(heartbeatMutex_);
            options = heartbeatOptions_;
        }

        const std::uint64_t currentUs = nowUs();
        std::uint64_t anchorUs =
            std::max(lastBusinessSendUs_.load(), lastHeartbeatSendUs_.load());
        if (anchorUs == 0) {
            anchorUs = currentUs;
            lastBusinessSendUs_.store(currentUs);
        }
        const std::uint64_t dueUs =
            anchorUs + static_cast<std::uint64_t>(options.intervalMs) * 1000ull;

        if (currentUs < dueUs) {
            std::unique_lock<std::mutex> lock(heartbeatMutex_);
            heartbeatCv_.wait_until(
                lock,
                std::chrono::steady_clock::time_point(
                    std::chrono::microseconds(static_cast<std::int64_t>(dueUs))),
                [this, dueUs]() {
                    return heartbeatStopping_ || !heartbeatOptions_.enabled ||
                           !connected_.load() || lastBusinessSendUs_.load() >= dueUs;
                });
            continue;
        }

        sendHeartbeatNow();
    }
}

bool LocalClient::sendHeartbeatNow() {
    if (!connected_.load() || !channel_ || connectionRejected()) {
        return false;
    }

    HeartbeatOptions options;
    HeartbeatHandler handler;
    {
        std::lock_guard<std::mutex> lock(heartbeatMutex_);
        options = heartbeatOptions_;
        handler = heartbeatHandler_;
    }

    Message message;
    message.header.senderId = clientId_;
    message.header.targetId = kServerId;
    message.header.type = static_cast<std::uint8_t>(MessageType::Heartbeat);
    message.header.delivery = static_cast<std::uint8_t>(DeliveryMode::Unicast);
    message.header.qos = static_cast<std::uint8_t>(QosLevel::BestEffort);
    message.header.flags |= FlagControl;
    message.header.seq = seq_.fetch_add(1) + 1;
    message.header.messageId = 0;
    message.header.timestampUs = nowUs();
    message.businessPayload =
        BusinessPayloadCodec::makeSimple(options.payload, PayloadEncoding::Raw);

    auto encoded = codec_->encodeFullMessage(message);
    if (!encoded.ok() ||
        !channel_->send(serverHost_, serverPort_, encoded.value)) {
        return false;
    }
    metrics_.onTx(encoded.value.size());

    const std::uint64_t sentUs = nowUs();
    const std::uint64_t previousSendUs = lastHeartbeatSendUs_.exchange(sentUs);
    if (previousSendUs != 0 && lastHeartbeatReplyUs_.load() < previousSendUs) {
        const auto missed =
            missedHeartbeats_.fetch_add(1) + 1;
        if (missed >= options.timeoutMultiplier &&
            !heartbeatTimeoutNotified_.exchange(true)) {
            log("heartbeat timeout for client " + std::to_string(clientId_));
            if (handler) {
                handler(HeartbeatStatus::Timeout, Bytes{}, 0, missed);
            }
        }
    }
    return true;
}

void LocalClient::handleHeartbeatReply(const Bytes& payload,
                                       std::uint64_t receiveUs) {
    HeartbeatOptions options;
    HeartbeatHandler handler;
    {
        std::lock_guard<std::mutex> lock(heartbeatMutex_);
        options = heartbeatOptions_;
        handler = heartbeatHandler_;
    }

    if (payload.size() < options.replySuffix.size() ||
        !endsWith(payload, options.replySuffix)) {
        metrics_.onDrop("invalid_heartbeat_reply");
        return;
    }

    Bytes userPayload(payload.begin(),
                      payload.end() - static_cast<std::ptrdiff_t>(
                                          options.replySuffix.size()));
    const auto sentUs = lastHeartbeatSendUs_.load();
    const auto rttUs = sentUs == 0 || receiveUs < sentUs ? 0 : receiveUs - sentUs;
    lastHeartbeatReplyUs_.store(receiveUs);
    lastHeartbeatRttUs_.store(rttUs);
    missedHeartbeats_.store(0);
    heartbeatTimeoutNotified_.store(false);

    if (handler) {
        handler(HeartbeatStatus::Reply, userPayload, rttUs, 0);
    }
}

bool LocalClient::sendGroupControl(MessageType type, std::uint32_t groupId) {
    if (!connected_ || !channel_) {
        return false;
    }

    Message message;
    message.header.senderId = clientId_;
    message.header.targetId = kServerId;
    message.header.groupId = groupId;
    message.header.type = static_cast<std::uint8_t>(type);
    message.header.delivery = static_cast<std::uint8_t>(DeliveryMode::Unicast);
    message.header.qos = static_cast<std::uint8_t>(QosLevel::Reliable);
    message.header.seq = seq_.fetch_add(1) + 1;
    message.header.messageId = messageId_.fetch_add(1) + 1;
    message.header.timestampUs = nowUs();
    message.businessPayload = BusinessPayloadCodec::makeSimple(Bytes{});
    return sendPreparedMessage(message);
}

bool LocalClient::joinGroup(std::uint32_t groupId) {
    return sendGroupControl(MessageType::JoinGroup, groupId);
}

bool LocalClient::leaveGroup(std::uint32_t groupId) {
    return sendGroupControl(MessageType::LeaveGroup, groupId);
}

std::uint32_t LocalClient::clientIdFromGuid(const identity::ClientGuid& guid) {
    return identity::deriveProtocolClientId(guid);
}

AckNackSnapshot LocalClient::ackNackSnapshot() const {
    std::lock_guard<std::mutex> lock(ackNackMutex_);
    return ackNackEngine_.snapshot();
}

void LocalClient::registerPendingMessage(const Bytes& wireMessage,
                                         std::uint32_t messageId,
                                         QosLevel qos) {
    if (messageId == 0 || qos == QosLevel::BestEffort) {
        return;
    }
    std::lock_guard<std::mutex> lock(ackNackMutex_);
    ackNackEngine_.onMessageSent(messageId, wireMessage, nowUs());
}

bool LocalClient::acceptReceivedMessage(std::uint32_t sourceId,
                                        MessageId messageId, QosLevel qos,
                                        std::uint64_t receiveUs) {
    if (messageId == 0 || qos == QosLevel::BestEffort) {
        return true;
    }
    std::lock_guard<std::mutex> lock(ackNackMutex_);
    return ackNackEngine_.onMessageReceived(sourceId, messageId, receiveUs) !=
           AckNackStatus::Duplicate;
}

void LocalClient::sendAckNack(MessageType type, MessageId messageId,
                              const std::string& host, std::uint16_t port) {
    if (!channel_) {
        return;
    }

    Message control;
    control.header.senderId = clientId_;
    control.header.targetId = kServerId;
    control.header.type = static_cast<std::uint8_t>(type);
    control.header.delivery = static_cast<std::uint8_t>(DeliveryMode::Unicast);
    control.header.qos = static_cast<std::uint8_t>(QosLevel::Reliable);
    control.header.seq = seq_.fetch_add(1) + 1;
    control.header.messageId = messageId;
    control.header.timestampUs = nowUs();
    control.businessPayload = BusinessPayloadCodec::makeSimple(Bytes{});

    auto encoded = codec_->encodeFullMessage(control);
    if (!encoded.ok()) {
        return;
    }
    channel_->send(host, port, encoded.value);
    metrics_.onTx(encoded.value.size());
}

std::size_t LocalClient::retransmitDue(std::uint64_t nowUsValue) {
    if (!connected_ || !channel_) {
        return 0;
    }

    std::vector<MessageId> due;
    AckNackSnapshot snapshot;
    {
        std::lock_guard<std::mutex> lock(ackNackMutex_);
        due = ackNackEngine_.dueRetransmissions(nowUsValue);
        snapshot = ackNackEngine_.snapshot();
    }
    for (MessageId messageId : due) {
        for (const auto& pending : snapshot.pending) {
            if (pending.messageId == messageId &&
                channel_->send(serverHost_, serverPort_, pending.wireBytes)) {
                metrics_.onTx(pending.wireBytes.size());
                break;
            }
        }
    }
    return due.size();
}

void LocalClient::addDataTransform(
    std::shared_ptr<const IDataTransform> transform) {
    transformChain_.add(std::move(transform));
}

void LocalClient::setCloudTransport(std::shared_ptr<ICloudTransport> transport) {
    cloudTransport_ = std::move(transport);
}

ICloudTransport* LocalClient::cloudTransport() const {
    return cloudTransport_.get();
}

VoidResult LocalClient::publishCloud(const CloudEnvelope& envelope) {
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

Result<CloudEnvelope> LocalClient::decodeCloudPayload(const Bytes& wire) const {
    auto transformed = transformChain_.decode(wire);
    if (!transformed.ok()) {
        return {errorForTransform(transformed.status), {}};
    }
    auto decoded = decodeCloudEnvelope(transformed.value);
    return {decoded.error, decoded.value};
}

bool LocalClient::send(const Bytes& payload,
                       DeliveryMode delivery,
                       std::uint32_t targetId,
                       std::uint32_t groupId,
                       std::uint32_t destinationId,
                       QosLevel qos,
                       std::uint8_t priority) {
    return sendPayload(
        BusinessPayloadCodec::makeSimple(payload, PayloadEncoding::Raw),
        delivery, targetId, groupId, destinationId, qos, priority);
}

bool LocalClient::sendPayload(const BusinessPayload& payload,
                              DeliveryMode delivery,
                              std::uint32_t targetId,
                              std::uint32_t groupId,
                              std::uint32_t destinationId,
                              QosLevel qos,
                              std::uint8_t priority) {
    if (!connected_ || !channel_) {
        return false;
    }

    Message message;
    message.header.senderId = clientId_;
    message.header.type = static_cast<std::uint8_t>(MessageType::Data);
    message.header.delivery = static_cast<std::uint8_t>(delivery);
    message.header.qos = static_cast<std::uint8_t>(qos);
    message.header.priority = priority;
    message.header.seq = seq_.fetch_add(1) + 1;
    message.header.timestampUs = nowUs();
    message.header.messageId = messageId_.fetch_add(1) + 1;
    message.header.targetId = delivery == DeliveryMode::Unicast ? targetId : 0;
    message.header.groupId = delivery == DeliveryMode::Multicast ? groupId : 0;
    if (delivery == DeliveryMode::Broadcast) {
        message.header.groupId = kGroupAll;
    }
    message.destination.destinationId = destinationId;
    message.businessPayload = payload;

    const bool sent = sendPreparedMessage(message);
    if (sent) {
        touchBusinessSend();
    }
    return sent;
}

bool LocalClient::sendPreparedMessage(Message& message) {
    if (connectionRejected()) {
        return false;
    }
    auto encoded = codec_->encodeFullMessage(message);
    if (!encoded.ok()) {
        return false;
    }

    const auto qos = static_cast<QosLevel>(message.header.qos);
    if (encoded.value.size() <= 1200) {
        registerPendingMessage(encoded.value, message.header.messageId, qos);
        if (!channel_->send(serverHost_, serverPort_, encoded.value)) {
            return false;
        }
        metrics_.onTx(encoded.value.size());
        return true;
    }

    auto fragments = fragmenter_->fragment(message, 1200);
    if (!fragments.ok()) {
        return false;
    }

    for (const auto& fragment : fragments.value) {
        auto header = codec_->encodeHeader(fragment.header);
        if (!header.ok()) {
            return false;
        }
        Bytes packet = header.value;
        packet.insert(packet.end(), fragment.wirePayload.begin(), fragment.wirePayload.end());
        registerPendingMessage(packet, message.header.messageId, qos);
        if (!channel_->send(serverHost_, serverPort_, packet)) {
            return false;
        }
        metrics_.onTx(packet.size());
    }
    return true;
}

bool LocalClient::requestPriority(std::uint8_t desiredLevel,
                                  std::uint32_t dataSizeHint) {
    std::lock_guard<std::mutex> lock(priorityMutex_);
    if (!connected_ || !priorityClient_) {
        return false;
    }
    return priorityClient_->requestPriority(desiredLevel, dataSizeHint, nowUs());
}

bool LocalClient::hasPriorityGrant() const {
    std::lock_guard<std::mutex> lock(priorityMutex_);
    return priorityClient_ && priorityClient_->hasGrant(nowUs());
}

bool LocalClient::sendWithPriority(const Bytes& payload,
                                   DeliveryMode delivery,
                                   std::uint32_t targetId,
                                   std::uint32_t groupId,
                                   std::uint32_t destinationId,
                                   QosLevel qos) {
    return sendWithPriority(
        BusinessPayloadCodec::makeSimple(payload, PayloadEncoding::Raw),
        delivery, targetId, groupId, destinationId, qos);
}

bool LocalClient::sendWithPriority(const BusinessPayload& payload,
                                   DeliveryMode delivery,
                                   std::uint32_t targetId,
                                   std::uint32_t groupId,
                                   std::uint32_t destinationId,
                                   QosLevel qos) {
    priority::PriorityResult grant;
    {
        std::lock_guard<std::mutex> lock(priorityMutex_);
        if (!connected_ || !channel_ || !priorityClient_) {
            return false;
        }
        grant = priorityClient_->takeGrant(nowUs());
    }
    if (static_cast<priority::ResultCode>(grant.resultCode) !=
            priority::ResultCode::Grant ||
        grant.tokenId == 0) {
        return false;
    }

    Message message;
    message.header.senderId = clientId_;
    message.header.type = static_cast<std::uint8_t>(MessageType::Data);
    message.header.delivery = static_cast<std::uint8_t>(delivery);
    message.header.qos = static_cast<std::uint8_t>(qos);
    message.header.priority = grant.grantedLevel;
    message.header.flags |= FlagPriorityGrant;
    message.header.seq = seq_.fetch_add(1) + 1;
    message.header.timestampUs = nowUs();
    message.header.messageId = messageId_.fetch_add(1) + 1;
    message.header.targetId = delivery == DeliveryMode::Unicast ? targetId : 0;
    message.header.groupId = delivery == DeliveryMode::Multicast ? groupId : 0;
    if (delivery == DeliveryMode::Broadcast) {
        message.header.groupId = kGroupAll;
    }
    message.destination.destinationId = destinationId;

    message.businessPayload = payload;
    PayloadSection tokenSection;
    tokenSection.header.tag = static_cast<std::uint16_t>(PayloadSectionTag::Meta);
    tokenSection.header.flags = SectionCritical | SectionInline;
    tokenSection.value = priority::makeTokenSection(grant.tokenId);
    tokenSection.header.length = static_cast<std::uint32_t>(tokenSection.value.size());
    message.businessPayload.sections.insert(message.businessPayload.sections.begin(),
                                            tokenSection);

    const bool sent = sendPreparedMessage(message);
    if (sent) {
        touchBusinessSend();
    }
    return sent;
}

std::uint32_t LocalClient::clientId() const {
    return clientId_;
}

std::uint16_t LocalClient::localPort() const {
    return channel_ ? channel_->localPort() : 0;
}

MetricsCollector& LocalClient::metrics() {
    return metrics_;
}

void LocalClient::log(const std::string& line) const {
    if (logHandler_) {
        logHandler_(line);
    }
}

void LocalClient::enqueueDatagram(const std::string& host,
                                  std::uint16_t port,
                                  const Bytes& datagram) {
    if (receiveStopping_.load()) {
        return;
    }
    std::lock_guard<std::mutex> lock(receiveQueueMutex_);
    if (receiveQueue_.size() >= 4096) {
        metrics_.onDrop("receive_queue_overflow");
        return;
    }
    receiveQueue_.push_back(DatagramTask{host, port, datagram});
    receiveQueueCv_.notify_one();
}

void LocalClient::receiveLoop() {
    while (true) {
        DatagramTask task;
        {
            std::unique_lock<std::mutex> lock(receiveQueueMutex_);
            receiveQueueCv_.wait(lock, [this]() {
                return receiveStopping_.load() || !receiveQueue_.empty();
            });
            if (receiveStopping_.load() && receiveQueue_.empty()) {
                return;
            }
            task = std::move(receiveQueue_.front());
            receiveQueue_.pop_front();
        }
        processDatagram(task.host, task.port, task.payload);
    }
}

void LocalClient::stopReceiveWorker() {
    receiveStopping_.store(true);
    receiveQueueCv_.notify_all();
    if (receiveThread_.joinable()) {
        receiveThread_.join();
    }
}

void LocalClient::processDatagram(const std::string& host,
                                  std::uint16_t port,
                                  const Bytes& datagram) {
    metrics_.onRx(datagram.size());
    if (datagram.size() < sizeof(MessageHeader)) {
        metrics_.onDrop("short_datagram");
        return;
    }

    Message message;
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

    const std::uint64_t receiveUs = nowUs();
    if (message.header.type ==
            static_cast<std::uint8_t>(MessageType::Heartbeat) &&
        message.header.senderId == kServerId &&
        message.header.targetId == clientId_) {
        handleHeartbeatReply(firstPayloadSection(message.businessPayload),
                             receiveUs);
        return;
    }
    if (message.header.type == static_cast<std::uint8_t>(MessageType::Error)) {
        ConnectionRejectReason reason = ConnectionRejectReason::None;
        if (!message.businessPayload.sections.empty()) {
            const auto& value = message.businessPayload.sections.front().value;
            const std::string text(
                reinterpret_cast<const char*>(value.data()), value.size());
            if (text == kRejectReasonClientLimit) {
                reason = ConnectionRejectReason::ClientLimitReached;
            }
        }
        if (reason != ConnectionRejectReason::None) {
            rejectReason_.store(static_cast<std::uint8_t>(reason));
            connected_ = false;
            metrics_.onDrop("connection_rejected");
            log("connection rejected: client limit reached");
            if (rejectHandler_) {
                rejectHandler_(reason);
            }
        }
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

    if (!filter_.accepts(message.destination, receiver_)) {
        metrics_.onDrop("destination_filtered");
        return;
    }

    if (message.header.type == static_cast<std::uint8_t>(MessageType::PriorityResult)) {
        auto result = priority::resultFromMessage(message);
        if (!result.ok()) {
            metrics_.onDrop(errorName(result.error));
            return;
        }
        {
            std::lock_guard<std::mutex> lock(priorityMutex_);
            if (priorityClient_) {
                priorityClient_->onResult(result.value, receiveUs);
            }
        }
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
        sendAckNack(MessageType::Ack, message.header.messageId, host, port);
    }

    if (messageHandler_) {
        messageHandler_(message);
    }
}

} // namespace sc
