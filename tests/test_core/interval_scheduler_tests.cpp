#include "interval_scheduler_tests.h"

#include <cassert>
#include <iostream>

#include "SharePanel/Flow/IntervalScheduler.h"

using namespace sc::flow;

namespace sc::tests {
namespace {

ScheduleInput input(std::uint32_t source,
                    std::uint64_t bytes,
                    std::uint8_t qos = 1,
                    std::uint8_t priority = 4,
                    std::uint64_t deadline = 100000000ull) {
    ScheduleInput result;
    result.sourceId = source;
    result.wireBytes = bytes;
    result.qos = qos;
    result.priority = priority;
    result.deadlineUs = deadline;
    return result;
}

SchedulerConfig highBandwidthConfig() {
    SchedulerConfig config;
    config.maxBytesPerSec = 1000000000000ull;
    config.maxMessagesPerSec = 10ull;
    config.longWindowUs = 100000000ull;
    config.shortWindowUs = 10000000ull;
    config.burstBytes = 100000000ull;
    config.burstMessages = 1000000ull;
    config.guardUs = 0;
    config.criticalToleranceUs = 0;
    config.maxQueueItems = 100;
    config.maxQueueBytes = 100000000ull;
    return config;
}

void testMessageRateInterval() {
    IntervalScheduler scheduler(highBandwidthConfig());
    scheduler.registerClient(1, 0);
    scheduler.registerClient(2, 0);

    auto first = scheduler.submit(input(1, 100), 0);
    assert(first.action == ScheduleAction::Send);
    assert(scheduler.snapshot(0).nextAllowedSendUs == 100000); // 1e6 / 1e6 msg/s

    auto second = scheduler.submit(input(2, 100), 50000);
    assert(second.action == ScheduleAction::Delay);
    assert(second.reason == LimitReason::MinInterval);
    assert(second.notBeforeUs == 100000);

    auto third = scheduler.submit(input(2, 100), 100000);
    assert(third.action == ScheduleAction::Send);
}

void testPayloadAffectsInterval() {
    SchedulerConfig config = highBandwidthConfig();
    config.maxBytesPerSec = 1000000ull;      // 1MB/s
    config.maxMessagesPerSec = 1000000000ull;
    IntervalScheduler scheduler(config);
    scheduler.registerClient(1, 0);

    auto first = scheduler.submit(input(1, 1000), 0);
    assert(first.action == ScheduleAction::Send);
    assert(scheduler.snapshot(0).nextAllowedSendUs == 1000); // 1000B / 1MB/s = 1ms

    auto second = scheduler.submit(input(1, 1000), 500);
    assert(second.action == ScheduleAction::Delay);
    assert(second.notBeforeUs == 1000);
}

void testQueueAndDrain() {
    IntervalScheduler scheduler(highBandwidthConfig());
    scheduler.registerClient(1, 0);

    auto first = scheduler.submit(input(1, 100), 0);
    assert(first.action == ScheduleAction::Send);

    auto queued = scheduler.submit(input(1, 100), 10000);
    assert(queued.action == ScheduleAction::Delay);
    assert(scheduler.snapshot(10000).queuedMessages == 1);

    auto tooEarly = scheduler.next(50000);
    assert(tooEarly.action == ScheduleAction::Delay);
    assert(tooEarly.notBeforeUs == 100000);

    auto sent = scheduler.next(100000);
    assert(sent.action == ScheduleAction::Send);
    assert(scheduler.snapshot(100000).queuedMessages == 0);
}

void testQueueFullPolicy() {
    SchedulerConfig config = highBandwidthConfig();
    config.maxQueueItems = 1;
    IntervalScheduler scheduler(config);
    scheduler.registerClient(1, 0);

    assert(scheduler.submit(input(1, 100), 0).action == ScheduleAction::Send);
    assert(scheduler.submit(input(1, 100, 1), 1000).action == ScheduleAction::Delay);

    auto reliable = scheduler.submit(input(1, 100, 1), 1000);
    assert(reliable.action == ScheduleAction::Reject);
    assert(reliable.reason == LimitReason::QueueFull);

    auto bestEffort = scheduler.submit(input(1, 100, 0), 1000);
    assert(bestEffort.action == ScheduleAction::Drop);
    assert(bestEffort.reason == LimitReason::QueueFull);
}

void testDeadlineAndRegistration() {
    IntervalScheduler scheduler(highBandwidthConfig());

    auto unregistered = scheduler.submit(input(9, 100), 0);
    assert(unregistered.action == ScheduleAction::Reject);
    assert(unregistered.reason == LimitReason::ClientNotRegistered);

    scheduler.registerClient(1, 0);
    auto reliable = scheduler.submit(input(1, 100, 1, 4, 0), 0);
    assert(reliable.action == ScheduleAction::Reject);
    assert(reliable.reason == LimitReason::InvalidRequest);

    auto bestEffort = scheduler.submit(input(1, 100, 0, 4, 0), 0);
    assert(bestEffort.action == ScheduleAction::Drop);
    assert(bestEffort.reason == LimitReason::InvalidRequest);
}

void testGlobalByteRateLimit() {
    SchedulerConfig config = highBandwidthConfig();
    config.maxBytesPerSec = 1000;
    config.maxMessagesPerSec = 1000000000ull;
    config.longWindowUs = 1000000ull;
    config.shortWindowUs = 1000000ull;
    config.burstBytes = 0;
    config.burstMessages = 0;
    IntervalScheduler scheduler(config);
    scheduler.registerClient(1, 0);

    auto first = scheduler.submit(input(1, 600), 0);
    assert(first.action == ScheduleAction::Send);

    auto second = scheduler.submit(input(1, 500), 200000);
    assert(second.action == ScheduleAction::Delay);
    assert(second.reason == LimitReason::GlobalByteRate);
    assert(second.notBeforeUs == 1000000);

    auto third = scheduler.submit(input(1, 400), 1000000);
    assert(third.action == ScheduleAction::Send);
}

void testBurstCredit() {
    SchedulerConfig config = highBandwidthConfig();
    config.maxBytesPerSec = 1000;
    config.maxMessagesPerSec = 1000000000ull;
    config.longWindowUs = 10000000ull;
    config.shortWindowUs = 100000ull;
    config.burstBytes = 1000;
    config.burstMessages = 1000;
    IntervalScheduler scheduler(config);
    scheduler.registerClient(1, 0);

    auto first = scheduler.submit(input(1, 500), 0);
    assert(first.action == ScheduleAction::Send);

    auto second = scheduler.submit(input(1, 500), 1000);
    assert(second.action == ScheduleAction::Delay);
    assert(second.reason == LimitReason::MinInterval);
    assert(second.notBeforeUs == 500000);

    auto sent = scheduler.next(500000);
    assert(sent.action == ScheduleAction::Send);
}

void testDynamicClients() {
    SchedulerConfig config = highBandwidthConfig();
    config.maxBytesPerSec = 1000;
    config.maxMessagesPerSec = 1000000000ull;
    config.longWindowUs = 1000000ull;
    config.shortWindowUs = 1000000ull;
    config.burstBytes = 0;
    config.burstMessages = 0;
    IntervalScheduler scheduler(config);
    scheduler.registerClient(1, 0);
    scheduler.registerClient(2, 0);

    auto first = scheduler.submit(input(1, 300), 0);
    assert(first.action == ScheduleAction::Send);
    assert(scheduler.snapshot(0).activeClients == 2);

    auto blocked = scheduler.submit(input(1, 300), 999999);
    assert(blocked.action == ScheduleAction::Delay);
    assert(blocked.reason == LimitReason::ClientByteRate);

    assert(scheduler.unregisterClient(2, 1000000) == SchedulerStatus::Ok);
    auto afterLeave = scheduler.submit(input(1, 300), 1000000);
    assert(afterLeave.action == ScheduleAction::Send);
    assert(afterLeave.fairShareBytesPerSec == 1000);
}

void testCriticalTolerance() {
    SchedulerConfig config = highBandwidthConfig();
    config.maxMessagesPerSec = 10;
    config.guardUs = 5000;
    config.criticalToleranceUs = 1000;
    IntervalScheduler scheduler(config);
    scheduler.registerClient(1, 0);

    assert(scheduler.submit(input(1, 100), 0).action == ScheduleAction::Send);

    auto critical = scheduler.submit(input(1, 100), 99500);
    assert(critical.action == ScheduleAction::Delay);
    assert(critical.notBeforeUs == 105000); // 100000 + guard
}

} // namespace

void runIntervalSchedulerTests() {
    testMessageRateInterval();
    testPayloadAffectsInterval();
    testQueueAndDrain();
    testQueueFullPolicy();
    testDeadlineAndRegistration();
    testGlobalByteRateLimit();
    testBurstCredit();
    testDynamicClients();
    testCriticalTolerance();

    std::cout << "IntervalScheduler tests passed" << std::endl;
}

} // namespace sc::tests
