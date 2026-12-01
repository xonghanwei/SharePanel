#pragma once

#include <cstdint>
#include <functional>

#include "SharePanel/Flow/PriorityProtocol.h"

namespace sc::flow {

struct PriorityClientConfig {
    std::uint64_t minBidIntervalUs = 10000;
};

class PriorityClient final {
public:
    using BidSender = std::function<bool(const priority::PriorityBid&)>;
    using ResultHandler = std::function<void(const priority::PriorityResult&)>;

    PriorityClient(std::uint32_t clientId,
                   BidSender sender,
                   PriorityClientConfig config = {});

    bool requestPriority(std::uint8_t desiredLevel,
                         std::uint32_t dataSizeHint,
                         std::uint64_t nowUs);
    void onResult(const priority::PriorityResult& result, std::uint64_t nowUs);

    bool hasGrant(std::uint64_t nowUs) const;
    priority::PriorityResult takeGrant(std::uint64_t nowUs);

    std::uint64_t nextBidAllowedUs() const;
    std::uint64_t bidSequence() const;

    void setResultHandler(ResultHandler handler);

private:
    std::uint32_t clientId_;
    BidSender sender_;
    PriorityClientConfig config_;
    ResultHandler resultHandler_;

    std::uint64_t bidSequence_ = 0;
    std::uint64_t lastSubmittedSeq_ = 0;
    std::uint64_t readyUs_ = 0;
    std::uint64_t nextBidAllowedUs_ = 0;
    priority::PriorityResult grant_;
};

} // namespace sc::flow
