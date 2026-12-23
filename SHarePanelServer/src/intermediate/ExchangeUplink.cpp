#include "SharePanel/Intermediate/ExchangeUplink.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "SharePanel/Intermediate/CenterClient.h"

namespace sc::intermediate {

ExchangeUplink::ExchangeUplink(std::shared_ptr<CenterClient> center,
                               std::size_t queueLimit,
                               std::size_t maxPayloadBytes,
                               std::uint32_t defaultRateLimitPerMin)
    : center_(std::move(center)),
      queueLimit_(queueLimit),
      maxPayloadBytes_(maxPayloadBytes),
      defaultRateLimitPerMin_(defaultRateLimitPerMin),
      stats_(std::make_shared<Stats>()) {}

ExchangeUplink::~ExchangeUplink() = default;

void ExchangeUplink::close() {
    if (center_) {
        center_->close();
    }
}

void ExchangeUplink::notifyOffline(
    std::function<void(bool ok, const std::string& error)> handler) {
    if (!center_) {
        if (handler) {
            handler(false, "uplink is not configured");
        }
        return;
    }
    center_->notifyOffline(std::move(handler));
}

TokenBucket& ExchangeUplink::bucketFor(std::uint32_t sourceGroupId,
                                        const std::string& exchangeId,
                                        std::uint32_t rateLimitPerMin) {
    const BucketKey key{sourceGroupId, exchangeId};
    auto it = buckets_.find(key);
    if (it == buckets_.end()) {
        auto bucket = std::make_unique<TokenBucket>(
            rateLimitPerMin, static_cast<double>(rateLimitPerMin) / 60.0);
        it = buckets_.emplace(key, std::move(bucket)).first;
    }
    return *it->second;
}

void ExchangeUplink::reject(const char* reason, const std::string& error,
                            const ExchangePublishHandler& handler) {
    ++stats_->rejected;
    if (std::strcmp(reason, kExchangeRejectRateLimited) == 0) {
        ++stats_->rateLimited;
    } else if (std::strcmp(reason, kExchangeRejectInvalidRequest) == 0) {
        ++stats_->invalid;
    } else if (std::strcmp(reason, kExchangeRejectQueueFull) == 0) {
        ++stats_->queueFull;
    }

    ExchangePublishResult result;
    result.ok = false;
    result.reason = reason;
    result.error = error;
    if (handler) {
        handler(result);
    }
}

void ExchangeUplink::publish(const ExchangePublishRequest& request,
                             ExchangePublishHandler handler) {
    if (!center_) {
        reject(kExchangeRejectNotConnected, "uplink center is not connected",
               handler);
        return;
    }

    if (request.exchangeId.empty()) {
        reject(kExchangeRejectInvalidRequest, "exchange id must not be empty",
               handler);
        return;
    }

    ExchangeChannel channel;
    if (!policy_.find(request.exchangeId, &channel)) {
        // Default deny: an unknown channel is refused without telling the
        // member whether other channels or groups exist.
        reject(kExchangeRejectUnknownChannel,
               "exchange channel is not available", handler);
        return;
    }
    if (!channel.enabled) {
        reject(kExchangeRejectChannelDisabled, "exchange channel is disabled",
               handler);
        return;
    }

    if (request.payloadType.empty()) {
        reject(kExchangeRejectInvalidRequest, "payload type must not be empty",
               handler);
        return;
    }
    if (!channel.allowedTypes.empty() &&
        std::find(channel.allowedTypes.begin(), channel.allowedTypes.end(),
                  request.payloadType) == channel.allowedTypes.end()) {
        reject(kExchangeRejectTypeNotAllowed,
               "payload type is not allowed on this exchange channel", handler);
        return;
    }

    std::string selector = request.selector;
    if (selector.empty()) {
        selector = channel.defaultSelector;
    }
    if (selector.empty()) {
        selector = kExchangeSelectorPrimary;
    }
    if (!isKnownExchangeSelector(selector)) {
        reject(kExchangeRejectSelectorNotAllowed, "selector is not allowed",
               handler);
        return;
    }

    const std::size_t limit = std::min(channel.maxPayloadBytes, maxPayloadBytes_);
    if (request.payload.size() > limit) {
        reject(kExchangeRejectPayloadTooLarge, "payload is too large", handler);
        return;
    }

    // Rate limit per (source group, exchange channel).
    const std::uint32_t rate =
        channel.rateLimitPerMin > 0 ? channel.rateLimitPerMin
                                   : defaultRateLimitPerMin_;
    TokenBucket& bucket = bucketFor(request.sourceGroupId, request.exchangeId,
                                    rate);
    if (!bucket.tryConsume(1.0)) {
        reject(kExchangeRejectRateLimited,
               "exchange channel rate limit exceeded", handler);
        return;
    }

    if (!center_->connected()) {
        reject(kExchangeRejectNotConnected, "uplink center is not connected",
               handler);
        return;
    }
    if (center_->pendingCount() >= queueLimit_) {
        reject(kExchangeRejectQueueFull, "uplink queue is full", handler);
        return;
    }

    const std::uint64_t requestId = nextRequestId_++;
    ++stats_->accepted;

    auto stats = stats_;
    center_->publish(request.exchangeId, request.payloadType, selector,
                     request.payload, request.sourceGroupId,
                     request.targetGroupId, requestId,
                     [stats, handler](std::uint64_t,
                                      const CenterPublishResult& centerResult) {
                         ExchangePublishResult result;
                         result.ok = centerResult.ok;
                         result.messageId = centerResult.messageId;
                         result.onlineTargets = centerResult.onlineTargets;
                         result.delivered = centerResult.delivered;
                         result.error = centerResult.error;
                         if (!centerResult.ok) {
                             if (centerResult.error.find("timeout") !=
                                 std::string::npos) {
                                 result.reason = kExchangeRejectTimeout;
                             } else if (centerResult.error.find("queue is full") !=
                                        std::string::npos) {
                                 result.reason = kExchangeRejectQueueFull;
                             } else if (centerResult.error.find("not connected") !=
                                        std::string::npos) {
                                 result.reason = kExchangeRejectNotConnected;
                             } else {
                                 result.reason = "center_error";
                             }
                             ++stats->failed;
                         } else {
                             ++stats->published;
                         }
                         if (handler) {
                             handler(result);
                         }
                     });
}

ExchangeUplink::Stats ExchangeUplink::stats() const {
    Stats out = *stats_;
    if (center_) {
        out.pending = center_->pendingCount();
        out.connected = center_->connected();
    }
    return out;
}

} // namespace sc::intermediate
