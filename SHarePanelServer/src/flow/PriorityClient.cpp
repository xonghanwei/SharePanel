#include "SharePanel/Flow/PriorityClient.h"

namespace sc::flow {

PriorityClient::PriorityClient(std::uint32_t clientId,
                               BidSender sender,
                               PriorityClientConfig config)
    : clientId_(clientId),
      sender_(std::move(sender)),
      config_(config) {}

void PriorityClient::setResultHandler(ResultHandler handler) {
    resultHandler_ = std::move(handler);
}

bool PriorityClient::requestPriority(std::uint8_t desiredLevel,
                                     std::uint32_t dataSizeHint,
                                     std::uint64_t nowUs) {
    if (!sender_ || clientId_ == 0 ||
        desiredLevel > static_cast<std::uint8_t>(priority::PriorityLevel::Critical)) {
        return false;
    }
    if (nowUs < nextBidAllowedUs_) {
        return false;
    }

    if (readyUs_ == 0) {
        readyUs_ = nowUs;
    }

    priority::PriorityBid bid;
    bid.clientId = clientId_;
    bid.bidSeq = ++bidSequence_;
    bid.desiredLevel = desiredLevel;
    bid.waitHintUs = nowUs >= readyUs_ ? nowUs - readyUs_ : 0;
    bid.dataSizeHint = dataSizeHint;

    if (!sender_(bid)) {
        --bidSequence_;
        return false;
    }

    lastSubmittedSeq_ = bid.bidSeq;
    nextBidAllowedUs_ = nowUs + config_.minBidIntervalUs;
    return true;
}

void PriorityClient::onResult(const priority::PriorityResult& result,
                              std::uint64_t nowUs) {
    if (result.clientId != clientId_ || result.bidSeq == 0 ||
        result.bidSeq != lastSubmittedSeq_) {
        return;
    }

    const auto code = static_cast<priority::ResultCode>(result.resultCode);
    if (code == priority::ResultCode::Grant && nowUs <= result.windowEndUs) {
        grant_ = result;
    } else {
        nextBidAllowedUs_ = result.nextBidUs;
    }

    if (resultHandler_) {
        resultHandler_(result);
    }
}

bool PriorityClient::hasGrant(std::uint64_t nowUs) const {
    return static_cast<priority::ResultCode>(grant_.resultCode) ==
               priority::ResultCode::Grant &&
           grant_.tokenId != 0 && nowUs <= grant_.windowEndUs;
}

priority::PriorityResult PriorityClient::takeGrant(std::uint64_t nowUs) {
    if (!hasGrant(nowUs)) {
        return {};
    }
    priority::PriorityResult result = grant_;
    grant_ = {};
    return result;
}

std::uint64_t PriorityClient::nextBidAllowedUs() const {
    return nextBidAllowedUs_;
}

std::uint64_t PriorityClient::bidSequence() const {
    return bidSequence_;
}

} // namespace sc::flow
