#pragma once

#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

#include "SharePanel/Core/Types.h"

namespace sc {

using MessageId = std::uint32_t;

struct AckRecord {
    MessageId messageId = 0;
    std::uint64_t firstAckUs = 0;
    std::uint64_t lastAckUs = 0;
    std::uint32_t count = 0;
};

struct NackRecord {
    MessageId messageId = 0;
    std::uint64_t firstNackUs = 0;
    std::uint64_t lastNackUs = 0;
    std::uint32_t count = 0;
};

struct PendingMessage {
    MessageId messageId = 0;
    Bytes wireBytes;
    std::uint64_t sentAtUs = 0;
    std::uint64_t lastRetryUs = 0;
    std::uint64_t expiresAtUs = 0;
    std::uint32_t retryCount = 0;
    bool forceRetry = false;
};

struct AckNackConfig {
    std::uint64_t retryTimeoutUs = 50000;
    std::uint32_t maxRetries = 3;
    std::uint64_t nackWindowUs = 20000;
    std::uint64_t ackTimeoutUs = 500000;
};

enum class AckNackStatus {
    Ok,
    AlreadyPending,
    NotFound,
    Duplicate,
    Suppressed,
    RetriesExhausted,
    Expired
};

struct AckNackSnapshot {
    std::vector<PendingMessage> pending;
    std::vector<AckRecord> acks;
    std::vector<NackRecord> nacks;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> received;
};

class IAckNackEngine {
public:
    virtual ~IAckNackEngine() = default;

    virtual AckNackStatus onMessageSent(MessageId messageId, const Bytes& wireBytes,
                                        std::uint64_t nowUs) = 0;
    virtual AckNackStatus onAck(MessageId messageId, std::uint64_t nowUs) = 0;
    virtual AckNackStatus onNack(MessageId messageId, std::uint64_t nowUs) = 0;
    virtual std::vector<MessageId> dueRetransmissions(std::uint64_t nowUs) = 0;
    virtual AckNackStatus onMessageReceived(MessageId messageId,
                                            std::uint64_t nowUs) = 0;
    virtual AckNackStatus onMessageReceived(std::uint32_t sourceId,
                                            MessageId messageId,
                                            std::uint64_t nowUs) = 0;
    virtual void cleanup(std::uint64_t nowUs) = 0;
    virtual AckNackSnapshot snapshot() const = 0;
};

class AckNackEngine final : public IAckNackEngine {
public:
    explicit AckNackEngine(AckNackConfig config = {});

    AckNackStatus onMessageSent(MessageId messageId, const Bytes& wireBytes,
                                std::uint64_t nowUs) override;
    AckNackStatus onAck(MessageId messageId, std::uint64_t nowUs) override;
    AckNackStatus onNack(MessageId messageId, std::uint64_t nowUs) override;
    std::vector<MessageId> dueRetransmissions(std::uint64_t nowUs) override;
    AckNackStatus onMessageReceived(MessageId messageId,
                                    std::uint64_t nowUs) override;
    AckNackStatus onMessageReceived(std::uint32_t sourceId,
                                    MessageId messageId,
                                    std::uint64_t nowUs) override;
    void cleanup(std::uint64_t nowUs) override;
    AckNackSnapshot snapshot() const override;

    const AckNackConfig& config() const { return config_; }

private:
    AckNackConfig config_;
    std::unordered_map<MessageId, PendingMessage> pending_;
    std::unordered_map<MessageId, AckRecord> acks_;
    std::unordered_map<MessageId, NackRecord> nacks_;
    std::unordered_map<std::uint64_t, std::uint64_t> received_;
};

} // namespace sc
