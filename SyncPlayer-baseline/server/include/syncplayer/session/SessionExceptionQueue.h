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

namespace syncplayer::session {

// 会话层异常分类：只收来自作业调度、且与会话身份相关的异常。
enum class SessionExceptionKind : std::uint8_t {
    ExecutionThrew = 1,
    RetryExhausted = 2,
    DequeuedStale = 3,
};

// 会话层异常载荷：只带身份与结果码。
struct SessionJobException {
    SessionExceptionKind kind = SessionExceptionKind::ExecutionThrew;
    std::uint8_t jobKind = 0;
    std::uint64_t jobId = 0;
    std::uint64_t connectionId = 0;
    protocol::RoomId roomId = 0;
    protocol::Guid sessionId{};
    std::uint8_t status = 0;
    protocol::MonoUs atMonoUs = 0;
};

struct SessionExceptionStats {
    std::uint64_t enqueued = 0;
    std::uint64_t processed = 0;
    std::uint64_t droppedAfterStop = 0;
};

// 会话层异常队列：与 Catalog 异常队列同构，单工作线程 FIFO。
// 调度器只往这里投递（只入队），实际处理在本层线程按序完成；
// 不参与业务判定、不回写房间状态、不在队列里关闭连接。
class SessionExceptionQueue final {
public:
    using ClockFn = std::function<protocol::MonoUs()>;
    using Handler = std::function<void(const SessionJobException&)>;

    explicit SessionExceptionQueue(Handler handler, ClockFn clock = {});
    ~SessionExceptionQueue();

    SessionExceptionQueue(const SessionExceptionQueue&) = delete;
    SessionExceptionQueue& operator=(const SessionExceptionQueue&) = delete;

    void start();
    void stopAndJoin();

    // 调度器异常入口：只入队。
    void post(SessionJobException exception);
    // 日志对象注入点：入队时上报一条记录。
    void setLogSink(observability::IExceptionLogSink* sink) noexcept;

    std::size_t pending() const;
    SessionExceptionStats stats() const;

private:
    void workerLoop();

    Handler handler_;
    ClockFn clock_;
    observability::IExceptionLogSink* logSink_ = nullptr;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;
    bool running_ = false;
    std::deque<SessionJobException> queue_;
    SessionExceptionStats stats_;
};

} // namespace syncplayer::session

