#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

#include "syncplayer/observability/ExceptionLog.h"
#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::servercatalog {

// Catalog 本层异常：只包含作业类异常，不接会话结束等别层事件。
enum class ServerExceptionKind : std::uint8_t {
    JobFailed = 1,
    RetryExhausted = 2,
    DestroyTimedOut = 3,
};

// 作业异常载荷：只带本层需要的身份与结果码。
struct ServerJobFailure {
    std::uint64_t jobId = 0;
    protocol::RoomId roomId = 0;
    protocol::Guid sessionId{};
    std::uint64_t connectionId = 0;
    std::uint8_t status = 0;
    ServerExceptionKind kind = ServerExceptionKind::JobFailed;
    protocol::MonoUs atMonoUs = 0;
};

struct ServerExceptionStats {
    std::uint64_t enqueuedJob = 0;
    std::uint64_t processed = 0;
    std::uint64_t droppedAfterStop = 0;
};

// 新栈 Catalog 层异常队列：只处理本层作业失败、重试耗尽、销毁超时。
// 单工作线程 FIFO；入队时上报日志对象，处理只在本层线程按序完成。
// 不接管会话结束事件，也不调用任何管家方法。
class ServerExceptionQueue final {
public:
    using ClockFn = std::function<protocol::MonoUs()>;
    using JobFailureHandler = std::function<void(const ServerJobFailure&)>;

    explicit ServerExceptionQueue(JobFailureHandler jobHandler, ClockFn clock = {});
    ~ServerExceptionQueue();

    ServerExceptionQueue(const ServerExceptionQueue&) = delete;
    ServerExceptionQueue& operator=(const ServerExceptionQueue&) = delete;

    void start();
    // 停止接纳，排空在册作业异常后退出线程并 join。
    void stopAndJoin();

    void postJobFailure(ServerJobFailure failure);

    // 日志对象注入点：入队时上报一条记录；只记录，不参与业务判定。
    void setLogSink(observability::IExceptionLogSink* sink) noexcept;

    std::size_t pending() const;
    ServerExceptionStats stats() const;

private:
    struct Entry {
        ServerExceptionKind kind = ServerExceptionKind::JobFailed;
        ServerJobFailure job;
    };

    void workerLoop();
    void deliver(const Entry& entry);

    JobFailureHandler jobHandler_;
    ClockFn clock_;
    observability::IExceptionLogSink* logSink_ = nullptr;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;
    bool running_ = false;
    std::deque<Entry> queue_;
    ServerExceptionStats stats_;
};

} // namespace syncplayer::servercatalog
