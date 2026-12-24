#include "syncplayer/servercatalog/ServerExceptionQueue.h"

#include <cstdio>
#include <utility>

#include "syncplayer/transport/MonoClock.h"

namespace syncplayer::servercatalog {

ServerExceptionQueue::ServerExceptionQueue(JobFailureHandler jobHandler, ClockFn clock)
    : jobHandler_(std::move(jobHandler))
    , clock_(std::move(clock))
{
    if (!clock_) {
        clock_ = [] { return transport::steadyNowMonoUs(); };
    }
}

ServerExceptionQueue::~ServerExceptionQueue()
{
    stopAndJoin();
}

void ServerExceptionQueue::start()
{
    bool startWorker = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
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

void ServerExceptionQueue::stopAndJoin()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void ServerExceptionQueue::setLogSink(observability::IExceptionLogSink* sink) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    logSink_ = sink;
}

void ServerExceptionQueue::postJobFailure(ServerJobFailure failure)
{
    if (failure.atMonoUs == 0) {
        failure.atMonoUs = clock_();
    }
    Entry entry;
    entry.kind = failure.kind;
    entry.job = failure;
    observability::IExceptionLogSink* log = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            ++stats_.droppedAfterStop;
            return;
        }
        ++stats_.enqueuedJob;
        queue_.push_back(entry);
        log = logSink_;
    }
    // 入队时上报日志对象：锁外调用，只记录，不回写本层状态。
    if (log != nullptr) {
        observability::ExceptionRecord record;
        record.layer = observability::ExceptionLayer::CatalogQueue;
        switch (failure.kind) {
        case ServerExceptionKind::JobFailed:
            record.type = observability::ExceptionType::JobFailed;
            break;
        case ServerExceptionKind::RetryExhausted:
            record.type = observability::ExceptionType::RetryExhausted;
            break;
        case ServerExceptionKind::DestroyTimedOut:
            record.type = observability::ExceptionType::DestroyTimedOut;
            break;
        }
        record.roomId = failure.roomId;
        record.sessionId = failure.sessionId;
        record.connectionId = failure.connectionId;
        record.jobId = failure.jobId;
        record.statusCode = failure.status;
        record.atMonoUs = failure.atMonoUs;
        log->onException(record);
    }
    cv_.notify_all();
}

std::size_t ServerExceptionQueue::pending() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

ServerExceptionStats ServerExceptionQueue::stats() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void ServerExceptionQueue::workerLoop()
{
    for (;;) {
        Entry entry;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return !queue_.empty() || !running_; });
            if (queue_.empty()) {
                if (!running_) {
                    return;
                }
                continue;
            }
            // FIFO：本层作业异常按入队顺序处理。
            entry = std::move(queue_.front());
            queue_.pop_front();
            ++stats_.processed;
        }
        deliver(entry);
    }
}

void ServerExceptionQueue::deliver(const Entry& entry)
{
    if (jobHandler_) {
        jobHandler_(entry.job);
        return;
    }
    std::fprintf(stderr,
                 "[ServerExceptionQueue] job exception (kind=%u job=%llu room=%u status=%u)\n",
                 static_cast<unsigned>(entry.job.kind),
                 static_cast<unsigned long long>(entry.job.jobId),
                 static_cast<unsigned>(entry.job.roomId),
                 static_cast<unsigned>(entry.job.status));
}

} // namespace syncplayer::servercatalog
