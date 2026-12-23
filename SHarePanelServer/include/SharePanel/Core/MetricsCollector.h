#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "SharePanel/Core/Interfaces.h"

namespace sc {

class MetricsCollector final : public IMetricsCollector {
public:
    void onRx(std::uint64_t bytes) override;
    void onTx(std::uint64_t bytes) override;
    void onDrop(const std::string& reason) override;

    std::uint64_t rxBytes() const override;
    std::uint64_t txBytes() const override;
    std::uint64_t dropped() const override;

private:
    std::atomic<std::uint64_t> rxBytes_{0};
    std::atomic<std::uint64_t> txBytes_{0};
    std::atomic<std::uint64_t> dropped_{0};
};

} // namespace sc
