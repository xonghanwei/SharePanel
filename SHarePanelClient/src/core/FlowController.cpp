#include "SharePanel/Core/FlowController.h"

#include <chrono>

namespace sc {
namespace {

std::uint64_t nowNs() {
    return static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
}

} // namespace

FlowController::FlowController(std::size_t rateBytesPerSecond, std::size_t burstBytes)
    : tokens_(burstBytes),
      lastRefillNs_(nowNs()),
      rate_(rateBytesPerSecond),
      burst_(burstBytes) {}

void FlowController::refill() const {
    const std::uint64_t now = nowNs();
    const std::uint64_t last = lastRefillNs_.load(std::memory_order_relaxed);
    const std::uint64_t elapsedNs = now > last ? now - last : 0;
    if (elapsedNs < 1'000'000ull) {
        return;
    }

    std::uint64_t expected = last;
    if (!lastRefillNs_.compare_exchange_weak(expected, now,
                                             std::memory_order_relaxed,
                                             std::memory_order_relaxed)) {
        return;
    }

    const std::size_t rate = rate_.load(std::memory_order_relaxed);
    const std::uint64_t add = static_cast<std::uint64_t>(rate) * elapsedNs / 1'000'000'000ull;
    std::uint64_t current = tokens_.load(std::memory_order_relaxed);
    std::uint64_t updated = current + add;
    if (updated > burst_) {
        updated = burst_;
    }
    tokens_.store(updated, std::memory_order_relaxed);
}

bool FlowController::acquire(std::size_t bytes) {
    refill();
    std::uint64_t current = tokens_.load(std::memory_order_relaxed);
    while (current >= bytes) {
        if (tokens_.compare_exchange_weak(current, current - bytes,
                                          std::memory_order_relaxed,
                                          std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

void FlowController::release(std::size_t bytes) {
    std::uint64_t current = tokens_.load(std::memory_order_relaxed);
    std::uint64_t updated = current + bytes;
    if (updated > burst_) {
        updated = burst_;
    }
    tokens_.store(updated, std::memory_order_relaxed);
}

void FlowController::setRate(std::size_t rateBytesPerSecond) {
    rate_.store(rateBytesPerSecond, std::memory_order_relaxed);
}

} // namespace sc
