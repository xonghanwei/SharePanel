#include "SharePanel/Flow/PriorityArbiter.h"

#include <algorithm>

namespace sc::flow {
namespace {

std::uint64_t clamp(std::uint64_t value, std::uint64_t maxValue) {
    return value > maxValue ? maxValue : value;
}

} // namespace

PriorityArbiter::PriorityArbiter(PriorityArbiterConfig config)
    : config_(config) {}

void PriorityArbiter::setConfig(const PriorityArbiterConfig& config) {
    config_ = config;
}

void PriorityArbiter::registerViolation(ClientState& state) {
    ++state.violations;
    if (state.violations >= config_.banAfterViolations) {
        state.banned = true;
    }
}

ArbiterStatus PriorityArbiter::observeClient(std::uint32_t clientId,
                                             std::uint64_t) {
    if (clientId == 0) {
        return ArbiterStatus::InvalidMessage;
    }
    if (clients_.find(clientId) == clients_.end()) {
        clients_.emplace(clientId, ClientState{});
    }
    return ArbiterStatus::Ok;
}

ArbiterStatus PriorityArbiter::unregisterClient(std::uint32_t clientId,
                                                std::uint64_t) {
    auto it = clients_.find(clientId);
    if (it == clients_.end()) {
        return ArbiterStatus::ClientNotRegistered;
    }
    clients_.erase(it);

    pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                  [clientId](const PendingBid& item) {
                                      return item.bid.clientId == clientId;
                                  }),
                   pending_.end());

    for (auto tokenIt = tokens_.begin(); tokenIt != tokens_.end();) {
        if (tokenIt->second.clientId == clientId) {
            tokenIt = tokens_.erase(tokenIt);
        } else {
            ++tokenIt;
        }
    }
    return ArbiterStatus::Ok;
}

ArbiterStatus PriorityArbiter::submit(const priority::PriorityBid& bid,
                                      std::uint64_t nowUs) {
    if (!priority::validateBidShape(bid)) {
        return ArbiterStatus::InvalidMessage;
    }

    auto it = clients_.find(bid.clientId);
    if (it == clients_.end()) {
        return ArbiterStatus::ClientNotRegistered;
    }

    ClientState& state = it->second;
    if (state.banned) {
        return ArbiterStatus::Banned;
    }
    if (state.hasBid && bid.bidSeq <= state.lastBidSeq) {
        registerViolation(state);
        return ArbiterStatus::DuplicateSequence;
    }
    if (state.hasBid &&
        nowUs < state.lastBidUs + config_.minBidIntervalUs) {
        registerViolation(state);
        return ArbiterStatus::IntervalViolation;
    }
    if (bid.waitHintUs > config_.maxWaitHintUs ||
        bid.dataSizeHint > config_.maxDataBytesPerGrant) {
        registerViolation(state);
        return ArbiterStatus::QuotaExceeded;
    }

    state.hasBid = true;
    state.lastBidUs = nowUs;
    state.lastBidSeq = bid.bidSeq;

    if (pending_.empty()) {
        windowStartUs_ = nowUs;
    }
    pending_.push_back(PendingBid{bid, nowUs});
    return ArbiterStatus::Ok;
}

bool PriorityArbiter::shouldDecide(std::uint64_t nowUs) const {
    if (pending_.empty()) {
        return false;
    }
    if (pending_.size() >= config_.maxBidsPerWindow) {
        return true;
    }
    return nowUs >= windowStartUs_ &&
           nowUs - windowStartUs_ >= config_.decideWindowUs;
}

