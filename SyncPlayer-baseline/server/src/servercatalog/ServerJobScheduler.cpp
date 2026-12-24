#include "syncplayer/servercatalog/ServerJobScheduler.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <set>
#include <utility>
#include <vector>

#include "syncplayer/protocol/RoomSwitchFeature.h"

namespace syncplayer::servercatalog {
namespace {

} // namespace

ServerJobScheduler::ServerJobScheduler(Executor executor, ClockFn clock)
    : executor_(std::move(executor))
    , clock_(std::move(clock))
{
    if (!clock_) {
        clock_ = [] {
            return static_cast<protocol::MonoUs>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        };
    }
}

ServerJobScheduler::~ServerJobScheduler()
{
    stopAndJoin();
}

void ServerJobScheduler::setValidator(SessionValidator validator) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    validator_ = std::move(validator);
}

void ServerJobScheduler::setDeliveryPost(DeliveryPost post)
{
    std::lock_guard<std::mutex> lock(mutex_);
    deliveryPost_ = std::move(post);
}

void ServerJobScheduler::setExceptionSink(ExceptionSink sink)
{
    std::lock_guard<std::mutex> lock(mutex_);
    exceptionSink_ = std::move(sink);
}

void ServerJobScheduler::setSessionExceptionSink(ExceptionSink sink)
{
    std::lock_guard<std::mutex> lock(mutex_);
    sessionExceptionSink_ = std::move(sink);
}

void ServerJobScheduler::setExceptionLogSink(observability::IExceptionLogSink* sink) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    exceptionLogSink_ = sink;
}

void ServerJobScheduler::reportException(const Job& job,
                                         CommandStatus status,
                                         JobExceptionReason reason)
{
    JobException event;
    event.reason = reason;
    event.kind = job.kind;
    event.jobId = job.id;
    event.connectionId = job.context.connectionId;
    event.sessionId = job.context.sessionId;
    event.roomId = job.context.targetRoomId != 0 ? job.context.targetRoomId
                                                 : job.context.fromRoomId;
    event.status = status;
    event.atMonoUs = clock_();

    ExceptionSink sink;
    observability::IExceptionLogSink* log = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sink = isSessionJobKind(job.kind) ? sessionExceptionSink_ : exceptionSink_;
        log = exceptionLogSink_;
    }
    // 有层队列接管：只做入队，日志由该层队列在入队时统一上报。
    if (sink) {
        sink(event);
        return;
    }
    // 旧路径/未装配队列：直接记一条，异常不会停在调度器里。
    if (log == nullptr) {
        return;
    }
    observability::ExceptionRecord record;
    record.layer = observability::ExceptionLayer::Scheduler;
    switch (reason) {
    case JobExceptionReason::ExecutionThrew:
        record.type = observability::ExceptionType::ExecutionThrew;
        break;
    case JobExceptionReason::RetryExhausted:
        record.type = observability::ExceptionType::RetryExhausted;
        break;
    case JobExceptionReason::DequeuedStale:
        record.type = observability::ExceptionType::DequeuedStale;
        break;
    case JobExceptionReason::DestroyTimedOut:
        record.type = observability::ExceptionType::DestroyTimedOut;
        break;
    }
    record.roomId = event.roomId;
    record.sessionId = event.sessionId;
    record.connectionId = event.connectionId;
    record.jobId = event.jobId;
    record.statusCode = static_cast<std::uint32_t>(status);
    record.atMonoUs = event.atMonoUs;
    log->onException(record);
}

void ServerJobScheduler::setPriorityScheduling(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    priorityEnabled_ = enabled;
}

void ServerJobScheduler::setQueueParams(std::size_t capacity,
                                        protocol::MonoUs waitTimeoutUs,
                                        std::uint32_t maxAttempts,
                                        protocol::MonoUs retryIntervalUs)
{
    std::lock_guard<std::mutex> lock(mutex_);
    capacity_ = capacity == 0 ? 1 : capacity;
    waitTimeoutUs_ = waitTimeoutUs;
    maxAttempts_ = maxAttempts == 0 ? 1 : maxAttempts;
    retryIntervalUs_ = retryIntervalUs;
}

