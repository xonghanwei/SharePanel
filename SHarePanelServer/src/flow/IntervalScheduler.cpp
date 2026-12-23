#include "SharePanel/Flow/IntervalScheduler.h"

#include <algorithm>
#include <limits>

namespace sc::flow {
namespace {

std::uint64_t scaledLimit(std::uint64_t perSecond,
                          std::uint64_t windowUs) {
    if (perSecond == 0 || windowUs == 0) {
        return 0;
    }
    const auto value = perSecond * windowUs / 1000000ull;
    return value == 0 ? 1 : value;
}

} // namespace

void IntervalScheduler::RateWindow::prune(std::uint64_t nowUs,
                                          std::uint64_t windowUs) {
    while (!events.empty() && events.front().first + windowUs <= nowUs) {
        const auto event = events.front();
        events.pop_front();
        count -= 1;
        bytes -= event.second;
    }
}

void IntervalScheduler::RateWindow::add(std::uint64_t nowUs,
                                        std::uint64_t bytesCount) {
    events.emplace_back(nowUs, bytesCount);
    count += 1;
    bytes += bytesCount;
}

bool IntervalScheduler::RateWindow::canAdd(std::uint64_t bytesCount,
                                           std::uint64_t byteLimit,
                                           std::uint64_t countLimit) const {
    return count + 1 <= countLimit && bytes + bytesCount <= byteLimit;
}

std::uint64_t IntervalScheduler::RateWindow::oldestTimestamp() const {
    return events.empty() ? 0 : events.front().first;
}

IntervalScheduler::IntervalScheduler(SchedulerConfig config)
    : config_(config) {}

void IntervalScheduler::setConfig(const SchedulerConfig& config) {
    config_ = config;
}

std::uint64_t IntervalScheduler::ceilDiv(std::uint64_t a, std::uint64_t b) {
    if (b == 0) {
        return 0;
    }
    return (a + b - 1) / b;
}

std::uint64_t IntervalScheduler::bytesToUs(std::uint64_t bytes,
                                           std::uint64_t bytesPerSec) {
    if (bytesPerSec == 0) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    if (bytes > std::numeric_limits<std::uint64_t>::max() / 1000000ull) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return ceilDiv(bytes * 1000000ull, bytesPerSec);
}

std::uint64_t IntervalScheduler::messagesToUs(std::uint64_t messagesPerSec) {
    if (messagesPerSec == 0) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return ceilDiv(1000000ull, messagesPerSec);
}

std::uint64_t IntervalScheduler::computeMinIntervalUs(std::uint64_t previousBytes,
                                                      std::uint64_t currentBytes) const {
    std::uint64_t result = config_.guardUs;
    result = std::max(result, messagesToUs(config_.maxMessagesPerSec));
    result = std::max(result, bytesToUs(previousBytes, config_.maxBytesPerSec));
    result = std::max(result, bytesToUs(currentBytes, config_.maxBytesPerSec));
    return result;
}

SchedulerStatus IntervalScheduler::registerClient(std::uint32_t clientId,
                                                  std::uint64_t) {
    if (clientId == 0) {
        return SchedulerStatus::InvalidArgument;
    }
    if (clients_.find(clientId) != clients_.end()) {
        return SchedulerStatus::DuplicateClient;
    }
    clients_.emplace(clientId, ClientState{});
    return SchedulerStatus::Ok;
}

SchedulerStatus IntervalScheduler::unregisterClient(std::uint32_t clientId,
                                                    std::uint64_t) {
    auto it = clients_.find(clientId);
    if (it == clients_.end()) {
        return SchedulerStatus::ClientNotRegistered;
    }
    clients_.erase(it);

    for (auto queueIt = queue_.begin(); queueIt != queue_.end();) {
        if (queueIt->input.sourceId == clientId) {
            queuedBytes_ -= queueIt->input.wireBytes;
            if (queueIt->input.qos == 0) {
                ++droppedMessages_;
            } else {
                ++rejectedMessages_;
            }
            queueIt = queue_.erase(queueIt);
        } else {
            ++queueIt;
        }
    }
    return SchedulerStatus::Ok;
}

IntervalScheduler::Feasibility IntervalScheduler::checkFeasibility(
    const ScheduleInput& input,
    std::uint64_t nowUs,
    bool checkInterval) {
    Feasibility result;

    auto clientIt = clients_.find(input.sourceId);
    if (clientIt == clients_.end()) {
        result.reason = LimitReason::ClientNotRegistered;
        return result;
    }
    if (input.wireBytes == 0 || input.deadlineUs <= nowUs) {
        result.reason = LimitReason::InvalidRequest;
        return result;
    }

    globalShort_.prune(nowUs, config_.shortWindowUs);
    globalLong_.prune(nowUs, config_.longWindowUs);
    clientIt->second.shortWindow.prune(nowUs, config_.shortWindowUs);
    clientIt->second.longWindow.prune(nowUs, config_.longWindowUs);

    const std::uint64_t longByteLimit = scaledLimit(config_.maxBytesPerSec, config_.longWindowUs);
    const std::uint64_t longMessageLimit = scaledLimit(config_.maxMessagesPerSec, config_.longWindowUs);
    const std::uint64_t shortByteLimit =
        scaledLimit(config_.maxBytesPerSec, config_.shortWindowUs) + config_.burstBytes;
    const std::uint64_t shortMessageLimit =
        scaledLimit(config_.maxMessagesPerSec, config_.shortWindowUs) + config_.burstMessages;

    const std::size_t clientCount = std::max<std::size_t>(1, clients_.size());
    const std::uint64_t fairByteRate = std::max<std::uint64_t>(1, config_.maxBytesPerSec / clientCount);
    const std::uint64_t fairMessageRate = std::max<std::uint64_t>(1, config_.maxMessagesPerSec / clientCount);
    const std::uint64_t clientLongByteLimit = scaledLimit(fairByteRate, config_.longWindowUs);
    const std::uint64_t clientLongMessageLimit = scaledLimit(fairMessageRate, config_.longWindowUs);
    const std::uint64_t clientShortByteLimit =
        scaledLimit(fairByteRate, config_.shortWindowUs) + config_.burstBytes / clientCount;
    const std::uint64_t clientShortMessageLimit =
        scaledLimit(fairMessageRate, config_.shortWindowUs) + config_.burstMessages / clientCount;

    auto blocked = [](LimitReason reason, const RateWindow& window, std::uint64_t windowUs) {
        Feasibility failure;
        failure.reason = reason;
        failure.notBeforeUs = window.oldestTimestamp() + windowUs;
        return failure;
    };

    if (!globalLong_.canAdd(input.wireBytes, longByteLimit, longMessageLimit)) {
        const bool byteBlocked = globalLong_.bytes + input.wireBytes > longByteLimit;
        return blocked(byteBlocked ? LimitReason::GlobalByteRate
                                   : LimitReason::GlobalMessageRate,
                       globalLong_, config_.longWindowUs);
    }
    if (!clientIt->second.longWindow.canAdd(input.wireBytes,
                                            clientLongByteLimit,
                                            clientLongMessageLimit)) {
        const bool byteBlocked =
            clientIt->second.longWindow.bytes + input.wireBytes > clientLongByteLimit;
        return blocked(byteBlocked ? LimitReason::ClientByteRate
                                   : LimitReason::ClientMessageRate,
                       clientIt->second.longWindow, config_.longWindowUs);
    }
    if (!globalShort_.canAdd(input.wireBytes, shortByteLimit, shortMessageLimit)) {
        return blocked(LimitReason::BurstCredit, globalShort_, config_.shortWindowUs);
    }
    if (!clientIt->second.shortWindow.canAdd(input.wireBytes,
                                             clientShortByteLimit,
                                             clientShortMessageLimit)) {
        return blocked(LimitReason::BurstCredit,
                       clientIt->second.shortWindow, config_.shortWindowUs);
    }

    const std::uint64_t minInterval = computeMinIntervalUs(lastWireBytes_, input.wireBytes);
    result.minIntervalUs = minInterval;

    if (checkInterval && nextAllowedSendUs_ > nowUs) {
        std::uint64_t barrier = nextAllowedSendUs_;
        const std::uint64_t remaining = nextAllowedSendUs_ - nowUs;
        if (remaining <= config_.criticalToleranceUs) {
            barrier += config_.guardUs;
        }
        if (nowUs < barrier) {
            result.reason = LimitReason::MinInterval;
            result.notBeforeUs = barrier;
            return result;
        }
    }

    result.ok = true;
    result.notBeforeUs = nowUs;
    return result;
}

ScheduleDecision IntervalScheduler::makeDecision(ScheduleAction action,
                                                 LimitReason reason,
                                                 std::uint64_t notBeforeUs,
                                                 const ScheduleInput& input) const {
    ScheduleDecision decision;
    decision.action = action;
    decision.reason = reason;
    decision.notBeforeUs = notBeforeUs;
    decision.userData = input.userData;
    decision.fairShareBytesPerSec =
        std::max<std::uint64_t>(1, config_.maxBytesPerSec /
                                       std::max<std::size_t>(1, clients_.size()));
    return decision;
}

void IntervalScheduler::consumeSchedule(const ScheduleInput& input,
                                        std::uint64_t nowUs) {
    globalShort_.add(nowUs, input.wireBytes);
    globalLong_.add(nowUs, input.wireBytes);
    clients_[input.sourceId].shortWindow.add(nowUs, input.wireBytes);
    clients_[input.sourceId].longWindow.add(nowUs, input.wireBytes);
    clients_[input.sourceId].servedMessages += 1;

    const std::uint64_t interval = computeMinIntervalUs(lastWireBytes_, input.wireBytes);
    nextAllowedSendUs_ = nowUs + interval;
    lastWireBytes_ = input.wireBytes;
    scheduledMessages_ += 1;
}

ScheduleDecision IntervalScheduler::submit(const ScheduleInput& input,
                                           std::uint64_t nowUs) {
    if (input.sourceId == 0 || input.wireBytes == 0 || input.deadlineUs <= nowUs) {
        if (input.qos == 0) {
            ++droppedMessages_;
            return makeDecision(ScheduleAction::Drop,
                                LimitReason::InvalidRequest, nowUs, input);
        }
        ++rejectedMessages_;
        return makeDecision(ScheduleAction::Reject,
                            LimitReason::InvalidRequest, nowUs, input);
    }

    if (clients_.find(input.sourceId) == clients_.end()) {
        ++rejectedMessages_;
        return makeDecision(ScheduleAction::Reject,
                            LimitReason::ClientNotRegistered, nowUs, input);
    }

    Feasibility feasibility = checkFeasibility(input, nowUs, true);
    if (feasibility.ok) {
        consumeSchedule(input, nowUs);
        return makeDecision(ScheduleAction::Send,
                            LimitReason::None, nowUs, input);
    }

    if (feasibility.notBeforeUs >= input.deadlineUs) {
        if (input.qos == 0) {
            ++droppedMessages_;
            return makeDecision(ScheduleAction::Drop,
                                LimitReason::DeadlineExpired, nowUs, input);
        }
        ++rejectedMessages_;
        return makeDecision(ScheduleAction::Reject,
                            LimitReason::DeadlineExpired, nowUs, input);
    }

    if (queue_.size() >= config_.maxQueueItems ||
        queuedBytes_ + input.wireBytes > config_.maxQueueBytes) {
        if (input.qos == 0) {
            ++droppedMessages_;
            return makeDecision(ScheduleAction::Drop,
                                LimitReason::QueueFull, nowUs, input);
        }
        ++rejectedMessages_;
        return makeDecision(ScheduleAction::Reject,
                            LimitReason::QueueFull, nowUs, input);
    }

    QueuedMessage message;
    message.input = input;
    message.enqueuedUs = nowUs;
    message.sequence = sequence_++;
    queue_.push_back(message);
    queuedBytes_ += input.wireBytes;

    return makeDecision(ScheduleAction::Delay,
                        feasibility.reason, feasibility.notBeforeUs, input);
}

void IntervalScheduler::pruneExpired(std::uint64_t nowUs) {
    for (auto it = queue_.begin(); it != queue_.end();) {
        if (it->input.deadlineUs <= nowUs) {
            queuedBytes_ -= it->input.wireBytes;
            if (it->input.qos == 0) {
                ++droppedMessages_;
            } else {
                ++rejectedMessages_;
            }
            it = queue_.erase(it);
        } else {
            ++it;
        }
    }
}

std::size_t IntervalScheduler::selectCandidate(std::uint64_t nowUs) const {
    std::vector<std::size_t> order(queue_.size());
    for (std::size_t i = 0; i < queue_.size(); ++i) {
        order[i] = i;
    }

    std::stable_sort(order.begin(), order.end(), [&](std::size_t lhs, std::size_t rhs) {
        const auto& a = queue_[lhs];
        const auto& b = queue_[rhs];

        auto effectivePriority = [&](const QueuedMessage& message) {
            const std::uint64_t age = nowUs > message.enqueuedUs
                                          ? nowUs - message.enqueuedUs
                                          : 0;
            const std::uint8_t boost = static_cast<std::uint8_t>(
                std::min<std::uint64_t>(config_.maxAgingBoost,
                                        age / std::max<std::uint64_t>(1, config_.agingPeriodUs)));
            return static_cast<int>(message.input.priority) + boost;
        };

        const int priorityA = effectivePriority(a);
        const int priorityB = effectivePriority(b);
        if (priorityA != priorityB) {
            return priorityA > priorityB;
        }

        const auto servedA = clients_.at(a.input.sourceId).servedMessages;
        const auto servedB = clients_.at(b.input.sourceId).servedMessages;
        if (servedA != servedB) {
            return servedA < servedB;
        }

        if (a.input.deadlineUs != b.input.deadlineUs) {
            return a.input.deadlineUs < b.input.deadlineUs;
        }
        return a.sequence < b.sequence;
    });

    return order.front();
}

ScheduleDecision IntervalScheduler::next(std::uint64_t nowUs) {
    pruneExpired(nowUs);
    if (queue_.empty()) {
        return makeDecision(ScheduleAction::NoWork, LimitReason::None, nowUs, {});
    }

    std::vector<std::size_t> order;
    order.reserve(queue_.size());
    const std::size_t candidate = selectCandidate(nowUs);
    order.push_back(candidate);
    for (std::size_t i = 0; i < queue_.size(); ++i) {
        if (i != candidate) {
            order.push_back(i);
        }
    }

    ScheduleDecision bestDelay;
    bestDelay.action = ScheduleAction::Delay;
    bestDelay.notBeforeUs = std::numeric_limits<std::uint64_t>::max();

    for (std::size_t index : order) {
        const ScheduleInput input = queue_[index].input;
        const Feasibility feasibility = checkFeasibility(input, nowUs, true);
        if (feasibility.ok) {
            queuedBytes_ -= input.wireBytes;
            queue_.erase(queue_.begin() + static_cast<std::ptrdiff_t>(index));
            consumeSchedule(input, nowUs);
            return makeDecision(ScheduleAction::Send,
                                LimitReason::None, nowUs, input);
        }

        if (feasibility.notBeforeUs < bestDelay.notBeforeUs) {
            bestDelay = makeDecision(ScheduleAction::Delay,
                                     feasibility.reason,
                                     feasibility.notBeforeUs, input);
        }

        if (feasibility.reason == LimitReason::MinInterval) {
            break;
        }
    }

    if (bestDelay.notBeforeUs == std::numeric_limits<std::uint64_t>::max()) {
        bestDelay.notBeforeUs = nowUs + config_.guardUs;
    }
    return bestDelay;
}

SchedulerSnapshot IntervalScheduler::snapshot(std::uint64_t) const {
    SchedulerSnapshot result;
    result.queuedMessages = queue_.size();
    result.queuedBytes = queuedBytes_;
    result.activeClients = clients_.size();
    result.nextAllowedSendUs = nextAllowedSendUs_;
    result.lastWireBytes = lastWireBytes_;
    result.scheduledMessages = scheduledMessages_;
    result.rejectedMessages = rejectedMessages_;
    result.droppedMessages = droppedMessages_;
    return result;
}

} // namespace sc::flow
