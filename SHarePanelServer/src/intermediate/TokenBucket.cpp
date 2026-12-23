#include "SharePanel/Intermediate/TokenBucket.h"

#include <algorithm>

namespace sc::intermediate {

TokenBucket::TokenBucket() = default;

TokenBucket::TokenBucket(std::uint32_t capacity, double refillPerSecond) {
    configure(capacity, refillPerSecond);
}

void TokenBucket::configure(std::uint32_t capacity, double refillPerSecond) {
    std::lock_guard<std::mutex> lock(mutex_);
    capacity_ = static_cast<double>(capacity);
    refillPerSecond_ = std::max(0.0, refillPerSecond);
    tokens_ = capacity_;
    lastRefill_ = Clock::now();
}

void TokenBucket::refillLocked(Clock::time_point now) const {
    if (now <= lastRefill_) {
        return;
    }
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::duration<double>>(now - lastRefill_);
    lastRefill_ = now;
    if (refillPerSecond_ <= 0.0) {
        return;
    }
    tokens_ = std::min(capacity_, tokens_ + elapsed.count() * refillPerSecond_);
}

bool TokenBucket::tryConsume(double amount) {
    if (amount <= 0.0) {
        return true;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    refillLocked(Clock::now());
    if (tokens_ + 1e-9 < amount) {
        return false;
    }
    tokens_ -= amount;
    return true;
}

double TokenBucket::available() const {
    std::lock_guard<std::mutex> lock(mutex_);
    refillLocked(Clock::now());
    return tokens_;
}

std::uint32_t TokenBucket::capacity() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return static_cast<std::uint32_t>(capacity_);
}

} // namespace sc::intermediate