void ServerJobScheduler::setDestroyPollInterval(protocol::MonoUs intervalUs) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    destroyPollIntervalUs_ = intervalUs;
}

void ServerJobScheduler::setDeliverySuppressed(bool suppressed) noexcept
{
    deliverySuppressed_.store(suppressed, std::memory_order_relaxed);
}

void ServerJobScheduler::start()
{
    bool startWorker = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_ = true;
        accepting_ = true;
        if (!running_) {
            running_ = true;
            startWorker = true;
        }
    }
    if (startWorker) {
        worker_ = std::thread([this] { workerLoop(); });
    }
    cv_.notify_all();
}

void ServerJobScheduler::joinWorker()
{
    if (worker_.joinable()) {
        worker_.join();
    }
}

void ServerJobScheduler::stopAndJoin()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        accepting_ = false;
        running_ = false;
    }
    cv_.notify_all();
    joinWorker();
}

void ServerJobScheduler::disable()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_ = false;
        accepting_ = false;
        running_ = false;
    }
    cv_.notify_all();
    joinWorker();
}

bool ServerJobScheduler::running() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return running_;
}

std::size_t ServerJobScheduler::readySize() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

std::size_t ServerJobScheduler::waitingSize() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return waiting_.size();
}

JobPriorityStats ServerJobScheduler::priorityStats() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return priorityStats_;
}

JobAbnormalStats ServerJobScheduler::abnormalStats() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return abnormalStats_;
}

session::ServerRoomCommandOutcome ServerJobScheduler::submit(JobPtr job, bool allowInlineLegacy)
{
    const protocol::MonoUs at = clock_();
    // 切房总开关属于协议层：新路径同样在调度器统一判定。
    if (job->kind == JobKind::SwitchRoom && !syncplayer::kRoomSwitchEnabled) {
        return session::ServerRoomCommandOutcome{
            session::ServerRoomCommandOutcomeStatus::RejectedSwitchDisabled,
            job->context.fromRoomId};
    }
    // 入队校验：即时读取连接层只读快照；取不到/异常/失效一律中止。
    bool sessionValid = true;
    if (isSessionJobKind(job->kind)) {
        SessionValidator validator;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            validator = validator_;
        }
        if (!validator) {
            std::fprintf(stderr,
                         "[ServerJobScheduler] abort enqueue: session state source missing "
                         "(connection=%llu kind=%u)\n",
                         static_cast<unsigned long long>(job->context.connectionId),
                         static_cast<unsigned>(job->kind));
            return session::ServerRoomCommandOutcome{
                session::ServerRoomCommandOutcomeStatus::StaleSession,
                job->context.targetRoomId};
        }
        try {
            // 锁外调用：持锁期间绝不碰外部层。
            sessionValid = validator(job->context);
        } catch (...) {
            std::fprintf(stderr,
                         "[ServerJobScheduler] abort enqueue: session query threw "
                         "(connection=%llu kind=%u)\n",
                         static_cast<unsigned long long>(job->context.connectionId),
                         static_cast<unsigned>(job->kind));
            sessionValid = false;
        }
        if (!sessionValid) {
            return session::ServerRoomCommandOutcome{
                session::ServerRoomCommandOutcomeStatus::StaleSession,
                job->context.targetRoomId};
        }
    }

    bool inlinePath = false;
    session::ServerRoomCommandOutcomeStatus rejected = session::ServerRoomCommandOutcomeStatus::Queued;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        job->id = ++nextJobId_;
        if (job->firstEnqueuedAtUs == 0) {
            job->firstEnqueuedAtUs = at;
        }
        job->readyAtUs = at;
        job->state = JobState::Pending;

        if (!enabled_) {
            if (allowInlineLegacy) {
                inlinePath = true;
            } else {
                rejected = session::ServerRoomCommandOutcomeStatus::QueueClosed;
            }
        } else if (!accepting_) {
            rejected = session::ServerRoomCommandOutcomeStatus::QueueClosed;
        } else {
            // 同会话已有等待作业：后续作业也进等待队列，避免越过更早的作业。
            bool sameSessionWaiting = false;
            for (const JobPtr& waiting : waiting_) {
                if (waiting->context.connectionId == job->context.connectionId) {
                    sameSessionWaiting = true;
                    break;
                }
            }
            if (sameSessionWaiting) {
                if (waiting_.size() >= capacity_) {
                    rejected = session::ServerRoomCommandOutcomeStatus::QueueFull;
                } else {
                    job->state = JobState::Waiting;
                    job->notBeforeUs = 0;
                    insertBySession(waiting_, job, false);
                    cv_.notify_all();
                }
            } else if (queue_.size() < capacity_) {
                queue_.push_back(job);
                cv_.notify_all();
            } else if (waiting_.size() < capacity_) {
                // 就绪队列满：转入等待队列，等下一轮再试，而不是直接丢弃。
                job->state = JobState::Waiting;
                job->notBeforeUs = at + retryIntervalUs_;
                insertBySession(waiting_, job, false);
                cv_.notify_all();
            } else {
                rejected = session::ServerRoomCommandOutcomeStatus::QueueFull;
            }
        }
    }
    if (rejected != session::ServerRoomCommandOutcomeStatus::Queued) {
        return session::ServerRoomCommandOutcome{rejected, job->context.targetRoomId};
    }
    if (inlinePath) {
        // 队列未启用时在调用线程同步执行，不启动工作线程。
        job->attempts = 1;
        job->state = JobState::Running;
        JobAttempt attempt;
        try {
            if (executor_) {
                attempt = executor_(job);
            }
        } catch (...) {
            attempt.status = CommandStatus::FailedException;
            attempt.roomId = job->context.targetRoomId;
            std::lock_guard<std::mutex> lock(mutex_);
            ++abnormalStats_.executionThrew;
        }
        job->state = attempt.status == CommandStatus::Succeeded
            ? JobState::Succeeded
            : JobState::Failed;
        return session::ServerRoomCommandOutcome{toSessionStatus(attempt.status), attempt.roomId,
                                                 attempt.slot};
    }
    return session::ServerRoomCommandOutcome{session::ServerRoomCommandOutcomeStatus::Queued,
                                       job->context.targetRoomId};
}

