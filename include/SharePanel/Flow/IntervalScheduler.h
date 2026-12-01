#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <utility>
#include <vector>

namespace sc::flow {

enum class ScheduleAction {
    Send,
    Delay,
    Reject,
    Drop,
    NoWork
};

enum class LimitReason {
    None,
    MinInterval,
    GlobalByteRate,
    GlobalMessageRate,
    ClientByteRate,
    ClientMessageRate,
    BurstCredit,
    QueueFull,
    DeadlineExpired,
    ClientNotRegistered,
    InvalidRequest
};

enum class SchedulerStatus {
    Ok,
    InvalidArgument,
    DuplicateClient,
    ClientNotRegistered
};

enum class DeliveryClass {
    Unicast,
    Multicast,
    Broadcast
};

struct ScheduleInput {
    std::uint32_t sourceId = 0;
    std::uint64_t wireBytes = 0;
    std::uint8_t priority = 4;
    std::uint8_t qos = 1; // 0=BestEffort, >=1=AckNack/Reliable
    std::uint64_t deadlineUs = 0;
    DeliveryClass delivery = DeliveryClass::Unicast;
    std::uint64_t userData = 0;
};

struct ScheduleDecision {
    ScheduleAction action = ScheduleAction::NoWork;
    LimitReason reason = LimitReason::None;
    std::uint64_t notBeforeUs = 0;
    std::uint64_t minIntervalUs = 0;
    std::uint64_t fairShareBytesPerSec = 0;
    std::uint64_t userData = 0;
};

struct SchedulerConfig {
    std::uint64_t maxBytesPerSec = 125000000ull;   // 1GbE, bytes/s
    std::uint64_t maxMessagesPerSec = 100000ull;
    std::uint64_t longWindowUs = 1000000ull;       // 1s
    std::uint64_t shortWindowUs = 100000ull;       // 100ms
    std::uint64_t burstBytes = 16777216ull;        // 16MiB
    std::uint64_t burstMessages = 10000ull;
    std::uint64_t guardUs = 2000ull;
    std::uint64_t criticalToleranceUs = 1000ull;
    std::size_t maxQueueItems = 10000;
    std::uint64_t maxQueueBytes = 67108864ull;
    std::uint64_t agingPeriodUs = 1000ull;
    std::uint8_t maxAgingBoost = 3;
};

struct SchedulerSnapshot {
    std::size_t queuedMessages = 0;
    std::uint64_t queuedBytes = 0;
    std::size_t activeClients = 0;
    std::uint64_t nextAllowedSendUs = 0;
    std::uint64_t lastWireBytes = 0;
    std::uint64_t scheduledMessages = 0;
    std::uint64_t rejectedMessages = 0;
    std::uint64_t droppedMessages = 0;
};

class IIntervalScheduler {
public:
    virtual ~IIntervalScheduler() = default;

    virtual SchedulerStatus registerClient(std::uint32_t clientId,
                                           std::uint64_t nowUs) = 0;
    virtual SchedulerStatus unregisterClient(std::uint32_t clientId,
                                             std::uint64_t nowUs) = 0;

    virtual ScheduleDecision submit(const ScheduleInput& input,
                                    std::uint64_t nowUs) = 0;
    virtual ScheduleDecision next(std::uint64_t nowUs) = 0;

    virtual SchedulerSnapshot snapshot(std::uint64_t nowUs) const = 0;
};

class IntervalScheduler final : public IIntervalScheduler {
public:
    explicit IntervalScheduler(SchedulerConfig config = {});

    SchedulerStatus registerClient(std::uint32_t clientId,
                                   std::uint64_t nowUs) override;
    SchedulerStatus unregisterClient(std::uint32_t clientId,
                                     std::uint64_t nowUs) override;

    ScheduleDecision submit(const ScheduleInput& input,
                            std::uint64_t nowUs) override;
    ScheduleDecision next(std::uint64_t nowUs) override;

    SchedulerSnapshot snapshot(std::uint64_t nowUs) const override;

    void setConfig(const SchedulerConfig& config);

private:
    struct RateWindow {
        std::deque<std::pair<std::uint64_t, std::uint64_t>> events;
        std::uint64_t count = 0;
        std::uint64_t bytes = 0;

        void prune(std::uint64_t nowUs, std::uint64_t windowUs);
        void add(std::uint64_t nowUs, std::uint64_t bytesCount);
        bool canAdd(std::uint64_t bytesCount,
                    std::uint64_t byteLimit,
                    std::uint64_t countLimit) const;
        std::uint64_t oldestTimestamp() const;
    };

    struct ClientState {
        RateWindow shortWindow;
        RateWindow longWindow;
        std::uint64_t servedMessages = 0;
    };

    struct QueuedMessage {
        ScheduleInput input;
        std::uint64_t enqueuedUs = 0;
        std::uint64_t sequence = 0;
    };

    struct Feasibility {
        bool ok = false;
        LimitReason reason = LimitReason::None;
        std::uint64_t notBeforeUs = 0;
        std::uint64_t minIntervalUs = 0;
    };

    static std::uint64_t ceilDiv(std::uint64_t a, std::uint64_t b);
    static std::uint64_t bytesToUs(std::uint64_t bytes, std::uint64_t bytesPerSec);
    static std::uint64_t messagesToUs(std::uint64_t messagesPerSec);

    std::uint64_t computeMinIntervalUs(std::uint64_t previousBytes,
                                       std::uint64_t currentBytes) const;

    Feasibility checkFeasibility(const ScheduleInput& input,
                                 std::uint64_t nowUs,
                                 bool checkInterval);

    void consumeSchedule(const ScheduleInput& input, std::uint64_t nowUs);
    void pruneExpired(std::uint64_t nowUs);
    std::size_t selectCandidate(std::uint64_t nowUs) const;

    ScheduleDecision makeDecision(ScheduleAction action,
                                  LimitReason reason,
                                  std::uint64_t notBeforeUs,
                                  const ScheduleInput& input) const;

    SchedulerConfig config_;
    std::map<std::uint32_t, ClientState> clients_;
    std::vector<QueuedMessage> queue_;

    RateWindow globalShort_;
    RateWindow globalLong_;

    std::uint64_t sequence_ = 0;
    std::uint64_t nextAllowedSendUs_ = 0;
    std::uint64_t lastWireBytes_ = 0;
    std::uint64_t scheduledMessages_ = 0;
    std::uint64_t rejectedMessages_ = 0;
    std::uint64_t droppedMessages_ = 0;
    std::uint64_t queuedBytes_ = 0;
};

} // namespace sc::flow
