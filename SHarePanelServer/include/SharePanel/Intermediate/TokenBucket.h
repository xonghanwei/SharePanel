#pragma once

#include <chrono>
#include <cstdint>
#include <mutex>

namespace sc::intermediate {

// Token bucket used to rate limit the uplink traffic of one exchange channel.
//
// The bucket refills continuously: a burst of `capacity` messages is allowed
// immediately while the long term average stays at `refillPerSecond`
// messages per second. The bucket is thread safe because the intermediate
// server may
// evaluate it from the network thread and from the statistics path.
class TokenBucket final {
public:
    TokenBucket();
    TokenBucket(std::uint32_t capacity, double refillPerSecond);

    // Reconfigures the bucket. The available tokens are reset to the new
    // capacity so that a policy change takes effect immediately.
    void configure(std::uint32_t capacity, double refillPerSecond);

    // Takes `amount` tokens when they are available.
    bool tryConsume(double amount = 1.0);

    // Number of tokens that are currently available.
    double available() const;

    std::uint32_t capacity() const;

private:
    using Clock = std::chrono::steady_clock;

    void refillLocked(Clock::time_point now) const;

    mutable std::mutex mutex_;
    double capacity_ = 0.0;
    mutable double tokens_ = 0.0;
    double refillPerSecond_ = 0.0;
    mutable Clock::time_point lastRefill_;
};

} // namespace sc::intermediate