bool ServerJobScheduler::submitShutdown(JobPtr job)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) {
        return false;
    }
    const protocol::MonoUs at = clock_();
    job->id = ++nextJobId_;
    if (job->firstEnqueuedAtUs == 0) {
        job->firstEnqueuedAtUs = at;
    }
    job->readyAtUs = at;
    job->state = JobState::Pending;
    queue_.push_back(job);
    cv_.notify_all();
    return true;
}

void ServerJobScheduler::insertBySession(std::deque<JobPtr>& queue,
                                         const JobPtr& job,
                                         bool beforeSameSession)
{
    const std::uint64_t connectionId = job->context.connectionId;
    if (beforeSameSession) {
        // 重试归位：插到同会话第一个作业之前，绝不越过更早的作业。
        for (auto it = queue.begin(); it != queue.end(); ++it) {
            if ((*it)->context.connectionId == connectionId) {
                queue.insert(it, job);
                return;
            }
        }
        queue.push_back(job);
        return;
    }
    // 新提交：排在同会话已排队作业之后，保持会话内先后顺序。
    for (auto it = queue.rbegin(); it != queue.rend(); ++it) {
        if ((*it)->context.connectionId == connectionId) {
            queue.insert(it.base(), job);
            return;
        }
    }
    queue.push_back(job);
}

void ServerJobScheduler::eraseJobFromQueuesLocked(const Job& job)
{
    queue_.erase(std::remove_if(queue_.begin(), queue_.end(),
                                [&job](const JobPtr& queued) {
                                    return queued.get() == &job;
                                }),
                 queue_.end());
    waiting_.erase(std::remove_if(waiting_.begin(), waiting_.end(),
                                  [&job](const JobPtr& queued) {
                                      return queued.get() == &job;
                                  }),
                   waiting_.end());
}