std::vector<ArbitrationOutcome> PriorityArbiter::decide(std::uint64_t nowUs) {
    std::vector<ArbitrationOutcome> outcomes;
    if (!shouldDecide(nowUs)) {
        return outcomes;
    }

    std::uint64_t servedMax = 0;
    for (const auto& [clientId, state] : clients_) {
        (void)clientId;
        servedMax = std::max(servedMax, state.servedMessages);
    }

    std::vector<RankedBid> ranked;
    ranked.reserve(pending_.size());
    for (std::size_t i = 0; i < pending_.size(); ++i) {
        const auto& bid = pending_[i].bid;
        const std::uint64_t level =
            std::min<std::uint64_t>(bid.desiredLevel,
                                    static_cast<std::uint64_t>(priority::PriorityLevel::Critical));
        const std::uint64_t levelWeight = (level + 1) * 4;
        const std::uint64_t waitFactor =
            config_.waitFactorDivisorUs == 0
                ? 0
                : clamp(bid.waitHintUs / config_.waitFactorDivisorUs,
                        config_.maxWaitFactor);
        const auto clientIt = clients_.find(bid.clientId);
        const std::uint64_t served =
            clientIt == clients_.end() ? 0 : clientIt->second.servedMessages;
        const std::uint64_t fairness =
            servedMax > served ? clamp(servedMax - served, config_.fairnessCap) : 0;
        const std::uint64_t penalty =
            config_.maxDataBytesPerGrant == 0
                ? 0
                : clamp(static_cast<std::uint64_t>(bid.dataSizeHint) * 4 /
                            config_.maxDataBytesPerGrant,
                        4);
        const std::uint64_t base = levelWeight + waitFactor + fairness;

        RankedBid item;
        item.index = i;
        item.score = base > penalty ? base - penalty : 0;
        item.waitUs = bid.waitHintUs;
        item.served = served;
        ranked.push_back(item);
    }

    std::stable_sort(ranked.begin(), ranked.end(),
                     [](const RankedBid& lhs, const RankedBid& rhs) {
                         if (lhs.score != rhs.score) {
                             return lhs.score > rhs.score;
                         }
                         if (lhs.waitUs != rhs.waitUs) {
                             return lhs.waitUs > rhs.waitUs;
                         }
                         if (lhs.served != rhs.served) {
                             return lhs.served < rhs.served;
                         }
                         return lhs.index < rhs.index;
                     });

    const std::size_t grantCount =
        std::min(config_.maxGrantsPerWindow, ranked.size());
    std::vector<bool> granted(pending_.size(), false);

    for (std::size_t i = 0; i < grantCount; ++i) {
        PendingBid& pending = pending_[ranked[i].index];
        granted[ranked[i].index] = true;

        std::uint8_t level = pending.bid.desiredLevel;
        if (pending.bid.waitHintUs > config_.grantWindowUs * 3 &&
            ranked[i].served < servedMax &&
            level < static_cast<std::uint8_t>(priority::PriorityLevel::Critical)) {
            ++level;
        }

        priority::PriorityResult result;
        result.clientId = pending.bid.clientId;
        result.bidSeq = pending.bid.bidSeq;
        result.resultCode = static_cast<std::uint8_t>(priority::ResultCode::Grant);
        result.grantedLevel = level;
        result.reasonCode = static_cast<std::uint8_t>(priority::ReasonCode::None);
        result.tokenId = ++tokenSequence_;
        result.windowStartUs = nowUs;
        result.windowEndUs = nowUs + config_.grantWindowUs;
        result.nextBidUs = nowUs + config_.minBidIntervalUs;

        tokens_.emplace(result.tokenId,
                        TokenRecord{pending.bid.clientId,
                                    level,
                                    pending.bid.dataSizeHint,
                                    result.windowEndUs});

        auto clientIt = clients_.find(pending.bid.clientId);
        if (clientIt != clients_.end()) {
            ++clientIt->second.servedMessages;
        }
        ++grantedMessages_;
        outcomes.push_back(ArbitrationOutcome{pending.bid, result});
    }

    for (std::size_t i = 0; i < pending_.size(); ++i) {
        if (granted[i]) {
            continue;
        }
        priority::PriorityResult result;
        result.clientId = pending_[i].bid.clientId;
        result.bidSeq = pending_[i].bid.bidSeq;
        result.resultCode = static_cast<std::uint8_t>(priority::ResultCode::Defer);
        result.grantedLevel = pending_[i].bid.desiredLevel;
        result.reasonCode = static_cast<std::uint8_t>(priority::ReasonCode::NoCapacity);
        result.nextBidUs = nowUs + config_.grantWindowUs + config_.minBidIntervalUs;
        ++deferredMessages_;
        outcomes.push_back(ArbitrationOutcome{pending_[i].bid, result});
    }

    pending_.clear();
    windowStartUs_ = nowUs;
    return outcomes;
}

std::vector<ArbitrationOutcome> PriorityArbiter::submitAndDecide(
    const priority::PriorityBid& bid,
    std::uint64_t nowUs) {
    ArbiterStatus status = submit(bid, nowUs);
    if (status != ArbiterStatus::Ok) {
        ++deniedMessages_;
        return {};
    }
    return decide(nowUs);
}

priority::PriorityResult PriorityArbiter::makeRejectResult(
    const priority::PriorityBid& bid,
    priority::ReasonCode reason,
    std::uint64_t nowUs) const {
    priority::PriorityResult result;
    result.clientId = bid.clientId;
    result.bidSeq = bid.bidSeq;
    result.resultCode = static_cast<std::uint8_t>(priority::ResultCode::Deny);
    result.grantedLevel = bid.desiredLevel;
    result.reasonCode = static_cast<std::uint8_t>(reason);
    result.nextBidUs = nowUs + config_.minBidIntervalUs;
    return result;
}

bool PriorityArbiter::validateToken(std::uint64_t tokenId,
                                    std::uint32_t clientId,
                                    std::uint64_t nowUs,
                                    std::uint32_t bytes) const {
    auto it = tokens_.find(tokenId);
    if (it == tokens_.end()) {
        return false;
    }
    const TokenRecord& token = it->second;
    if (token.clientId != clientId || nowUs > token.expiresUs) {
        return false;
    }
    return token.maxBytes == 0 || bytes <= token.maxBytes;
}

bool PriorityArbiter::consumeToken(std::uint64_t tokenId) {
    auto it = tokens_.find(tokenId);
    if (it == tokens_.end()) {
        return false;
    }
    tokens_.erase(it);
    return true;
}

PriorityArbiterSnapshot PriorityArbiter::snapshot() const {
    PriorityArbiterSnapshot result;
    result.pendingBids = pending_.size();
    result.activeClients = clients_.size();
    result.activeTokens = tokens_.size();
    result.grantedMessages = grantedMessages_;
    result.deferredMessages = deferredMessages_;
    result.deniedMessages = deniedMessages_;
    return result;
}

} // namespace sc::flow
