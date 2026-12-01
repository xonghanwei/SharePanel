#include "SharePanel/Core/AckNack.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace sc {
namespace {

std::uint64_t saturatingAdd(std::uint64_t a, std::uint64_t b) {
    const auto maxValue = std::numeric_limits<std::uint64_t>::max();
    return (a > maxValue - b) ? maxValue : (a + b);
}

bool windowExpired(std::uint64_t nowUs, std::uint64_t lastUs,
                   std::uint64_t windowUs) {
    return nowUs >= lastUs && (nowUs - lastUs) >= windowUs;
}

std::uint64_t receivedKey(std::uint32_t sourceId, MessageId messageId) {
    return (static_cast<std::uint64_t>(sourceId) << 32) |
           static_cast<std::uint64_t>(messageId);
}

} // namespace

AckNackEngine::AckNackEngine(AckNackConfig config) : config_(config) {}

AckNackStatus AckNackEngine::onMessageSent(MessageId messageId,
                                           const Bytes& wireBytes,
                                           std::uint64_t nowUs) {
    if (pending_.find(messageId) != pending_.end()) {
        return AckNackStatus::AlreadyPending;
    }

    acks_.erase(messageId);
    nacks_.erase(messageId);

    PendingMessage entry;
    entry.messageId = messageId;
    entry.wireBytes = wireBytes;
    entry.sentAtUs = nowUs;
    entry.lastRetryUs = nowUs;
    entry.expiresAtUs = saturatingAdd(nowUs, config_.ackTimeoutUs);
    entry.retryCount = 0;
    entry.forceRetry = false;
    pending_.emplace(messageId, std::move(entry));
    return AckNackStatus::Ok;
}

AckNackStatus AckNackEngine::onAck(MessageId messageId, std::uint64_t nowUs) {
    auto ackIt = acks_.find(messageId);
    if (ackIt != acks_.end()) {
        ++ackIt->second.count;
        ackIt->second.lastAckUs = nowUs;
        return AckNackStatus::Duplicate;
    }

    auto pendingIt = pending_.find(messageId);
    if (pendingIt == pending_.end()) {
        return AckNackStatus::NotFound;
    }

    AckRecord record;
    record.messageId = messageId;
    record.firstAckUs = nowUs;
    record.lastAckUs = nowUs;
    record.count = 1;
    acks_.emplace(messageId, record);
    pending_.erase(pendingIt);
    return AckNackStatus::Ok;
}

AckNackStatus AckNackEngine::onNack(MessageId messageId, std::uint64_t nowUs) {
    auto nackIt = nacks_.find(messageId);
    if (nackIt != nacks_.end() &&
        (nowUs < nackIt->second.lastNackUs ||
         nowUs - nackIt->second.lastNackUs < config_.nackWindowUs)) {
        ++nackIt->second.count;
        return AckNackStatus::Suppressed;
    }

    auto pendingIt = pending_.find(messageId);
    if (pendingIt == pending_.end()) {
        return AckNackStatus::NotFound;
    }
    if (pendingIt->second.retryCount >= config_.maxRetries) {
        pending_.erase(pendingIt);
        return AckNackStatus::RetriesExhausted;
    }

    if (nackIt != nacks_.end()) {
        nackIt->second.lastNackUs = nowUs;
        ++nackIt->second.count;
    } else {
        NackRecord record;
        record.messageId = messageId;
        record.firstNackUs = nowUs;
        record.lastNackUs = nowUs;
        record.count = 1;
        nacks_.emplace(messageId, record);
    }
    pendingIt->second.forceRetry = true;
    return AckNackStatus::Ok;
}

std::vector<MessageId> AckNackEngine::dueRetransmissions(std::uint64_t nowUs) {
    std::vector<MessageId> due;
    for (auto it = pending_.begin(); it != pending_.end();) {
        PendingMessage& entry = it->second;

        if (nowUs >= entry.expiresAtUs) {
            it = pending_.erase(it);
            continue;
        }

        const bool timerDue =
            nowUs >= entry.lastRetryUs &&
            (nowUs - entry.lastRetryUs) >= config_.retryTimeoutUs;
        if (!entry.forceRetry && !timerDue) {
            ++it;
            continue;
        }

        if (entry.retryCount >= config_.maxRetries) {
            it = pending_.erase(it);
            continue;
        }

        ++entry.retryCount;
        entry.lastRetryUs = nowUs;
        entry.forceRetry = false;
        due.push_back(entry.messageId);
        ++it;
    }
    std::sort(due.begin(), due.end());
    return due;
}

AckNackStatus AckNackEngine::onMessageReceived(MessageId messageId,
                                               std::uint64_t nowUs) {
    return onMessageReceived(0, messageId, nowUs);
}

AckNackStatus AckNackEngine::onMessageReceived(std::uint32_t sourceId,
                                               MessageId messageId,
                                               std::uint64_t nowUs) {
    const auto key = receivedKey(sourceId, messageId);
    auto it = received_.find(key);
    if (it != received_.end()) {
        if (nowUs >= it->second &&
            (nowUs - it->second) < config_.ackTimeoutUs) {
            return AckNackStatus::Duplicate;
        }
        it->second = nowUs;
        return AckNackStatus::Ok;
    }
    received_.emplace(key, nowUs);
    return AckNackStatus::Ok;
}

void AckNackEngine::cleanup(std::uint64_t nowUs) {
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (nowUs >= it->second.expiresAtUs) {
            it = pending_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = acks_.begin(); it != acks_.end();) {
        if (windowExpired(nowUs, it->second.lastAckUs, config_.ackTimeoutUs)) {
            it = acks_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = nacks_.begin(); it != nacks_.end();) {
        if (windowExpired(nowUs, it->second.lastNackUs, config_.ackTimeoutUs)) {
            it = nacks_.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = received_.begin(); it != received_.end();) {
        if (windowExpired(nowUs, it->second, config_.ackTimeoutUs)) {
            it = received_.erase(it);
        } else {
            ++it;
        }
    }
}

AckNackSnapshot AckNackEngine::snapshot() const {
    AckNackSnapshot result;
    result.pending.reserve(pending_.size());
    for (const auto& item : pending_) {
        result.pending.push_back(item.second);
    }
    result.acks.reserve(acks_.size());
    for (const auto& item : acks_) {
        result.acks.push_back(item.second);
    }
    result.nacks.reserve(nacks_.size());
    for (const auto& item : nacks_) {
        result.nacks.push_back(item.second);
    }
    result.received.reserve(received_.size());
    for (const auto& item : received_) {
        result.received.push_back(item);
    }
    return result;
}

} // namespace sc