int ServerJobScheduler::effectivePriorityLocked(const Job& job,
                                                protocol::MonoUs nowMonoUs) const
{
    int rank = static_cast<int>(job.priority);
    if (rank == 0) {
        return rank;
    }
    const protocol::MonoUs waited =
        (job.readyAtUs != 0 && nowMonoUs > job.readyAtUs)
            ? nowMonoUs - job.readyAtUs
            : 0;
    // 防饿死：等待超龄或被让行次数达到阈值，提升到最高优先级。
    if (starvationAgeUs_ > 0 && waited >= starvationAgeUs_) {
        return 0;
    }
    if (starvationBypass_ > 0 && job.bypassCount >= starvationBypass_) {
        return 0;
    }
    return rank;
}

JobPtr ServerJobScheduler::popReadyLocked(protocol::MonoUs nowMonoUs)
{
    if (queue_.empty()) {
        return nullptr;
    }
    if (!priorityEnabled_) {
        JobPtr job = queue_.front();
        queue_.pop_front();
        return job;
    }

    // 同会话保序：某会话更早的作业出现过一次后，后续同会话作业本轮不可越过。
    std::set<std::uint64_t> blockedSessions;
    std::vector<std::size_t> candidates;
    std::size_t bestIndex = queue_.size();
    int bestRank = 0;
    for (std::size_t i = 0; i < queue_.size(); ++i) {
        const JobPtr& candidate = queue_[i];
        const std::uint64_t connectionId = candidate->context.connectionId;
        if (blockedSessions.find(connectionId) != blockedSessions.end()) {
            continue;
        }
        blockedSessions.insert(connectionId);
        candidates.push_back(i);
        const int rank = effectivePriorityLocked(*candidate, nowMonoUs);
        if (bestIndex == queue_.size() || rank < bestRank) {
            bestIndex = i;
            bestRank = rank;
        }
    }
    if (bestIndex >= queue_.size()) {
        JobPtr job = queue_.front();
        queue_.pop_front();
        return job;
    }

    JobPtr chosen = queue_[bestIndex];
    if (chosen->priority != JobPriority::High && bestRank == 0) {
        const protocol::MonoUs waited =
            (chosen->readyAtUs != 0 && nowMonoUs > chosen->readyAtUs)
                ? nowMonoUs - chosen->readyAtUs
                : 0;
        if (starvationAgeUs_ > 0 && waited >= starvationAgeUs_) {
            ++priorityStats_.promotedByAge;
        } else {
            ++priorityStats_.promotedByBypass;
        }
    }
    for (const std::size_t index : candidates) {
        if (index != bestIndex) {
            ++queue_[index]->bypassCount;
        }
    }
    queue_.erase(queue_.begin() + static_cast<std::ptrdiff_t>(bestIndex));
    return chosen;
}

void ServerJobScheduler::recordExecutionLocked(const Job& job)
{
    switch (job.priority) {
    case JobPriority::High:
        ++priorityStats_.executedHigh;
        break;
    case JobPriority::Normal:
        ++priorityStats_.executedNormal;
        break;
    case JobPriority::Low:
        ++priorityStats_.executedLow;
        break;
    case JobPriority::Idle:
        ++priorityStats_.executedIdle;
        break;
    }
}

bool ServerJobScheduler::isRetryable(const JobPtr& job, CommandStatus status) const
{
    switch (status) {
    case CommandStatus::RejectedTimeout:
    case CommandStatus::RejectedQueueFull:
        return true;
    case CommandStatus::FailedAtCapacity:
        // EnterRoom 满员立即回 SessionFull，不重试到队列超时；CreateRoom 仍可重试。
        return job->kind == JobKind::CreateRoom;
    case CommandStatus::FailedBind:
        return job->kind == JobKind::SwitchRoom;
    case CommandStatus::FailedRelease:
        return job->kind == JobKind::DestroyRoom;
    default:
        return false;
    }
}

