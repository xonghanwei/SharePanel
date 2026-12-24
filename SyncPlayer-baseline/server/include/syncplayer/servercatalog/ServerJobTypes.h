#pragma once

#include <cstdint>
#include <functional>
#include <memory>

#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/session/IServerRoomCommandQueue.h"

namespace syncplayer::servercatalog {

// 新栈作业种类：只描述 Catalog 自己要做的事，与旧 room::RoomJobKind 无类型关系。
enum class JobKind : std::uint8_t {
    EnterRoom = 0,
    LeaveRoom = 1,
    SwitchRoom = 2,
    // 保留：仅启动期建房使用，运行期不提供外部入口。
    CreateRoom = 3,
    // 退出期销毁：只由关服路径提交。
    DestroyRoom = 4,
};

// 作业优先级：数值越小越优先。
enum class JobPriority : std::uint8_t {
    High = 0,
    Normal = 1,
    Low = 2,
    Idle = 3,
};

// 作业状态：随作业对象在就绪/等待两条队列间流转。
enum class JobState : std::uint8_t {
    Pending = 0,
    Running = 1,
    Succeeded = 2,
    Failed = 3,
    Waiting = 4,
};

// 单次尝试的结果码：与连接层结果枚举一一映射（新栈独立定义，不复用旧枚举）。
enum class CommandStatus : std::uint8_t {
    Succeeded = 0,
    FailedNotFound = 2,
    FailedAtCapacity = 3,
    FailedRelease = 4,
    FailedBind = 5,
    RejectedQueueFull = 6,
    RejectedTimeout = 7,
    DroppedStaleSession = 8,
    RejectedRoomDestroying = 9,
    RejectedQueueClosed = 10,
    RejectedSwitchDisabled = 11,
    FailedAlreadyExists = 12,
    RejectedCreateDisabled = 13,
    RejectedDestroyDisabled = 14,
    FailedException = 15,
};

struct JobPriorityStats {
    std::uint64_t executedHigh = 0;
    std::uint64_t executedNormal = 0;
    std::uint64_t executedLow = 0;
    std::uint64_t executedIdle = 0;
    std::uint64_t promotedByAge = 0;
    std::uint64_t promotedByBypass = 0;
};

// 异常作业统计：只计数，不保留作业。
struct JobAbnormalStats {
    std::uint64_t dequeuedStale = 0;
    std::uint64_t executionThrew = 0;
    std::uint64_t retryExhausted = 0;
    std::uint64_t validationFailed = 0;
};

struct JobContext {
    std::uint64_t connectionId = 0;
    std::uint64_t generation = 0;
    protocol::Role role = protocol::Role::Replica;
    protocol::Guid sessionId{};
    // 切房目标会话标识；0 表示沿用 Guid。
    protocol::Guid targetSessionId{};
    protocol::RoomId fromRoomId = 0;
    protocol::RoomId targetRoomId = 0;
};

// 一次执行的返回：提交侧据此复核是否达标。
struct JobAttempt {
    CommandStatus status = CommandStatus::Succeeded;
    protocol::RoomId roomId = 0;
    // v5.6：进房/切房成功时由管家回填的槽位。
    std::uint8_t slot = protocol::kUnassignedSlot;
};

struct Job {
    std::uint64_t id = 0;
    JobKind kind = JobKind::EnterRoom;
    JobPriority priority = JobPriority::Low;
    std::uint32_t bypassCount = 0;
    JobContext context;
    bool sessionValid = true;
    std::uint32_t attempts = 0;
    JobState state = JobState::Pending;
    protocol::MonoUs readyAtUs = 0;
    protocol::MonoUs firstEnqueuedAtUs = 0;
    protocol::MonoUs notBeforeUs = 0;
    protocol::MonoUs deadlineUs = 0;
    session::ServerRoomCommandCallback onDone;
};

using JobPtr = std::shared_ptr<Job>;

// 出队校验：会话是否仍然有效（只读快照）。
using SessionValidator = std::function<bool(const JobContext&)>;

inline bool isSessionJobKind(JobKind kind) noexcept
{
    return kind == JobKind::EnterRoom ||
           kind == JobKind::LeaveRoom ||
           kind == JobKind::SwitchRoom;
}

// 新栈结果码 → 会话层契约结果码：只在边界处搬运，不改语义。
inline session::ServerRoomCommandOutcomeStatus toSessionStatus(CommandStatus status) noexcept
{
    switch (status) {
    case CommandStatus::Succeeded:
        return session::ServerRoomCommandOutcomeStatus::Succeeded;
    case CommandStatus::FailedNotFound:
        return session::ServerRoomCommandOutcomeStatus::NotFound;
    case CommandStatus::FailedAtCapacity:
        return session::ServerRoomCommandOutcomeStatus::AtCapacity;
    case CommandStatus::FailedRelease:
        return session::ServerRoomCommandOutcomeStatus::ReleaseFailed;
    case CommandStatus::FailedBind:
        return session::ServerRoomCommandOutcomeStatus::BindFailed;
    case CommandStatus::RejectedQueueFull:
        return session::ServerRoomCommandOutcomeStatus::QueueFull;
    case CommandStatus::RejectedTimeout:
        return session::ServerRoomCommandOutcomeStatus::Timeout;
    case CommandStatus::DroppedStaleSession:
        return session::ServerRoomCommandOutcomeStatus::StaleSession;
    case CommandStatus::RejectedRoomDestroying:
        return session::ServerRoomCommandOutcomeStatus::RoomDestroying;
    case CommandStatus::RejectedQueueClosed:
        return session::ServerRoomCommandOutcomeStatus::QueueClosed;
    case CommandStatus::RejectedSwitchDisabled:
        return session::ServerRoomCommandOutcomeStatus::RejectedSwitchDisabled;
    case CommandStatus::FailedAlreadyExists:
        return session::ServerRoomCommandOutcomeStatus::FailedAlreadyExists;
    case CommandStatus::RejectedCreateDisabled:
        return session::ServerRoomCommandOutcomeStatus::RejectedCreateDisabled;
    case CommandStatus::RejectedDestroyDisabled:
        return session::ServerRoomCommandOutcomeStatus::RejectedDestroyDisabled;
    case CommandStatus::FailedException:
        return session::ServerRoomCommandOutcomeStatus::ReleaseFailed;
    }
    return session::ServerRoomCommandOutcomeStatus::Queued;
}

} // namespace syncplayer::servercatalog
