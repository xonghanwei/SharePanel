#include "syncplayer/session/SessionExceptionQueue.h"

#include <cstdio>
#include <utility>

#include "syncplayer/transport/MonoClock.h"

namespace syncplayer::session {

SessionExceptionQueue::SessionExceptionQueue(Handler handler, ClockFn clock)
    : handler_(std::move(handler))
    , clock_(std::move(clock))
{
    if (!clock_) {
        clock_ = [] { return transport::steadyNowMonoUs(); };
    }
}

SessionExceptionQueue::~SessionExceptionQueue()
{
    stopAndJoin();
}

void SessionExceptionQueue::start()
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

void SessionExceptionQueue::stopAndJoin()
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

void SessionExceptionQueue::setLogSink(observability::IExceptionLogSink* sink) noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    logSink_ = sink;
}

void SessionExceptionQueue::post(SessionJobException exception)
{
    if (exception.atMonoUs == 0) {
        exception.atMonoUs = clock_();
    }
    observability::IExceptionLogSink* log = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            ++stats_.droppedAfterStop;
            return;
        }
        ++stats_.enqueued;
        queue_.push_back(exception);
        log = logSink_;
    }
    if (log != nullptr) {
        observability::ExceptionRecord record;
        record.layer = observability::ExceptionLayer::SessionQueue;
        switch (exception.kind) {
        case SessionExceptionKind::ExecutionThrew:
            record.type = observability::ExceptionType::ExecutionThrew;
            break;
        case SessionExceptionKind::RetryExhausted:
            record.type = observability::ExceptionType::RetryExhausted;
            break;
        case SessionExceptionKind::DequeuedStale:
            record.type = observability::ExceptionType::DequeuedStale;
            break;
        }
        record.roomId = exception.roomId;
        record.sessionId = exception.sessionId;
        record.connectionId = exception.connectionId;
        record.jobId = exception.jobId;
        record.statusCode = exception.status;
        record.atMonoUs = exception.atMonoUs;
        log->onException(record);
    }
    cv_.notify_all();
}

std::size_t SessionExceptionQueue::pending() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

SessionExceptionStats SessionExceptionQueue::stats() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void SessionExceptionQueue::workerLoop()
{
    for (;;) {
        SessionJobException exception;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return !queue_.empty() || !running_; });
            if (queue_.empty()) {
                if (!running_) {
                    return;
                }
                continue;
            }
            // FIFO：本层异常按入队顺序处理。
            exception = std::move(queue_.front());
            queue_.pop_front();
            ++stats_.processed;
        }
        if (handler_) {
            handler_(exception);
            continue;
        }
        std::fprintf(stderr,
                     "[SessionExceptionQueue] job exception (kind=%u job=%llu "
                     "room=%u connection=%llu status=%u)\n",
                     static_cast<unsigned>(exception.kind),
                     static_cast<unsigned long long>(exception.jobId),
                     static_cast<unsigned>(exception.roomId),
                     static_cast<unsigned long long>(exception.connectionId),
                     static_cast<unsigned>(exception.status));
    }
}

} // namespace syncplayer::session

