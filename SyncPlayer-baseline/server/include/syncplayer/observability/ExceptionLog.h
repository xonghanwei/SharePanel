#pragma once

#include <cstdint>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::observability {

// 异常所属层：只用于日志归口，不参与业务判定。
enum class ExceptionLayer : std::uint8_t {
    ServerCatalog = 1, // 服务器级房间目录对象
    CatalogQueue = 2,  // Catalog 层异常队列
    Scheduler = 3,     // 调度器（无接管方时的兜底记录）
    SessionQueue = 4,  // 会话层异常队列
    RoomManager = 5,   // 房间管家层（预留注入点）
};

// 异常类型：与各层队列的异常种类一一对应。
enum class ExceptionType : std::uint8_t {
    JobFailed = 1,
    ExecutionThrew = 2,
    RetryExhausted = 3,
    DequeuedStale = 4,
    DestroyTimedOut = 5,
    ShutdownIncomplete = 6,
};

// 一条异常记录：只带身份、分类、结果码与时刻。
struct ExceptionRecord {
    ExceptionLayer layer = ExceptionLayer::Scheduler;
    ExceptionType type = ExceptionType::JobFailed;
    protocol::RoomId roomId = 0;
    protocol::Guid sessionId{};
    std::uint64_t connectionId = 0;
    std::uint64_t jobId = 0;
    std::uint32_t statusCode = 0;
    protocol::MonoUs atMonoUs = 0;
};

// 独立日志对象接口：只做记录，不参与业务判定、不回写状态、不阻塞调用方。
// 实现方必须保证 onException 快速返回（必要时自行入队/异步落盘），
// 不得在回调里反向调用房间/会话层。
class IExceptionLogSink {
public:
    virtual ~IExceptionLogSink() = default;
    virtual void onException(const ExceptionRecord& record) noexcept = 0;
};

// 默认空实现：未装配日志对象时使用，保证调用点无需判空。
class NullExceptionLogSink final : public IExceptionLogSink {
public:
    void onException(const ExceptionRecord&) noexcept override {}
};

} // namespace syncplayer::observability
