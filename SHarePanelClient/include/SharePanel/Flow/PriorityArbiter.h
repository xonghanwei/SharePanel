#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

#include "SharePanel/Flow/PriorityProtocol.h"

namespace sc::flow {

struct PriorityArbiterConfig {
    std::uint64_t decideWindowUs = 0;
    std::size_t maxBidsPerWindow = 32;
    std::uint64_t minBidIntervalUs = 10000;
    std::uint64_t grantWindowUs = 10000;
    std::size_t maxGrantsPerWindow = 1;
    std::uint32_t maxDataBytesPerGrant = 65536;
    std::uint64_t maxWaitHintUs = 100000000ull;
    std::uint64_t waitFactorDivisorUs = 10000;
    std::uint64_t maxWaitFactor = 10;
    std::uint64_t fairnessCap = 8;
    std::uint32_t banAfterViolations = 8;
};

enum class ArbiterStatus {
    Ok,
    InvalidMessage,
    ClientNotRegistered,
    IntervalViolation,
    DuplicateSequence,
    QuotaExceeded,
    Banned
};

struct ArbitrationOutcome {
    priority::PriorityBid bid;
    priority::PriorityResult result;
};

struct PriorityArbiterSnapshot {
    std::size_t pendingBids = 0;
    std::size_t activeClients = 0;
    std::size_t activeTokens = 0;
    std::uint64_t grantedMessages = 0;
    std::uint64_t deferredMessages = 0;
    std::uint64_t deniedMessages = 0;
};

class IPriorityArbiter {
public:
    virtual ~IPriorityArbiter() = default;

    virtual ArbiterStatus submit(const priority::PriorityBid& bid,
                                 std::uint64_t nowUs) = 0;
    virtual std::vector<ArbitrationOutcome> decide(std::uint64_t nowUs) = 0;
    virtual priority::PriorityResult makeRejectResult(const priority::PriorityBid& bid,
                                                      priority::ReasonCode reason,
                                                      std::uint64_t nowUs) const = 0;
    virtual bool validateToken(std::uint64_t tokenId,
                               std::uint32_t clientId,
                               std::uint64_t nowUs,
                               std::uint32_t bytes) const = 0;
    virtual bool consumeToken(std::uint64_t tokenId) = 0;
};

class PriorityArbiter final : public IPriorityArbiter {
public:
    explicit PriorityArbiter(PriorityArbiterConfig config = {});
    ~PriorityArbiter() override = default;

    ArbiterStatus observeClient(std::uint32_t clientId, std::uint64_t nowUs);
    ArbiterStatus unregisterClient(std::uint32_t clientId, std::uint64_t nowUs);

    ArbiterStatus submit(const priority::PriorityBid& bid,
                         std::uint64_t nowUs) override;
    std::vector<ArbitrationOutcome> decide(std::uint64_t nowUs) override;
    std::vector<ArbitrationOutcome> submitAndDecide(const priority::PriorityBid& bid,
                                                    std::uint64_t nowUs);

    priority::PriorityResult makeRejectResult(const priority::PriorityBid& bid,
                                              priority::ReasonCode reason,
                                              std::uint64_t nowUs) const override;
    bool validateToken(std::uint64_t tokenId,
                       std::uint32_t clientId,
                       std::uint64_t nowUs,
                       std::uint32_t bytes) const override;
    bool consumeToken(std::uint64_t tokenId) override;

    void setConfig(const PriorityArbiterConfig& config);
    PriorityArbiterSnapshot snapshot() const;

private:
    struct ClientState {
        bool hasBid = false;
        std::uint64_t lastBidUs = 0;
        std::uint64_t lastBidSeq = 0;
        std::uint64_t servedMessages = 0;
        std::uint32_t violations = 0;
        bool banned = false;
    };

    struct PendingBid {
        priority::PriorityBid bid;
        std::uint64_t receivedUs = 0;
    };

    struct TokenRecord {
        std::uint32_t clientId = 0;
        std::uint8_t level = 0;
        std::uint32_t maxBytes = 0;
        std::uint64_t expiresUs = 0;
    };

    struct RankedBid {
        std::size_t index = 0;
        std::uint64_t score = 0;
        std::uint64_t waitUs = 0;
        std::uint64_t served = 0;
    };

    void registerViolation(ClientState& state);
    bool shouldDecide(std::uint64_t nowUs) const;

    PriorityArbiterConfig config_;
    std::map<std::uint32_t, ClientState> clients_;
    std::vector<PendingBid> pending_;
    std::map<std::uint64_t, TokenRecord> tokens_;

    std::uint64_t windowStartUs_ = 0;
    std::uint64_t tokenSequence_ = 0;
    std::uint64_t grantedMessages_ = 0;
    std::uint64_t deferredMessages_ = 0;
    std::uint64_t deniedMessages_ = 0;
};

} // namespace sc::flow
