#pragma once

#include <cstdint>
#include <functional>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::session {

// v5.5 生命周期命令结果：与 Catalog 队列状态一一对应，供连接层决定后续动作。
enum class ServerRoomCommandOutcomeStatus : std::uint8_t {
    Succeeded = 0,
    // 已入队未完成：连接层按“等待回调”处理，不当作失败也不立即回包。
    Queued = 1,
    NotFound = 2,
    AtCapacity = 3,
    ReleaseFailed = 4,
    BindFailed = 5,
    QueueFull = 6,
    Timeout = 7,
    // 排队期间断线/被踢/代际不符：丢弃，不绑房。
    StaleSession = 8,
    RoomDestroying = 9,
    // 关服已停止入队：后续提交一律拒绝。
    QueueClosed = 10,
    // 切房总开关关闭：未入队，旧房绑定保持不变。
    RejectedSwitchDisabled = 11,
    // 运行期建房：显式房号已被占用。
    FailedAlreadyExists = 12,
    // 运行期建房/销毁总开关关闭。
    RejectedCreateDisabled = 13,
    RejectedDestroyDisabled = 14,
};

struct ServerRoomCommandOutcome {
    ServerRoomCommandOutcomeStatus status = ServerRoomCommandOutcomeStatus::Queued;
    // 实际目标房号（自动分配时由 Catalog 回填）。
    protocol::RoomId roomId = 0;
    // 管家分配的房内槽位（v5.6）；失败或未分配时为 kUnassignedSlot。
    std::uint8_t slot = protocol::kUnassignedSlot;
};

// 命令最终结果回调：由 Catalog 投递回事件循环后执行，回调内可以安全发包。
using ServerRoomCommandCallback = std::function<void(ServerRoomCommandOutcome)>;

// 连接层提交进房/出房/切房的唯一入口；实现方（RoomCatalog）负责 FIFO 串行。
// 返回 Queued 表示已入队，最终结果通过 onDone 回调送达（已回到事件循环）；
// 其余返回值表示未入队/已同步完成，命令不会再触发回调。
class IServerRoomCommandQueue {
public:
    virtual ~IServerRoomCommandQueue() = default;
    virtual ServerRoomCommandOutcome enter(protocol::RoomId targetRoomId,
                                     protocol::Role role,
                                     protocol::Guid sessionId,
                                     std::uint64_t connectionId,
                                     std::uint64_t generation,
                                     ServerRoomCommandCallback onDone = {}) = 0;
    virtual ServerRoomCommandOutcome leave(protocol::RoomId fromRoomId,
                                     protocol::Role role,
                                     protocol::Guid sessionId,
                                     std::uint64_t connectionId,
                                     std::uint64_t generation,
                                     ServerRoomCommandCallback onDone = {}) = 0;
    virtual ServerRoomCommandOutcome switchRoom(protocol::RoomId fromRoomId,
                                          protocol::RoomId targetRoomId,
                                          protocol::Role role,
                                          protocol::Guid sessionId,
                                          std::uint64_t connectionId,
                                          std::uint64_t generation,
                                          ServerRoomCommandCallback onDone = {}) = 0;
};

} // namespace syncplayer::session

