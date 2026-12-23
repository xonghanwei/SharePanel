#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>

#include "SharePanel/Core/Types.h"
#include "SharePanel/Intermediate/ExchangePolicy.h"
#include "SharePanel/Intermediate/TokenBucket.h"

namespace sc::intermediate {

class CenterClient;

// Machine readable rejection reasons of the uplink.
inline constexpr const char* kExchangeRejectInvalidRequest = "invalid_request";
inline constexpr const char* kExchangeRejectUnknownChannel = "unknown_channel";
inline constexpr const char* kExchangeRejectChannelDisabled = "channel_disabled";
inline constexpr const char* kExchangeRejectTypeNotAllowed = "type_not_allowed";
inline constexpr const char* kExchangeRejectSelectorNotAllowed =
    "selector_not_allowed";
inline constexpr const char* kExchangeRejectPayloadTooLarge = "payload_too_large";
inline constexpr const char* kExchangeRejectRateLimited = "rate_limited";
inline constexpr const char* kExchangeRejectQueueFull = "queue_full";
inline constexpr const char* kExchangeRejectNotConnected = "not_connected";
inline constexpr const char* kExchangeRejectTimeout = "timeout";

// Publish request of a member, normalised by the intermediate server.
struct ExchangePublishRequest {
    std::string exchangeId;
    std::string payloadType;
    std::string selector;
    Bytes payload;
    std::uint32_t sourceGroupId = 0;
    // Group the message is addressed to. The central server uses it to pick
    // the single group server registered for that group.
    std::uint32_t targetGroupId = 0;
    std::string requesterGuid;
};

// Answer of the uplink for one publish request.
struct ExchangePublishResult {
    bool ok = false;
    std::string messageId;
    std::uint32_t onlineTargets = 0;
    std::uint32_t delivered = 0;
    std::string error;
    // Machine readable rejection reason, empty on success.
    std::string reason;
};

using ExchangePublishHandler = std::function<void(const ExchangePublishResult&)>;

// Aggregates the cross group traffic of one group towards the central
// server.
//
// The uplink owns the policy decisions that can be made without the center:
//
//   * the channel has to exist and has to be enabled,
//   * the payload type has to be listed by the channel,
//   * the payload must not exceed the size limit of the channel,
//   * the selector has to be one of the whitelisted values,
//   * the request has to fit into the rate limit of the channel,
//   * the number of requests in flight has to stay bounded.
//
// Only the accepted requests are pushed to the central server; their answer
// is reported back to the caller, which forwards it to the member.
class ExchangeUplink final {
public:
    ExchangeUplink(std::shared_ptr<CenterClient> center,
                   std::size_t queueLimit,
                   std::size_t maxPayloadBytes,
                   std::uint32_t defaultRateLimitPerMin);
    ~ExchangeUplink();

    ExchangeUplink(const ExchangeUplink&) = delete;
    ExchangeUplink& operator=(const ExchangeUplink&) = delete;

    // Local cache of the uplink channels.
    ExchangePolicyCache& policy() { return policy_; }
    const ExchangePolicyCache& policy() const { return policy_; }

    // Closes the link towards the central server.
    void close();

    // Tells the central server that this instance goes offline on purpose.
    // The handler is invoked exactly once.
    void notifyOffline(std::function<void(bool ok, const std::string& error)> handler);

    // Validates and forwards the request. The handler is invoked exactly
    // once, synchronously on rejection and asynchronously with the answer of
    // the central server.
    void publish(const ExchangePublishRequest& request,
                 ExchangePublishHandler handler);

    std::size_t maxPayloadBytes() const { return maxPayloadBytes_; }
    std::size_t queueLimit() const { return queueLimit_; }

    struct Stats {
        std::uint64_t accepted = 0;
        std::uint64_t published = 0;
        std::uint64_t rejected = 0;
        std::uint64_t rateLimited = 0;
        std::uint64_t invalid = 0;
        std::uint64_t queueFull = 0;
        std::uint64_t failed = 0;
        std::size_t pending = 0;
        bool connected = false;
    };

    Stats stats() const;

private:
    using BucketKey = std::pair<std::uint32_t, std::string>;

    TokenBucket& bucketFor(std::uint32_t sourceGroupId,
                           const std::string& exchangeId,
                           std::uint32_t rateLimitPerMin);
    void reject(const char* reason, const std::string& error,
                const ExchangePublishHandler& handler);

    std::shared_ptr<CenterClient> center_;
    ExchangePolicyCache policy_;
    std::size_t queueLimit_ = 4096;
    std::size_t maxPayloadBytes_ = 262144;
    std::uint32_t defaultRateLimitPerMin_ = 60;
    std::uint64_t nextRequestId_ = 1;

    std::map<BucketKey, std::unique_ptr<TokenBucket>> buckets_;
    // Shared with the pending callbacks so that a late answer of the center
    // never touches a destroyed uplink.
    std::shared_ptr<Stats> stats_;
};

} // namespace sc::intermediate