void ServerJobScheduler::workerLoop()
{
    for (;;) {
        JobPtr job;
        SessionValidator validator;
        bool sessionJob = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            for (;;) {
                const protocol::MonoUs at = clock_();
                // 等待队列：到期、关服排空，或前面已无同会话就绪作业时放行。
                if (!waiting_.empty()) {
                    const bool gated = waiting_.front()->notBeforeUs == 0;
                    const bool due = !running_ ||
                        (gated ? queue_.empty()
                               : at >= waiting_.front()->notBeforeUs);
                    if (due) {
                        JobPtr waiting = waiting_.front();
                        waiting_.pop_front();
                        waiting->state = JobState::Pending;
                        waiting->readyAtUs = at;
                        waiting->notBeforeUs = 0;
                        insertBySession(queue_, waiting, false);
                        continue;
                    }
                }
                if (!queue_.empty()) {
                    job = popReadyLocked(at);
                    if (!job) {
                        continue;
                    }
                    job->state = JobState::Running;
                    ++job->attempts;
                    validator = validator_;
                    sessionJob = isSessionJobKind(job->kind);
                    break;
                }
                if (!running_) {
                    // 已停止接纳且两条队列都排空：退出工作线程。
                    return;
                }
                if (!waiting_.empty() && waiting_.front()->notBeforeUs != 0) {
                    const protocol::MonoUs due = waiting_.front()->notBeforeUs;
                    const protocol::MonoUs delta = due > at ? due - at : 0;
                    const protocol::MonoUs capped = delta > 50'000 ? 50'000 : delta;
                    if (capped > 0) {
                        cv_.wait_for(lock, std::chrono::microseconds(capped), [this] {
                            return !queue_.empty() || !running_;
                        });
                    }
                    continue;
                }
                cv_.wait(lock, [this] {
                    return !queue_.empty() || !running_;
                });
            }
        }

        // 出队后、执行前再复核一次会话连接状态：锁外调用，不阻塞调度。
        if (sessionJob) {
            bool valid = false;
            if (validator) {
                try {
                    valid = validator(job->context);
                } catch (...) {
                    valid = false;
                }
            }
            if (!valid) {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    job->state = JobState::Failed;
                    ++abnormalStats_.dequeuedStale;
                    eraseJobFromQueuesLocked(*job);
                }
                std::fprintf(stderr,
                             "[ServerJobScheduler] drop stale job at dequeue "
                             "(job=%llu connection=%llu kind=%u)\n",
                             static_cast<unsigned long long>(job->id),
                             static_cast<unsigned long long>(job->context.connectionId),
                             static_cast<unsigned>(job->kind));
                reportException(*job, CommandStatus::DroppedStaleSession,
                                JobExceptionReason::DequeuedStale);
                deliver(job, CommandStatus::DroppedStaleSession,
                        job->context.targetRoomId);
                continue;
            }
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            recordExecutionLocked(*job);
        }

        JobAttempt attempt;
        bool threw = false;
        try {
            if (executor_) {
                attempt = executor_(job);
            }
        } catch (...) {
            threw = true;
        }
        if (threw) {
            // 执行期异常：作业终止，彻底出队，不再调度。
            {
                std::lock_guard<std::mutex> lock(mutex_);
                job->state = JobState::Failed;
                ++abnormalStats_.executionThrew;
                eraseJobFromQueuesLocked(*job);
            }
            std::fprintf(stderr,
                         "[ServerJobScheduler] job threw, dropped (job=%llu kind=%u)\n",
                         static_cast<unsigned long long>(job->id),
                         static_cast<unsigned>(job->kind));
            reportException(*job, CommandStatus::FailedException,
                            JobExceptionReason::ExecutionThrew);
            deliver(job, CommandStatus::FailedException, job->context.targetRoomId);
            continue;
        }
        reviewAttempt(job, attempt);
    }
}

