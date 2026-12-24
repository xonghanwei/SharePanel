#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

#include "syncplayer/observability/ExceptionLog.h"
#include "syncplayer/servercatalog/ServerJobTypes.h"

namespace syncplayer::servercatalog {

// 调度器自身产生的异常分类：执行抛异常、重试耗尽、出队失效、销毁超时。
enum class JobExceptionReason : std::uint8_t {
    ExecutionThrew = 1,
    RetryExhausted = 2,
    DequeuedStale = 3,
    DestroyTimedOut = 4,
};

// 调度器异常载荷：只带身份与结果码，由注入方按作业所属层归口。
struct JobException {
    JobExceptionReason reason = JobExceptionReason::ExecutionThrew;
    JobKind kind = JobKind::EnterRoom;
    std::uint64_t jobId = 0;
    std::uint64_t connectionId = 0;
    protocol::RoomId roomId = 0;
    protocol::Guid sessionId{};
    CommandStatus status = CommandStatus::FailedException;
    protocol::MonoUs atMonoUs = 0;
};

// 新栈独立调度器：只负责调度，不持有任何房间业务状态，也不依赖旧 Catalog 类型。
// 职责：
// - 入队校验（提交线程读取连接层只读快照，取不到/失效直接拒绝）；
// - 优先级调度与同会话保序、防饿死提升；
// - 出队后执行前再次复核（只读快照；持锁期间绝不向外调用）；
// - 异常作业彻底出队，只计数并按层投递；
// - 关服排空与 join。
class ServerJobScheduler final {
public:
    using Executor = std::function<JobAttempt(const JobPtr&)>;
    using ClockFn = std::function<protocol::MonoUs()>;
    using DeliveryPost = std::function<void(std::function<void()>)>;

    ServerJobScheduler(Executor executor, ClockFn clock);
    ~ServerJobScheduler();

    ServerJobScheduler(const ServerJobScheduler&) = delete;
    ServerJobScheduler& operator=(const ServerJobScheduler&) = delete;

    // 注入点：按作业所属层投递异常。回调只允许做入队，处理由各层自己的线程完成。
    using ExceptionSink = std::function<void(const JobException&)>;
    // 作业/房间类异常出口（进入 Catalog 层异常队列）。
    void setExceptionSink(ExceptionSink sink);
    // 会话类异常出口（进入会话层异常队列）。
    void setSessionExceptionSink(ExceptionSink sink);
    // 日志对象：仅当没有层队列接管时兜底记录，不参与业务判定。
    void setExceptionLogSink(observability::IExceptionLogSink* sink) noexcept;

    void setValidator(SessionValidator validator) noexcept;
    void setDeliveryPost(DeliveryPost post);
    void setPriorityScheduling(bool enabled);
    void setQueueParams(std::size_t capacity,
                        protocol::MonoUs waitTimeoutUs,
                        std::uint32_t maxAttempts,
                        protocol::MonoUs retryIntervalUs);
    void setDestroyPollInterval(protocol::MonoUs intervalUs) noexcept;
    void setDeliverySuppressed(bool suppressed) noexcept;

    void start();
    void stopAndJoin();
    void disable();

    session::ServerRoomCommandOutcome submit(JobPtr job, bool allowInlineLegacy = true);
    bool submitShutdown(JobPtr job);

    std::size_t readySize() const;
    std::size_t waitingSize() const;
    JobPriorityStats priorityStats() const;
    JobAbnormalStats abnormalStats() const;
    bool running() const;

private:
    void workerLoop();
    JobPtr popReadyLocked(protocol::MonoUs nowMonoUs);
    int effectivePriorityLocked(const Job& job, protocol::MonoUs nowMonoUs) const;
    void recordExecutionLocked(const Job& job);
    void reviewAttempt(const JobPtr& job, const JobAttempt& attempt);
    bool isRetryable(const JobPtr& job, CommandStatus status) const;
    static void insertBySession(std::deque<JobPtr>& queue,
                                const JobPtr& job,
                                bool beforeSameSession);
    void eraseJobFromQueuesLocked(const Job& job);
    void deliver(const JobPtr& job,
                 CommandStatus status,
                 protocol::RoomId roomId,
                 std::uint8_t slot = protocol::kUnassignedSlot);
    void reportException(const Job& job,
                         CommandStatus status,
                         JobExceptionReason reason);
    void joinWorker();

    Executor executor_;
    ClockFn clock_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;
    bool enabled_ = false;
    bool running_ = false;
    bool accepting_ = false;
    bool priorityEnabled_ = true;
    std::size_t capacity_ = 64;
    protocol::MonoUs waitTimeoutUs_ = 2'000'000;
    std::uint32_t maxAttempts_ = 3;
    protocol::MonoUs retryIntervalUs_ = 200'000;
    protocol::MonoUs destroyPollIntervalUs_ = 50'000;
    protocol::MonoUs starvationAgeUs_ = 1'000'000;
    std::uint32_t starvationBypass_ = 8;
    std::uint64_t nextJobId_ = 0;
    std::deque<JobPtr> queue_;
    std::deque<JobPtr> waiting_;
    SessionValidator validator_;
    DeliveryPost deliveryPost_;
    ExceptionSink exceptionSink_;
    ExceptionSink sessionExceptionSink_;
    observability::IExceptionLogSink* exceptionLogSink_ = nullptr;
    std::atomic<bool> deliverySuppressed_{false};
    JobPriorityStats priorityStats_;
    JobAbnormalStats abnormalStats_;
};

} // namespace syncplayer::servercatalog
