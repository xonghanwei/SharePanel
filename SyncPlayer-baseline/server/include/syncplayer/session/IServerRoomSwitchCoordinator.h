#pragma once

#include <cstdint>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::session {

// v5.5 切房协调请求：只描述会话与房号，不携带任何房间对象。
struct ServerRoomSwitchRequest {
    protocol::RoomId fromRoomId = 0;
    protocol::Role role = protocol::Role::Host;
    protocol::Guid fromSessionId{};
    protocol::RoomId targetRoomId = 0;
    // 目标房完成 Join 后分配的会话标识（在同一连接内可能变化）。
    protocol::Guid targetSessionId{};
    std::uint64_t connectionId = 0;
    // 连接代际：随作业入队，出队时校验连接是否仍有效。
    std::uint64_t generation = 0;
    protocol::MonoUs atMonoUs = 0;
};

// 切房结果：任一步失败都有明确落点，不留下中间状态。
enum class ServerRoomSwitchOutcome : std::uint8_t {
    // 已成功：旧房管家已释放，新房管家已绑定。
    Switched = 0,
    // 失败且仍归旧房（旧房未释放）。
    KeptOldRoom = 1,
    // 失败且已明确离房（旧房已释放、未绑定新房）。
    LeftRoom = 2,
    // 目标房已满（未创建）。
    TargetFull = 3,
    // 目标房号无效/不存在。
    TargetNotFound = 4,
    // 已入队，等待工作线程串行执行；结果不再同步返回（协调器只做入队转发）。
    Queued = 5,
    // 切房总开关关闭：未执行任何动作，旧房保持原样。
    Disabled = 6,
};

// 由中间层 RoomCatalog 实现；连接层只负责发起与按结果落地会话绑定。
class IServerRoomSwitchCoordinator {
public:
    virtual ~IServerRoomSwitchCoordinator() = default;
    virtual ServerRoomSwitchOutcome switchRoom(const ServerRoomSwitchRequest& request) = 0;
};

} // namespace syncplayer::session

