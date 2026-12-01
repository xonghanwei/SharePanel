#pragma once

#include <atomic>
#include <chrono>

#include "SharePanel/Core/Interfaces.h"

namespace sc {

class FlowController final : public IFlowController {
public:
    explicit FlowController(std::size_t rateBytesPerSecond,
                            std::size_t burstBytes);

    bool acquire(std::size_t bytes) override;
    void release(std::size_t bytes) override;

    void setRate(std::size_t rateBytesPerSecond);

private:
    void refill() const;

    mutable std::atomic<std::uint64_t> tokens_;
    mutable std::atomic<std::uint64_t> lastRefillNs_;
    std::atomic<std::size_t> rate_;
    std::size_t burst_;
};

} // namespace sc
