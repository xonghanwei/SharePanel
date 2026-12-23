#include "SharePanel/Core/MetricsCollector.h"

namespace sc {

void MetricsCollector::onRx(std::uint64_t bytes) {
    rxBytes_.fetch_add(bytes, std::memory_order_relaxed);
}

void MetricsCollector::onTx(std::uint64_t bytes) {
    txBytes_.fetch_add(bytes, std::memory_order_relaxed);
}

void MetricsCollector::onDrop(const std::string&) {
    dropped_.fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t MetricsCollector::rxBytes() const {
    return rxBytes_.load(std::memory_order_relaxed);
}

std::uint64_t MetricsCollector::txBytes() const {
    return txBytes_.load(std::memory_order_relaxed);
}

std::uint64_t MetricsCollector::dropped() const {
    return dropped_.load(std::memory_order_relaxed);
}

} // namespace sc