void ServerJobScheduler::reviewAttempt(const JobPtr& job,
                                       const JobAttempt& attempt)
{
    CommandStatus finalStatus = attempt.status;
    bool terminal = false;
    bool staleValidation = false;
    bool retryExhausted = false;
    bool destroyTimedOut = false;

    // 复核前重取会话状态：取不到就按死机处理，不重试、不补偿。
    bool stateAcquired = true;
    bool sessionValid = true;
    if (isSessionJobKind(job->kind)) {
        SessionValidator validator;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            validator = validator_;
        }
        if (!validator) {
            stateAcquired = false;
        } else {
            try {
                sessionValid = validator(job->context);
            } catch (...) {
                stateAcquired = false;
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        const protocol::MonoUs at = clock_();
        if (attempt.status == CommandStatus::Succeeded) {
            job->state = JobState::Succeeded;
            terminal = true;
        } else if (!accepting_) {
            // 关服已停入队：不再重试，明确收敛为队列关闭。
            job->state = JobState::Failed;
            finalStatus = CommandStatus::RejectedQueueClosed;
            terminal = true;
            eraseJobFromQueuesLocked(*job);
        } else if (job->kind == JobKind::DestroyRoom &&
                   attempt.status == CommandStatus::RejectedTimeout &&
                   job->deadlineUs != 0 && at < job->deadlineUs) {
            // 运行期销毁：按截止时刻轮询推进，不受普通重试上限约束。
            job->state = JobState::Waiting;
            job->notBeforeUs = at + destroyPollIntervalUs_;
            insertBySession(waiting_, job, true);
            cv_.notify_all();
            return;
        } else if (job->kind == JobKind::DestroyRoom &&
                   job->deadlineUs != 0 && at >= job->deadlineUs) {
            // 销毁收尾超过截止时刻：明确超时收场，异常按本层归口上报。
            job->state = JobState::Failed;
            finalStatus = CommandStatus::RejectedTimeout;
            terminal = true;
            destroyTimedOut = true;
            eraseJobFromQueuesLocked(*job);
        } else if (stateAcquired && sessionValid && isRetryable(job, attempt.status) &&
                   job->attempts < maxAttempts_ && waiting_.size() < capacity_) {
            // 未达标但可重试：转等待队列，保持同会话顺序，等间隔后下一轮再试。
            job->state = JobState::Waiting;
            job->notBeforeUs = at + retryIntervalUs_;
            insertBySession(waiting_, job, true);
            cv_.notify_all();
            return;
        } else {
            // 超过重试上限或不可重试：落到明确终态，彻底出队。
            job->state = JobState::Failed;
            terminal = true;
            const bool retryable = isRetryable(job, attempt.status);
            if (!stateAcquired || !sessionValid) {
                finalStatus = CommandStatus::DroppedStaleSession;
                ++abnormalStats_.validationFailed;
                staleValidation = true;
            } else if (retryable && job->attempts >= maxAttempts_) {
                ++abnormalStats_.retryExhausted;
                retryExhausted = true;
            } else if (retryable) {
                finalStatus = CommandStatus::RejectedQueueFull;
            }
            eraseJobFromQueuesLocked(*job);
        }
    }
    if (terminal) {
        if (destroyTimedOut) {
            reportException(*job, finalStatus, JobExceptionReason::DestroyTimedOut);
        } else if (staleValidation) {
            reportException(*job, finalStatus, JobExceptionReason::DequeuedStale);
        } else if (attempt.status == CommandStatus::FailedException) {
            reportException(*job, finalStatus, JobExceptionReason::ExecutionThrew);
        } else if (retryExhausted) {
            reportException(*job, finalStatus, JobExceptionReason::RetryExhausted);
        }
        if (finalStatus != CommandStatus::Succeeded) {
            std::fprintf(stderr,
                         "[ServerJobScheduler] job terminated (job=%llu kind=%u status=%u "
                         "attempts=%u)\n",
                         static_cast<unsigned long long>(job->id),
                         static_cast<unsigned>(job->kind),
                         static_cast<unsigned>(finalStatus),
                         static_cast<unsigned>(job->attempts));
        }
        deliver(job, finalStatus, attempt.roomId, attempt.slot);
    }
}

void ServerJobScheduler::deliver(const JobPtr& job,
                                 CommandStatus status,
                                 protocol::RoomId roomId,
                                 std::uint8_t slot)
{
    if (deliverySuppressed_.load(std::memory_order_relaxed) || !job->onDone) {
        return;
    }
    DeliveryPost post;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        post = deliveryPost_;
    }
    const session::ServerRoomCommandOutcome outcome{toSessionStatus(status), roomId, slot};
    if (post) {
        // 工作线程绝不直接回调：回执投回事件循环后再执行。
        const session::ServerRoomCommandCallback callback = job->onDone;
        post([callback, outcome] { callback(outcome); });
        return;
    }
    job->onDone(outcome);
}

} // namespace syncplayer::servercatalog
