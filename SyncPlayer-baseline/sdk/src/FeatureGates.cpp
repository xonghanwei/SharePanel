#include "syncplayer/sdk/FeatureGates.h"

#include "syncplayer/sdk/SdkLog.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <utility>

namespace syncplayer::sdk::gates {
namespace {

constexpr std::size_t kGateCount = static_cast<std::size_t>(Gate::Count);

// 每个路径分配的档位：level 达到该值即锁住。
constexpr unsigned kGateLevels[] = {
    /*JoinPreparePlay*/ 11,
    /*SnapshotStartIntent*/ 5,
    /*AutoPlay*/ 6,
    /*AutoSelect*/ 8,
    /*AutoAdvance*/ 7,
    /*StandbyPreload*/ 10,
    /*DeferredPlayResend*/ 4,
    /*RetryJoinPlayback*/ 3,
    /*FrozenRecoveryReopen*/ 9,
    /*UiPlayCommand*/ 2,
    /*AutoPlayAfterPrepare*/ 1,
};

static_assert(sizeof(kGateLevels) / sizeof(kGateLevels[0]) == kGateCount,
              "gate level table size mismatch");

const char* const kGateNames[] = {
    "joinPreparePlay",
    "snapshotStartIntent",
    "autoPlay",
    "autoSelect",
    "autoAdvance",
    "standbyPreload",
    "deferredPlayResend",
    "retryJoinPlayback",
    "frozenRecoveryReopen",
    "uiPlayCommand",
    "autoPlayAfterPrepare",
};

static_assert(sizeof(kGateNames) / sizeof(kGateNames[0]) == kGateCount,
              "gate name table size mismatch");

std::atomic<unsigned>& levelRef()
{
    static std::atomic<unsigned> value{0};   // 默认全放开
    return value;
}

std::atomic<bool>& enabledRef()
{
    static std::atomic<bool> value{false};   // 默认不启用门控
    return value;
}

std::mutex& loggerMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::function<void(const std::string&)>& loggerRef()
{
    static std::function<void(const std::string&)> logger;
    return logger;
}

void emit(const std::string& line)
{
    // 优先走 SDK 统一输出口；宿主未安装时保留旧的 setLogger 兼容路径。
    if (hasLogSink()) {
        logMessage(LogLevel::Info, line);
        return;
    }
    std::function<void(const std::string&)> logger;
    {
        std::lock_guard<std::mutex> lock(loggerMutex());
        logger = loggerRef();
    }
    if (logger) {
        logger(line);
    }
}

} // namespace

bool enabled() noexcept
{
    return enabledRef().load(std::memory_order_relaxed);
}

void setEnabled(bool value) noexcept
{
    enabledRef().store(value, std::memory_order_relaxed);
}

const char* name(Gate gate) noexcept
{
    const auto index = static_cast<std::size_t>(gate);
    if (index >= kGateCount) {
        return "unknown";
    }
    return kGateNames[index];
}

unsigned levelOf(Gate gate) noexcept
{
    const auto index = static_cast<std::size_t>(gate);
    if (index >= kGateCount) {
        return kMaxGateLevel;
    }
    return kGateLevels[index];
}

unsigned level() noexcept
{
    return levelRef().load(std::memory_order_relaxed);
}

void setLevel(unsigned value) noexcept
{
    if (value > kMaxGateLevel) {
        value = kMaxGateLevel;
    }
    levelRef().store(value, std::memory_order_relaxed);
}

bool locked(Gate gate) noexcept
{
    return level() >= levelOf(gate);
}

bool allow(Gate gate, const std::string& action, const std::string& detail)
{
    // 未启用门控：直接放行且不写日志，保持与未接入门控时一致的行为。
    if (!enabled()) {
        return true;
    }
    const bool isLocked = locked(gate);
    char prefix[128] = {};
    std::snprintf(prefix, sizeof(prefix), "[Gate] 档位%u/%u %s %s ", levelOf(gate), level(),
                  name(gate), isLocked ? "锁住" : "放开");
    std::string line = prefix;
    line += action;
    if (!detail.empty()) {
        line += " | ";
        line += detail;
    }
    emit(line);
    return !isLocked;
}

void setLogger(std::function<void(const std::string&)> logger)
{
    std::lock_guard<std::mutex> lock(loggerMutex());
    loggerRef() = std::move(logger);
}

void logStates()
{
    if (!enabled()) {
        return;
    }
    char head[96] = {};
    std::snprintf(head, sizeof(head), "[Gate] 当前档位=%u（0=全部放开，数值越大锁得越多）",
                  level());
    emit(head);
    for (unsigned step = 1; step <= kMaxGateLevel; ++step) {
        const char* gateName = "unknown";
        for (std::size_t i = 0; i < kGateCount; ++i) {
            if (kGateLevels[i] == step) {
                gateName = kGateNames[i];
                break;
            }
        }
        char line[160] = {};
        std::snprintf(line, sizeof(line), "[Gate] 第%u档 %s = %s", step, gateName,
                      level() >= step ? "锁住" : "放开");
        emit(line);
    }
}

} // namespace syncplayer::sdk::gates
