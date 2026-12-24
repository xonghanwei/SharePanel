#pragma once

#include <cstdint>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::session {

// 连接层主动推送的会话生命周期事件（v5.5，与拉取并存）。
enum class ServerRoomSessionEventReason : std::uint8_t {
    // 连接断开/传输层关闭。
    Disconnected = 0,
    // 心跳超时（主播存活检测或分播心跳缺失达到阈值）。
    HeartbeatTimeout = 1,
};

// 事件携带房间、角色、会话标识、绑定代际、原因与发生时刻。
// generation 用于识别“同一 Guid 已重建”，避免旧事件误伤新绑定。
struct ServerRoomSessionEvent {
    protocol::RoomId roomId = 0;
    protocol::Role role = protocol::Role::Replica;
    protocol::Guid sessionId{};
    std::uint64_t generation = 0;
    ServerRoomSessionEventReason reason = ServerRoomSessionEventReason::Disconnected;
    protocol::MonoUs atMonoUs = 0;
};

// 事件推送出口：连接层直接推给对应房间的 RoomManager。
// 收到事件的管理者立即做本房收尾（释放成员、镜像复位、交接台账登记），不再等下一次查询。
class IServerRoomLifecycleSink {
public:
    virtual ~IServerRoomLifecycleSink() = default;
    virtual void onServerRoomSessionEvent(const ServerRoomSessionEvent& event) = 0;
};

// 反向出口：房内收尾完成后，由 RoomCatalog 把“踢出该会话”的请求投回事件循环。
// 实现方只做会话层动作（发 SessionKicked、关连接、清绑定/存活），不碰房内状态。
class IServerRoomSessionKickSink {
public:
    virtual ~IServerRoomSessionKickSink() = default;
    virtual void onRoomSessionKick(const ServerRoomSessionEvent& event) = 0;
};

} // namespace syncplayer::session

